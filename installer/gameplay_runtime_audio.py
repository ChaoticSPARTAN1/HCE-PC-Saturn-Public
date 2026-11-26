"""Pack original gameplay effect audio into independently readable SCSP clips."""
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import zlib

from .audio_decode import AudioDecoder
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .pc_cache_reader import PcCacheReader
from .multiplayer_audio import multiplayer_sound_bindings, shield_feedback_sound_bindings, sound_datums
from .scsp_pcm import encode_scsp_pcm
from .source_audio import SoundResources, prepare_audio_pack
from .source_catalog import MAPS
from .source_world import _block, _dependency, fields
from .xiso import _private_output


SECTOR = 2048
FILE_NAME = "MATCHSFX.HCA"
POWERUP_FILE_NAME = "POWERUP.HCA"
SHIELD_FILE_NAME = "SHIELD.HCA"
SHIELD_MAGIC = b"HCSB"
SHIELD_CLIP_MAGIC = b"HCS8"
SHIELD_SLOTS = (
    ("shield_hit", 11025, 0x0002),
    ("shield_low", 11025, 0x0003),
    ("shield_depleted", 11025, 0x0003),
    ("shield_recharge", 8000, 0x0002),
    ("blood_splatter", 11025, 0x0002),
)
POWERUP_SLOTS = {"health_pack": 0, "overshield": 1, "active_camouflage": 2}
ROLES = {"firing": 0, "reload": 1, "empty": 2, "chamber": 3, "misfire": 4,
         "reload_empty": 5, "reload_full": 6, "ready": 7, "melee": 8,
         "animation_fire": 9, "animation_chamber": 10, "detonate": 11, "teleport": 12,
         "grenade_throw": 13, "grenade_contact": 14, "grenade_detonate": 15, "grenade_surface_detonate": 16,
         "charge_start": 17, "charge_loop": 18, "overheat_exit": 19, "overheat_recoil": 20,
         "reload_enter": 21, "reload_exit_empty": 22, "reload_exit_full": 23,
         "supercombine": 24,
         "veh_chaingun_fire": 25, "veh_scorpion_rumble": 26,
         "veh_scorpion_engine": 27, "veh_warthog_engine": 28, "veh_ghost_engine": 29,
         "veh_banshee_engine": 30, "veh_turret_loop": 31}
WORLD_SUBJECT = 10
GRENADE_SUBJECT = 11
VEHICLE_SUBJECT = 13
FLAMETHROWER_SUBJECT = 9
NEEDLER_SUBJECT = 4
FLAMETHROWER_LOOP_MAX_FRAMES = 22050
PORTAL_PCM_CAPACITY = 0x1dc00
ROW_BYTES = 44
MAX_BANK = 128 << 20


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _read(path, limit):
    path = checked_path(path)
    if path.stat().st_size > limit:
        raise SourceError("CAPACITY", "Gameplay sound input exceeds the byte bound")
    data = path.read_bytes()
    if len(data) > limit:
        raise SourceError("CAPACITY", "Gameplay sound input grew past the byte bound")
    return data


def _pad(bytes_):
    return (-bytes_) % SECTOR


def _sound_edges(weapon):
    for trigger_index, trigger in enumerate(weapon["triggers"]):
        for effect_index, effect in enumerate(trigger["sounds"]):
            for role in ("firing", "empty", "misfire"):
                for sound in effect[role]:
                    yield trigger_index, effect_index, role, sound
        for sound in trigger.get("terminal_sounds", ()):
            if sound["event"] == 0 and sound["delay"] == [0.0, 0.0] and sound["environment"] <= 1 and not sound["violence"]:
                yield trigger_index, 0, "detonate", sound
    for magazine_index, magazine in enumerate(weapon["magazines"]):
        for role in ("reload", "chamber"):
            for sound in magazine[role + "_sounds"]:
                yield 0, magazine_index, role, sound
    for sound in weapon.get("animation_sounds", ()):
        yield 0, 0, sound["role"], {"event": None, "part": None, **sound}
    if "charge_audio" in weapon:
        for role in ("start", "loop"):
            yield 0, 0, "charge_"+role, {"event": None, "part": None, **weapon["charge_audio"]["sounds"][role]}


def _powerup_sound_edges(source, name, source_sha256):
    powerups = source.get("powerups") or {}
    for key in sorted(powerups, key=lambda item: (POWERUP_SLOTS.get(item, 255), item)):
        entry = powerups[key]
        if not isinstance(entry, dict):
            continue
        sound = entry.get("pickup_sound")
        if not sound:
            continue
        if key not in POWERUP_SLOTS or sound.get("class") != "snd!":
            raise SourceError("INTEGRITY", "Unknown powerup pickup sound binding")
        yield POWERUP_SLOTS[key], key, name, source_sha256, sound


def _map_sound_edges(source, name, source_sha256):
    if len(source["weapons"]) != WORLD_SUBJECT:
        raise SourceError("INTEGRITY", "Gameplay sound weapon inventory differs")
    for expected_id, weapon in enumerate(source["weapons"]):
        if weapon["id"] != expected_id:
            raise SourceError("INTEGRITY", "Gameplay sound weapons are out of registry order")
        fields = weapon["source"]
        for trigger, effect, role, sound in _sound_edges(fields):
            yield expected_id, fields["source_map"], fields["source_cache_sha256"], trigger, effect, role, sound
    world_sounds = source.get("world_sounds", ())
    if len(world_sounds) > 1:
        raise SourceError("INTEGRITY", "Duplicate multiplayer world sound binding")
    for sound in world_sounds:
        if sound["role"] != "teleport" or sound["slot"] != 0x1b or sound["class"] != "snd!":
            raise SourceError("INTEGRITY", "Unknown multiplayer world sound binding")
        yield WORLD_SUBJECT, name, source_sha256, 0, 0, sound["role"], {"event": None, "part": None, **sound}
    grenades = source.get("grenade_visuals", ())
    if grenades and len(grenades) != 2:
        raise SourceError("INTEGRITY", "Gameplay sound grenade inventory differs")
    for index, grenade in enumerate(grenades):
        for sound in grenade.get("sound_events", ()):
            role, material, variant = sound["role"], sound["material"], sound["variant"]
            if role not in ("grenade_throw", "grenade_contact", "grenade_detonate", "grenade_surface_detonate") or (
                    not 0 <= material < 33 or variant not in (0, 1) or sound["class"] != "snd!"):
                raise SourceError("INTEGRITY", "Invalid grenade sound binding")
            yield GRENADE_SUBJECT + index, name, source_sha256, material, variant, role, sound


def _half_rate_mono(pcm):
    samples = tuple(sample for sample, in struct.iter_unpack("<h", pcm))
    # Binomial low-pass filtering precedes decimation. Edge samples extend
    # the source so the attack and tail retain the original duration.
    padded = (samples[0],)*3 + samples + (samples[-1],)*3
    filtered = ((sum(a*b for a,b in zip(padded[i:i+7],(1,6,15,20,15,6,1)))+32)//64
                for i in range(0,len(samples),2))
    return b"".join(struct.pack("<h",value) for value in filtered)


def _slice_loop_mono_s16le(pcm, max_frames):
    """Extract a zero-crossing-aligned loop window from an overlong owned mono loop."""
    samples = struct.unpack(f"<{len(pcm) // 2}h", pcm)
    n = len(samples)
    if n <= max_frames:
        return pcm, n
    target_start = min(n - max_frames, max(0, n // 8))
    start = target_start
    search_end = min(n - max_frames, target_start + 512)
    for i in range(max(1, target_start), search_end):
        if samples[i - 1] <= 0 < samples[i]:
            start = i
            break
    target_end = min(n, start + max_frames)
    end = target_end
    for i in range(target_end - 1, max(start + 1024, target_end - 512), -1):
        if samples[i - 1] <= 0 < samples[i]:
            end = i
            break
    if (end - start) & 1:
        end -= 1
    sliced = samples[start:end]
    return struct.pack(f"<{len(sliced)}h", *sliced), len(sliced)


def _placed_vehicle_families(reader, definitions):
    """Return the set of vehicle families placed in the map's scenario tag."""
    if not reader.tags:
        return set()
    scnr = reader.tags[0]
    skind = definitions.fourcc_struct(scnr.group)
    pcount, pblock, pstride, pkind = _block(reader, definitions, scnr.address, skind, "vehicle palette")
    if not pcount:
        return set()
    pname_off = fields(definitions, pkind)["name"][0]
    palette = []
    for i in range(pcount):
        datum = _dependency(reader, pblock + i * pstride + pname_off)
        tag = reader.tag(datum) if datum != 0xFFFFFFFF else None
        palette.append(tag.name.lower() if tag else "")
    vcount, vblock, vstride, vkind = _block(reader, definitions, scnr.address, skind, "vehicles")
    vtype_off = fields(definitions, vkind)["type"][0]
    families = set()
    for i in range(vcount):
        ti = struct.unpack("<h", reader.read(vblock + i * vstride + vtype_off, 2))[0]
        if not 0 <= ti < len(palette):
            continue
        path = palette[ti]
        if "rwarthog" in path:
            families.add("rwarthog")
        elif "warthog" in path:
            families.add("warthog")
        elif "ghost" in path:
            families.add("ghost")
        elif "scorpion" in path:
            families.add("scorpion")
        elif "banshee" in path:
            families.add("banshee")
        elif "turret" in path:
            families.add("turret")
    return families


def _extended_sfx_bindings(reader, definitions):
    """Resolve verified owned weapon/vehicle snd! tags directly from the map cache."""
    by_path = {tag.name.lower(): tag for tag in reader.tags if tag.group_name == "snd!"}
    placed = _placed_vehicle_families(reader, definitions)
    specs = [
        (FLAMETHROWER_SUBJECT, "firing", r"sound\sfx\weapons\flamethrower\fire", FLAMETHROWER_LOOP_MAX_FRAMES, True),
        (NEEDLER_SUBJECT, "supercombine", r"sound\sfx\impulse\impacts\needler_super_expl", 0, False),
    ]
    if "warthog" in placed or "scorpion" in placed:
        specs.append((VEHICLE_SUBJECT, "veh_chaingun_fire", r"sound\sfx\weapons\chaingun\fire", 0, False))
    if "scorpion" in placed:
        specs.append((VEHICLE_SUBJECT, "veh_scorpion_rumble", r"sound\sfx\impulse\impacts\scorpion_suspension", 0, False))
        specs.append((VEHICLE_SUBJECT, "veh_scorpion_engine", r"sound\sfx\vehicles\warthog_engine", 0, True))
    if "warthog" in placed or "rwarthog" in placed:
        specs.append((VEHICLE_SUBJECT, "veh_warthog_engine", r"sound\sfx\vehicles\warthog_7_engine", 0, True))
    if "ghost" in placed:
        specs.append((VEHICLE_SUBJECT, "veh_ghost_engine", r"sound\sfx\vehicles\ghost_lp", 0, True))
    if "banshee" in placed:
        specs.append((VEHICLE_SUBJECT, "veh_banshee_engine", r"sound\sfx\vehicles\banshee_engine", 0, True))
    if "turret" in placed:
        specs.append((VEHICLE_SUBJECT, "veh_turret_loop", r"sound\sfx\vehicles\c_turret2", 0, True))
    resolved = []
    for subject, role, tag_path, max_frames, single_perm in specs:
        tag = by_path.get(tag_path)
        if tag is None:
            raise SourceError("MISSING_SOURCE", f"Map missing expected owned sound tag: {tag_path}")
        resolved.append({
            "subject": subject,
            "role": role,
            "path": tag.name,
            "datum": tag.datum,
            "max_frames": max_frames,
            "single_perm": single_perm,
        })
    return resolved


def _pcm_to_mono_samples(pcm_s16le, channels):
    raw = struct.unpack(f"<{len(pcm_s16le) // 2}h", pcm_s16le)
    if channels == 1:
        return list(raw)
    if channels == 2:
        return [(raw[i] + raw[i + 1]) // 2 for i in range(0, len(raw), 2)]
    raise SourceError("UNSUPPORTED_FORMAT", "Unsupported channel count for 8-bit feedback clip")


def _slice_owned_pcm(samples, role, src_rate):
    """Trim trailing silence or isolate one clean original beep cycle for loopable cues."""
    if not samples:
        raise SourceError("INTEGRITY", "Original feedback audio clip is empty")
    if role in ("shield_low", "shield_depleted"):
        # Detect consecutive silence-to-beep transitions (1ms resolution) to isolate one clean cycle.
        step = max(1, src_rate // 1000)
        in_beep = False
        onsets = []
        for i in range(0, len(samples) - step, step):
            peak = max(abs(x) for x in samples[i:i + step])
            if peak > 300 and not in_beep:
                in_beep = True
                onsets.append(i)
            elif peak <= 100 and in_beep:
                in_beep = False
        if len(onsets) < 2:
            raise SourceError("INTEGRITY", f"Could not isolate a clean original beep cycle for {role}")
        start = max(0, onsets[0] - step)
        end = max(start + step * 10, onsets[1] - step)
        return samples[start:end]
    # Trim dead trailing silence while preserving a clean release tail.
    last_nz = len(samples) - 1
    while last_nz > 0 and abs(samples[last_nz]) < 200:
        last_nz -= 1
    end = min(len(samples), last_nz + 1 + max(64, src_rate // 80))
    return samples[:end]


def _resample_mono_s8(samples, src_rate, dst_rate):
    """Band-limited downsample and signed 8-bit quantization for SCSP 8-bit PCM."""
    if not samples or src_rate <= 0 or dst_rate <= 0 or dst_rate > src_rate:
        raise SourceError("INVALID_ARGUMENT", "Invalid sample rate conversion for SCSP 8-bit clip")
    if dst_rate * 2 == src_rate:
        # Exact 2x binomial low-pass + decimation.
        padded = [samples[0]] * 3 + samples + [samples[-1]] * 3
        out = bytearray()
        for i in range(0, len(samples), 2):
            v = (padded[i] + 6 * padded[i + 1] + 15 * padded[i + 2] + 20 * padded[i + 3] +
                 15 * padded[i + 4] + 6 * padded[i + 5] + padded[i + 6] + 32) // 64
            q = (v + 128) >> 8
            if q > 127:
                q = 127
            elif q < -128:
                q = -128
            out.append(q & 0xFF)
    else:
        # Box-averaged anti-aliased resampling to dst_rate (e.g., 22050 -> 8000 Hz).
        out_frames = max(2, (len(samples) * dst_rate + src_rate // 2) // src_rate)
        out = bytearray(out_frames)
        n = len(samples)
        for j in range(out_frames):
            lo = (j * n) // out_frames
            hi = ((j + 1) * n) // out_frames
            if hi <= lo:
                hi = min(n, lo + 1)
            avg = sum(samples[lo:hi]) // (hi - lo)
            q = (avg + 128) >> 8
            if q > 127:
                q = 127
            elif q < -128:
                q = -128
            out[j] = q & 0xFF
    # Keep even byte length so 16-bit SCSP DMA transfers stay word-aligned.
    if len(out) & 1:
        out.append(0)
    if len(out) > 65535:
        raise SourceError("CAPACITY", "8-bit feedback clip exceeds SCSP 65535-sample slot limit")
    return bytes(out)


def _encode_shield_clip(pcm_s16le, *, src_rate, src_channels, dst_rate, role, flags):
    mono = _pcm_to_mono_samples(pcm_s16le, src_channels)
    sliced = _slice_owned_pcm(mono, role, src_rate)
    pcm_s8 = _resample_mono_s8(sliced, src_rate, dst_rate)
    header = struct.pack(">4sIIHH", SHIELD_CLIP_MAGIC, dst_rate, len(pcm_s8), flags, 0)
    return header + pcm_s8, len(pcm_s8)


def _build_shield_feedback_bank(map_feedback_rows, decoded, decoded_root, budget):
    """Pack SHIELD.HCA (HCSB v1) containing strictly owned 8-bit signed shield + blood clips."""
    if len(map_feedback_rows) != len(MAPS):
        raise SourceError("INTEGRITY", "Shield feedback bank requires all 19 maps")
    clips, clip_info = {}, {}
    map_slots = []
    for map_name, bindings, refs in map_feedback_rows:
        by_datum = {}
        for ref in refs:
            by_datum.setdefault(ref["datum"], []).append(ref)
        row_slots = []
        for slot_idx, (role, dst_rate, flags) in enumerate(SHIELD_SLOTS):
            budget.check()
            sound = bindings.get(role)
            if not sound or sound.get("class") != "snd!":
                raise SourceError("MISSING_SOURCE", f"Map {map_name} missing original feedback sound {role}")
            candidates = [r for r in by_datum.get(sound["datum"], ())
                          if r.get("pitch_range", 0) == 0 and r.get("next_index", 65535) == 65535]
            if not candidates:
                raise SourceError("MISSING_SOURCE", f"Map {map_name} has no decoded clip for {role}")
            candidates.sort(key=lambda r: r["permutation"])
            ref = candidates[0]
            key = ref["decoded"]
            if not isinstance(key, str) or not re.fullmatch("[0-9a-f]{64}", key):
                raise SourceError("INTEGRITY", "Feedback PCM decode identity is malformed")
            meta = decoded["decoded"][key]
            clip_key = _sha(f"s8:{role}:{dst_rate}:{key}".encode("ascii"))
            if clip_key not in clips:
                pcm = _read(Path(decoded_root) / "pcm" / (key + ".pcm"), 4 << 20)
                if len(pcm) != meta["bytes"] or _sha(pcm) != meta["pcm_sha256"] or (
                    len(pcm) != meta["frames"] * meta["channels"] * 2):
                    raise SourceError("INTEGRITY", "Verified original feedback PCM differs from decode receipt")
                payload, out_frames = _encode_shield_clip(
                    pcm, src_rate=meta["sample_rate_hz"], src_channels=meta["channels"],
                    dst_rate=dst_rate, role=role, flags=flags)
                clips[clip_key] = payload
                clip_info[clip_key] = {
                    "role": role, "rate": dst_rate, "frames": out_frames, "flags": flags,
                    "bytes": len(payload), "scsp_aligned_bytes": (out_frames + 31) & ~31,
                    "source_rate": meta["sample_rate_hz"], "source_frames": meta["frames"],
                    "source_pcm_sha256": meta["pcm_sha256"], "sha256": _sha(payload),
                }
            row_slots.append((slot_idx, role, sound, key, clip_key, dst_rate, flags))
        map_slots.append((map_name, row_slots))

    offsets = {}
    cursor = SECTOR
    for ck in sorted(clips):
        payload = clips[ck]
        offsets[ck] = cursor
        clip_info[ck]["offset"] = cursor
        cursor += len(payload) + _pad(len(payload))
    header = bytearray(struct.pack(">4sIII", SHIELD_MAGIC, 1, len(MAPS), len(SHIELD_SLOTS)))
    evidence = []
    for map_name, row_slots in map_slots:
        slots_ev = []
        scsp_total = 0
        for slot_idx, role, sound, key, ck, dst_rate, flags in row_slots:
            payload = clips[ck]
            crc = zlib.crc32(payload) & 0xFFFFFFFF
            header.extend(struct.pack(">IIIHH", offsets[ck], len(payload), crc, dst_rate, flags))
            scsp_total += clip_info[ck]["scsp_aligned_bytes"]
            slots_ev.append({
                "slot": slot_idx, "role": role, "source_tag": sound["path"],
                "source_datum": sound["datum"], "pcm_identity": key,
                "offset": offsets[ck], "bytes": len(payload), "crc32": crc,
                "rate": dst_rate, "flags": flags,
                "scsp_aligned_bytes": clip_info[ck]["scsp_aligned_bytes"],
            })
        evidence.append({"map": map_name, "scsp_aligned_bytes": scsp_total, "slots": slots_ev})
    if len(header) > SECTOR or cursor > MAX_BANK:
        raise SourceError("CAPACITY", "Shield feedback bank exceeds sector header or bank limit")
    header.extend(bytes(SECTOR - len(header)))
    bank = bytearray(header)
    for ck in sorted(clips):
        payload = clips[ck]
        bank.extend(payload)
        bank.extend(bytes(_pad(len(payload))))
    manifest = {
        "schema": "saturn-shield-feedback-audio-v1",
        "file": SHIELD_FILE_NAME,
        "file_bytes": len(bank),
        "sha256": _sha(bytes(bank)),
        "clips": clip_info,
        "maps": evidence,
    }
    return bytes(bank), manifest


def build_gameplay_sfx_bundle(*, gameplay_root, decoded_root, output, cancel=None, progress=None):
    """Preserve selected original gameplay sound permutations and rates."""
    gameplay_root, decoded_root = Path(gameplay_root), Path(decoded_root)
    gameplay_bytes = _read(gameplay_root / "MANIFEST.json", 1 << 20)
    decoded_bytes = _read(decoded_root / "MANIFEST.json", 32 << 20)
    gameplay, decoded = json.loads(gameplay_bytes), json.loads(decoded_bytes)
    if (gameplay.get("schema") != "saturn-gameplay-bundle-v1" or
        [(row["map"], row["edition"]) for row in gameplay["maps"]] != list(MAPS)):
        raise SourceError("INTEGRITY", "Gameplay sound source requires all cooked maps")
    if (decoded.get("schema") != "decoded-audio-source-v1" or
        decoded.get("tools_verified_after") is not True or
        decoded.get("channels_preserved") is not True or decoded.get("sample_rates_preserved") is not True or
        decoded.get("resampled") is not False or
        [(row["map"], row["edition"]) for row in decoded["maps"]] != list(MAPS)):
        raise SourceError("INTEGRITY", "Gameplay sound requires the verified original PCM inventory")
    pcm_by_map, sha_by_map, ext_by_map = {}, {}, {}
    for row in decoded["maps"]:
        if len(row["references"]) > 65536:
            raise SourceError("CAPACITY", "Source sound reference count exceeds per-map bound")
        sha_by_map[row["map"]] = row["source_sha256"]
        ext_by_map[row["map"]] = row.get("extended_sfx", ())
        by_datum = {}
        for reference in row["references"]:
            by_datum.setdefault(reference["datum"], []).append(reference)
        pcm_by_map[row["map"]] = by_datum

    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Gameplay sound output or staging already exists")
    budget = Budget(1800.0, cancel, progress)
    clips, clip_info, pages, evidence, needs_streaming = {}, {}, [], [], []
    powerup_clips, powerup_info, powerup_maps = {}, {}, []
    clip_bytes = 0
    for index, map_info in enumerate(gameplay["maps"]):
        map_name = map_info["map"]
        budget.check(stage="gameplay-sound", map=map_name, maps_done=index, maps_total=len(MAPS))
        original = _read(gameplay_root / (map_name + ".json"), 64 << 20)
        if _sha(original) != map_info["sha256"]:
            raise SourceError("INTEGRITY", "Cooked gameplay sound source changed")
        row = json.loads(original)
        if row["source_sha256"] != map_info["source_sha256"] or row["source_sha256"] != sha_by_map[map_name]:
            raise SourceError("INTEGRITY", "Gameplay and decoded sound bind different source caches")
        bindings, map_evidence = [], []
        for expected_id, origin, origin_sha, trigger, effect, role, sound in _map_sound_edges(
                row["source"], map_name, row["source_sha256"]):
            if sha_by_map.get(origin) != origin_sha:
                raise SourceError("INTEGRITY", "Gameplay sound source map hash differs")
            budget.check()
            refs = pcm_by_map[origin].get(sound["datum"])
            if not refs:
                raise SourceError("MISSING_SOURCE", "Original gameplay sound is absent from decoded inventory")
            if role == "teleport" and len(refs) != 1:
                raise SourceError("UNSUPPORTED_FORMAT", "Teleporter cue requires one complete source clip")
            if not 0 <= trigger < (33 if expected_id >= GRENADE_SUBJECT else 16) or not 0 <= effect < 64:
                raise SourceError("CAPACITY", "Weapon sound trigger or effect exceeds native range")
            part = (sound["event"] or 0) * 64 + (sound["part"] or 0)
            for ref in refs:
                key = ref["decoded"]
                if not isinstance(key, str) or not re.fullmatch("[0-9a-f]{64}", key):
                    raise SourceError("INTEGRITY", "PCM decode identity is malformed")
                metadata = decoded["decoded"][key]
                record = {"weapon": expected_id, "role": role, "trigger": trigger,
                    "effect": effect, "part": part, "pitch": ref["pitch_range"],
                    "permutation": ref["permutation"], "source_cache_sha256": sha_by_map[origin],
                    "source_datum": sound["datum"], "source_tag": sound["path"], "pcm_identity": key,
                    "source_animation": sound.get("animation"), "source_frame": sound.get("frame", 0)}
                complete_single = (ref.get("next_index", 65535) == 65535 and
                                   ref["permutation"] < ref.get("actual_count", 256))
                half_rate = (role != "teleport" and complete_single and
                             65535 < metadata["frames"] <= 65535 * 2 and
                             metadata["channels"] == 1 and metadata["sample_rate_hz"] == 22050)
                target_frames = (metadata["frames"] + 1) // 2 if half_rate else metadata["frames"]
                if target_frames > 65535 or not complete_single:
                    if role == "teleport":
                        raise SourceError("UNSUPPORTED_FORMAT", "Teleporter cue needs streamed playback")
                    needs_streaming.append({"map": map_name, **record})
                    continue
                if role == "teleport" and metadata["bytes"] > PORTAL_PCM_CAPACITY:
                    raise SourceError("CAPACITY", "Teleporter cue exceeds reserved sound RAM")
                if not 0 <= ref["pitch_range"] < 64 or not 0 <= ref["permutation"] < 256:
                    raise SourceError("CAPACITY", "Weapon sound pitch/permutation exceeds native range")
                clip_key = _sha(("half-rate:" + key).encode("ascii")) if half_rate else key
                if half_rate:
                    record["target_pcm_identity"] = clip_key
                if clip_key not in clips:
                    pcm = _read(decoded_root / "pcm" / (key + ".pcm"), 65535 * 4)
                    if len(pcm) != metadata["bytes"] or _sha(pcm) != metadata["pcm_sha256"] or (
                        len(pcm) != metadata["frames"] * metadata["channels"] * 2):
                        raise SourceError("INTEGRITY", "Verified original PCM differs from decode receipt")
                    rate = 11025 if half_rate else metadata["sample_rate_hz"]
                    target_pcm = _half_rate_mono(pcm) if half_rate else pcm
                    clip = encode_scsp_pcm(target_pcm, rate=rate, channels=metadata["channels"])
                    clip_bytes += len(clip) + _pad(len(clip))
                    if clip_bytes > MAX_BANK:
                        raise SourceError("CAPACITY", "Source sound data exceeds bank byte bound")
                    clips[clip_key] = clip
                    clip_info[clip_key] = {"sha256": _sha(clip), "source_pcm_sha256": _sha(pcm),
                                           "bytes": len(clip), "frames": target_frames,
                                           "rate": rate, "channels": metadata["channels"]}
                    if half_rate:
                        clip_info[clip_key].update(source_rate=22050,source_frames=metadata["frames"])
                bindings.append((expected_id, ROLES[role], trigger, effect, part,
                                 ref["pitch_range"], ref["permutation"], sound.get("frame", 0), clip_key))
                map_evidence.append(record)
        for ext in ext_by_map.get(map_name, ()):
            budget.check()
            subject = ext["subject"]
            role = ext["role"]
            if role not in ROLES:
                raise SourceError("INTEGRITY", f"Unknown extended sound role: {role}")
            refs = pcm_by_map[map_name].get(ext["datum"])
            if not refs:
                raise SourceError("MISSING_SOURCE", f"Extended sound {ext['path']} absent from decoded inventory")
            candidates = [r for r in refs if r.get("pitch_range", 0) == 0 and
                          r.get("next_index", 65535) == 65535 and
                          r["permutation"] < r.get("actual_count", 256)]
            if not candidates:
                raise SourceError("UNSUPPORTED_FORMAT", f"Extended sound {ext['path']} has no complete pitch-0 clip")
            candidates.sort(key=lambda r: r["permutation"])
            if ext.get("single_perm"):
                candidates = candidates[:1]
            max_frames = int(ext.get("max_frames", 0) or 0)
            for ref in candidates:
                key = ref["decoded"]
                if not isinstance(key, str) or not re.fullmatch("[0-9a-f]{64}", key):
                    raise SourceError("INTEGRITY", "Extended PCM decode identity is malformed")
                metadata = decoded["decoded"][key]
                if metadata["channels"] != 1:
                    raise SourceError("UNSUPPORTED_FORMAT", f"Extended sound {ext['path']} must be mono")
                use_slice = max_frames > 0 and metadata["frames"] > max_frames
                raw_frames = max_frames if use_slice else metadata["frames"]
                half_rate = (not use_slice and 65535 < raw_frames <= 65535 * 2 and
                             metadata["sample_rate_hz"] == 22050)
                if not use_slice and ((raw_frames + 1) // 2 if half_rate else raw_frames) > 65535:
                    raise SourceError("CAPACITY", f"Extended sound {ext['path']} exceeds SCSP frame bound")
                clip_key = (_sha(f"slice:{max_frames}:{key}".encode("ascii")) if use_slice else
                            _sha(("half-rate:" + key).encode("ascii")) if half_rate else key)
                if clip_key not in clips:
                    pcm = _read(decoded_root / "pcm" / (key + ".pcm"), 8 << 20)
                    if len(pcm) != metadata["bytes"] or _sha(pcm) != metadata["pcm_sha256"] or (
                        len(pcm) != metadata["frames"] * metadata["channels"] * 2):
                        raise SourceError("INTEGRITY", "Verified original extended PCM differs from decode receipt")
                    if use_slice:
                        target_pcm, target_frames = _slice_loop_mono_s16le(pcm, max_frames)
                        rate = metadata["sample_rate_hz"]
                    elif half_rate:
                        target_pcm = _half_rate_mono(pcm)
                        target_frames = (metadata["frames"] + 1) // 2
                        rate = 11025
                    else:
                        target_pcm = pcm
                        target_frames = metadata["frames"]
                        rate = metadata["sample_rate_hz"]
                    clip = encode_scsp_pcm(target_pcm, rate=rate, channels=1)
                    clip_bytes += len(clip) + _pad(len(clip))
                    if clip_bytes > MAX_BANK:
                        raise SourceError("CAPACITY", "Source sound data exceeds bank byte bound")
                    clips[clip_key] = clip
                    clip_info[clip_key] = {"sha256": _sha(clip), "source_pcm_sha256": _sha(pcm),
                                           "bytes": len(clip), "frames": target_frames,
                                           "rate": rate, "channels": 1}
                    if use_slice or half_rate:
                        clip_info[clip_key].update(source_rate=metadata["sample_rate_hz"],
                                                   source_frames=metadata["frames"])
                record = {"weapon": subject, "role": role, "trigger": 0,
                          "effect": 0, "part": 0, "pitch": ref["pitch_range"],
                          "permutation": ref["permutation"], "source_cache_sha256": sha_by_map[map_name],
                          "source_datum": ext["datum"], "source_tag": ext["path"], "pcm_identity": key,
                          "source_animation": None, "source_frame": 0}
                if clip_key != key:
                    record["target_pcm_identity"] = clip_key
                bindings.append((subject, ROLES[role], 0, 0, 0,
                                 ref["pitch_range"], ref["permutation"], 0, clip_key))
                map_evidence.append(record)
        map_powerups = {}
        for slot, pname, origin, origin_sha, sound in _powerup_sound_edges(
                row["source"], map_name, row["source_sha256"]):
            if sha_by_map.get(origin) != origin_sha:
                raise SourceError("INTEGRITY", "Powerup sound source map hash differs")
            refs = pcm_by_map[origin].get(sound["datum"])
            if not refs:
                continue
            candidates = [r for r in refs if r.get("next_index", 65535) == 65535 and
                          r["permutation"] < r.get("actual_count", 256)]
            if not candidates:
                raise SourceError("UNSUPPORTED_FORMAT", "Powerup pickup cue requires a complete source clip")
            candidates.sort(key=lambda r: (r["pitch_range"], r["permutation"]))
            ref = candidates[0]
            key = ref["decoded"]
            if not isinstance(key, str) or not re.fullmatch("[0-9a-f]{64}", key):
                raise SourceError("INTEGRITY", "Powerup PCM decode identity is malformed")
            metadata = decoded["decoded"][key]
            half_rate = (65535 < metadata["frames"] <= 65535 * 2 and
                         metadata["channels"] == 1 and metadata["sample_rate_hz"] == 22050)
            target_frames = (metadata["frames"] + 1) // 2 if half_rate else metadata["frames"]
            if target_frames > 65535:
                raise SourceError("UNSUPPORTED_FORMAT", "Powerup pickup cue exceeds SCSP frame bound")
            clip_key = _sha(("half-rate:" + key).encode("ascii")) if half_rate else key
            if clip_key not in powerup_clips:
                pcm = _read(decoded_root / "pcm" / (key + ".pcm"), 65535 * 4)
                if len(pcm) != metadata["bytes"] or _sha(pcm) != metadata["pcm_sha256"] or (
                    len(pcm) != metadata["frames"] * metadata["channels"] * 2):
                    raise SourceError("INTEGRITY", "Verified original powerup PCM differs from decode receipt")
                rate = 11025 if half_rate else metadata["sample_rate_hz"]
                target_pcm = _half_rate_mono(pcm) if half_rate else pcm
                clip = encode_scsp_pcm(target_pcm, rate=rate, channels=metadata["channels"])
                powerup_clips[clip_key] = clip
                powerup_info[clip_key] = {"sha256": _sha(clip), "source_pcm_sha256": _sha(pcm),
                                          "bytes": len(clip), "frames": target_frames,
                                          "rate": rate, "channels": metadata["channels"]}
                if half_rate:
                    powerup_info[clip_key].update(source_rate=22050, source_frames=metadata["frames"])
            map_powerups[slot] = {"slot": slot, "powerup": pname, "source_datum": sound["datum"],
                                  "source_tag": sound["path"], "pcm_identity": key,
                                  "clip_key": clip_key}
        powerup_maps.append({"map": map_name, "slots": map_powerups})
        if len(bindings) > 4096:
            raise SourceError("CAPACITY", "Gameplay sound map bindings exceed native range")
        pages.append(sorted(bindings))
        evidence.append({"map": map_name, "bindings": map_evidence})

    clips_start = SECTOR
    for page in pages:
        size = len(page) * ROW_BYTES
        clips_start += size + _pad(size)
    offsets = {}
    next_offset = clips_start
    for key, clip in sorted(clips.items()):
        offsets[key] = next_offset
        next_offset += len(clip) + _pad(len(clip))
        clip_info[key]["offset"] = offsets[key]
    if next_offset > MAX_BANK:
        raise SourceError("CAPACITY", "Gameplay audio bank exceeds total byte bound")
    subjects = {binding[0] for page in pages for binding in page}
    events = {binding[1] for page in pages for binding in page}
    version = (8 if (VEHICLE_SUBJECT in subjects or ROLES["supercombine"] in events) else
               7 if ROLES["reload_enter"] in events else 6 if ROLES["overheat_exit"] in events else
               5 if ROLES["charge_start"] in events else
               4 if any(subject >= GRENADE_SUBJECT for subject in subjects) else 3 if WORLD_SUBJECT in subjects else 2)
    index_data = bytearray(struct.pack(">4s7I", b"HCSF", version, SECTOR, next_offset,
                                      len(MAPS), clips_start, 0, 0))
    map_sections = []
    next_page = SECTOR
    for page in pages:
        table = bytearray()
        for *values, frame, key in page:
            clip = clips[key]
            table.extend(struct.pack(">11I", *values, offsets[key], len(clip), zlib.crc32(clip), frame))
        index_data.extend(struct.pack(">4I", next_page, len(table), len(page), zlib.crc32(table)))
        table.extend(bytes(_pad(len(table))))
        next_page += len(table)
        map_sections.append(table)
    index_data.extend(bytes(SECTOR - len(index_data)))
    if next_page != clips_start:
        raise SourceError("INTEGRITY", "Gameplay sound map page accounting differs")

    staging.mkdir(parents=True, exist_ok=False)
    digest = hashlib.sha256()
    bank = staging / FILE_NAME
    with bank.open("xb") as stream:
        def write(data):
            budget.check()
            stream.write(data)
            digest.update(data)
        write(index_data)
        for table in map_sections:
            write(table)
        for key in sorted(clips):
            clip = clips[key]
            write(clip)
            write(bytes(_pad(len(clip))))
        stream.flush()
        os.fsync(stream.fileno())
    with bank.open("rb") as stream:
        if bank.stat().st_size != next_offset or hashlib.file_digest(stream, "sha256").hexdigest() != digest.hexdigest():
            raise SourceError("INTEGRITY", "Gameplay sound bank readback differs")
    powerup_manifest = None
    if powerup_clips:
        p_offsets = {}
        p_next = SECTOR
        for key in sorted(powerup_clips):
            clip = powerup_clips[key]
            p_offsets[key] = p_next
            powerup_info[key]["offset"] = p_next
            p_next += len(clip) + _pad(len(clip))
        p_header = bytearray(struct.pack(">4sIII", b"HCPU", 1, len(MAPS), len(POWERUP_SLOTS)))
        p_evidence = []
        for entry in powerup_maps:
            slots_ev = []
            for slot in range(len(POWERUP_SLOTS)):
                item = entry["slots"].get(slot)
                if item:
                    ck = item["clip_key"]
                    clip = powerup_clips[ck]
                    p_header.extend(struct.pack(">III", p_offsets[ck], len(clip), zlib.crc32(clip)))
                    slots_ev.append({k: v for k, v in item.items() if k != "clip_key"} |
                                    {"offset": p_offsets[ck], "bytes": len(clip)})
                else:
                    p_header.extend(struct.pack(">III", 0, 0, 0))
            p_evidence.append({"map": entry["map"], "slots": slots_ev})
        if len(p_header) > SECTOR or p_next > MAX_BANK:
            raise SourceError("CAPACITY", "Powerup sound bank exceeds its bound")
        p_header.extend(bytes(SECTOR - len(p_header)))
        p_digest = hashlib.sha256()
        p_bank = staging / POWERUP_FILE_NAME
        with p_bank.open("xb") as p_stream:
            def p_write(data):
                budget.check()
                p_stream.write(data)
                p_digest.update(data)
            p_write(p_header)
            for key in sorted(powerup_clips):
                clip = powerup_clips[key]
                p_write(clip)
                p_write(bytes(_pad(len(clip))))
            p_stream.flush()
            os.fsync(p_stream.fileno())
        with p_bank.open("rb") as p_stream:
            if p_bank.stat().st_size != p_next or hashlib.file_digest(p_stream, "sha256").hexdigest() != p_digest.hexdigest():
                raise SourceError("INTEGRITY", "Powerup sound bank readback differs")
        powerup_manifest = {"file": POWERUP_FILE_NAME, "file_bytes": p_next,
                            "sha256": p_digest.hexdigest(), "clips": powerup_info, "maps": p_evidence}
    shield_manifest = None
    if all(isinstance(row.get("multiplayer"), dict) and row["multiplayer"].get("feedback")
           for row in decoded["maps"]):
        fb_rows = [(row["map"], row["multiplayer"]["feedback"], row["references"])
                   for row in decoded["maps"]]
        s_bank_bytes, shield_manifest = _build_shield_feedback_bank(fb_rows, decoded, decoded_root, budget)
        s_bank = staging / SHIELD_FILE_NAME
        with s_bank.open("xb") as s_stream:
            s_stream.write(s_bank_bytes)
            s_stream.flush()
            os.fsync(s_stream.fileno())
        if _sha(s_bank.read_bytes()) != shield_manifest["sha256"]:
            raise SourceError("INTEGRITY", "Shield feedback sound bank readback differs")
    if (_read(gameplay_root / "MANIFEST.json", 1 << 20) != gameplay_bytes or
        _read(decoded_root / "MANIFEST.json", 32 << 20) != decoded_bytes):
        raise SourceError("INTEGRITY", "Gameplay sound input manifest changed during conversion")
    manifest = {"schema": f"saturn-gameplay-sfx-v{version}", "file": FILE_NAME, "file_bytes": next_offset,
                "sha256": digest.hexdigest(), "gameplay_bundle_sha256": _sha(gameplay_bytes),
                "original_decode_sha256": _sha(decoded_bytes), "clips": clip_info,
                "maps": evidence, "streaming_required": needs_streaming,
                "limits": ["Complete SCSP clips only. Original channels and durations are preserved.",
                           "Overlong single-channel gameplay clips up to 131,070 frames use filtered half-rate 11,025 Hz playback.",
                           "Each map contains every admitted pitch/permutation and effect sound part.",
                           "Original effect timing, random sequence, player-space mixing and stream playback are separate runtime gates."]}
    if powerup_manifest is not None:
        manifest["powerups"] = powerup_manifest
    if shield_manifest is not None:
        manifest["shield_feedback"] = shield_manifest
    with (staging / "MANIFEST.json").open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(manifest, stream, sort_keys=True, separators=(",", ":"), allow_nan=False)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    staging.rename(target)
    return manifest


def decode_gameplay_sfx_sources(*, catalogue, definitions, gameplay_root, decoder_tools, output,
                                include_multiplayer=False, cancel=None, progress=None):
    """Re-read and decode only the event sounds reachable from this installer run."""
    if catalogue.get("schema") != "source-catalogue-v1" or catalogue.get("identification_complete") is not True:
        raise SourceError("MISSING_SOURCE", "Completed selected-source catalogue required")
    all_sources = catalogue.get("sources")
    if not isinstance(all_sources, list) or len(all_sources) > 128:
        raise SourceError("INTEGRITY", "Selected source catalogue is malformed")
    expected_keys = {edition + ":" + name for name, edition in MAPS} | {"pc:sounds"}
    sources = {}
    for record in all_sources:
        key = record.get("key")
        if key not in expected_keys:
            continue
        if key in sources or record.get("status") != "IDENTIFIED":
            raise SourceError("INTEGRITY", "Selected source is duplicated or unverified")
        sources[key] = record
    if set(sources) != expected_keys:
        raise SourceError("MISSING_SOURCE", "Original gameplay audio inputs are incomplete")
    root = Path(gameplay_root)
    gameplay_bytes = _read(root / "MANIFEST.json", 1 << 20)
    gameplay = json.loads(gameplay_bytes)
    if (gameplay.get("schema") != "saturn-gameplay-bundle-v1" or
        [(row["map"], row["edition"]) for row in gameplay["maps"]] != list(MAPS)):
        raise SourceError("INTEGRITY", "Gameplay source rules must precede selected sound decode")
    selected = {name: set() for name, _ in MAPS}
    edition_of = dict(MAPS)
    budget = Budget(1800.0, cancel, progress)

    def stopped():
        budget.check()
        return False

    for entry in gameplay["maps"]:
        budget.check()
        name, edition = entry["map"], entry["edition"]
        expected = sources[edition + ":" + name]["sha256"]
        raw = _read(root / (name + ".json"), 64 << 20)
        if entry["source_sha256"] != expected or _sha(raw) != entry["sha256"]:
            raise SourceError("INTEGRITY", "Selected gameplay source hash differs from cooked rules")
        parsed_source = json.loads(raw)["source"]
        for _, origin, origin_sha, _, _, _, sound in _map_sound_edges(parsed_source, name, expected):
            if origin not in edition_of or origin_sha != sources[edition_of[origin] + ":" + origin]["sha256"]:
                raise SourceError("INTEGRITY", "Gameplay sound provenance differs from the selected original map")
            selected[origin].add(sound["datum"])
        for _, _, origin, origin_sha, sound in _powerup_sound_edges(parsed_source, name, expected):
            if origin not in edition_of or origin_sha != sources[edition_of[origin] + ":" + origin]["sha256"]:
                raise SourceError("INTEGRITY", "Powerup sound provenance differs from the selected original map")
            selected[origin].add(sound["datum"])

    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Selected sound decode output or staging already exists")
    staging.mkdir(parents=True, exist_ok=False)
    (staging / "pcm").mkdir()
    pc = sources["pc:sounds"]
    resources = SoundResources(pc["path"], expected_sha256=pc["sha256"], cancel=stopped)
    decoded, maps = {}, []
    decoded_bytes = 0
    with AudioDecoder(decoder_tools) as decoder:
        for index, (name, edition) in enumerate(MAPS):
            budget.check(stage="decode-gameplay-sound", map=name, maps_done=index, maps_total=len(MAPS))
            source = sources[edition + ":" + name]
            map_row = {"map": name, "edition": edition, "source_sha256": source["sha256"], "references": []}
            maps.append(map_row)
            reader_type = CacheReader if edition == "xbox" else PcCacheReader
            reader = reader_type(source["path"], limits=ReadLimits(), cancel=stopped)
            if reader.sha256 != source["sha256"] or reader.header["name"] != name or reader.header["kind"] != 1:
                raise SourceError("INTEGRITY", "Gameplay audio source cache identity changed")
            datums = set(selected[name])
            ext_bindings = _extended_sfx_bindings(reader, definitions)
            map_row["extended_sfx"] = ext_bindings
            datums |= {item["datum"] for item in ext_bindings}
            if include_multiplayer:
                bindings = multiplayer_sound_bindings(reader, definitions, edition)
                map_row["multiplayer"] = bindings
                datums = datums | sound_datums(bindings)
            pack = prepare_audio_pack(reader, definitions, resources=resources if edition == "pc" else None,
                                     sound_datums=datums, cancel=stopped)
            chunks = dict(pack.chunks)
            for tag in pack.metadata["tags"]:
                original = next(field for field in tag["data"]["fields"] if field["name"] == "pitch ranges")
                ranges = original["values"][0]["items"]
                for pitch in tag["pitch_ranges"]:
                    pitch_fields = ranges[pitch["index"]]["fields"]
                    permutations = next(field for field in pitch_fields if field["name"] == "permutations")
                    permutation_fields = permutations["values"][0]["items"]
                    for item in pitch["permutations"]:
                        budget.check()
                        sample = item["payloads"]["samples"]
                        if not sample["bytes"] or "chunk" not in sample:
                            raise SourceError("MISSING_SOURCE", "Source sound permutation is empty")
                        expected = None
                        if item["format"] == 3:
                            original_fields = permutation_fields[item["index"]]["fields"]
                            expected = next(field for field in original_fields if field["name"] == "buffer size")["values"][0]["value"]
                        identity = {"source_sha256": sample["sha256"], "format": item["format"],
                                    "rate": tag["sample_rate_hz"], "channels": tag["channels"],
                                    "expected_pcm_bytes": expected}
                        key = _sha(json.dumps(identity, sort_keys=True, separators=(",", ":")).encode())
                        if key not in decoded:
                            result = decoder.decode(chunks[sample["chunk"]], format=item["format"],
                                rate=tag["sample_rate_hz"], channels=tag["channels"],
                                expected_pcm_bytes=expected, cancel=stopped)
                            pcm = result.pop("pcm_s16le")
                            decoded_bytes += len(pcm)
                            if decoded_bytes > MAX_BANK:
                                raise SourceError("CAPACITY", "Selected source PCM exceeds stage limit")
                            path = staging / "pcm" / (key + ".pcm")
                            with path.open("xb") as stream:
                                stream.write(pcm)
                                stream.flush()
                                os.fsync(stream.fileno())
                            if _sha(_read(path, 32 << 20)) != result["pcm_sha256"]:
                                raise SourceError("INTEGRITY", "Selected source PCM readback differs")
                            decoded[key] = result | {"bytes": len(pcm), "identity": identity}
                        map_row["references"].append({"datum": tag["datum"], "pitch_range": pitch["index"],
                            "permutation": item["index"], "decoded": key,
                            "actual_count": pitch["chains"]["actual_count"],
                            "next_index": pitch["chains"]["next_indices"][item["index"]]})
    if not decoder.verified_complete or _read(root / "MANIFEST.json", 1 << 20) != gameplay_bytes:
        raise SourceError("INTEGRITY", "Gameplay sound source or decoder changed")
    manifest = {"schema": "decoded-audio-source-v1", "scope": "selected-original-gameplay-event-audio",
                "maps": maps, "decoded": decoded, "tools_verified_after": True,
                "channels_preserved": True, "sample_rates_preserved": True, "resampled": False,
                "gameplay_bundle_sha256": _sha(gameplay_bytes), "sound_resource_sha256": resources.sha256}
    with (staging / "MANIFEST.json").open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(manifest, stream, sort_keys=True, separators=(",", ":"), allow_nan=False)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    staging.rename(target)
    return manifest


def build_gameplay_sfx_from_sources(*, catalogue, definitions, gameplay_root, decoder_tools,
                                    decoded_output, output, include_multiplayer=False, cancel=None, progress=None):
    decode_gameplay_sfx_sources(catalogue=catalogue, definitions=definitions, gameplay_root=gameplay_root,
        decoder_tools=decoder_tools, output=decoded_output, include_multiplayer=include_multiplayer,
        cancel=cancel, progress=progress)
    return build_gameplay_sfx_bundle(gameplay_root=gameplay_root, decoded_root=decoded_output,
                                      output=output, cancel=cancel, progress=progress)


def cook_shield_feedback_audio(*, catalogue, definitions, decoded_root, output, cancel=None, progress=None):
    """Cook standalone SHIELD.HCA (8-bit signed shield + blood SFX) from verified decoded PCM."""
    if catalogue.get("schema") != "source-catalogue-v1" or catalogue.get("identification_complete") is not True:
        raise SourceError("MISSING_SOURCE", "Completed selected-source catalogue required")
    sources = {r["key"]: r for r in catalogue.get("sources", ()) if r.get("status") == "IDENTIFIED"}
    decoded_root = Path(decoded_root)
    decoded_bytes = _read(decoded_root / "MANIFEST.json", 32 << 20)
    decoded = json.loads(decoded_bytes)
    if (decoded.get("schema") != "decoded-audio-source-v1" or
        decoded.get("tools_verified_after") is not True or
        decoded.get("resampled") is not False or
        [(row["map"], row["edition"]) for row in decoded["maps"]] != list(MAPS)):
        raise SourceError("INTEGRITY", "Shield feedback audio requires verified original decoded PCM")
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Shield feedback output or staging already exists")
    budget = Budget(600.0, cancel, progress)

    def stopped():
        budget.check()
        return False

    fb_rows = []
    for map_row in decoded["maps"]:
        map_name, edition = map_row["map"], map_row["edition"]
        budget.check(stage="shield-feedback-audio", map=map_name)
        src = sources.get(edition + ":" + map_name)
        if not src or src["sha256"] != map_row["source_sha256"]:
            raise SourceError("INTEGRITY", "Shield feedback source cache hash differs")
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(src["path"], limits=ReadLimits(), cancel=stopped)
        if reader.sha256 != src["sha256"]:
            raise SourceError("INTEGRITY", "Shield feedback source cache changed")
        bindings = shield_feedback_sound_bindings(reader, definitions)
        fb_rows.append((map_name, bindings, map_row["references"]))
    bank_bytes, manifest = _build_shield_feedback_bank(fb_rows, decoded, decoded_root, budget)
    manifest["original_decode_sha256"] = _sha(decoded_bytes)
    staging.mkdir(parents=True, exist_ok=False)
    for fname, content in ((SHIELD_FILE_NAME, bank_bytes),
                           ("MANIFEST.json", (json.dumps(manifest, sort_keys=True, separators=(",", ":"), allow_nan=False) + "\n").encode())):
        path = staging / fname
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY", "Shield feedback bank readback differs")
    staging.rename(target)
    return manifest

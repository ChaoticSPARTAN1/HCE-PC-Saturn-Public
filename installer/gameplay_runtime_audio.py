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
from .multiplayer_audio import multiplayer_sound_bindings, sound_datums
from .scsp_pcm import encode_scsp_pcm
from .source_audio import SoundResources, prepare_audio_pack
from .source_catalog import MAPS
from .xiso import _private_output


SECTOR = 2048
FILE_NAME = "MATCHSFX.HCA"
ROLES = {"firing": 0, "reload": 1, "empty": 2, "chamber": 3, "misfire": 4,
         "reload_empty": 5, "reload_full": 6, "ready": 7, "melee": 8,
         "animation_fire": 9, "animation_chamber": 10, "detonate": 11, "teleport": 12,
         "grenade_throw": 13, "grenade_contact": 14, "grenade_detonate": 15, "grenade_surface_detonate": 16,
         "charge_start": 17, "charge_loop": 18, "overheat_exit": 19, "overheat_recoil": 20,
         "reload_enter": 21, "reload_exit_empty": 22, "reload_exit_full": 23}
WORLD_SUBJECT = 10
GRENADE_SUBJECT = 11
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
        if weapon["tag"]["name"] == "weapons\\rocket launcher\\rocket launcher":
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
    pcm_by_map, sha_by_map = {}, {}
    for row in decoded["maps"]:
        if len(row["references"]) > 65536:
            raise SourceError("CAPACITY", "Source sound reference count exceeds per-map bound")
        sha_by_map[row["map"]] = row["source_sha256"]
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
                if (metadata["frames"] > 65535 or ref.get("next_index", 65535) != 65535 or
                    ref["permutation"] >= ref.get("actual_count", 256)):
                    if role == "teleport":
                        raise SourceError("UNSUPPORTED_FORMAT", "Teleporter cue needs streamed playback")
                    needs_streaming.append({"map": map_name, **record})
                    continue
                if role == "teleport" and metadata["bytes"] > PORTAL_PCM_CAPACITY:
                    raise SourceError("CAPACITY", "Teleporter cue exceeds reserved sound RAM")
                if not 0 <= ref["pitch_range"] < 64 or not 0 <= ref["permutation"] < 256:
                    raise SourceError("CAPACITY", "Weapon sound pitch/permutation exceeds native range")
                if key not in clips:
                    pcm = _read(decoded_root / "pcm" / (key + ".pcm"), 65535 * 4)
                    if len(pcm) != metadata["bytes"] or _sha(pcm) != metadata["pcm_sha256"] or (
                        len(pcm) != metadata["frames"] * metadata["channels"] * 2):
                        raise SourceError("INTEGRITY", "Verified original PCM differs from decode receipt")
                    clip = encode_scsp_pcm(pcm, rate=metadata["sample_rate_hz"], channels=metadata["channels"])
                    clip_bytes += len(clip) + _pad(len(clip))
                    if clip_bytes > MAX_BANK:
                        raise SourceError("CAPACITY", "Source sound data exceeds bank byte bound")
                    clips[key] = clip
                    clip_info[key] = {"sha256": _sha(clip), "source_pcm_sha256": _sha(pcm),
                                      "bytes": len(clip), "frames": metadata["frames"],
                                      "rate": metadata["sample_rate_hz"], "channels": metadata["channels"]}
                bindings.append((expected_id, ROLES[role], trigger, effect, part,
                                 ref["pitch_range"], ref["permutation"], sound.get("frame", 0), key))
                map_evidence.append(record)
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
    version = (7 if ROLES["reload_enter"] in events else 6 if ROLES["overheat_exit"] in events else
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
    if (_read(gameplay_root / "MANIFEST.json", 1 << 20) != gameplay_bytes or
        _read(decoded_root / "MANIFEST.json", 32 << 20) != decoded_bytes):
        raise SourceError("INTEGRITY", "Gameplay sound input manifest changed during conversion")
    manifest = {"schema": f"saturn-gameplay-sfx-v{version}", "file": FILE_NAME, "file_bytes": next_offset,
                "sha256": digest.hexdigest(), "gameplay_bundle_sha256": _sha(gameplay_bytes),
                "original_decode_sha256": _sha(decoded_bytes), "clips": clip_info,
                "maps": evidence, "streaming_required": needs_streaming,
                "limits": ["Complete SCSP clips only. Original PCM frame count, channel count and rate are preserved.",
                           "Each map contains every admitted pitch/permutation and effect sound part.",
                           "Original effect timing, random sequence, player-space mixing and stream playback are separate runtime gates."]}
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
        for _, origin, origin_sha, _, _, _, sound in _map_sound_edges(json.loads(raw)["source"], name, expected):
            if origin not in edition_of or origin_sha != sources[edition_of[origin] + ":" + origin]["sha256"]:
                raise SourceError("INTEGRITY", "Gameplay sound provenance differs from the selected original map")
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
            if not selected[name] and not include_multiplayer:
                continue
            reader_type = CacheReader if edition == "xbox" else PcCacheReader
            reader = reader_type(source["path"], limits=ReadLimits(), cancel=stopped)
            if reader.sha256 != source["sha256"] or reader.header["name"] != name or reader.header["kind"] != 1:
                raise SourceError("INTEGRITY", "Gameplay audio source cache identity changed")
            datums = selected[name]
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

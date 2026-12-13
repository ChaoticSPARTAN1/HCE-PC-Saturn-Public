"""Bind multiplayer and biped dialogue audio to the original cache tables."""

import hashlib
import json
from pathlib import Path
import re
import struct
import zlib

from .cache_reader import Budget, SourceError, checked_path
from .gameplay_runtime import _source_ref
from .scsp_pcm import encode_scsp_pcm
from .source_catalog import MAPS
from .source_pack import SourcePack, encode_pack, inspect_pack
from .source_world import _block, _dependency, fields
from .xiso import _private_output

PACK = "MATCHVOX.hsp"
RESIDENT_PACK = "MATCHVOX.HCV"
STREAM_PACK = "MATCHANN.HVA"
RESIDENT_CUES = (21, 29, 31, 44, 45, 46, 47, 48)
MANDATORY_RESIDENT_COUNT = 4
DEATH_RESIDENT_SOURCES = (
    ("quiet", 0),
    ("quiet", 1),
    ("quiet", 2),
    ("violent", 8),
    ("violent", 6),
)
STREAM_CUES = (
    0, 1, 2, 3, 4, 5, 6, 7,
    8, 9, 10, 11, 12, 13,
    14, 15, 16, 17, 18,
    19, 20, 21, 22,
    23, 24, 25,
    28,
    32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42,
)
SECTOR = 2048
STREAM_BLOCK_BYTES = 4 * SECTOR
RESIDENT_BYTES = 0x70000 - 0x52400
LIMIT = 32 << 20
DEATH_KINDS = ("quiet", "violent", "falling", "agonizing", "instant", "flying")


def _unique_tag(reader, group, name):
    tags = [tag for tag in reader.tags if tag.group_name == group and tag.name == name]
    if len(tags) != 1:
        raise SourceError("INTEGRITY", "Expected one original " + name + " tag")
    return tags[0]


def _resolve_hud_sound_datum(reader, definitions, datum):
    if datum == 0xFFFFFFFF:
        return None
    tag = reader.tag(datum)
    if tag is None:
        raise SourceError("INTEGRITY", "HUD sound dependency escapes cache")
    if tag.group_name == "snd!":
        return _source_ref(reader, datum, "snd!")
    if tag.group_name == "lsnd":
        lkind = definitions.fourcc_struct(tag.group)
        count, ptr, _, tkind = _block(reader, definitions, tag.address, lkind, "tracks")
        if count < 1:
            raise SourceError("MISSING_SOURCE", "HUD looping sound has no tracks: " + tag.name)
        loop_off = fields(definitions, tkind)["loop"][0]
        loop_datum = _dependency(reader, ptr + loop_off)
        ref = _source_ref(reader, loop_datum, "snd!")
        if ref is None:
            raise SourceError("MISSING_SOURCE", "HUD looping sound lacks loop snd!: " + tag.name)
        return ref
    raise SourceError("INTEGRITY", "Unexpected HUD sound tag class: " + tag.group_name)


def shield_feedback_sound_bindings(reader, definitions):
    """Bind authentic Halo CE shield HUD sounds (unhi: ui\\hud\\cyborg_mp) and blood splatters."""
    unhi = _unique_tag(reader, "unhi", "ui\\hud\\cyborg_mp")
    ukind = definitions.fourcc_struct(unhi.group)
    count, block, stride, skind = _block(reader, definitions, unhi.address, ukind, "sounds")
    if count < 4:
        raise SourceError("MISSING_SOURCE", "Original cyborg_mp HUD interface lacks shield sounds")
    sfields = fields(definitions, skind)
    sound_off = sfields["sound"][0]
    latched_off = sfields["latched to"][0]
    latched_map = {
        0x2: "shield_hit",
        0x1: "shield_recharge",
        0x4: "shield_low",
        0x8: "shield_depleted",
    }
    feedback = {}
    for i in range(count):
        addr = block + i * stride
        latched = struct.unpack("<I", reader.read(addr + latched_off, 4))[0]
        role = latched_map.get(latched)
        if role is None:
            continue
        ref = _resolve_hud_sound_datum(reader, definitions, _dependency(reader, addr + sound_off))
        if ref is None:
            raise SourceError("MISSING_SOURCE", "Missing HUD shield sound binding: " + role)
        feedback[role] = ref
    missing = [role for role in latched_map.values() if role not in feedback]
    if missing:
        raise SourceError("MISSING_SOURCE", "Missing original cyborg_mp shield sounds: " + ",".join(missing))
    blood = _unique_tag(reader, "snd!", "sound\\sfx\\impulse\\impacts\\blood_splatters")
    feedback["blood_splatter"] = {"class": "snd!", "datum": blood.datum, "path": blood.name}
    return feedback


def multiplayer_sound_bindings(reader, definitions, edition):
    globals_ = _unique_tag(reader, "matg", "globals\\globals")
    count, block, _, kind = _block(reader, definitions, globals_.address, "Globals", "multiplayer information")
    if count != 1:
        raise SourceError("INTEGRITY", "Expected one multiplayer information block")
    count, block, stride, sound_kind = _block(reader, definitions, block, kind, "sounds")
    if count != (43 if edition == "xbox" else 44):
        raise SourceError("UNSUPPORTED_EDITION", "Original multiplayer sound table size differs")
    sound = fields(definitions,sound_kind)["sound"][0]
    announcer = [_source_ref(reader,_dependency(reader,block+i*stride+sound),"snd!") for i in range(count)]
    if any(ref is None for ref in announcer):
        raise SourceError("MISSING_SOURCE", "An original multiplayer sound slot is empty")
    actor = _unique_tag(reader, "bipd", "characters\\cyborg_mp\\cyborg_mp")
    count, block, stride, kind = _block(reader, definitions, actor.address, "Biped", "dialogue variants")
    if not 0 < count <= 32:
        raise SourceError("INTEGRITY", "Original multiplayer biped dialogue inventory differs")
    dialogue_offset = fields(definitions,kind)["dialogue"][0]
    speech = fields(definitions,"Dialogue")
    deaths = []
    for i in range(count):
        dialogue = _source_ref(reader,_dependency(reader,block+i*stride+dialogue_offset),"udlg")
        if dialogue is None:
            raise SourceError("MISSING_SOURCE", "Original multiplayer dialogue variant is empty")
        tag = reader.tag(dialogue["datum"])
        deaths.append({"source": dialogue, "sounds": {
            name:_source_ref(reader,_dependency(reader,tag.address+speech[f"death {name}"][0]),"snd!")
            for name in DEATH_KINDS}})
    if not all(any(row["sounds"].values()) for row in deaths):
        raise SourceError("MISSING_SOURCE", "Original multiplayer biped lacks death vocalizations")
    feedback = shield_feedback_sound_bindings(reader, definitions)
    return {"announcer":announcer, "deaths":deaths, "feedback":feedback}


def sound_datums(bindings):
    voices = (ref for row in bindings["deaths"] for ref in row["sounds"].values() if ref)
    feedback = (ref for ref in bindings.get("feedback", {}).values() if ref)
    return {ref["datum"] for ref in (*bindings["announcer"], *voices, *feedback)}


def build_multiplayer_audio_pack(*, decoded_root, output, cancel=None, progress=None):
    root = Path(decoded_root)
    manifest = checked_path(root/"MANIFEST.json")
    if manifest.stat().st_size > LIMIT:
        raise SourceError("CAPACITY", "Decoded multiplayer sound index exceeds its bound")
    decoded = json.loads(manifest.read_bytes())
    if (decoded.get("schema") != "decoded-audio-source-v1" or
            decoded.get("tools_verified_after") is not True or decoded.get("resampled") is not False or
            [(m["map"],m["edition"]) for m in decoded["maps"]] != list(MAPS)):
        raise SourceError("INTEGRITY", "Decoded multiplayer sound source differs")
    budget = Budget(300,cancel,progress)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Multiplayer audio output or staging already exists")
    maps, chunks, clips = [], {}, {}
    for page in decoded["maps"]:
        budget.check(stage="gameplay-multiplayer-audio", map=page["map"])
        bindings = page["multiplayer"]
        requested = sound_datums(bindings)
        references = [ref for ref in page["references"] if ref["datum"] in requested]
        if {ref["datum"] for ref in references} != requested:
            raise SourceError("MISSING_SOURCE", "Multiplayer audio clips are missing")
        for ref in references:
            key = ref["decoded"]
            if not isinstance(key,str) or not re.fullmatch(r"[0-9a-f]{64}",key):
                raise SourceError("INTEGRITY", "Multiplayer PCM identity is malformed")
            if key in clips:
                continue
            metadata = decoded["decoded"][key]
            path = checked_path(root/"pcm"/f"{key}.pcm")
            if path.stat().st_size > 4 << 20:
                raise SourceError("CAPACITY", "Original multiplayer PCM clip exceeds its bound")
            pcm = path.read_bytes()
            if (metadata["channels"] not in (1,2) or metadata["sample_rate_hz"] not in (22050,44100) or
                len(pcm) != metadata["frames"]*metadata["channels"]*2 or
                hashlib.sha256(pcm).hexdigest() != metadata["pcm_sha256"]):
                raise SourceError("INTEGRITY", "Original multiplayer PCM differs from its receipt")
            # Retain full source PCM, including long clips and chained permutations.
            chunk = "pcm/"+metadata["pcm_sha256"]+".pcm"
            chunks[chunk] = pcm
            clips[key] = {k:metadata[k] for k in ("frames","channels","sample_rate_hz","pcm_sha256")} | {"chunk":chunk}
        maps.append({k:page[k] for k in ("map","edition","source_sha256")} |
                    {"bindings":bindings,"references":references})
    pack = encode_pack(SourcePack({"schema":"source-pack-v1","content":"multiplayer-event-audio-v1",
                                   "maps":maps,"clips":clips},tuple(sorted(chunks.items()))),limit=LIMIT)
    inspect_pack(pack,limit=LIMIT)
    resident, resident_evidence = _resident_pack(maps, clips, chunks)
    stream, stream_evidence = _stream_pack(maps, clips, chunks)
    result = {"schema":"saturn-multiplayer-event-audio-v1","file":PACK,
              "sha256":hashlib.sha256(pack).hexdigest(),"bytes":len(pack),"map_count":len(maps),
              "unique_clips":len(chunks),"target_ready":False,
              "resident":{"file":RESIDENT_PACK,"bytes":len(resident),
                          "sha256":hashlib.sha256(resident).hexdigest(),"maps":resident_evidence},
              "stream":{"file":STREAM_PACK,"bytes":len(stream),
                        "sha256":hashlib.sha256(stream).hexdigest(),"maps":stream_evidence}}
    staging.mkdir(parents=True)
    for name,data in ((PACK,pack),(RESIDENT_PACK,resident),(STREAM_PACK,stream),
                      ("MANIFEST.json",(json.dumps(result,sort_keys=True)+"\n").encode())):
        budget.check()
        with (staging/name).open("xb") as stream:
            stream.write(data)
        if (staging/name).read_bytes()!=data:
            raise SourceError("INTEGRITY", "Multiplayer sound bank differs after write")
    budget.check()
    staging.rename(target)
    return result



def _resident_pack(maps, clips, chunks):
    """Pack original complete resident cues plus additional biped death permutations."""
    header = bytearray(struct.pack(">4sIII", b"HCV1", 1, len(maps), len(RESIDENT_CUES)))
    data = bytearray()
    offsets, evidence = {}, []
    for page in maps:
        selected = []
        mandatory_footprint = 0
        total_footprint = 0
        for slot_index, cue in enumerate(RESIDENT_CUES):
            bindings = page["bindings"]
            if cue < 44:
                permutation = 0
                sound = bindings["announcer"][cue]
            else:
                death_kind, permutation = DEATH_RESIDENT_SOURCES[cue - 44]
                sound = bindings["deaths"][0]["sounds"][death_kind]
            candidates = [row for row in page["references"] if sound and row["datum"] == sound["datum"]
                          and row["pitch_range"] == 0 and row["permutation"] == permutation
                          and row["actual_count"] > 0 and row["next_index"] == 65535]
            if len(candidates) != 1:
                raise SourceError("MISSING_SOURCE", "Resident multiplayer cue lacks a complete original clip")
            key = candidates[0]["decoded"]
            clip = clips[key]
            if key not in offsets:
                payload = encode_scsp_pcm(chunks[clip["chunk"]],rate=clip["sample_rate_hz"],channels=clip["channels"])
                offsets[key] = (SECTOR+len(data),len(payload),zlib.crc32(payload))
                data.extend(payload)
                data.extend(bytes(-len(data)%SECTOR))
            offset, length, crc = offsets[key]
            aligned = (length-32+31)&~31
            total_footprint += aligned
            if slot_index < MANDATORY_RESIDENT_COUNT:
                mandatory_footprint += aligned
            header.extend(struct.pack(">III",offset,length,crc))
            selected.append({"cue":cue,"permutation":permutation,"source_datum":sound["datum"],
                             "decoded":key,"frames":clip["frames"]})
        if mandatory_footprint > RESIDENT_BYTES:
            raise SourceError("CAPACITY", "Resident multiplayer cues exceed their sound RAM range")
        evidence.append({"map":page["map"],"resident_pcm_bytes":mandatory_footprint,
                         "total_resident_pcm_bytes":total_footprint,"cues":selected})
    if len(header) > SECTOR or len(data)+SECTOR > LIMIT:
        raise SourceError("CAPACITY", "Resident multiplayer voice bank exceeds its bound")
    return bytes(header)+bytes(SECTOR-len(header))+bytes(data), evidence


def _stream_pack(maps, clips, chunks):
    """Prepare exact source stereo half-buffer blocks for the Saturn audio ring."""
    frames_per_block = STREAM_BLOCK_BYTES // 4
    data_start = SECTOR * (1 + len(maps))
    header = struct.pack(">4sIII", b"HCVA", 1, len(maps), len(STREAM_CUES))
    directory, payload, evidence = bytearray(header.ljust(SECTOR, b"\0")), bytearray(), []
    offsets = {}
    for page in maps:
        rows, traces = bytearray(), []
        for cue in STREAM_CUES:
            sound = page["bindings"]["announcer"][cue]
            refs = [r for r in page["references"] if r["datum"] == sound["datum"] and
                    r["pitch_range"] == r["permutation"] == 0 and r["actual_count"] and r["next_index"] == 65535]
            if len(refs) != 1:
                raise SourceError("MISSING_SOURCE", "Announcer route lacks a complete original clip")
            key = refs[0]["decoded"]
            clip = clips[key]
            if clip["channels"] not in (1, 2) or clip["sample_rate_hz"] != 22050:
                raise SourceError("UNSUPPORTED_FORMAT", "Announcer stream requires an original 22 kHz clip")
            if key not in offsets:
                start = data_start + len(payload)
                samples = encode_scsp_pcm(chunks[clip["chunk"]],rate=22050,channels=clip["channels"])[32:]
                if clip["channels"] == 2:
                    left = samples[:2*clip["frames"]]
                    right = samples[2*clip["frames"]:]
                else:
                    left = samples
                    right = samples
                checksums = bytearray()
                for frame in range(0,clip["frames"],frames_per_block):
                    begin, end = frame*2, (frame+frames_per_block)*2
                    block = left[begin:end].ljust(STREAM_BLOCK_BYTES//2,b"\0") + right[begin:end].ljust(STREAM_BLOCK_BYTES//2,b"\0")
                    payload.extend(block)
                    checksums.extend(struct.pack(">I",zlib.crc32(block)))
                crc_at = data_start + len(payload)
                payload.extend(checksums.ljust(SECTOR,b"\0"))
                offsets[key] = start, crc_at, zlib.crc32(checksums)
            start, crc_at, crc = offsets[key]
            rows.extend(struct.pack(">5I",cue,start,crc_at,clip["frames"],crc))
            traces.append({"cue":cue,"source_datum":sound["datum"],"decoded":key,
                           "frames":clip["frames"],"channels":clip["channels"]})
        if len(rows) > SECTOR:
            raise SourceError("CAPACITY", "Announcer map directory exceeds one sector")
        directory.extend(rows.ljust(SECTOR,b"\0"))
        evidence.append({"map":page["map"],"cues":traces})
    if len(directory) != data_start or len(directory)+len(payload) > LIMIT:
        raise SourceError("CAPACITY", "Announcer stream exceeds its bound")
    return bytes(directory+payload), evidence

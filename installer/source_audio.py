"""Retain compiled sound graphs and exact original encoded audio payloads."""
from dataclasses import asdict, dataclass
import hashlib
import json
import math
import re
import struct

from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, check_span, checked_path, stamp
from .pc_cache_reader import PcCacheReader
from .source_pack import SourcePack
from .source_rules import FLOAT_TYPES, INTEGER_TYPES
from .source_world import fields


@dataclass(frozen=True)
class AudioLimits:
    tags: int = 2048
    structures: int = 100000
    permutations: int = 16384
    depth: int = 16
    payload_bytes: int = 128 << 20
    metadata_bytes: int = 32 << 20
    encoded_metadata_bytes: int = 8 << 20
    seconds: float = 180.0

    def __post_init__(self):
        if any(not isinstance(value, int) or isinstance(value, bool) or value <= 0
               for key, value in asdict(self).items() if key != "seconds") or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid audio retention limits")


class SoundResources:
    """Immutable, hash-bound snapshot of the selected retail-PC sounds map."""
    def __init__(self, path, *, expected_sha256=None, limits=ReadLimits(), metadata_bytes=16 << 20, cancel=None):
        if expected_sha256 is not None and (not isinstance(expected_sha256, str) or not re.fullmatch("[0-9a-f]{64}", expected_sha256)):
            raise SourceError("INVALID_ARGUMENT", "Expected sound-resource hash must be lowercase SHA-256")
        if not isinstance(metadata_bytes, int) or isinstance(metadata_bytes, bool) or not 0 < metadata_bytes <= 256 << 20:
            raise SourceError("INVALID_ARGUMENT", "Invalid sound-resource metadata limit")
        path = checked_path(path)
        budget = Budget(limits.seconds, cancel)
        with path.open("rb") as stream:
            before = stamp(stream)
            if not 16 <= before[2] <= limits.input_bytes:
                raise SourceError("CAPACITY", "Sound-resource input exceeds limit")
            data = bytearray()
            digest = hashlib.sha256()
            while block := stream.read(1 << 20):
                budget.check()
                if len(data) + len(block) > before[2]:
                    raise SourceError("INPUT_CHANGED", "Sound-resource input grew")
                data.extend(block)
                digest.update(block)
            if len(data) != before[2] or before != stamp(stream) or path.stat().st_ino != before[1]:
                raise SourceError("INPUT_CHANGED", "Sound-resource input changed")
        self.sha256 = digest.hexdigest()
        if expected_sha256 is not None and self.sha256 != expected_sha256:
            raise SourceError("INTEGRITY", "Sound-resource input differs from selected source")
        self.data = bytes(data)
        kind, paths, index, count = struct.unpack_from("<4I", data)
        if kind != 2 or not 0 < count <= limits.block_count or not 16 <= paths < index:
            raise SourceError("INTEGRITY", "Invalid sound-resource header")
        check_span(index, count * 12, len(data), "sound-resource index")
        if index + count * 12 != len(data):
            raise SourceError("INTEGRITY", "Unexpected sound-resource trailer")
        estimate = count * 512
        if estimate > metadata_bytes:
            raise SourceError("CAPACITY", "Sound-resource index exceeds metadata limit")
        self.entries = {}
        for name, size, offset in struct.iter_unpack("<3I", memoryview(data)[index:]):
            budget.check()
            check_span(offset, size, paths, "sound-resource payload")
            check_span(paths + name, 1, index, "sound-resource path")
            raw = bytes(data[paths + name:min(index, paths + name + limits.string_bytes)])
            if b"\0" not in raw:
                raise SourceError("INTEGRITY", "Unterminated sound-resource path")
            raw = raw.split(b"\0", 1)[0]
            if not raw or any(value < 32 or value > 126 for value in raw) or offset < 16:
                raise SourceError("INTEGRITY", "Invalid sound-resource path or extent")
            estimate += len(raw) * 6
            if estimate > metadata_bytes:
                raise SourceError("CAPACITY", "Sound-resource paths exceed metadata limit")
            name = raw.decode("ascii").casefold()
            if name in self.entries:
                raise SourceError("INTEGRITY", "Duplicate sound-resource path")
            self.entries[name] = (offset, size)

    def sample(self, name, offset, size):
        if self.entries.get(name.casefold()) != (offset, size):
            raise SourceError("INTEGRITY", "Sound sample differs from its named resource extent")
        return self.data[offset:offset + size]


def validate_chains(next_indices, actual_count):
    """Validate split-permutation links without inventing timing or selection."""
    count = len(next_indices)
    if not isinstance(actual_count, int) or not 0 <= actual_count <= count:
        raise SourceError("INTEGRITY", "Actual audio permutation count exceeds retained list")
    if any(not isinstance(value, int) or value != 65535 and not 0 <= value < count for value in next_indices):
        raise SourceError("INTEGRITY", "Audio continuation index escapes permutation list")
    colors = bytearray(count)
    for first in range(count):
        at, chain = first, []
        while at != 65535 and colors[at] != 2:
            if colors[at] == 1:
                raise SourceError("INTEGRITY", "Audio continuation graph contains a cycle")
            colors[at] = 1
            chain.append(at)
            at = next_indices[at]
        for at in chain:
            colors[at] = 2
    return {"actual_count": actual_count, "next_indices": list(next_indices)}


def prepare_audio_pack(reader, definitions, *, resources=None, sound_datums=None,
                       limits=AudioLimits(), cancel=None, progress=None):
    if not isinstance(reader, CacheReader) or resources is not None and not isinstance(resources, SoundResources):
        raise SourceError("INVALID_ARGUMENT", "Validated audio source readers required")
    for name, size in (("Sound", 164), ("SoundPitchRange", 72), ("SoundPermutation", 124)):
        if definitions.size(name) != size:
            raise SourceError("UNSUPPORTED_FORMAT", "Unsupported compiled sound structure layout")
    budget = Budget(limits.seconds, cancel, progress)
    if sound_datums is None:
        selected = [tag for tag in reader.tags if tag.group_name in ("snd!", "lsnd", "snde", "udlg")]
    else:
        if not isinstance(sound_datums, (list, tuple, set, frozenset)) or any(
                type(datum) is not int or not 0 <= datum < 0xffffffff for datum in sound_datums):
            raise SourceError("INVALID_ARGUMENT", "Expected exact source sound datums")
        requested = set(sound_datums)
        selected = [tag for tag in reader.tags if tag.group_name == "snd!" and tag.datum in requested]
        if {tag.datum for tag in selected} != requested:
            raise SourceError("MISSING_SOURCE", "Selected original sound datum is absent")
    if not selected or len(selected) > limits.tags:
        raise SourceError("CAPACITY", "Audio tag inventory exceeds limit")
    chunks = {}
    structures = metadata_used = payload_used = permutation_count = sample_bytes = 0
    active = set()

    def payload(value):
        nonlocal payload_used
        digest = hashlib.sha256(value).hexdigest()
        name = "audio/" + digest
        if name not in chunks:
            if len(value) > limits.payload_bytes - payload_used:
                raise SourceError("CAPACITY", "Audio payload retention exceeds limit")
            chunks[name] = value
            payload_used += len(value)
        elif chunks[name] != value:
            raise SourceError("INTEGRITY", "Audio content hash collision")
        return {"chunk": name, "bytes": len(value), "sha256": digest}

    def decode(at, kind, depth):
        nonlocal structures, metadata_used
        budget.check()
        structures += 1
        if depth > limits.depth or structures > limits.structures:
            raise SourceError("CAPACITY", "Audio structure traversal exceeds limit")
        if (at, kind) in active:
            raise SourceError("INTEGRITY", "Audio reflexive graph contains a cycle")
        raw = reader.read(at, definitions.size(kind))
        metadata_used += len(raw) * 2 + 256
        active.add((at, kind))
        rows = []
        for offset, field in definitions.fields(kind):
            if field.kind == "pad":
                continue
            metadata_used += len(field.name) * 6 + 320
            if metadata_used > limits.metadata_bytes:
                raise SourceError("CAPACITY", "Audio metadata retention exceeds limit")
            row = {"name": field.name, "offset": offset, "type": field.type,
                   "metadata": {key: value for key, value in field.raw.items()
                                if key in ("unit", "bounds", "cache_only", "non_cached", "endian")}, "values": []}
            for index in range(field.count):
                budget.check()
                location = at + offset + field.size * index
                data = reader.read(location, field.size)
                value = {"raw": data.hex()}
                if field.kind == "TagReflexive":
                    stride = definitions.size(field.struct)
                    count, pointer = reader.block(location, stride)
                    if count > limits.structures - structures:
                        raise SourceError("CAPACITY", "Audio reflexive count exceeds limit")
                    value.update(count=count, pointer=pointer, items=[decode(pointer + item * stride, field.struct, depth + 1) for item in range(count)])
                elif field.kind == "struct":
                    value = decode(location, field.struct, depth + 1)
                elif field.kind == "TagDependency":
                    group, _, _, datum = struct.unpack("<4I", data)
                    tag = reader.tag(datum)
                    if tag and group not in (tag.group, *tag.parents, 0xffffffff):
                        raise SourceError("INTEGRITY", "Audio dependency class differs from source tag")
                    value.update(datum=datum, **{"class": tag.group_name if tag else None, "path": tag.name if tag else None})
                elif field.type in FLOAT_TYPES:
                    numbers = list(struct.unpack("<" + "f" * (field.size // 4), data))
                    if not all(math.isfinite(number) for number in numbers):
                        raise SourceError("INTEGRITY", "Nonfinite compiled sound value")
                    value["value"] = numbers[0] if len(numbers) == 1 else numbers
                elif field.type in INTEGER_TYPES:
                    value["value"] = struct.unpack("<" + INTEGER_TYPES[field.type], data)[0]
                elif field.type in definitions.enums:
                    number = int.from_bytes(data, "little")
                    options = definitions.enums[field.type]["options"]
                    value.update(value=number, label=options[number] if number < len(options) else None)
                elif field.type in definitions.bitfields:
                    value["value"] = int.from_bytes(data, "little")
                row["values"].append(value)
            rows.append(row)
        active.remove((at, kind))
        return {"structure": kind, "address": at, "raw": raw.hex(), "fields": rows}

    tags = []
    for number, tag in enumerate(selected):
        budget.check(stage="audio-source", tags_done=number, tags_total=len(selected))
        if tag.indexed or not tag.address:
            raise SourceError("UNSUPPORTED_EDITION", "Indexed audio-tag structures are not qualified")
        retained = {"datum": tag.datum, "class": tag.group_name, "name": tag.name,
                    "data": decode(tag.address, definitions.fourcc_struct(tag.group), 0)}
        if tag.group_name == "snd!":
            sound_fields = fields(definitions, "Sound")
            rate, channels = (struct.unpack("<H", reader.read(tag.address + sound_fields[name][0], 2))[0]
                              for name in ("sample rate", "channel count"))
            if rate > 1 or channels > 1:
                raise SourceError("UNSUPPORTED_FORMAT", "Unknown original audio sample rate or channel count")
            retained.update(sample_rate_hz=(22050,44100)[rate], channels=channels+1, pitch_ranges=[])
            count, pointer = reader.block(tag.address + sound_fields["pitch ranges"][0], 72)
            pf, ff = fields(definitions, "SoundPitchRange"), fields(definitions, "SoundPermutation")
            for pitch in range(count):
                at = pointer + pitch * 72
                actual = struct.unpack("<H", reader.read(at + pf["actual permutation count"][0], 2))[0]
                n, p = reader.block(at + pf["permutations"][0], 124)
                if n > limits.permutations - permutation_count:
                    raise SourceError("CAPACITY", "Audio permutation count exceeds limit")
                permutation_count += n
                links = [struct.unpack("<H", reader.read(p + j*124 + ff["next permutation index"][0], 2))[0] for j in range(n)]
                pitch_row = {"index": pitch, "chains": validate_chains(links, actual), "permutations": []}
                for permutation in range(n):
                    budget.check()
                    at = p + permutation*124
                    form = struct.unpack("<H", reader.read(at + ff["format"][0], 2))[0]
                    if form > 3:
                        raise SourceError("UNSUPPORTED_FORMAT", "Unknown original audio encoding")
                    item = {"index": permutation, "format": form, "payloads": {}}
                    for label in ("samples", "mouth data", "subtitle data"):
                        descriptor = reader.read(at + ff[label][0], 20)
                        size, external, offset, virtual, _ = struct.unpack("<5I", descriptor)
                        if external not in (0, 1) or size > limits.payload_bytes:
                            raise SourceError("INTEGRITY", "Invalid sound payload descriptor")
                        record = {"descriptor_raw": descriptor.hex(), "bytes": size}
                        if size:
                            if label == "samples":
                                if external:
                                    if not isinstance(reader, PcCacheReader) or resources is None:
                                        raise SourceError("MISSING_SOURCE", "External sound requires its selected PC resource")
                                    resource_name = tag.name + "__" + str(pitch) + "__" + str(permutation)
                                    data = resources.sample(resource_name, offset, size)
                                    record["resource_name"] = resource_name
                                else:
                                    check_span(offset, size, len(reader.data), "inline audio sample")
                                    start, length = reader.header["tag_offset"], reader.header["tag_bytes"]
                                    if offset < 2048 or offset < start+length and start < offset+size:
                                        raise SourceError("INTEGRITY", "Inline audio overlaps cache structures")
                                    data = reader.data[offset:offset+size]
                                sample_bytes += size
                            else:
                                if external:
                                    raise SourceError("UNSUPPORTED_FORMAT", "External audio mouth/subtitle data is not qualified")
                                data = reader.read(virtual, size)
                            record.update(payload(data))
                        item["payloads"][label] = record
                    pitch_row["permutations"].append(item)
                retained["pitch_ranges"].append(pitch_row)
        tags.append(retained)
    metadata = {"schema": "source-pack-v1", "content_kind": "compiled-audio-source-v1", "source_sha256": reader.sha256,
                "source_header": reader.header, "layout_reader_sha256": definitions.reader_sha256,
                "layout_manifest_sha256": definitions.source_manifest_sha256,
                "sound_resource_sha256": resources.sha256 if resources else None,
                "counts": {"tags": len(tags), "permutations": permutation_count, "sample_bytes": sample_bytes,
                           "unique_payload_bytes": payload_used, "structures": structures},
                "tags": tags, "target_ready": False, "runtime_ready": False,
                "limitations": ["Original encoded samples, continuation links and compiled metadata retained; no audio synthesized or resampled.",
                                "Codec decoding, sample-accurate playback, spatial mixing, loop/promotion selection and SCSP residency remain unqualified."]}
    if len(json.dumps(metadata, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()) > limits.encoded_metadata_bytes:
        raise SourceError("CAPACITY", "Audio pack metadata exceeds limit")
    budget.check()
    return SourcePack(metadata, tuple(sorted(chunks.items())))

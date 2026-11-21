"""Retain compiled gameplay-tag values without inventing engine interpretation."""
from dataclasses import dataclass
import hashlib
import json
import math
import struct

from .cache_reader import Budget, CacheReader, SourceError

RULE_CLASSES = frozenset(("bipd", "weap", "proj", "eqip", "vehi", "matg", "jpt!"))
FLOAT_TYPES = frozenset(("float", "Angle", "Fraction", "Point2D", "Point3D", "Vector2D", "Vector3D",
                         "Euler2D", "Euler3D", "ColorRGB", "ColorARGB", "Quaternion", "Plane2D", "Plane3D", "Matrix"))
INTEGER_TYPES = {"int8": "b", "uint8": "B", "int16": "h", "uint16": "H", "Index": "H",
                 "int32": "i", "uint32": "I", "TagID": "I", "TagFourCC": "I", "Pointer": "I", "ColorARGBInt": "I"}


@dataclass(frozen=True)
class RulesLimits:
    tags: int = 1024
    structures: int = 100000
    depth: int = 32
    retained_bytes: int = 64 << 20
    seconds: float = 120.0

    def __post_init__(self):
        if any(not isinstance(value, int) or isinstance(value, bool) or value <= 0
               for value in (self.tags, self.structures, self.depth, self.retained_bytes)):
            raise SourceError("INVALID_ARGUMENT", "Rule limits must be positive integers")
        if not isinstance(self.seconds, (float, int)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid rule time limit")


def extract_rules(reader, definitions, *, limits=RulesLimits(), cancel=None, progress=None):
    if not isinstance(reader, CacheReader):
        raise SourceError("INVALID_ARGUMENT", "Validated source reader required")
    budget = Budget(limits.seconds, cancel, progress)
    selected = [tag for tag in reader.tags if tag.group_name in RULE_CLASSES]
    if not selected or len(selected) > limits.tags:
        raise SourceError("CAPACITY", "Source gameplay tag count exceeds supported bounds")
    structures = retained = 0
    active = set()

    def decode(at, kind, depth):
        nonlocal structures, retained
        budget.check()
        structures += 1
        if depth > limits.depth or structures > limits.structures:
            raise SourceError("CAPACITY", "Gameplay structure traversal exceeds budget")
        if (at, kind) in active:
            raise SourceError("INTEGRITY", "Gameplay reflexive graph contains a cycle")
        size = definitions.size(kind)
        retained += size * 2 + 512
        if retained > limits.retained_bytes:
            raise SourceError("CAPACITY", "Gameplay source retention exceeds budget")
        raw = reader.read(at, size)
        active.add((at, kind))
        rows = []
        for offset, field in definitions.fields(kind):
            budget.check()
            if field.kind == "pad":
                continue
            metadata = {key: value for key, value in field.raw.items()
                        if key in ("unit", "bounds", "cache_only", "non_cached", "ignore_cached", "endian", "flagged")}
            row = {"name": field.name, "type": field.type, "offset": offset,
                   "count": field.count, "metadata": metadata, "values": []}
            retained += len(field.name) * 6 + 512
            if retained > limits.retained_bytes:
                raise SourceError("CAPACITY", "Gameplay field retention exceeds budget")
            for index in range(field.count):
                location = at + offset + field.size * index
                payload = reader.read(location, field.size)
                if field.raw.get("non_cached"):
                    value = {"raw": payload.hex(), "interpretation": "non-cached field; bytes retained without asserting a compiled value"}
                elif field.kind == "TagReflexive":
                    stride = definitions.size(field.struct)
                    count, pointer = reader.block(location, stride)
                    if structures + count > limits.structures:
                        raise SourceError("CAPACITY", "Gameplay reflexive count exceeds budget")
                    value = {"count": count, "pointer": pointer, "raw": payload.hex(),
                             "items": [decode(pointer + item * stride, field.struct, depth + 1) for item in range(count)]}
                elif field.kind == "struct":
                    value = decode(location, field.struct, depth + 1)
                elif field.kind == "TagDependency":
                    group, _, _, datum = struct.unpack("<4I", payload)
                    tag = reader.tag(datum)
                    if tag and group not in (tag.group, *tag.parents, 0xffffffff):
                        raise SourceError("INTEGRITY", "Gameplay dependency class differs from tag")
                    value = {"raw": payload.hex(), "datum": datum, "class": tag.group_name if tag else None,
                             "path": tag.name if tag else None}
                elif field.type in FLOAT_TYPES:
                    values = list(struct.unpack("<" + "f" * (field.size // 4), payload))
                    if not all(math.isfinite(item) for item in values):
                        raise SourceError("INTEGRITY", "Nonfinite compiled gameplay value")
                    value = {"raw": payload.hex(), "value": values[0] if len(values) == 1 else values}
                elif field.type in INTEGER_TYPES:
                    value = {"raw": payload.hex(), "value": struct.unpack("<" + INTEGER_TYPES[field.type], payload)[0]}
                elif field.type in definitions.enums:
                    number = int.from_bytes(payload, "little")
                    options = definitions.enums[field.type]["options"]
                    value = {"raw": payload.hex(), "value": number, "label": options[number] if number < len(options) else None}
                elif field.type in definitions.bitfields:
                    value = {"raw": payload.hex(), "value": int.from_bytes(payload, "little")}
                else:
                    value = {"raw": payload.hex(), "interpretation": "payload/resource/script semantics not decoded"}
                row["values"].append(value)
            rows.append(row)
        active.remove((at, kind))
        return {"structure": kind, "address": at, "raw": raw.hex(), "fields": rows}

    tags = []
    for number, tag in enumerate(selected):
        budget.check(stage="gameplay-values", tags_done=number, tags_total=len(selected))
        kind = definitions.fourcc_struct(tag.group)
        if kind is None or tag.indexed or not tag.address:
            raise SourceError("UNSUPPORTED_EDITION", "Gameplay tag has no reviewed local structure")
        value = decode(tag.address, kind, 0)
        tags.append({"datum": tag.datum, "class": tag.group_name, "name": tag.name, "data": value})
    result = {"schema": "compiled-gameplay-source-v1", "source_sha256": reader.sha256,
              "source_header": reader.header, "layout_reader_sha256": definitions.reader_sha256,
              "layout_manifest_sha256": definitions.source_manifest_sha256,
              "tag_count": len(tags), "structure_count": structures, "tags": tags,
              "runtime_ready": False,
              "limitations": ["Compiled source values and schema metadata are retained, not assumed to be per-second/uncompiled editor tuning.",
                              "Engine unit/tick/postcompile interpretation, resource payloads and complete behavior remain unimplemented.",
                              "No fallback tuning or invented damage/movement rules are supplied."]}
    encoded = json.dumps(result, allow_nan=False, sort_keys=True, separators=(",", ":")).encode()
    if len(encoded) > limits.retained_bytes:
        raise SourceError("CAPACITY", "Gameplay canonical output exceeds budget")
    result["retained_content_sha256"] = hashlib.sha256(encoded).hexdigest()
    budget.check()
    return result

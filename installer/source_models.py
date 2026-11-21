"""Retain original compiled model channels; no sprite or animation conversion."""
from dataclasses import asdict, dataclass
import hashlib
import json
import math
import struct

from .cache_reader import Budget, CacheReader, SourceError, check_span
from .source_world import fields, _block


@dataclass(frozen=True)
class ModelLimits:
    models: int = 512
    structures: int = 200000
    vertices: int = 2000000
    indices: int = 8000000
    depth: int = 32
    retained_bytes: int = 256 << 20
    seconds: float = 180.0

    def __post_init__(self):
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for k, v in asdict(self).items() if k != "seconds") or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid source model limits")


FLOAT_TYPES = frozenset(("float", "Fraction", "Angle", "Point2D", "Point3D", "Vector3D", "Quaternion", "Matrix"))
INTEGER_TYPES = {"uint8": "B", "int8": "b", "uint16": "H", "int16": "h", "Index": "H", "uint32": "I", "int32": "i", "Pointer": "I"}
MODEL_CLASSES = frozenset(("mode", "mod2"))


def _dependency(reader, data):
    group, _, _, datum = struct.unpack("<4I", data)
    tag = reader.tag(datum)
    if tag is not None and group not in (tag.group, *tag.parents, 0xffffffff):
        raise SourceError("INTEGRITY", "Model dependency class differs from tag identity")
    return {"raw": data.hex(), "datum": datum, "class": tag.group_name if tag else None,
            "path": tag.name if tag else None}


def multiplayer_models(reader, definitions, *, limits=ModelLimits(), cancel=None):
    """Retain and validate the actual globals -> multiplayer unit -> model path."""
    result = []
    budget = Budget(limits.seconds, cancel)
    for tag in reader.tags:
        if tag.group_name != "matg":
            continue
        count, pointer, stride, kind = _block(reader, definitions, tag.address, "Globals", "multiplayer information")
        if count + len(result) > limits.structures or (count + len(result)) * (stride * 2 + 4096) > limits.retained_bytes:
            raise SourceError("CAPACITY", "Multiplayer model root retention exceeds bounds")
        for index in range(count):
            budget.check()
            at = pointer + index * stride
            unit_field = fields(definitions, kind)["unit"][0]
            unit_dep = _dependency(reader, reader.read(at + unit_field, 16))
            unit = reader.tag(unit_dep["datum"])
            if unit is None or unit.group_name != "bipd":
                raise SourceError("MISSING_SOURCE", "Multiplayer unit is not a retained biped")
            offset = fields(definitions, "Biped")["model"][0]
            model_dep = _dependency(reader, reader.read(unit.address + offset, 16))
            model = reader.tag(model_dep["datum"])
            if model is None or model.group_name not in MODEL_CLASSES:
                raise SourceError("MISSING_SOURCE", "Multiplayer biped has no retained source model")
            result.append({"globals_datum": tag.datum, "multiplayer_index": index,
                           "multiplayer_structure_raw": reader.read(at, stride).hex(),
                           "unit": unit_dep, "model": model_dep})
    if not result:
        raise SourceError("MISSING_SOURCE", "No original multiplayer unit/model path found")
    return result


def validate_strip(indices, vertex_count):
    """Compiled strips retain every index and parity, including degenerates.

    This cache format stores count+2 live indices. A 0xffff value inside that
    range is invalid, not an invented primitive restart. Tag-file padding is
    outside this compiled range. No triangle list is substituted for the strip.
    """
    if vertex_count <= 0 or len(indices) < 3:
        raise SourceError("INTEGRITY", "Empty compiled model strip")
    if any(not isinstance(value, int) or not 0 <= value < vertex_count for value in indices):
        raise SourceError("INTEGRITY", "Compiled model strip index escapes vertices")
    degenerate = sum(len({indices[i], indices[i + 1], indices[i + 2]}) < 3 for i in range(len(indices) - 2))
    return {"index_count": len(indices), "strip_windows": len(indices) - 2,
            "degenerate_windows": degenerate, "nondegenerate_windows": len(indices) - 2 - degenerate,
            "policy": "Original index order; winding alternates for every window including degenerates; no restart sentinel"}


def validate_nodes(nodes):
    """Validate parent hierarchy and complete child/sibling correspondence."""
    count = len(nodes)
    if not count or count > 65535:
        raise SourceError("INTEGRITY", "Source model has no skeleton nodes")
    children = [set() for _ in nodes]
    for index, node in enumerate(nodes):
        values = node["values"]
        for name in ("parent node index", "first child node index", "next sibling node index"):
            target = values[name]
            if target != 65535 and (not 0 <= target < count or target == index):
                raise SourceError("INTEGRITY", "Model hierarchy index is invalid")
        if values["parent node index"] != 65535:
            children[values["parent node index"]].add(index)
    colors = bytearray(count)
    for start in range(count):
        at, chain = start, []
        while at != 65535 and colors[at] != 2:
            if colors[at] == 1:
                raise SourceError("INTEGRITY", "Model parent hierarchy contains a cycle")
            colors[at] = 1
            chain.append(at)
            at = nodes[at]["values"]["parent node index"]
        for at in chain:
            colors[at] = 2
    for parent, node in enumerate(nodes):
        at, seen = node["values"]["first child node index"], set()
        while at != 65535:
            if at in seen or nodes[at]["values"]["parent node index"] != parent:
                raise SourceError("INTEGRITY", "Model child/sibling chain is cyclic or disagrees with parent")
            seen.add(at)
            at = nodes[at]["values"]["next sibling node index"]
        if seen != children[parent]:
            raise SourceError("INTEGRITY", "Model child chain omits skeleton nodes")
    # Root sibling chains also require consistent parents and no cycles.
    root_colors = bytearray(count)
    for index, node in enumerate(nodes):
        if node["values"]["parent node index"] != 65535:
            continue
        at, chain = index, []
        while at != 65535 and root_colors[at] != 2:
            if root_colors[at] == 1 or nodes[at]["values"]["parent node index"] != 65535:
                raise SourceError("INTEGRITY", "Model root sibling chain is invalid")
            root_colors[at] = 1
            chain.append(at)
            at = nodes[at]["values"]["next sibling node index"]
        for at in chain:
            root_colors[at] = 2


def _snorm16(raw):
    # Preserve raw words separately; asymmetric endpoints follow the source encoding.
    return ((raw & 32767) - (32767 if raw & 32768 else 0)) / 32767


def decode_vertices(raw, *, compressed, node_count, local_nodes=None, check=None):
    stride = 32 if compressed else 68
    if len(raw) % stride:
        raise SourceError("INTEGRITY", "Model vertex payload is not stride aligned")
    decoded = []
    for number, values in enumerate(struct.iter_unpack("<3f3I2h2bH" if compressed else "<14f2H2f", raw)):
        if check and number % 256 == 0:
            check()
        if compressed:
            position, packed, uv_raw, nodes_raw, weight_raw = values[:3], values[3:6], values[6:8], values[8:10], values[10]
            if any(value >= 0 and value % 3 for value in nodes_raw):
                raise SourceError("INTEGRITY", "Packed model bone index is not a triple-node offset")
            indices = tuple(65535 if value < 0 else value // 3 for value in nodes_raw)
            weights = (_snorm16(weight_raw), 1 - _snorm16(weight_raw))
            uv = tuple(_snorm16(value & 65535) for value in uv_raw)
            row = {"position": position, "packed_frame": packed, "uv_raw": uv_raw, "uv": uv,
                   "node_indices_raw": nodes_raw, "node0_weight_raw": weight_raw}
            finite = position
        else:
            position, indices, weights = values[:3], values[14:16], values[16:18]
            row = {"position": position, "normal": values[3:6], "binormal": values[6:9],
                   "tangent": values[9:12], "uv": values[12:14], "node_indices_raw": indices}
            finite = values[:14] + weights
        if not all(math.isfinite(value) for value in finite) or any(not 0 <= value <= 1 for value in weights) or abs(sum(weights) - 1) > 2 ** -20:
            raise SourceError("INTEGRITY", "Invalid model position/frame/UV/weights")
        resolved = []
        for index, weight in zip(indices, weights):
            if index == 65535:
                if weight != 0:
                    raise SourceError("INTEGRITY", "Weighted model vertex has no bone")
                resolved.append(65535)
                continue
            if local_nodes is not None:
                if index >= len(local_nodes):
                    raise SourceError("INTEGRITY", "Model vertex escapes local bone table")
                index = local_nodes[index]
            if not 0 <= index < node_count:
                raise SourceError("INTEGRITY", "Model vertex bone index escapes skeleton")
            resolved.append(index)
        row["node_indices"] = resolved
        row["weights"] = weights
        decoded.append(row)
    return decoded


def extract_models(reader, definitions, *, limits=ModelLimits(), model_datums=None, cancel=None, progress=None):
    if not isinstance(reader, CacheReader) or reader.header["version"] not in (5, 7):
        raise SourceError("INVALID_ARGUMENT", "Validated original Xbox or retail PC reader required")
    budget = Budget(limits.seconds, cancel, progress)
    roots = [] if model_datums is not None and reader.header.get("kind") == 2 else multiplayer_models(
        reader, definitions, limits=limits, cancel=cancel)
    available = {tag.datum: tag for tag in reader.tags if tag.group_name in MODEL_CLASSES}
    if model_datums is None:
        selected = list(available.values())
    else:
        requested = tuple(model_datums)
        if len(set(requested)) != len(requested) or any(datum not in available for datum in requested):
            raise SourceError("INVALID_ARGUMENT", "Requested source model is absent or duplicated")
        selected = [available[datum] for datum in requested]
    if not selected or len(selected) > limits.models:
        raise SourceError("CAPACITY", "Source model count exceeds limit")
    is_pc = reader.header["version"] == 7
    expected_class = "mod2" if is_pc else "mode"
    if any(tag.group_name != expected_class or tag.indexed or not tag.address for tag in selected):
        raise SourceError("UNSUPPORTED_EDITION", "Model class/storage differs from original cache edition")
    pc_region = xbox_tables = None
    part_header_count = struct.unpack_from("<I", reader.data, reader.header["tag_offset"] + 16)[0]
    if not 0 < part_header_count <= limits.structures:
        raise SourceError("CAPACITY", "Model buffer header part count exceeds bounds")
    if is_pc:
        offset = reader.header["tag_offset"]
        part_count, base, repeated, vertex_bytes, total = struct.unpack_from("<5I", reader.data, offset + 16)
        check_span(base, total, len(reader.data), "PC model region")
        if base < 2048 or vertex_bytes > total or not part_count or part_count != repeated:
            raise SourceError("INTEGRITY", "Invalid PC model-data header")
        tag_start = reader.header["tag_offset"]
        tag_end = tag_start + reader.header["tag_bytes"]
        if base < tag_end and tag_start < base + total:
            raise SourceError("INTEGRITY", "PC model region overlaps tag data")
        pc_region = {"file_offset": base, "vertex_bytes": vertex_bytes, "bytes": total, "part_count": part_count,
                     "raw_header": reader.data[offset:offset + 40].hex()}
    else:
        offset = reader.header["tag_offset"]
        count, vertices, repeated, indices = struct.unpack_from("<4I", reader.data, offset + 16)
        if count != repeated or count * 48 > limits.retained_bytes:
            raise SourceError("INTEGRITY", "Invalid Xbox model-buffer header counts")
        xbox_tables = {"part_count": count, "vertex_table_address": vertices, "index_table_address": indices,
                       "vertex_table_raw": reader.read(vertices, count * 12).hex(),
                       "index_table_raw": reader.read(indices, count * 12).hex(),
                       "raw_header": reader.data[offset:offset + 36].hex()}
    structures = retained = vertex_total = index_total = 0
    part_total = 0
    used_vertex_descriptors, used_index_descriptors = set(), set()
    active = set()

    def reserve(count):
        nonlocal retained
        retained += count
        if retained > limits.retained_bytes:
            raise SourceError("CAPACITY", "Source model retention exceeds byte budget")

    def decode(at, kind, depth=0):
        nonlocal structures
        budget.check()
        structures += 1
        if structures > limits.structures or depth > limits.depth:
            raise SourceError("CAPACITY", "Source model structure traversal exceeds bounds")
        if (at, kind) in active:
            raise SourceError("INTEGRITY", "Source model reflexive structure cycle")
        raw = reader.read(at, definitions.size(kind))
        reserve(len(raw) * 2 + 1024)
        active.add((at, kind))
        values = {}
        for offset, field in definitions.fields(kind):
            if field.kind == "pad":
                continue
            field_values = []
            for index in range(field.count):
                location = at + offset + field.size * index
                payload = reader.read(location, field.size)
                if field.raw.get("non_cached"):
                    value = {"raw": payload.hex(), "not_dereferenced": "non-cached descriptor"}
                elif field.kind == "TagReflexive":
                    stride = definitions.size(field.struct)
                    count, pointer = reader.block(location, stride)
                    if structures + count > limits.structures:
                        raise SourceError("CAPACITY", "Source model block exceeds structure budget")
                    value = [decode(pointer + number * stride, field.struct, depth + 1) for number in range(count)]
                elif field.kind == "TagDependency":
                    value = _dependency(reader, payload)
                elif field.type in FLOAT_TYPES:
                    vector = struct.unpack("<" + "f" * (field.size // 4), payload)
                    if not all(math.isfinite(number) for number in vector):
                        raise SourceError("INTEGRITY", "Nonfinite source model transform/value")
                    value = vector[0] if len(vector) == 1 else vector
                elif field.type in INTEGER_TYPES:
                    value = struct.unpack("<" + INTEGER_TYPES[field.type], payload)[0]
                elif field.type == "TagString":
                    text = payload.split(b"\0", 1)[0]
                    if any(number < 32 or number > 126 for number in text):
                        raise SourceError("INTEGRITY", "Unsupported source model string encoding")
                    value = text.decode("ascii")
                elif field.type in definitions.enums or field.type in definitions.bitfields:
                    value = int.from_bytes(payload, "little")
                else:
                    raise SourceError("UNSUPPORTED_FORMAT", "Model structure field is not qualified")
                field_values.append(value)
            values[field.name] = field_values[0] if field.count == 1 else field_values
        active.remove((at, kind))
        return {"structure": kind, "address": at, "raw": raw.hex(), "values": values}

    models = []
    for number, tag in enumerate(selected):
        budget.check(stage="source-models", models_done=number, models_total=len(selected))
        model = decode(tag.address, definitions.fourcc_struct(tag.group))
        value = model["values"]
        nodes, geometries, shaders, regions = (value[name] for name in ("nodes", "geometries", "shaders", "regions"))
        validate_nodes(nodes)
        for label in ("super low", "low", "medium", "high", "super high"):
            if value[label + " detail node count"] > len(nodes):
                raise SourceError("INTEGRITY", "Source model LOD node count exceeds skeleton")
        for region in regions:
            for permutation in region["values"]["permutations"]:
                for label in ("super low", "low", "medium", "high", "super high"):
                    index = permutation["values"][label]
                    if index != 65535 and index >= len(geometries):
                        raise SourceError("INTEGRITY", "Source model LOD geometry index escapes inventory")
                for marker in permutation["values"]["markers"]:
                    if marker["values"]["node index"] >= len(nodes):
                        raise SourceError("INTEGRITY", "Permutation marker bone escapes skeleton")
        for marker in value["markers"]:
            for instance in marker["values"]["instances"]:
                iv = instance["values"]
                if iv["node index"] >= len(nodes):
                    raise SourceError("INTEGRITY", "Model marker bone escapes skeleton")
                region, permutation = iv["region index"], iv["permutation index"]
                if region != 255 and (region >= len(regions) or permutation >= len(regions[region]["values"]["permutations"])):
                    raise SourceError("INTEGRITY", "Model marker region/permutation escapes inventory")
        for shader in shaders:
            dependency = shader["values"]["shader"]
            if dependency["class"] is None:
                raise SourceError("MISSING_SOURCE", "Model shader dependency is missing")
            shader_tag = reader.tag(dependency["datum"])
            if shader_tag.group_name != "shdr" and int.from_bytes(b"shdr", "big") not in shader_tag.parents:
                raise SourceError("INTEGRITY", "Model material dependency is not a shader")
        payload_hashes = []
        for geometry in geometries:
            parts = geometry["values"]["parts"]
            for part in parts:
                budget.check()
                part_total += 1
                pv = part["values"]
                if pv["shader index"] >= len(shaders):
                    raise SourceError("INTEGRITY", "Model part shader index escapes inventory")
                for label in ("prev filthy part index", "next filthy part index"):
                    if pv[label] != 255 and pv[label] >= len(parts):
                        raise SourceError("INTEGRITY", "Model part chain index escapes geometry")
                centroid_weights = [pv["centroid primary weight"], pv["centroid secondary weight"]]
                centroid_nodes = [pv["centroid primary node"], pv["centroid secondary node"]]
                if any(not 0 <= weight <= 1 for weight in centroid_weights) or abs(sum(centroid_weights) - 1) > 2 ** -20:
                    raise SourceError("INTEGRITY", "Model centroid bone weights are invalid")
                for node, weight in zip(centroid_nodes, centroid_weights):
                    if node != 65535 and node >= len(nodes) or node == 65535 and weight != 0:
                        raise SourceError("INTEGRITY", "Model centroid bone escapes skeleton")
                if pv["triangle buffer type"] != 1 or pv["vertex type"] != (4 if is_pc else 5):
                    raise SourceError("UNSUPPORTED_FORMAT", "Unsupported source model vertex/primitive encoding")
                vc, ic = pv["vertex count"], pv["triangle count"] + 2
                vertex_total += vc
                index_total += ic
                if not vc or vc > 65535 or vertex_total > limits.vertices or index_total > limits.indices:
                    raise SourceError("CAPACITY", "Source model vertices/indices exceed limits")
                stride = 68 if is_pc else 32
                reserve(vc * (stride * 2 + 640) + ic * 12)
                vo, io = pv["vertex offset"], pv["triangle offset"]
                if is_pc:
                    check_span(vo, vc * stride, pc_region["vertex_bytes"], "PC model vertex subregion")
                    check_span(io, ic * 2, pc_region["bytes"] - pc_region["vertex_bytes"], "PC model index subregion")
                    base = pc_region["file_offset"]
                    vertex_raw = reader.data[base + vo:base + vo + vc * stride]
                    index_raw = reader.data[base + pc_region["vertex_bytes"] + io:base + pc_region["vertex_bytes"] + io + ic * 2]
                    source = {"vertex_file_offset": base + vo, "index_file_offset": base + pc_region["vertex_bytes"] + io}
                else:
                    vertex_table, index_table = xbox_tables["vertex_table_address"], xbox_tables["index_table_address"]
                    secondary = pv["triangle offset 2"]
                    if vo < vertex_table or (vo - vertex_table) % 12 or vo - vertex_table >= part_header_count * 12 or secondary < index_table or (secondary - index_table) % 12 or secondary - index_table >= part_header_count * 12:
                        raise SourceError("INTEGRITY", "Xbox model descriptor escapes its declared table")
                    indirect = reader.read(vo, 12)
                    index_indirect = reader.read(secondary, 12)
                    if struct.unpack_from("<I", index_indirect, 4)[0] != io:
                        raise SourceError("INTEGRITY", "Xbox index descriptor differs from direct strip address")
                    address = struct.unpack_from("<I", indirect, 4)[0]
                    used_vertex_descriptors.add((vo - vertex_table) // 12)
                    used_index_descriptors.add((secondary - index_table) // 12)
                    vertex_raw = reader.read(address, vc * stride)
                    index_raw = reader.read(io, ic * 2)
                    source = {"vertex_indirect_address": vo, "vertex_indirect_raw": indirect.hex(),
                              "index_indirect_address": secondary, "index_indirect_raw": index_indirect.hex(),
                              "vertex_address": address, "index_address": io}
                indices = struct.unpack("<" + "H" * ic, index_raw)
                strip = validate_strip(indices, vc)
                local = None
                if is_pc and value["flags"] & 2:
                    count = pv["local node count"]
                    if count > len(pv["local node indices"]):
                        raise SourceError("INTEGRITY", "Local model bone count exceeds table")
                    local = pv["local node indices"][:count]
                    if any(index >= len(nodes) for index in local):
                        raise SourceError("INTEGRITY", "Local model bone table escapes skeleton")
                vertices = decode_vertices(vertex_raw, compressed=not is_pc, node_count=len(nodes), local_nodes=local, check=budget.check)
                digest = hashlib.sha256(vertex_raw + index_raw).hexdigest()
                payload_hashes.append(digest)
                part["payload"] = {"source": source, "vertex_stride": stride, "vertex_raw": vertex_raw.hex(),
                                   "index_raw": index_raw.hex(), "vertices": vertices, "indices": indices,
                                   "strip": strip, "sha256": digest}
        encoded = json.dumps(model, sort_keys=True, allow_nan=False, separators=(",", ":")).encode()
        models.append({"datum": tag.datum, "class": tag.group_name, "name": tag.name, "data": model,
                       "retained_sha256": hashlib.sha256(encoded).hexdigest(),
                       "geometry_payload_sequence_sha256": hashlib.sha256("".join(payload_hashes).encode("ascii")).hexdigest()})
    complete = len(selected) == len(available)
    if complete and (part_total != part_header_count or not is_pc and
                     (len(used_vertex_descriptors) != part_header_count or len(used_index_descriptors) != part_header_count)):
        raise SourceError("INTEGRITY", "Complete model inventory does not cover source buffer descriptors")
    result = {"schema": "original-model-source-v1", "origin": "native-retail-pc-v7" if is_pc else "original-xbox-v5",
              "source_sha256": reader.sha256, "source_header": reader.header,
              "layout_manifest_sha256": definitions.source_manifest_sha256, "layout_reader_sha256": definitions.reader_sha256,
              "multiplayer_roots": roots, "available_model_count": len(available), "model_count": len(models),
              "structure_count": structures, "vertex_count": vertex_total, "index_count": index_total,
              "pc_model_region": pc_region, "xbox_model_tables": xbox_tables,
              "buffer_coverage": {"complete_model_inventory": complete, "header_parts": part_header_count,
                                  "retained_parts": part_total, "xbox_vertex_descriptors_used": len(used_vertex_descriptors),
                                  "xbox_index_descriptors_used": len(used_index_descriptors)},
              "models": models, "runtime_ready": False,
              "limitations": ["Original compiled structures and every selected model geometry/LOD payload are retained without pose or visual changes.",
                              "Animation playback, shaders/material baking, attachments, sprites, gameplay and target memory/performance remain unqualified.",
                              "Packed Xbox frames are retained verbatim; native PC float frames are not replaced with normalized Xbox data."]}
    encoded = json.dumps(result, sort_keys=True, allow_nan=False, separators=(",", ":")).encode()
    if len(encoded) > limits.retained_bytes:
        raise SourceError("CAPACITY", "Source model canonical result exceeds byte budget")
    result["retained_content_sha256"] = hashlib.sha256(encoded).hexdigest()
    budget.check()
    return result

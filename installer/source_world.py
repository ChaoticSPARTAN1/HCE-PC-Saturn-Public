"""Source-space BSP extraction; no target-space visual simplification."""
from dataclasses import asdict, dataclass, replace
import hashlib
import json
import math
from pathlib import Path
import struct
import types
from .cache_reader import Budget, CacheReader, SourceError, checked_path
from . import tag_layouts

LAYOUT_READER_SHA256 = "35bad3a73437fd8dc057d747bcd29572d67d65370b92c3201272eae3dbaec9cc"
LAYOUT_MANIFEST_SHA256 = "d3171fc115e8d4c7f3bd00917248d730b5827559b488565fb1fc476359d73433"
MAX_LAYOUT_READER_BYTES = 1 << 20


@dataclass(frozen=True)
class WorldLimits:
    vertices: int = 2_000_000
    triangles: int = 2_000_000
    structure_visits: int = 2_000_000
    output_bytes: int = 256 << 20
    seconds: float = 120.0

    def __post_init__(self):
        if any(not isinstance(value, int) or isinstance(value, bool) or value <= 0 for key, value in asdict(self).items() if key != "seconds") or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid world extraction limits")


def load_layouts(*, reader_path, definition_root, manifest_path):
    """Load the reviewed tag definitions with a built-in or pinned reader."""
    if reader_path:
        with checked_path(reader_path).open("rb") as stream:
            reader = stream.read(MAX_LAYOUT_READER_BYTES + 1)
        if len(reader) > MAX_LAYOUT_READER_BYTES:
            raise SourceError("CAPACITY", "Layout reader exceeds limit")
        if hashlib.sha256(reader).hexdigest() != LAYOUT_READER_SHA256:
            raise SourceError("INTEGRITY", "Layout reader differs from reviewed source")
    manifest_path = checked_path(manifest_path)
    with manifest_path.open("rb") as stream:
        receipt = stream.read((1 << 20) + 1)
    if len(receipt) > 1 << 20:
        raise SourceError("CAPACITY", "Layout manifest exceeds limit")
    manifest = json.loads(receipt)
    if hashlib.sha256(json.dumps(manifest, sort_keys=True, separators=(",", ":")).encode()).hexdigest() != LAYOUT_MANIFEST_SHA256:
        raise SourceError("INTEGRITY", "Layout hash set differs from the reviewed revision")
    directory = Path(definition_root).absolute()
    base = directory.parents[3]
    files = sorted(directory.glob("*.json"))
    if not 1 <= len(files) <= 256:
        raise SourceError("CAPACITY", "Layout file count exceeds limit")
    total = 0
    fourcc = "include/invader/hek/fourcc.hpp"
    verified = {}
    for path in files + [base / fourcc, base / "LICENSE.md", base / "gplv3.txt"]:
        path = checked_path(path)
        limit = min(4 << 20, (32 << 20) - total)
        with path.open("rb") as stream:
            payload = stream.read(limit + 1)
        if len(payload) > limit:
            raise SourceError("CAPACITY", "Layout input exceeds size limit")
        total += len(payload)
        relative = path.relative_to(base).as_posix()
        if manifest.get(relative) != hashlib.sha256(payload).hexdigest():
            raise SourceError("INTEGRITY", "Tag layout differs from supplied hash manifest")
        if not reader_path:
            verified[relative] = payload
    expected_json = {key for key in manifest if key.startswith("src/tag/hek/definition/") and key.endswith(".json")}
    if expected_json != {path.relative_to(base).as_posix() for path in files}:
        raise SourceError("INTEGRITY", "Tag layout file set differs from manifest")
    if reader_path:
        module = types.ModuleType("verified_tag_layouts")
        exec(compile(reader, "<verified-tag-layout-reader>", "exec"), module.__dict__)
        definitions = module.TagDefinitions(directory)
        definitions.reader_sha256 = LAYOUT_READER_SHA256
    else:
        definitions = tag_layouts.TagLayouts((verified[name] for name in sorted(expected_json)), verified[fourcc])
        definitions.reader_sha256 = hashlib.sha256(Path(tag_layouts.__file__).read_bytes()).hexdigest()
    definitions.source_manifest_sha256 = hashlib.sha256(receipt).hexdigest()
    return definitions


def matches_layout_receipt(definitions, manifest_sha256, reader_sha256):
    if definitions.source_manifest_sha256 != manifest_sha256:
        return False
    # The built-in reader produces the same layouts for the pinned schemas.
    return (definitions.reader_sha256 == reader_sha256 or
            (isinstance(definitions, tag_layouts.TagLayouts) and reader_sha256 == LAYOUT_READER_SHA256))


def fields(definitions, name):
    return {field.name: (offset, field) for offset, field in definitions.fields(name)}


def _block(reader, definitions, address, kind, name):
    offset, field = fields(definitions, kind)[name]
    stride = definitions.size(field.struct)
    count, pointer = reader.block(address + offset, stride)
    return count, pointer, stride, field.struct


def _dependency(reader, address):
    group, _, _, datum = struct.unpack("<4I", reader.read(address, 16))
    tag = reader.tag(datum)
    if tag and group not in (tag.group, *tag.parents, 0xffffffff):
        raise SourceError("INTEGRITY", "Dependency class differs from tag identity")
    return datum


def transitive_graph(reader, definitions, bsps, *, limits, cancel=None, progress=None):
    """Traverse schema-declared dependencies with exact generation checks.

    Dynamic script values and engine-specific raw pointers remain explicit gaps.
    No claim of whole-game dependency completeness follows from this traversal.
    """
    budget = Budget(limits.seconds, cancel, progress)
    bsp_addresses = {b["tag"].datum: b["address"] for b in bsps}
    pending = [reader.scenario.datum]
    nodes, edges, gaps = {}, [], set()
    visited = set()
    visits = 0
    retained_bytes = 0
    while pending:
        datum = pending.pop()
        if datum in nodes:
            continue
        tag = reader.tag(datum)
        kind = definitions.fourcc_struct(tag.group)
        address = bsp_addresses.get(datum, tag.address)
        node = {"datum": datum, "class": tag.group_name, "name": tag.name,
                "address": address, "indexed": tag.indexed, "structure": kind}
        retained_bytes += len(tag.name) * 6 + 1024
        if retained_bytes > limits.output_bytes:
            raise SourceError("CAPACITY", "Tag graph retention exceeds output budget")
        nodes[datum] = node
        budget.check(stage="graph", tags_done=len(nodes), tags_total=len(reader.tags))
        if tag.indexed or kind is None or not address:
            gaps.add("unsupported/indexed/unloaded tag class: " + tag.group_name)
            continue
        node["root_structure_sha256"] = hashlib.sha256(reader.read(address, definitions.size(kind))).hexdigest()
        stack = [(address, kind, "", 0)]
        while stack:
            at, structure, location, depth = stack.pop()
            if (at, structure, datum) in visited:
                continue
            visited.add((at, structure, datum))
            visits += 1
            if visits > limits.structure_visits or depth > 64:
                raise SourceError("CAPACITY", "Dependency structure traversal exceeds limits")
            budget.check()
            reader.read(at, definitions.size(structure))
            for offset, field in definitions.fields(structure):
                if field.raw.get("non_cached"):
                    continue
                for index in range(field.count):
                    value = at + offset + index * field.size
                    label = location + "/" + field.name + ("[%u]" % index if field.count > 1 else "")
                    if field.kind == "TagDependency":
                        child = _dependency(reader, value)
                        if child != 0xffffffff:
                            retained_bytes += len(label) * 6 + 512
                            if retained_bytes > limits.output_bytes:
                                raise SourceError("CAPACITY", "Dependency edge retention exceeds output budget")
                            edges.append({"from": datum, "to": child, "field": label, "address": value})
                            if len(edges) > limits.structure_visits:
                                raise SourceError("CAPACITY", "Dependency edge limit exceeded")
                            pending.append(child)
                    elif field.kind == "TagReflexive":
                        count, pointer = reader.block(value, definitions.size(field.struct))
                        if visits + len(stack) + count > limits.structure_visits:
                            raise SourceError("CAPACITY", "Dependency block traversal exceeds limits")
                        stack.extend((pointer + i * definitions.size(field.struct), field.struct, label + "[%u]" % i, depth + 1) for i in range(count))
                    elif field.kind == "struct":
                        stack.append((value, field.struct, label, depth + 1))
                    elif field.type == "ScenarioScriptNodeValue":
                        gaps.add("dynamic script-node references require typed script decoding")
                    elif field.type == "TagID":
                        gaps.add("standalone TagID fields require semantic validation")
    return {"nodes": sorted(nodes.values(), key=lambda row: row["datum"]),
            "edges": sorted(edges, key=lambda row: (row["from"], row["field"], row["to"])),
            "schema_declared_traversal_complete": not any(value.startswith("unsupported/") for value in gaps), "semantic_graph_complete": False,
            "unresolved": sorted(gaps | {"raw engine pointers/resource payloads are not transitive TagDependency fields"}),
            "structure_visits": visits}


def extract_world(reader, definitions, *, limits, cancel=None, progress=None):
    if not isinstance(reader, CacheReader):
        raise SourceError("INVALID_ARGUMENT", "A validated cache reader is required")
    budget = Budget(limits.seconds, cancel, progress)
    bsps = reader.load_bsps()
    if not bsps:
        raise SourceError("MISSING_SOURCE", "Scenario contains no structure BSP")
    worlds = []
    total_vertices = total_triangles = 0
    estimated_output = 0
    for bsp in bsps:
        budget.check(stage="world", bsp=bsp["index"], bsp_count=len(bsps))
        base = bsp["address"]
        main = fields(definitions, "ScenarioStructureBSP")
        count, pointer, stride, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "surfaces")
        estimated_output += bsp["bytes"] * 2 + count * 96
        if estimated_output > limits.output_bytes:
            raise SourceError("CAPACITY", "Source BSP retention exceeds output budget")
        if stride != 6 or total_triangles + count > limits.triangles:
            raise SourceError("CAPACITY", "Unsupported surface stride or triangle limit exceeded")
        surfaces = [list(struct.unpack("<3H", reader.read(pointer + i * 6, 6))) for i in range(count)]
        owners = [-1] * count
        total_triangles += count
        lightmaps = []
        materials = []
        lc, lp, ls, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "lightmaps")
        for li in range(lc):
            at = lp + li * ls
            lo = fields(definitions, "ScenarioStructureBSPLightmap")
            page = struct.unpack("<h", reader.read(at + lo["bitmap"][0], 2))[0]
            mc, mp, ms, _ = _block(reader, definitions, at, "ScenarioStructureBSPLightmap", "materials")
            lightmaps.append({"index": li, "bitmap_index": page, "material_count": mc, "raw": reader.read(at, ls).hex()})
            mo = fields(definitions, "ScenarioStructureBSPMaterial")
            for mi in range(mc):
                budget.check()
                address = mp + mi * ms
                raw = reader.read(address, ms)
                first, amount = struct.unpack_from("<2i", raw, mo["surfaces"][0])
                vertices = struct.unpack_from("<I", raw, mo["rendered vertices count"][0])[0]
                lv = struct.unpack_from("<I", raw, mo["lightmap vertices count"][0])[0]
                size, flags, file_offset, data_pointer, unused = struct.unpack_from("<5I", raw, mo["compressed vertices"][0])
                if first < 0 or amount < 0 or first + amount > count:
                    raise SourceError("INTEGRITY", "Material surface range escapes BSP")
                total_vertices += vertices
                estimated_output += vertices * 640 + ms * 2 + lv * 64 + 1024
                if estimated_output > limits.output_bytes:
                    raise SourceError("CAPACITY", "Vertex retention exceeds output budget")
                if total_vertices > limits.vertices or lv not in (0, vertices):
                    raise SourceError("CAPACITY", "Vertex count exceeds supported extraction limits")
                expected_bytes = vertices * 32 + lv * 8
                # Xbox cache data offsets may retain size=0 while pointers/counts carry the data.
                if size not in (0, expected_bytes):
                    raise SourceError("INTEGRITY", "Compressed vertex payload has inconsistent size")
                packed = reader.read(data_pointer, expected_bytes) if expected_bytes else b""
                decoded = []
                for vi in range(vertices):
                    if vi % 1024 == 0:
                        budget.check()
                    values = struct.unpack_from("<3fIII2f", packed, vi * 32)
                    if not all(math.isfinite(v) for v in values[:3] + values[6:]):
                        raise SourceError("INTEGRITY", "Nonfinite source vertex or texture coordinate")
                    decoded.append({"position": values[:3], "normal_packed": values[3], "binormal_packed": values[4],
                                    "tangent_packed": values[5], "uv": values[6:]})
                light_vertices = [list(struct.unpack_from("<Ihh", packed, vertices * 32 + i * 8)) for i in range(lv)]
                material_index = len(materials)
                for si in range(first, first + amount):
                    if owners[si] != -1 or any(v >= vertices for v in surfaces[si]):
                        raise SourceError("INTEGRITY", "Overlapping material ownership or invalid vertex index")
                    owners[si] = material_index
                materials.append({"index": material_index, "lightmap": li, "source_index": mi,
                                  "shader_datum": _dependency(reader, address + mo["shader"][0]),
                                  "first_surface": first, "surface_count": amount, "raw": raw.hex(),
                                  "vertices": decoded, "lightmap_vertices_packed": light_vertices,
                                  "compressed_vertices": packed.hex(), "compressed_descriptor": [size, flags, file_offset, data_pointer, unused]})
        if any(owner < 0 for owner in owners):
            raise SourceError("INTEGRITY", "BSP surfaces lack complete material coverage")
        collision = []
        cc, cp, cs, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "collision bsp")
        for ci in range(cc):
            arrays = []
            for offset, field in definitions.fields("ModelCollisionGeometryBSP"):
                if field.kind != "TagReflexive":
                    continue
                item_size = definitions.size(field.struct)
                amount, addr = reader.block(cp + ci * cs + offset, item_size)
                estimated_output += amount * item_size * 2 + 256
                if estimated_output > limits.output_bytes:
                    raise SourceError("CAPACITY", "Collision retention exceeds output budget")
                arrays.append({"name": field.name, "structure": field.struct, "count": amount,
                               "stride": item_size, "source_address": addr,
                               "bytes": reader.read(addr, amount * item_size).hex() if amount else ""})
            collision.append({"index": ci, "arrays": arrays})
        raw_bsp = bytes(reader.data[bsp["file_offset"]:bsp["file_offset"] + bsp["bytes"]])
        worlds.append({key: value for key, value in bsp.items() if key != "tag"} | {
            "tag_datum": bsp["tag"].datum, "tag_name": bsp["tag"].name,
            "raw_bsp": raw_bsp.hex(), "surfaces": surfaces, "surface_material": owners,
            "materials": materials, "lightmaps": lightmaps, "collision": collision,
            "lightmaps_bitmap_datum": _dependency(reader, base + main["lightmaps bitmap"][0]),
            "retention": "Entire source BSP retained, including unparsed visibility/placements/lighting records."})
    graph = transitive_graph(reader, definitions, bsps,
                             limits=replace(limits, output_bytes=limits.output_bytes - estimated_output),
                             cancel=cancel, progress=progress)
    result = {"schema": "source-world-v1", "source_sha256": reader.sha256, "source_header": reader.header,
              "layout_reader_sha256": definitions.reader_sha256, "layout_manifest_sha256": definitions.source_manifest_sha256,
              "coordinate_policy": "Original source float32 positions/UVs, axes, units, winding and packed vectors retained; no target transform.",
              "counts": {"bsps": len(worlds), "triangles": total_triangles, "vertices": total_vertices},
              "bsps": worlds, "tag_graph": graph, "target_ready": False,
              "unimplemented": ["Bitmap/lightmap pixels and shader evaluation", "Collision topology semantics and queries",
                                "PVS/navigation/spawn/gameplay semantics", "Complete dynamic dependency closure", "Saturn encoding/rendering"]}
    budget.check()
    if len(json.dumps(result, allow_nan=False, sort_keys=True, indent=2).encode()) > limits.output_bytes:
        raise SourceError("CAPACITY", "Canonical source output exceeds supplied limit")
    return result

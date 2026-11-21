"""Lossless retail-PC world geometry retention in original source coordinates."""
from dataclasses import replace
import json
import math
import struct

from .cache_reader import Budget, SourceError
from .pc_cache_reader import PcCacheReader
from .source_world import _block, _dependency, fields, transitive_graph


def decode_pc_vertices(reader, raw, offsets, *, max_vertices, budget):
    count = struct.unpack_from("<I", raw, offsets["rendered vertices count"][0])[0]
    light_count = struct.unpack_from("<I", raw, offsets["lightmap vertices count"][0])[0]
    if count > max_vertices or light_count not in (0, count):
        raise SourceError("CAPACITY", "PC vertex counts exceed the supported limits")
    vertex_type = struct.unpack_from("<H", raw, offsets["rendered vertices type"][0])[0]
    light_type = struct.unpack_from("<H", raw, offsets["lightmap vertices type"][0])[0]
    if vertex_type != 0 or (light_count and light_type != 2):
        raise SourceError("UNSUPPORTED_EDITION", "Expected uncompressed retail-PC BSP vertices")
    descriptor = struct.unpack_from("<5I", raw, offsets["uncompressed vertices"][0])
    size, _, _, address, _ = descriptor
    expected = count * 56 + light_count * 20
    if size not in (0, expected):
        raise SourceError("INTEGRITY", "Uncompressed PC vertex size is inconsistent")
    packed = reader.read(address, expected) if expected else b""
    vertices, light_vertices = [], []
    for index in range(count):
        if index % 1024 == 0:
            budget.check()
        values = struct.unpack_from("<14f", packed, index * 56)
        if not all(math.isfinite(value) for value in values):
            raise SourceError("INTEGRITY", "Nonfinite PC source vertex")
        vertices.append({"position": values[:3], "normal": values[3:6],
                         "binormal": values[6:9], "tangent": values[9:12], "uv": values[12:]})
    for index in range(light_count):
        if index % 1024 == 0:
            budget.check()
        values = struct.unpack_from("<5f", packed, count * 56 + index * 20)
        if not all(math.isfinite(value) for value in values):
            raise SourceError("INTEGRITY", "Nonfinite PC lightmap vertex")
        light_vertices.append({"normal": values[:3], "uv": values[3:]})
    return vertices, light_vertices, packed, descriptor


def extract_pc_world(reader, definitions, *, limits, cancel=None, progress=None):
    if not isinstance(reader, PcCacheReader):
        raise SourceError("INVALID_ARGUMENT", "A validated retail-PC reader is required")
    budget = Budget(limits.seconds, cancel, progress)
    bsps = reader.load_bsps()
    if not bsps:
        raise SourceError("MISSING_SOURCE", "Scenario contains no structure BSP")
    worlds = []
    triangle_count = vertex_count = retained = 0
    for bsp in bsps:
        budget.check(stage="pc-world", bsp=bsp["index"], bsp_count=len(bsps))
        base = bsp["address"]
        main = fields(definitions, "ScenarioStructureBSP")
        count, pointer, stride, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "surfaces")
        retained += bsp["bytes"] * 2 + count * 96
        triangle_count += count
        if stride != 6 or triangle_count > limits.triangles or retained > limits.output_bytes:
            raise SourceError("CAPACITY", "PC surface retention exceeds budget")
        surfaces = [list(struct.unpack("<3H", reader.read(pointer + index * 6, 6))) for index in range(count)]
        owners = [-1] * count
        materials, lightmaps = [], []
        lc, lp, ls, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "lightmaps")
        lo = fields(definitions, "ScenarioStructureBSPLightmap")
        mo = fields(definitions, "ScenarioStructureBSPMaterial")
        for li in range(lc):
            at = lp + li * ls
            page = struct.unpack("<h", reader.read(at + lo["bitmap"][0], 2))[0]
            mc, mp, ms, _ = _block(reader, definitions, at, "ScenarioStructureBSPLightmap", "materials")
            lightmaps.append({"index": li, "bitmap_index": page, "material_count": mc,
                              "raw": reader.read(at, ls).hex()})
            for mi in range(mc):
                budget.check()
                address = mp + mi * ms
                raw = reader.read(address, ms)
                first, amount = struct.unpack_from("<2i", raw, mo["surfaces"][0])
                if first < 0 or amount < 0 or first + amount > count:
                    raise SourceError("INTEGRITY", "PC material surface range escapes BSP")
                vertices_in_material = struct.unpack_from("<I", raw, mo["rendered vertices count"][0])[0]
                retained += vertices_in_material * 1200 + ms * 2 + 1024
                if retained > limits.output_bytes:
                    raise SourceError("CAPACITY", "PC vertex retention exceeds budget")
                vertices, lights, packed, descriptor = decode_pc_vertices(
                    reader, raw, mo, max_vertices=limits.vertices - vertex_count, budget=budget)
                vertex_count += len(vertices)
                material_index = len(materials)
                for si in range(first, first + amount):
                    if owners[si] != -1 or any(index >= len(vertices) for index in surfaces[si]):
                        raise SourceError("INTEGRITY", "Invalid PC material ownership or vertex index")
                    owners[si] = material_index
                materials.append({"index": material_index, "lightmap": li, "source_index": mi,
                                  "shader_datum": _dependency(reader, address + mo["shader"][0]),
                                  "first_surface": first, "surface_count": amount, "raw": raw.hex(),
                                  "vertices": vertices, "lightmap_vertices": lights,
                                  "uncompressed_vertices": packed.hex(), "uncompressed_descriptor": list(descriptor)})
        if any(owner < 0 for owner in owners):
            raise SourceError("INTEGRITY", "PC surfaces lack complete material coverage")
        collision = []
        cc, cp, cs, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "collision bsp")
        for ci in range(cc):
            arrays = []
            for offset, field in definitions.fields("ModelCollisionGeometryBSP"):
                if field.kind != "TagReflexive":
                    continue
                item_size = definitions.size(field.struct)
                amount, addr = reader.block(cp + ci * cs + offset, item_size)
                retained += amount * item_size * 2 + 256
                if retained > limits.output_bytes:
                    raise SourceError("CAPACITY", "PC collision retention exceeds budget")
                arrays.append({"name": field.name, "structure": field.struct, "count": amount,
                               "stride": item_size, "source_address": addr,
                               "bytes": reader.read(addr, amount * item_size).hex() if amount else ""})
            collision.append({"index": ci, "arrays": arrays})
        raw_bsp = reader.data[bsp["file_offset"]:bsp["file_offset"] + bsp["bytes"]]
        worlds.append({key: value for key, value in bsp.items() if key != "tag"} | {
            "tag_datum": bsp["tag"].datum, "tag_name": bsp["tag"].name,
            "raw_bsp": raw_bsp.hex(), "surfaces": surfaces, "surface_material": owners,
            "materials": materials, "lightmaps": lightmaps, "collision": collision,
            "lightmaps_bitmap_datum": _dependency(reader, base + main["lightmaps bitmap"][0]),
            "retention": "Entire PC BSP retained with original float32 geometry; no Xbox normalization."})
    graph = transitive_graph(reader, definitions, bsps,
                             limits=replace(limits, output_bytes=limits.output_bytes - retained),
                             cancel=cancel, progress=progress)
    result = {"schema": "source-world-pc-v1", "source_sha256": reader.sha256, "source_header": reader.header,
              "layout_reader_sha256": definitions.reader_sha256,
              "layout_manifest_sha256": definitions.source_manifest_sha256,
              "coordinate_policy": "Original PC float32 positions, normal frames and UVs, axes, units and winding retained.",
              "counts": {"bsps": len(worlds), "triangles": triangle_count, "vertices": vertex_count},
              "bsps": worlds, "tag_graph": graph, "target_ready": False,
              "unimplemented": ["PC external bitmap/audio payloads and shader evaluation",
                                "Collision/PVS/navigation/spawn semantics", "Complete dynamic dependency closure",
                                "Native PC to Saturn encoding/rendering"]}
    budget.check()
    if len(json.dumps(result, allow_nan=False, sort_keys=True, indent=2).encode()) > limits.output_bytes:
        raise SourceError("CAPACITY", "PC canonical output exceeds supplied limit")
    return result

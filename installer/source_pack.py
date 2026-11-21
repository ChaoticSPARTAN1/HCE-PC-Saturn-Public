"""Deterministic source-world packs; unresolved shader passes stay explicit."""
from dataclasses import asdict, dataclass
from fractions import Fraction
import hashlib
import json
import math
import struct
from .cache_reader import Budget, SourceError
from .environment_materials import rasterizer_bindings, rasterizer_volume
from .source_bitmaps import PALETTE_SHA256, bitmap_records, decode_image, image_layout
from .source_world import _block, fields


@dataclass(frozen=True)
class PackLimits:
    bytes: int = 256 << 20
    bitmaps: int = 1024
    triangles: int = 2_000_000
    vertices: int = 2_000_000
    seconds: float = 120.0

    def __post_init__(self):
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for k, v in asdict(self).items() if k != "seconds") or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid pack limits")


@dataclass(frozen=True)
class SourcePack:
    metadata: dict
    chunks: tuple


def fixed(value, scale=1):
    if not isinstance(value, (int, float, Fraction)) or not math.isfinite(value):
        raise SourceError("INTEGRITY", "Nonfinite source coordinate")
    number = Fraction(value) * scale * 65536
    sign = -1 if number < 0 else 1
    number = abs(number)
    rounded = sign * ((number.numerator * 2 + number.denominator) // (2 * number.denominator))
    if not -(1 << 31) <= rounded < 1 << 31:
        raise SourceError("CAPACITY", "Fixed-point conversion overflows signed 32-bit range")
    return rounded


def encode_mesh(world, *, limits):
    """Encode every source BSP triangle, retaining source indices and UV traces."""
    vertices = bytearray()
    triangles = bytearray()
    material_ranges = []
    count_vertices = count_triangles = 0
    max_position_error = max_uv_error = 0.0
    for bsp in world["bsps"]:
        materials = bsp["materials"]
        bases = []
        for material in materials:
            start = count_vertices
            bases.append(start)
            raw = bytes.fromhex(material["compressed_vertices"])
            source = material["vertices"]
            light = material["lightmap_vertices_packed"]
            if len(raw) != len(source) * 32 + len(light) * 8 or len(light) not in (0, len(source)):
                raise SourceError("INTEGRITY", "Canonical vertex payload size is inconsistent")
            if count_vertices + len(source) > limits.vertices:
                raise SourceError("CAPACITY", "Target mesh exceeds vertex limit")
            for index, vertex in enumerate(source):
                original = struct.pack("<3fIII2f", *vertex["position"], vertex["normal_packed"], vertex["binormal_packed"], vertex["tangent_packed"], *vertex["uv"])
                if original != raw[index * 32:index * 32 + 32]:
                    raise SourceError("INTEGRITY", "Canonical vertices differ from retained source bytes")
                x, y, z = vertex["position"]
                position = [fixed(x, 16), fixed(-z, 16), fixed(y, 16)]
                uv = [fixed(value) for value in vertex["uv"]]
                if light:
                    packed = struct.pack("<Ihh", *light[index])
                    if packed != raw[len(source) * 32 + index * 8:len(source) * 32 + index * 8 + 8]:
                        raise SourceError("INTEGRITY", "Lightmap coordinates differ from source bytes")
                    lu, lv = light[index][1:]
                    lm = [fixed(Fraction(lu, 32767)), fixed(Fraction(lv, 32767))]
                else:
                    lm = [0, 0]
                vertices.extend(struct.pack(">7i3I", *position, *uv, *lm,
                                            vertex["normal_packed"], vertex["binormal_packed"], vertex["tangent_packed"]))
                max_position_error = max(max_position_error, *(abs(value / 65536 / 16 - original) for value, original in zip(position, (x, -z, y))))
                max_uv_error = max(max_uv_error, *(abs(value / 65536 - original) for value, original in zip(uv, vertex["uv"])))
            count_vertices += len(source)
            material_ranges.append({"bsp": bsp["index"], "material": material["index"], "first_vertex": start,
                                    "vertex_count": len(source), "first_surface": material["first_surface"],
                                    "surface_count": material["surface_count"], "shader_datum": material["shader_datum"],
                                    "lightmap_group": material["lightmap"], "has_lightmap_vertices": bool(light)})
        if len(bsp["surfaces"]) != len(bsp["surface_material"]):
            raise SourceError("INTEGRITY", "Surface ownership count mismatch")
        for index, surface in enumerate(bsp["surfaces"]):
            owner = bsp["surface_material"][index]
            if not 0 <= owner < len(materials) or len(surface) != 3 or any(not isinstance(v, int) or not 0 <= v < len(materials[owner]["vertices"]) for v in surface):
                raise SourceError("INTEGRITY", "Invalid source triangle or material ownership")
            triangles.extend(struct.pack(">6I", *(value + bases[owner] for value in surface), bsp["index"], owner, index))
            count_triangles += 1
            if count_triangles > limits.triangles:
                raise SourceError("CAPACITY", "Target mesh exceeds triangle limit")
    if len(vertices) + len(triangles) > limits.bytes:
        raise SourceError("CAPACITY", "Target mesh exceeds output limit")
    header = struct.pack(">4s5I", b"HCM1", 1, count_vertices, count_triangles, 40, 24)
    return header + vertices + triangles, {"vertices": count_vertices, "triangles": count_triangles,
        "vertex_stride": 40, "triangle_stride": 24, "material_ranges": material_ranges,
        "conversion": "big endian; signed Q16.16; (X,Y,Z)=(source x,-source z,source y)*16; source winding retained; UV unwrapped Q16.16; nearest ties away from zero",
        "lightmap_uv": "signed source shorts divided by 32767, Q16.16; no clamp; missing coordinates flagged per material",
        "position_max_error_source_units": max_position_error, "uv_max_error": max_uv_error,
        "normal_policy": "Original packed source normal/binormal/tangent retained, not reinterpreted as shading constants"}


def _validate_world(reader, definitions, world, bsps):
    if world.get("schema") != "source-world-v1" or world.get("source_sha256") != reader.sha256 or world.get("source_header") != reader.header:
        raise SourceError("INTEGRITY", "World snapshot does not match the opened source cache")
    if len(bsps) != len(world["bsps"]):
        raise SourceError("INTEGRITY", "World snapshot omits a source BSP")
    for original, converted in zip(bsps, world["bsps"]):
        source = reader.data[original["file_offset"]:original["file_offset"] + original["bytes"]]
        if any(converted[key] != original[key] for key in ("index", "address", "base", "file_offset", "bytes", "sha256")):
            raise SourceError("INTEGRITY", "World BSP metadata differs from source")
        if converted["tag_datum"] != original["tag"].datum or bytes.fromhex(converted["raw_bsp"]) != source:
            raise SourceError("INTEGRITY", "Retained BSP differs from source cache")
        count, pointer, stride, _ = _block(reader, definitions, original["address"], "ScenarioStructureBSP", "surfaces")
        surfaces = b"".join(struct.pack("<3H", *surface) for surface in converted["surfaces"])
        if stride != 6 or len(converted["surfaces"]) != count or surfaces != reader.read(pointer, count * 6):
            raise SourceError("INTEGRITY", "World snapshot changes or omits source surfaces")
        lc, lp, ls, _ = _block(reader, definitions, original["address"], "ScenarioStructureBSP", "lightmaps")
        if len(converted["lightmaps"]) != lc:
            raise SourceError("INTEGRITY", "World snapshot omits a lightmap group")
        expected_materials = []
        bo = fields(definitions, "ScenarioStructureBSP")
        bitmap = struct.unpack("<I", reader.read(original["address"] + bo["lightmaps bitmap"][0] + 12, 4))[0]
        if converted["lightmaps_bitmap_datum"] != bitmap:
            raise SourceError("INTEGRITY", "World lightmap bitmap reference differs from source")
        lo = fields(definitions, "ScenarioStructureBSPLightmap")
        for li in range(lc):
            lightmap = converted["lightmaps"][li]
            if bytes.fromhex(lightmap["raw"]) != reader.read(lp + li * ls, ls) or lightmap["bitmap_index"] != struct.unpack("<h", reader.read(lp + li * ls + lo["bitmap"][0], 2))[0]:
                raise SourceError("INTEGRITY", "Lightmap page mapping differs from source")
            mc, mp, ms, _ = _block(reader, definitions, lp + li * ls, "ScenarioStructureBSPLightmap", "materials")
            for mi in range(mc):
                expected_materials.append((li, mi, mp + mi * ms, ms))
        if len(expected_materials) != len(converted["materials"]):
            raise SourceError("INTEGRITY", "World snapshot omits a source material")
        mo = fields(definitions, "ScenarioStructureBSPMaterial")
        owners = [-1] * count
        for number, ((li, mi, address, size), material) in enumerate(zip(expected_materials, converted["materials"])):
            raw = reader.read(address, size)
            data_size, _, _, pointer, _ = struct.unpack_from("<5I", raw, mo["compressed vertices"][0])
            vc = struct.unpack_from("<I", raw, mo["rendered vertices count"][0])[0]
            lv = struct.unpack_from("<I", raw, mo["lightmap vertices count"][0])[0]
            first, amount = struct.unpack_from("<2i", raw, mo["surfaces"][0])
            datum = struct.unpack_from("<I", raw, mo["shader"][0] + 12)[0]
            if material["index"] != number or material["lightmap"] != li or material["source_index"] != mi or bytes.fromhex(material["raw"]) != raw or material["shader_datum"] != datum or (material["first_surface"], material["surface_count"]) != (first, amount):
                raise SourceError("INTEGRITY", "World material mapping differs from source")
            if len(material["vertices"]) != vc or len(material["lightmap_vertices_packed"]) != lv or bytes.fromhex(material["compressed_vertices"]) != reader.read(pointer, vc * 32 + lv * 8):
                raise SourceError("INTEGRITY", "World vertex data differs from source")
            for surface in range(first, first + amount):
                if not 0 <= surface < count or owners[surface] != -1:
                    raise SourceError("INTEGRITY", "Invalid source material surface coverage")
                owners[surface] = number
        if any(owner < 0 for owner in owners) or owners != converted["surface_material"]:
            raise SourceError("INTEGRITY", "World snapshot changes material ownership")


def prepare_world_pack(reader, definitions, world, *, limits, pixel_limits, palette, cancel=None, progress=None):
    budget = Budget(limits.seconds, cancel, progress)
    bsps = reader.load_bsps()
    _validate_world(reader, definitions, world, bsps)
    chunks = []
    used = 0
    def add(name, payload):
        nonlocal used
        used += len(payload) + 16
        if used > limits.bytes:
            raise SourceError("CAPACITY", "Source pack exceeds supplied output budget")
        chunks.append((name, payload))
    mesh, mesh_info = encode_mesh(world, limits=limits)
    add("mesh.bin", mesh)
    add("source-world.json", json.dumps(world, sort_keys=True, separators=(",", ":"), allow_nan=False).encode())
    offset, size = reader.header["tag_offset"], reader.header["tag_bytes"]
    add("source-tag-data.bin", reader.data[offset:offset + size])
    roots = {material["shader_datum"] for bsp in world["bsps"] for material in bsp["materials"]}
    roots.update(bsp["lightmaps_bitmap_datum"] for bsp in world["bsps"])
    adjacency = {}
    for edge in world["tag_graph"]["edges"]:
        reader.tag(edge["from"])
        reader.tag(edge["to"])
        adjacency.setdefault(edge["from"], set()).add(edge["to"])
    todo = list(roots)
    closure = set()
    while todo:
        datum = todo.pop()
        if datum == 0xffffffff or datum in closure:
            continue
        reader.tag(datum)
        closure.add(datum)
        todo.extend(adjacency.get(datum, set()) - closure)
    # Re-read bitmap dependencies directly from shader structures to validate the
    # graph's bitmap closure before accepting its decoded pixel inventory.
    from .source_world import transitive_graph, WorldLimits
    graph_reader = type("ShaderGraphView", (), {})()
    graph_reader.__dict__.update(reader.__dict__)
    graph_reader.tags = reader.tags
    graph_reader.tag = reader.tag
    graph_reader.read = reader.read
    graph_reader.block = reader.block
    expected = set()
    expected_edges = set()
    for datum in roots:
        if datum == 0xffffffff:
            continue
        graph_reader.scenario = reader.tag(datum)
        graph = transitive_graph(graph_reader, definitions, bsps, limits=WorldLimits(output_bytes=limits.bytes), cancel=cancel)
        expected.update(node["datum"] for node in graph["nodes"])
        expected_edges.update((edge["from"], edge["to"], edge["field"], edge["address"]) for edge in graph["edges"])
    if expected != closure:
        raise SourceError("INTEGRITY", "Canonical shader dependency closure differs from source structures")
    retained_edges = {(edge["from"], edge["to"], edge["field"], edge["address"])
                      for edge in world["tag_graph"]["edges"] if edge["from"] in closure}
    if expected_edges != retained_edges:
        raise SourceError("INTEGRITY", "Canonical shader dependency edges differ from source structures")
    rasterizer = rasterizer_bindings(reader, definitions)
    volume, volume_payloads = rasterizer_volume(reader, definitions, rasterizer["distance attenuation"], budget=budget)
    for payload in volume_payloads:
        add(*payload)
    rasterizer_planes = set(rasterizer.values()) - {rasterizer["distance attenuation"]}
    bitmap_tags = [reader.tag(datum) for datum in sorted(closure | rasterizer_planes)
                   if reader.tag(datum).group_name == "bitm"]
    if len(bitmap_tags) > limits.bitmaps:
        raise SourceError("CAPACITY", "Source bitmap tag count exceeds limit")
    bitmaps = []
    top_rgba = all_rgba = planes = 0
    palette_retained = False
    for number, tag in enumerate(bitmap_tags):
        budget.check(stage="bitmap_pack", tags_done=number, tags_total=len(bitmap_tags))
        for record in bitmap_records(reader, definitions, tag, limits=pixel_limits):
            if record.format == 17 and not palette_retained:
                if palette is None or hashlib.sha256(palette).hexdigest() != PALETTE_SHA256:
                    raise SourceError("INTEGRITY", "Source pack P8 palette differs from reviewed bytes")
                add("palette-argb.bin", palette)
                palette_retained = True
            layout = image_layout(record, limits=pixel_limits)
            stem = "bitmap-%08x-image-%04u" % (tag.datum, record.index)
            encoded = reader.data[record.offset:record.offset + record.size]
            add(stem + "-source.bin", encoded)
            row = {"tag_datum": tag.datum, "tag_path": tag.name, "descriptor": asdict(record), "layout": layout,
                   "encoded_chunk": stem + "-source.bin", "encoded_sha256": hashlib.sha256(encoded).hexdigest(), "planes": []}
            for face in range(layout["faces"]):
                for level in layout["levels"]:
                    budget.check()
                    decoded = decode_image(reader, tag, record, limits=pixel_limits, mip=level["mip"], face=face,
                                           palette=palette, cancel=cancel)
                    name = stem + "-face-%u-mip-%u.rgba" % (face, level["mip"])
                    add(name, decoded.rgba)
                    row["planes"].append({"chunk": name, "width": decoded.width, "height": decoded.height,
                                           "provenance": decoded.provenance})
                    planes += 1
                    all_rgba += len(decoded.rgba)
                    if level["mip"] == 0:
                        top_rgba += len(decoded.rgba)
            bitmaps.append(row)
    shaders = []
    for datum in sorted(roots):
        if datum == 0xffffffff or reader.tag(datum).group_name == "bitm":
            continue
        tag = reader.tag(datum)
        structure = definitions.fourcc_struct(tag.group)
        size = definitions.size(structure)
        shaders.append({"datum": datum, "class": tag.group_name, "name": tag.name,
                        "source_root_address": tag.address, "source_root_bytes": size,
                        "source_root_sha256": hashlib.sha256(reader.read(tag.address, size)).hexdigest(),
                        "dependencies": sorted([{"field": edge["field"], "tag_datum": edge["to"]}
                                                 for edge in world["tag_graph"]["edges"] if edge["from"] == datum],
                                                key=lambda row: (row["field"], row["tag_datum"])),
                        "status": "SOURCE_CHANNELS_RETAINED; SHADER_EVALUATION_UNIMPLEMENTED"})
    metadata = {"schema": "source-pack-v1", "source_sha256": reader.sha256,
                "layout_manifest_sha256": definitions.source_manifest_sha256, "layout_reader_sha256": definitions.reader_sha256,
                "mesh": mesh_info, "bitmaps": bitmaps, "shaders": shaders, "rasterizer": rasterizer,
                "distance_attenuation_volume": volume,
                "counts": {"bitmap_tags": len(bitmap_tags), "bitmap_images": len(bitmaps), "decoded_planes": planes,
                           "rgba_bytes": all_rgba, "top_level_rgba_bytes": top_rgba},
                "target_ready": False, "source_channels_decoded": True,
                "qualification": "Complete source BSP mesh and its shader bitmap closure; no shader/channel evaluation or visual fidelity pass.",
                "target_gates": ["Evaluate all senv/sotr/swat material channels and dynamic passes", "Faithful UV/material/lightmap encoding and bounded VRAM residency",
                                 "Source visibility/PVS and target command admission", "Sky/scenery/models and remaining scene dependencies", "Diagnostic camera and source-camera/FOV qualification"],
                "static_texture_preflight": {"top_level_rgb16_bytes": top_rgba // 2, "raw_vdp1_vram_bytes": 512 << 10,
                                             "fits_without_commands_or_tables": top_rgba // 2 <= 512 << 10},
                "retained": "Canonical source coordinates/collision/PVS bytes, exact tag data, every bitmap source payload including unqualified compressed mip tails"}
    return SourcePack(metadata, tuple(chunks))


def encode_pack(pack, *, limit):
    entries = []
    cursor = 0
    names = set()
    for name, payload in pack.chunks:
        if name in names or not name or any(char not in "abcdefghijklmnopqrstuvwxyz0123456789-./" for char in name) or ".." in name or name.startswith("/"):
            raise SourceError("INTEGRITY", "Invalid or duplicate pack chunk name")
        names.add(name)
        cursor = (cursor + 15) // 16 * 16
        entries.append({"name": name, "payload_offset": cursor, "bytes": len(payload), "sha256": hashlib.sha256(payload).hexdigest()})
        cursor += len(payload)
        if cursor > limit:
            raise SourceError("CAPACITY", "Pack chunks exceed output limit")
    manifest = json.dumps(pack.metadata | {"chunks": entries}, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()
    start = (16 + len(manifest) + 15) // 16 * 16
    if start + cursor > limit:
        raise SourceError("CAPACITY", "Pack metadata and payload exceed output limit")
    out = bytearray(start + cursor)
    struct.pack_into(">8s2I", out, 0, b"HCSWPK01", len(manifest), len(entries))
    out[16:16 + len(manifest)] = manifest
    for entry, (_, payload) in zip(entries, pack.chunks):
        at = start + entry["payload_offset"]
        out[at:at + len(payload)] = payload
    return bytes(out)


def inspect_pack(data, *, limit):
    """Validate a private pack's container ranges and exact chunk hashes."""
    if not 16 <= len(data) <= limit:
        raise SourceError("CAPACITY", "Source pack exceeds supplied size limit")
    magic, length, count = struct.unpack_from(">8s2I", data)
    if magic != b"HCSWPK01" or not 0 < length <= min(8 << 20, len(data) - 16) or count > 100000:
        raise SourceError("INTEGRITY", "Invalid source pack header")
    def unique(pairs):
        result = {}
        for name, value in pairs:
            if name in result:
                raise SourceError("INTEGRITY", "Duplicate pack metadata key")
            result[name] = value
        return result
    try:
        metadata = json.loads(data[16:16 + length], object_pairs_hook=unique)
    except (ValueError, RecursionError, UnicodeError) as error:
        raise SourceError("INTEGRITY", "Invalid source pack metadata") from error
    if not isinstance(metadata, dict) or metadata.get("schema") != "source-pack-v1" or not isinstance(metadata.get("chunks"), list) or len(metadata["chunks"]) != count:
        raise SourceError("INTEGRITY", "Source pack manifest does not match header")
    start = (16 + length + 15) // 16 * 16
    if any(data[16 + length:start]):
        raise SourceError("INTEGRITY", "Unexpected pack metadata padding")
    previous_end = 0
    names = set()
    for entry in metadata["chunks"]:
        if not isinstance(entry, dict):
            raise SourceError("INTEGRITY", "Invalid pack chunk entry")
        name, offset, size = entry.get("name"), entry.get("payload_offset"), entry.get("bytes")
        if not isinstance(name, str) or name in names or not name or ".." in name or name.startswith("/") or any(char not in "abcdefghijklmnopqrstuvwxyz0123456789-./" for char in name):
            raise SourceError("INTEGRITY", "Invalid pack chunk name")
        names.add(name)
        if not isinstance(offset, int) or not isinstance(size, int) or offset < previous_end or offset % 16 or size < 0 or offset > len(data) - start or size > len(data) - start - offset:
            raise SourceError("INTEGRITY", "Invalid pack chunk range")
        if any(data[start + previous_end:start + offset]):
            raise SourceError("INTEGRITY", "Unexpected pack chunk padding")
        payload = memoryview(data)[start + offset:start + offset + size]
        if hashlib.sha256(payload).hexdigest() != entry.get("sha256"):
            raise SourceError("INTEGRITY", "Pack chunk hash mismatch")
        previous_end = offset + size
    if start + previous_end != len(data):
        raise SourceError("INTEGRITY", "Unexpected pack trailer")
    return metadata

"""Cook private sector-addressed Saturn map resources from verified retail data."""

from dataclasses import dataclass, replace
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path, stamp
from .collision_pack import encode_collision_locator
from .collision_materials import encode_contact_materials
from .map_runtime_ladders import cook_ladders
from .map_runtime_placements import cook_placements
from .pc_cache_reader import PcCacheReader
from .quad_merge import plan_bsp_quads
from .source_catalog import MAPS
from .source_models import multiplayer_models
from .source_pack import PackLimits, _validate_world, encode_mesh, fixed, inspect_pack
from .source_pc_pack import encode_pc_mesh
from .source_pc_world import extract_pc_world
from .source_visibility import VisibilityLimits, decode_visibility, encode_visibility, extract_visibility
from .source_world import WorldLimits, _block, _dependency, fields, load_layouts
from .xiso import _private_output


SECTOR = 2048
NONE = 0xFFFFFFFF
GEOMETRY, SPAWNS, COLLISION, VISIBILITY, MATERIALS, SCENARIO, PICKUPS, NETGAME_FLAGS, OBJECTS, CONTACT, LADDERS = range(1, 12)
PROJECTION, PORTALS = 12, 13
INDEX_HEADER = struct.Struct(">8s14I32s")
INDEX_ENTRY = struct.Struct(">8I6i2I")
GEOMETRY_HEADER = struct.Struct(">4s7I")
PORTALS_HEADER = struct.Struct(">4s6I")
PORTAL_CLUSTER = struct.Struct(">2H")
PORTAL_RECORD = struct.Struct(">4H")
PORTAL_VERTEX = struct.Struct(">3h")
TRIANGLE = struct.Struct(">6I")
RUNTIME_TRIANGLE = struct.Struct(">4H")
RUNTIME_QUAD = struct.Struct(">6H")
SPAWN = struct.Struct(">3iIH6hH")
MATERIAL = struct.Struct(">10I")
TEXTURE_HEADER = struct.Struct(">8s6I32s")
TEXTURE_ENTRY = struct.Struct(">10I")

# Values in this table are serialized format identifiers, independent of tag offsets.
SCENARIO_BLOCKS = (
    "player starting locations", "player starting profile", "netgame flags",
    "netgame equipment", "starting equipment", "object names",
    "scenery", "scenery palette", "bipeds", "biped palette", "vehicles",
    "vehicle palette", "equipment", "equipment palette", "weapons", "weapon palette",
    "device groups", "machines", "machine palette", "controls", "control palette",
    "light fixtures", "light fixture palette", "sound scenery", "sound scenery palette",
    "trigger volumes", "bsp switch trigger volumes", "decals", "decal palette",
    "detail object collection palette", "skies",
)


@dataclass(frozen=True)
class MapCookLimits:
    geometry_page_bytes: int = 32 << 10
    source_bytes: int = 256 << 20
    output_bytes: int = 4 << 30
    scenario_records: int = 65535
    seconds: float = 1800.0

    def __post_init__(self):
        for value in (self.geometry_page_bytes, self.source_bytes, self.output_bytes, self.scenario_records):
            if type(value) is not int or not 0 < value <= 1 << 32:
                raise SourceError("INVALID_ARGUMENT", "Invalid map cooking limit")
        if not SECTOR <= self.geometry_page_bytes <= 64 << 10 or self.geometry_page_bytes % SECTOR:
            raise SourceError("INVALID_ARGUMENT", "Geometry page limit must be sector aligned")
        if not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid map cooking deadline")


@dataclass(frozen=True)
class Page:
    kind: int
    bsp: int
    first: int
    count: int
    payload: bytes
    bounds: tuple = (0, 0, 0, 0, 0, 0)


def _digest(data):
    return hashlib.sha256(data).hexdigest()


def _aligned(value):
    return (value + SECTOR - 1) & -SECTOR


def _read(path, limit):
    path = checked_path(path)
    with path.open("rb") as stream:
        before = stamp(stream)
        if before[2] > limit:
            raise SourceError("CAPACITY", "Map source file exceeds input limit")
        data = stream.read(before[2] + 1)
        if len(data) != before[2] or stamp(stream) != before:
            raise SourceError("INPUT_CHANGED", "Map source file changed during read")
    return data


def _json(data):
    try:
        return json.loads(data)
    except (ValueError, UnicodeError, RecursionError) as error:
        raise SourceError("INTEGRITY", "Malformed map metadata") from error


def _serialize(value):
    return (json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False) + "\n").encode()


def _geometry(mesh, metadata, bsps, limits, budget):
    if len(mesh) < 24:
        raise SourceError("INTEGRITY", "Truncated source mesh")
    magic, version, vertices, triangles, vs, ts = struct.unpack_from(">4s5I", mesh)
    if ((magic, vs) not in ((b"HCM1", 40), (b"HCM2", 64)) or version != 1 or ts != TRIANGLE.size
            or 24 + vertices * vs + triangles * ts != len(mesh)
            or (vertices, triangles, vs, ts) != tuple(metadata[k] for k in
                  ("vertices", "triangles", "vertex_stride", "triangle_stride"))):
        raise SourceError("INTEGRITY", "Source mesh header and manifest differ")
    source_vertices = mesh[24:24 + vertices * vs]
    source_faces = mesh[24 + vertices * vs:]
    ranges = {(row["bsp"], row["material"]): row for row in metadata["material_ranges"]}
    pages, remap, records, local_vertices = [], {}, [], []
    referenced = set()
    total_surfaces = sum(len(bsp["surfaces"]) for bsp in bsps)
    if total_surfaces != triangles or len(ranges) != sum(len(bsp["materials"]) for bsp in bsps):
        raise SourceError("INTEGRITY", "Mesh coverage differs from canonical BSP")
    bsp_id = first = 0
    # Keep the same bounded native polygon workspace as the v1 page.
    face_limit = (limits.geometry_page_bytes - GEOMETRY_HEADER.size) // TRIANGLE.size

    def emit():
        if not records:
            return
        positions = [struct.unpack_from(">3i", vertex) for vertex in local_vertices]
        bounds = tuple(value for axis in range(3)
                       for value in (min(p[axis] for p in positions), max(p[axis] for p in positions)))
        payload = (GEOMETRY_HEADER.pack(b"HCGP", 2, bsp_id, first, len(records), len(local_vertices), vs,
                                        RUNTIME_TRIANGLE.size)
                   + b"".join(local_vertices) + b"".join(records))
        if len(payload) > limits.geometry_page_bytes:
            raise SourceError("CAPACITY", "Geometry page exceeds its admission limit")
        pages.append(Page(GEOMETRY, bsp_id, first, len(records), payload, bounds))
        remap.clear()
        records.clear()
        local_vertices.clear()

    ordinal = 0
    for expected_bsp, bsp in enumerate(bsps):
        if bsp["index"] != expected_bsp:
            raise SourceError("INTEGRITY", "BSP indices are not canonical")
        for expected_surface, expected_indices in enumerate(bsp["surfaces"]):
            if not ordinal & 255:
                budget.check()
            a, b, c, source_bsp, material, surface = TRIANGLE.unpack_from(source_faces, ordinal * ts)
            indices = (a, b, c)
            row = ranges.get((source_bsp, material))
            if (source_bsp != expected_bsp or surface != expected_surface
                    or material != bsp["surface_material"][surface] or row is None
                    or tuple(index - row["first_vertex"] for index in indices) != tuple(expected_indices)
                    or any(index >= vertices for index in indices)):
                raise SourceError("INTEGRITY", "Mesh changes canonical source triangle identity")
            new_count = len(set(indices) - remap.keys())
            projected = (GEOMETRY_HEADER.size + (len(remap) + new_count) * vs
                         + (len(records) + 1) * RUNTIME_TRIANGLE.size)
            if source_bsp != bsp_id or projected > limits.geometry_page_bytes or len(records) >= face_limit:
                emit()
            if not records:
                bsp_id, first = source_bsp, surface
            for index in indices:
                if index not in remap:
                    remap[index] = len(remap)
                    local_vertices.append(source_vertices[index * vs:(index + 1) * vs])
            if material > 65535:
                raise SourceError("CAPACITY", "Source material index exceeds the runtime page wire")
            records.append(RUNTIME_TRIANGLE.pack(*(remap[index] for index in indices), material))
            referenced.update(indices)
            ordinal += 1
        emit()
    return pages, vertices, triangles, vertices - len(referenced)


def _projection_pages(pages, bsps, visibility_tables, page_limit, budget):
    """Emit HCGP v4 native Saturn quad-merged projection pages per geometry page."""
    result = []
    stats = {"primitives": 0, "merged_quads": 0, "standalone_triangles": 0, "pruned_slivers": 0}
    for bsp, vis_table in zip(bsps, visibility_tables, strict=True):
        bsp_id = bsp["index"]
        bsp_pages = [page for page in pages if page.kind == GEOMETRY and page.bsp == bsp_id]
        page_ranges = [(page.first, page.count) for page in bsp_pages]
        plan = plan_bsp_quads(bsp, page_ranges, visibility=vis_table)
        stats["primitives"] += plan.emitted_primitives
        stats["merged_quads"] += plan.merged_quads
        stats["standalone_triangles"] += plan.standalone_triangles
        stats["pruned_slivers"] += plan.pruned_slivers
        mat_pos_bytes = [
            [struct.pack(">3i", fixed(v["position"][0], 16), fixed(-v["position"][2], 16), fixed(v["position"][1], 16))
             for v in material["vertices"]]
            for material in bsp["materials"]
        ]
        for page, prims in zip(bsp_pages, plan.primitives_by_page, strict=True):
            budget.check()
            positions = {}
            records = []
            prev_delta = -1
            for prim in prims:
                delta = prim.surface - page.first
                if not 0 <= delta < page.count or delta <= prev_delta or delta > 65535:
                    raise SourceError("INTEGRITY", "Projection primitive surface delta is invalid")
                prev_delta = delta
                pos_table = mat_pos_bytes[prim.material]
                va = positions.setdefault(pos_table[prim.vertices[0]], len(positions))
                vb = positions.setdefault(pos_table[prim.vertices[1]], len(positions))
                vc = positions.setdefault(pos_table[prim.vertices[2]], len(positions))
                vd = positions.setdefault(pos_table[prim.vertices[3]], len(positions)) if prim.is_quad else vc
                if prim.is_quad and vd == vc:
                    raise SourceError("INTEGRITY", "Merged quad collapsed onto degenerate triangle vertex")
                if prim.material > 65535:
                    raise SourceError("CAPACITY", "Projection material index exceeds runtime wire")
                records.append(RUNTIME_QUAD.pack(va, vb, vc, vd, prim.material, delta))
            if not records or len(positions) > 65536:
                raise SourceError("CAPACITY", "Projection page exceeds native vertex or primitive bounds")
            header = GEOMETRY_HEADER.pack(b"HCGP", 4, bsp_id, page.first, len(records), len(positions),
                                          12, RUNTIME_QUAD.size)
            payload = header + b"".join(positions) + b"".join(records)
            if len(payload) > page_limit:
                raise SourceError("CAPACITY", "Projection page exceeds its admission limit")
            result.append(Page(PROJECTION, bsp_id, page.first, page.count, payload, page.bounds))
    return result, stats


def _jo_i16(value):
    if not isinstance(value, (int, float, Fraction)) or not math.isfinite(value):
        raise SourceError("INTEGRITY", "Nonfinite portal vertex coordinate")
    number = Fraction(value) * 16
    sign = -1 if number < 0 else 1
    number = abs(number)
    rounded = sign * ((number.numerator * 2 + number.denominator) // (2 * number.denominator))
    if not -32768 <= rounded <= 32767:
        raise SourceError("CAPACITY", "Portal vertex exceeds signed 16-bit Jo range")
    return rounded


def _encode_portals(vis_record):
    """Encode validated sbsp cluster portals into a compact HCPT v1 section (Jo units)."""
    bsp_id = vis_record["bsp"]
    clusters = vis_record["clusters"]
    portals = vis_record["portals"]
    if not portals:
        return None
    if len(clusters) > 65535 or len(portals) > 65535:
        raise SourceError("CAPACITY", "Portal or cluster count exceeds HCPT u16 wire")
    cluster_rows = bytearray()
    portal_indices = bytearray()
    index_cursor = 0
    for cid, cluster in enumerate(clusters):
        pids = cluster["portal_indices"]
        if index_cursor + len(pids) > 65535:
            raise SourceError("CAPACITY", "Cluster portal index table exceeds HCPT u16 wire")
        cluster_rows.extend(PORTAL_CLUSTER.pack(index_cursor, len(pids)))
        for pid in pids:
            if not 0 <= pid < len(portals):
                raise SourceError("INTEGRITY", "Cluster portal index out of range")
            portal = portals[pid]
            if cid not in (portal["front"], portal["back"]):
                raise SourceError("INTEGRITY", "Cluster portal index is not incident to cluster")
            portal_indices.extend(struct.pack(">H", pid))
        index_cursor += len(pids)
    portal_rows = bytearray()
    vertex_rows = bytearray()
    vert_cursor = 0
    for portal in portals:
        front, back = portal["front"], portal["back"]
        verts = portal["vertices"]
        if (front != 65535 and not 0 <= front < len(clusters)) or (back != 65535 and not 0 <= back < len(clusters)):
            raise SourceError("INTEGRITY", "Portal cluster endpoint out of range")
        if len(verts) > 128 or vert_cursor + len(verts) > 65535:
            raise SourceError("CAPACITY", "Portal vertex table exceeds HCPT u16 wire")
        portal_rows.extend(PORTAL_RECORD.pack(front, back, vert_cursor, len(verts)))
        for x, y, z in verts:
            vertex_rows.extend(PORTAL_VERTEX.pack(_jo_i16(x), _jo_i16(-z), _jo_i16(y)))
        vert_cursor += len(verts)
    header = PORTALS_HEADER.pack(b"HCPT", 1, bsp_id, len(clusters), len(portals), vert_cursor, index_cursor)
    payload = header + bytes(cluster_rows) + bytes(portal_rows) + bytes(portal_indices) + bytes(vertex_rows)
    return Page(PORTALS, bsp_id, 0, len(portals), payload)


def _scenario(reader, definitions, bsp_count, limits, budget):
    blocks, records = [], bytearray()
    spawn_records = slayer = total = 0
    source_types = definitions.enums["ScenarioSpawnType"]["options"]
    eligible = {source_types.index(label) for label in
                ("slayer", "all games", "all except ctf", "all except race and ctf")}
    for identifier, name in enumerate(SCENARIO_BLOCKS):
        budget.check()
        count, pointer, stride, kind = _block(reader, definitions, reader.scenario.address, "Scenario", name)
        total += count
        if total > limits.scenario_records or count * stride > limits.source_bytes:
            raise SourceError("CAPACITY", "Scenario records exceed map budget")
        raw = reader.read(pointer, count * stride) if count else b""
        blocks.append((identifier, count, stride, raw))
        if identifier:
            continue
        spawn_records = count
        offsets = {name: field[0] for name, field in fields(definitions, kind).items()}
        for index in range(count):
            at = index * stride
            position = struct.unpack_from("<3f", raw, at + offsets["position"])
            yaw = struct.unpack_from("<f", raw, at + offsets["facing"])[0]
            team, bsp = (struct.unpack_from("<h", raw, at + offsets[key])[0] for key in ("team index", "bsp index"))
            types = tuple(struct.unpack_from("<h", raw, at + offsets["type %u" % i])[0] for i in range(4))
            if not math.isfinite(yaw) or bsp < -1 or bsp >= bsp_count:
                raise SourceError("INTEGRITY", "Source start has invalid angle or BSP index")
            flags = int(any(mode in eligible for mode in types))
            records.extend(SPAWN.pack(*(fixed(value) for value in position), index,
                                      round(yaw * 65536 / math.tau) & 65535, team, bsp, *types, flags))
            slayer += flags
    if not spawn_records or not slayer:
        raise SourceError("MISSING_SOURCE", "Source map lacks identified Slayer starting locations")
    raw = bytearray(struct.pack(">4s3I", b"HCSR", 1, len(blocks), total))
    for identifier, count, stride, data in blocks:
        raw.extend(struct.pack(">4I", identifier, count, stride, zlib.crc32(data)))
        raw.extend(data)
        raw.extend(bytes(-len(raw) % 4))
    spawn = struct.pack(">4s3I", b"HCSN", 1, spawn_records, SPAWN.size) + records
    return (Page(SPAWNS, NONE, 0, spawn_records, spawn), Page(SCENARIO, NONE, 0, len(blocks), bytes(raw)),
            slayer, {SCENARIO_BLOCKS[number]: count for number, count, _, _ in blocks})


def _material_pages(reader, definitions, bsps, budget):
    pages, provenance = [], []
    for bsp in bsps:
        out = bytearray(struct.pack(">4s3I", b"HCMT", 1, len(bsp["materials"]), MATERIAL.size))
        lightmaps = {row["index"]: row["bitmap_index"] for row in bsp["lightmaps"]}
        for material in bsp["materials"]:
            budget.check()
            shader = reader.tag(material["shader_datum"])
            if shader is None:
                raise SourceError("MISSING_SOURCE", "Source BSP material has no shader")
            kind = definitions.fourcc_struct(shader.group)
            offsets = fields(definitions, kind)
            shader_raw = reader.read(shader.address, definitions.size(kind))
            base = _dependency(reader, shader.address + offsets["base map"][0]) if "base map" in offsets else NONE
            image = lightmaps[material["lightmap"]]
            flags = int(bool(material.get("lightmap_vertices", material.get("lightmap_vertices_packed"))))
            side_fields = []
            for name, (offset, field) in offsets.items():
                layout = definitions.bitfields.get(field.type)
                if not layout or "two sided" not in layout["fields"]:
                    continue
                index = layout["fields"].index("two sided")
                length = layout["width"] // 8
                value = int.from_bytes(shader_raw[offset:offset + length], "little")
                side_fields.append((name, bool(value & (1 << index))))
            if len(side_fields) > 1:
                raise SourceError("INTEGRITY", "Ambiguous source sidedness fields")
            if side_fields:
                flags |= 2 | (4 if side_fields[0][1] else 0)
            if image < 0 or image == 65535:
                image, light_datum = NONE, NONE
            else:
                light_datum = bsp["lightmaps_bitmap_datum"]
            out.extend(MATERIAL.pack(bsp["index"], material["index"], material["first_surface"],
                                     material["surface_count"], shader.datum, shader.group, base,
                                     light_datum, image, flags))
            provenance.append({"bsp": bsp["index"], "material": material["index"], "shader": shader.datum,
                               "shader_class": shader.group_name, "shader_record_sha256": _digest(shader_raw),
                               "base": base, "lightmap": [light_datum, image], "sidedness": side_fields})
        pages.append(Page(MATERIALS, bsp["index"], 0, len(bsp["materials"]), bytes(out)))
    return pages, provenance


def _map_bank(source_digest, map_index, edition, bsps, vertices, triangles, pages, page_limit):
    first_data = _aligned(INDEX_HEADER.size + len(pages) * INDEX_ENTRY.size)
    directory, cursor = bytearray(), first_data
    for page in pages:
        directory.extend(INDEX_ENTRY.pack(page.kind, page.bsp, page.first, page.count, cursor, len(page.payload),
                                          zlib.crc32(page.payload), 0, *page.bounds, 0, 0))
        cursor += _aligned(len(page.payload))
    material_count = sum(page.count for page in pages if page.kind == MATERIALS)
    spawn_count = sum(page.count for page in pages if page.kind == SPAWNS)
    header = INDEX_HEADER.pack(b"HCMAP001", 1, map_index, int(edition == "pc"), bsps, vertices, triangles,
                               material_count, spawn_count, len(pages), first_data, cursor, page_limit,
                               zlib.crc32(directory), 0, bytes.fromhex(source_digest))
    payload = bytearray(cursor)
    payload[:INDEX_HEADER.size] = header
    payload[INDEX_HEADER.size:INDEX_HEADER.size + len(directory)] = directory
    for page, entry in zip(pages, INDEX_ENTRY.iter_unpack(directory)):
        payload[entry[4]:entry[4] + entry[5]] = page.payload
    return payload


def _texture_bank(metadata, source_chunks, budget):
    planes = []
    for bitmap in metadata["bitmaps"]:
        for plane in bitmap["planes"]:
            budget.check()
            trace = plane["provenance"]
            key = (trace["tag_datum"], trace["image"], trace["source_face"], trace["mip"])
            width, height = plane["width"], plane["height"]
            data = source_chunks[plane["chunk"]]
            if (key[0] != bitmap["tag_datum"] or key[1] != bitmap["descriptor"]["index"]
                    or trace["cache_sha256"] != metadata["source_sha256"] or len(data) != width * height * 4
                    or _digest(data) != trace["rgba_sha256"]):
                raise SourceError("INTEGRITY", "Source texture plane identity differs from retained source")
            planes.append((key, width, height, data))
    planes.sort(key=lambda plane: plane[0])
    if len(planes) != metadata["counts"]["decoded_planes"] or len({plane[0] for plane in planes}) != len(planes):
        raise SourceError("INTEGRITY", "Missing or duplicate texture plane identities")
    start = _aligned(TEXTURE_HEADER.size + len(planes) * TEXTURE_ENTRY.size)
    cursor, directory = start, bytearray()
    for key, width, height, data in planes:
        directory.extend(TEXTURE_ENTRY.pack(*key, width, height, cursor, len(data), zlib.crc32(data), 0))
        cursor += _aligned(len(data))
    header = TEXTURE_HEADER.pack(b"HCTEX001", 1, len(planes), start, cursor, zlib.crc32(directory), 0,
                                 bytes.fromhex(metadata["source_sha256"]))
    return header, directory, planes, cursor


def _source_body(reader, definitions, stopped):
    models = multiplayer_models(reader, definitions, cancel=stopped)
    if len(models) != 1:
        raise SourceError("UNSUPPORTED_FORMAT", "Expected one original multiplayer biped")
    biped = reader.tag(models[0]["unit"]["datum"])
    layout = fields(definitions, "Biped")
    names = ("collision radius", "standing collision height", "crouching collision height")
    raw = [reader.read(biped.address + layout[name][0], 4) for name in names]
    dimensions = [fixed(struct.unpack("<f", field)[0]) for field in raw]
    if not 0 < dimensions[0] <= dimensions[1] // 2 or not 0 < dimensions[2] <= dimensions[1]:
        raise SourceError("INTEGRITY", "Original multiplayer biped dimensions are inconsistent")
    return {"biped": biped.datum, "source_fields_le": dict(zip(names, (field.hex() for field in raw), strict=True)),
            "radius_q16": dimensions[0], "standing_height_q16": dimensions[1],
            "crouching_height_q16": dimensions[2]}


def _check_source_mesh(reader, definitions, world, edition, payload, mesh_metadata, limit, stopped):
    limits = PackLimits(bytes=limit)
    if edition == "xbox":
        _validate_world(reader, definitions, world, reader.load_bsps())
        expected, metadata = encode_mesh(world, limits=limits)
    else:
        checked = extract_pc_world(reader, definitions, limits=WorldLimits(output_bytes=limit), cancel=stopped)
        if _serialize(checked) != _serialize(world):
            raise SourceError("INTEGRITY", "Canonical PC geometry differs from its original map")
        expected, metadata = encode_pc_mesh(checked, limits=limits, cancel=stopped)
    if payload != expected or mesh_metadata != metadata:
        raise SourceError("INTEGRITY", "Retained mesh differs from the original source re-encode")


def cook_maps(*, catalogue, source_build, output, layout_reader, definitions_root, layout_manifest,
              limits=MapCookLimits(), cancel=None, progress=None, compact_contact_indices=False):
    """Bind all 19 maps and atomically publish a private Saturn resource transaction.

    Resource readiness covers decoded/streamable records. The game's renderer,
    shader passes, object behavior, physical budgets and scene timing are
    separate qualification boundaries.
    """
    selected = _catalogue(catalogue)
    source = Path(source_build)
    original = _read(source / "SOURCE_BUILD.json", 1 << 20)
    manifest = _json(original)
    if (manifest.get("schema") != "world-source-build-v1"
            or [(row.get("map"), row.get("edition")) for row in manifest.get("maps", [])] != list(MAPS)):
        raise SourceError("MISSING_SOURCE", "A complete, ordered original world-source build is required")
    definitions = load_layouts(reader_path=layout_reader, definition_root=definitions_root,
                               manifest_path=layout_manifest)
    if (manifest["layout_reader_sha256"] != definitions.reader_sha256
            or manifest["layout_manifest_sha256"] != definitions.source_manifest_sha256):
        raise SourceError("INTEGRITY", "Source build uses a different tag layout")
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    budget = Budget(limits.seconds, cancel, progress)
    staging.mkdir(parents=True, exist_ok=False)
    rows, used = [], 0

    def stopped():
        budget.check()
        return False

    def write(path, blocks, size):
        nonlocal used
        if size > limits.output_bytes - used:
            raise SourceError("CAPACITY", "Map transaction exceeds private output budget")
        digest = hashlib.sha256()
        with path.open("xb") as stream:
            for block in blocks:
                budget.check()
                stream.write(block)
                digest.update(block)
            stream.flush()
            os.fsync(stream.fileno())
        reread = hashlib.sha256()
        with path.open("rb") as stream:
            while data := stream.read(1 << 20):
                budget.check()
                reread.update(data)
        if path.stat().st_size != size or reread.digest() != digest.digest():
            raise SourceError("INTEGRITY", "Map output failed size or hash readback")
        used += size
        return digest.hexdigest()

    for map_index, (name, edition) in enumerate(MAPS):
        budget.check(stage="cook-map-runtime", source=edition + ":" + name, maps_done=map_index, maps_total=len(MAPS))
        row = manifest["maps"][map_index]
        entry = selected[edition + ":" + name]
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(entry["path"], limits=ReadLimits(), cancel=stopped)
        if (reader.sha256 != entry["sha256"] or reader.sha256 != row["source_sha256"]
                or reader.header["name"] != name or reader.header["kind"] != 1):
            raise SourceError("INTEGRITY", "Selected map differs from retained source identity")
        canonical = _read(source / "canonical" / (name + ".json"), limits.source_bytes)
        pack = _read(source / "worlds" / (name + ".hcsw"), limits.source_bytes)
        if (_digest(canonical) != row["canonical_sha256"] or len(pack) != row["pack_bytes"]
                or _digest(pack) != row["pack_sha256"]):
            raise SourceError("INTEGRITY", "Retained map data differs from the source build receipt")
        metadata = inspect_pack(pack, limit=limits.source_bytes)
        world = _json(canonical)
        if (world["source_sha256"] != reader.sha256 or metadata["source_sha256"] != reader.sha256
                or world["source_header"] != reader.header):
            raise SourceError("INTEGRITY", "Bound map files disagree on original cache identity")
        if edition == "pc" and metadata["resource_sha256"] != selected["pc:bitmaps"]["sha256"]:
            raise SourceError("INTEGRITY", "PC bitmap bank differs from selected official resource")
        source_start = (16 + struct.unpack_from(">I", pack, 8)[0] + 15) & -16
        view = memoryview(pack)
        source_chunks = {part["name"]: view[source_start + part["payload_offset"]:
                                            source_start + part["payload_offset"] + part["bytes"]]
                         for part in metadata["chunks"]}
        _check_source_mesh(reader, definitions, world, edition, source_chunks["mesh.bin"],
                           metadata["mesh"], limits.source_bytes, stopped)
        bsps = world["bsps"]
        # Large worlds need smaller decode scratch beside their immutable collision and PVS.
        # The wire carries the page limit per map and the source geometry order is preserved.
        page_limit = limits.geometry_page_bytes
        if metadata["mesh"]["triangles"] > 16384:
            page_limit = min(page_limit, 16 << 10)
        page_limits = replace(limits, geometry_page_bytes=page_limit)
        pages, vertices, triangles, unreferenced = _geometry(source_chunks["mesh.bin"], metadata["mesh"], bsps,
                                                               page_limits, budget)
        visibility = extract_visibility(reader, definitions, world, limits=VisibilityLimits(), cancel=stopped)
        proj_pages, proj_stats = _projection_pages(pages, bsps, visibility.tables, page_limit, budget)
        pages.extend(proj_pages)
        spawn, scenario, slayer, placements = _scenario(reader, definitions, len(bsps), limits, budget)
        pages.extend((spawn, scenario))
        placement_tables = cook_placements(reader, definitions, limits.scenario_records, budget)
        for kind, (payload, count, _) in zip((PICKUPS, NETGAME_FLAGS, OBJECTS), placement_tables, strict=True):
            if count:
                pages.append(Page(kind, NONE, 0, count, payload))
        materials, material_trace = _material_pages(reader, definitions, bsps, budget)
        pages.extend(materials)
        collision_info = []
        for bsp, table, vis_record in zip(bsps, visibility.tables, visibility.metadata["bsps"], strict=True):
            if len(bsp["collision"]) != 1:
                raise SourceError("UNSUPPORTED_FORMAT", "Runtime BSP requires one source collision tree")
            collision, info = encode_collision_locator(bsp["collision"][0], compact=True, cancel=stopped)
            contact, contact_info = encode_contact_materials(reader, definitions, bsp, cancel=stopped,
                                                             compact_indices=compact_contact_indices)
            ladders, ladder_count = cook_ladders(bsp["collision"][0], definitions, budget, cancel=stopped)
            if (contact_info["planes"], contact_info["leaves"]) != (info["planes"], info["leaves"]):
                raise SourceError("INTEGRITY", "Contact lookup and collision BSP disagree")
            encoded = encode_visibility(table, limits=VisibilityLimits(), compact=True)
            decoded = decode_visibility(encoded, limits=VisibilityLimits())
            if (decoded.bsp != bsp["index"] or decoded.surface_count != len(bsp["surfaces"])
                    or len(decoded.leaf_clusters) != info["leaves"]):
                raise SourceError("INTEGRITY", "Static visibility does not match the source collision BSP")
            portal_page = _encode_portals(vis_record)
            pages.append(Page(COLLISION, bsp["index"], 0, info["nodes"], collision))
            pages.append(Page(VISIBILITY, bsp["index"], 0, table.surface_count, encoded))
            pages.append(Page(CONTACT, bsp["index"], 0, info["leaves"], contact))
            if ladder_count:
                pages.append(Page(LADDERS, bsp["index"], 0, ladder_count, ladders))
            if portal_page is not None:
                pages.append(portal_page)
            collision_info.append({"bsp": bsp["index"], "bytes": len(collision), "pvs_bytes": len(encoded),
                                   "leaves": info["leaves"], "collision_sha256": _digest(collision),
                                   "visibility_sha256": _digest(encoded),
                                   "contact_sha256": _digest(contact), "contact_bytes": len(contact),
                                   "contact": contact_info, "ladder_faces": ladder_count,
                                   "ladders_sha256": _digest(ladders) if ladder_count else None,
                                   "portal_count": portal_page.count if portal_page is not None else 0,
                                   "portals_bytes": len(portal_page.payload) if portal_page is not None else 0,
                                   "portals_sha256": _digest(portal_page.payload) if portal_page is not None else None})
        bank = _map_bank(reader.sha256, map_index, edition, len(bsps), vertices, triangles, pages, page_limit)
        for index, page in enumerate(pages):
            if page.kind == CONTACT:
                start = INDEX_HEADER.size + index * INDEX_ENTRY.size
                collision_info[page.bsp]["contact_offset"] = INDEX_ENTRY.unpack_from(bank, start)[4]
        map_name, texture_name = "MAP%02u.HCM" % map_index, "MAP%02u.HCT" % map_index
        bank_sha = write(staging / map_name, (bank,), len(bank))
        header, directory, texture_planes, texture_size = _texture_bank(metadata, source_chunks, budget)

        def texture_blocks():
            yield header
            yield directory
            yield bytes(_aligned(len(header) + len(directory)) - len(header) - len(directory))
            for _, _, _, plane in texture_planes:
                yield plane
                yield bytes(_aligned(len(plane)) - len(plane))

        tex_sha = write(staging / texture_name, texture_blocks(), texture_size)
        rows.append({"map": name, "edition": edition, "source_sha256": reader.sha256,
                     "canonical_sha256": row["canonical_sha256"], "source_pack_sha256": row["pack_sha256"],
                     "map_file": map_name, "map_sha256": bank_sha, "map_bytes": len(bank),
                     "textures_file": texture_name, "textures_sha256": tex_sha, "textures_bytes": texture_size,
                     "texture_planes": len(texture_planes), "vertices": vertices, "triangles": triangles,
                     "unused_source_vertices_retained_in_source_pack": unreferenced,
                     "geometry_pages": sum(page.kind == GEOMETRY for page in pages), "geometry_page_bytes": page_limit,
                     "projection_pages": sum(page.kind == PROJECTION for page in pages),
                     "projection_primitives": proj_stats["primitives"],
                     "projection_merged_quads": proj_stats["merged_quads"],
                     "projection_standalone_triangles": proj_stats["standalone_triangles"],
                     "projection_pruned_slivers": proj_stats["pruned_slivers"],
                     "largest_geometry_page": max(len(page.payload) for page in pages if page.kind == GEOMETRY),
                     "bsps": collision_info, "spawn_records": spawn.count, "slayer_spawns": slayer,
                     "scenario_records": placements, "materials": material_trace,
                     "source_body": _source_body(reader, definitions, stopped),
                     "placement_tables": dict(zip(("pickups", "flags", "objects"),
                                                  (table[2] for table in placement_tables), strict=True))})
        del reader, canonical, pack, view, source_chunks, texture_planes, world, bsps, pages, bank
    result = {"schema": "saturn-map-runtime-v1", "status": "MAP_RESOURCE_COOK_COMPLETE",
              "game_ready": False, "map_count": len(rows), "maps": rows, "bytes": used,
              "ladder_face_count": sum(bsp["ladder_faces"] for row in rows for bsp in row["bsps"]),
              "ladder_map_count": sum(any(bsp["ladder_faces"] for bsp in row["bsps"]) for row in rows),
              "source_build_sha256": _digest(original), "cooker_sha256": _digest(Path(__file__).read_bytes()),
              "placement_cooker_sha256": _digest(Path(__file__).with_name("map_runtime_placements.py").read_bytes()),
              "ladder_cooker_sha256": _digest(Path(__file__).with_name("map_runtime_ladders.py").read_bytes()),
              "quad_merge_cooker_sha256": _digest(Path(__file__).with_name("quad_merge.py").read_bytes()),
              "layout_manifest_sha256": definitions.source_manifest_sha256,
              "geometry_page_bytes": limits.geometry_page_bytes,
              "remaining": ["Native CD scheduling and CPU/VRAM residency", "Complete native shader, sky, and object rendering",
                            "Original scenario placement and trigger behavior", "Swept body and map-specific runtime qualification"]}
    payload = _serialize(result)
    write(staging / "MAP_BUILD.json", (payload,), len(payload))
    budget.check()
    if target.exists():
        raise SourceError("INTEGRITY", "Map output appeared before transaction promotion")
    staging.rename(target)
    return result

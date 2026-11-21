"""Bake original first-person weapon and hand poses for the Saturn viewport."""
from array import array
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import sys
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .gameplay_runtime import WEAPON_NAMES
from .pc_cache_reader import PcCacheReader
from .source_actor_materials import prepare_actor_materials
from .source_animations import extract_animations
from .source_bitmaps import load_palette
from .source_models import extract_models
from .source_pack import PackLimits, SourcePack, encode_pack, inspect_pack
from .source_pose import frame_transforms, skin_position
from .source_world import fields
from .xiso import _private_output


FILE_NAME = "MATCHFP.HCF"
BANDED_FILE_NAME = "PLASMAFP.HCB"
METER_FILE_NAME = "PLASMAMETER.hsp"
METER_PACK_LIMIT = 512 << 10
METER_SHADERS = {
    "plasma rifle": "weapons\\plasma rifle\\fp\\shaders\\gauge",
    "plasma pistol": "weapons\\plasma pistol\\shaders\\pp gauge",
}
SECTOR = 2048
ROW = 32
MAX_PACK = 256 << 20
WIDTH = 320
HEIGHTS = (224, 112)
NEAR_CLIP = 0.01171875
# Retail camera uses tan(70 degrees / 2) * 0.85 overscan * 3/4.
VERTICAL_TANGENT = math.tan(math.radians(35)) * .85 * .75
SOURCES = (("beavercreek", "xbox", 8), ("dangercanyon", "pc", 10))
BASE_POSES = (0, 2, 7, 8)
PLASMA_POSES = {9: "first-person overheated", 12: "first-person overcharged",
                14: "first-person fire-2", 21: "first-person overheating",
                26: "first-person o-h-exit", 27: "first-person o-h-s-enter"}
SHOTGUN_POSES = {23: "first-person enter", 24: "first-person exit-empty", 25: "first-person exit-full"}


def _banded_pixels(bounds, pixels):
    _, _, width, height = bounds
    bands, payload = [], bytearray()
    for y in range(0, height, 24):
        occupied = []
        for row in range(y, min(y + 24, height)):
            opaque = [x for x in range(width) if pixels[(row * width + x) * 2] & 0x80]
            if opaque:
                occupied.append((row, opaque[0], opaque[-1]))
        if not occupied:
            continue
        left = min(first for _, first, _ in occupied)
        right = max(last for _, _, last in occupied) + 1
        stride = (right - left + 7) & ~7
        left = min(left, width - stride)
        top, bottom = occupied[0][0], occupied[-1][0] + 1
        bands.append((left, top, stride, bottom - top))
        for row in range(top, bottom):
            start = (row * width + left) * 2
            payload.extend(pixels[start:start + stride * 2])
    if not 0 < len(bands) <= 10:
        raise SourceError("INTEGRITY", "Plasma sprite has no valid opaque bands")
    # Verify the authored pixels with transparent padding restored.
    restored = bytearray(len(pixels))
    start = 0
    for left, top, stride, rows in bands:
        for row in range(top, top + rows):
            dest = (row * width + left) * 2
            restored[dest:dest + stride * 2] = payload[start:start + stride * 2]
            start += stride * 2
    if restored != pixels:
        raise SourceError("INTEGRITY", "Banded plasma sprite does not reproduce its original pixels")
    return bands, bytes(payload)


def _banded_bank(entries):
    selected = [row for row in entries if row[0][3] in PLASMA_POSES]
    if len(selected) != 4 * len(PLASMA_POSES):
        raise SourceError("MISSING_SOURCE", "Incomplete plasma sprite band inventory")
    bank = bytearray(SECTOR)
    receipts = []
    for i, (key, bounds, pixels, clip, frame, _) in enumerate(selected):
        bands, texture = _banded_pixels(bounds, pixels)
        payload = struct.pack(">2I", len(bands), 0) + b"".join(struct.pack(">4H", *b) for b in bands) + texture
        struct.pack_into(">4B3I6HI", bank, 16 + i * ROW, *key, len(bank), len(payload),
                         zlib.crc32(payload), *bounds, clip, frame, 0)
        bank.extend(payload)
        bank.extend(bytes(-len(bank) % SECTOR))
        receipts.append({"key": key, "bands": len(bands), "texture_bytes": len(texture),
                         "source_pixels_sha256": _sha(pixels), "texture_sha256": _sha(texture)})
    struct.pack_into(">4s2H2I", bank, 0, b"HCFB", 1, ROW, len(selected), len(bank))
    return bank, {"file": BANDED_FILE_NAME, "bytes": len(bank), "sha256": _sha(bank), "entries": receipts}


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _json(row):
    return json.dumps(row, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()


def _read(path, limit):
    path = checked_path(path)
    if path.stat().st_size > limit:
        raise SourceError("CAPACITY", "Original sprite source exceeds its byte bound")
    data = path.read_bytes()
    if len(data) > limit:
        raise SourceError("CAPACITY", "Original sprite source grew beyond its byte bound")
    return data


def _retained(root, map_name, member, digest_key):
    root = Path(root)
    receipt = json.loads(_read(root / "MANIFEST.json", 8 << 20))
    rows = [row for row in receipt["rows"] if row["map"] == map_name]
    if len(rows) != 1:
        raise SourceError("MISSING_SOURCE", "First-person source receipt is missing or ambiguous")
    data = _read(root / (map_name + member), MAX_PACK)
    if _sha(data) != rows[0][digest_key]:
        raise SourceError("INTEGRITY", "Retained first-person source hash differs")
    return data


@dataclass(frozen=True)
class _Texture:
    width: int
    height: int
    rgba: bytes
    alpha_test: bool
    uv_scale: tuple
    evidence: dict

    def sample(self, u, v):
        # D3D wrap and linear sampling about the source texel center.
        u = (u % 1) * self.width - .5
        v = (v % 1) * self.height - .5
        x, y = math.floor(u), math.floor(v)
        a, b = u - x, v - y
        i, j = x % self.width, (x + 1) % self.width
        k, l = y % self.height, (y + 1) % self.height
        tl, tr = (k * self.width + i) * 4, (k * self.width + j) * 4
        bl, br = (l * self.width + i) * 4, (l * self.width + j) * 4
        w, x, y, z = (1 - a) * (1 - b), a * (1 - b), (1 - a) * b, a * b

        def channel(c):
            return round(self.rgba[tl + c] * w + self.rgba[tr + c] * x +
                         self.rgba[bl + c] * y + self.rgba[br + c] * z)

        return tuple(channel(c) for c in range(4))

    def color(self, u, v):
        red, green, blue, alpha = self.sample(u,v)
        if self.alpha_test and alpha <= 127:
            return 0
        return 0x8000 | (red >> 3) | (green >> 3) << 5 | (blue >> 3) << 10


class _MeterSamples(_Texture):
    def color(self, u, v):
        # Keep coverage even when the source sample is transparent black.
        return 1 + int.from_bytes(bytes(self.sample(u, v)), "big")


class _Materials:
    def __init__(self, reader, definitions, raw, metadata):
        start = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) // 16 * 16
        self.raw = memoryview(raw)[start:]
        self.chunks = {row["name"]: row for row in metadata["chunks"]}
        graph = json.loads(self.chunk("source-shader-graph.json"))
        self.nodes = {row["datum"]: row for row in graph["nodes"]}
        self.edges = {(row["from"], row["field"]): row["to"] for row in graph["edges"]}
        self.images = {row["tag_datum"]: row for row in metadata["bitmaps"]
                       if row["descriptor"]["index"] == 0}
        self.reader = reader
        self.definitions = definitions
        self.shaders = {}

    def chunk(self, key):
        row = self.chunks[key]
        return bytes(self.raw[row["payload_offset"]:row["payload_offset"] + row["bytes"]])

    def shader(self, datum):
        if datum in self.shaders:
            return self.shaders[datum]
        node = self.nodes[datum]
        if node["class"] != "soso":
            result = (None, node["class"])
        else:
            result = self._model_shader(datum, node)
        self.shaders[datum] = result
        return result

    def _model_shader(self, datum, node):
        layout = fields(self.definitions, node["structure"])
        source = self.reader.read(node["address"], self.definitions.size(node["structure"]))
        if _sha(source) != node["root_structure_sha256"]:
            raise SourceError("INTEGRITY", "First-person source shader differs from retained bytes")
        flags = struct.unpack_from("<H", source, layout["shader model flags"][0])[0]
        if flags & 8:
            return None, "alpha-blended-decal"
        if (datum, "/base map") not in self.edges:
            return None, "soso-no-base-map"
        bitmap_datum = self.edges[datum, "/base map"]
        scales = tuple(struct.unpack_from("<f", source, layout[f"map {axis} scale"][0])[0] for axis in "uv")
        if not all(math.isfinite(x) and x > 0 for x in scales):
            raise SourceError("INTEGRITY", "First-person source shader UV scale is invalid")
        bitmap = self.bitmap(bitmap_datum)
        if bitmap is None:
            return None, "unsupported-base-image"
        width, height, rgba, rgba_sha = bitmap
        evidence = {"shader_datum": datum, "shader_sha256": node["root_structure_sha256"],
                    "bitmap_datum": bitmap_datum, "rgba_sha256": rgba_sha,
                    "two_sided": bool(flags & 2), "uv_scale": scales}
        return _Texture(width, height, rgba, not bool(flags & 4), scales, evidence), None

    def bitmap(self, datum):
        image = self.images.get(datum)
        if not image or image["descriptor"]["type"] != 0:
            return None
        plane = next((row for row in image["planes"] if row["provenance"]["mip"] == 0 and
                      row["provenance"]["source_face"] == 0), None)
        if plane is None:
            raise SourceError("INTEGRITY", "First-person source bitmap has no 2D base plane")
        rgba = self.chunk(plane["chunk"])
        digest = _sha(rgba)
        if len(rgba) != plane["width"] * plane["height"] * 4 or digest != plane["provenance"]["rgba_sha256"]:
            raise SourceError("INTEGRITY", "First-person source texture bytes differ")
        return plane["width"], plane["height"], rgba, digest


def _clip(triangle):
    """Clip camera-space depth before dividing; keep source UVs attached."""
    result = []
    p = triangle[-1]
    for q in triangle:
        if (p[0] >= NEAR_CLIP) != (q[0] >= NEAR_CLIP):
            t = (NEAR_CLIP - p[0]) / (q[0] - p[0])
            result.append((NEAR_CLIP, *(a + (b - a) * t for a, b in zip(p[1:], q[1:]))))
        if q[0] >= NEAR_CLIP:
            result.append(q)
        p = q
    return result


class _Raster:
    def __init__(self, height):
        self.height = height
        self.focal = (height / 2) / VERTICAL_TANGENT
        self.depth = [0.0] * (WIDTH * height)
        self.pixels = array("H", [0]) * (WIDTH * height)

    def triangle(self, triangle, texture):
        polygon = _clip(triangle)
        if len(polygon) < 3:
            return
        projected = []
        for d, y, z, u, v in polygon:
            inv = 1 / d
            projected.append((WIDTH / 2 - y * self.focal * inv, self.height / 2 - z * self.focal * inv,
                              inv, u * inv, v * inv))
        for i in range(1, len(projected) - 1):
            self._projected(projected[0], projected[i], projected[i + 1], texture)

    def _projected(self, a, b, c, texture):
        ax, ay, ad, au, av = a
        bx, by, bd, bu, bv = b
        cx, cy, cd, cu, cv = c
        area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
        # The original model pass culls counterclockwise source strips.
        if not area or (area < 0 and not texture.evidence["two_sided"]):
            return
        x0 = max(0, math.ceil(min(ax, bx, cx) - .5))
        x1 = min(WIDTH - 1, math.floor(max(ax, bx, cx) - .5))
        y0 = max(0, math.ceil(min(ay, by, cy) - .5))
        y1 = min(self.height - 1, math.floor(max(ay, by, cy) - .5))
        dbx, dby = (cy - ay) / area, (ax - cx) / area
        dcx, dcy = (ay - by) / area, (bx - ax) / area
        for y in range(y0, y1 + 1):
            ry = y + .5 - ay
            for x in range(x0, x1 + 1):
                rx = x + .5 - ax
                wb, wc = rx * dbx + ry * dby, rx * dcx + ry * dcy
                wa = 1 - wb - wc
                if min(wa, wb, wc) < -1e-10:
                    continue
                depth = wa * ad + wb * bd + wc * cd
                at = y * WIDTH + x
                if depth <= self.depth[at]:
                    continue
                color = texture.color((wa * au + wb * bu + wc * cu) / depth,
                                      (wa * av + wb * bv + wc * cv) / depth)
                if color:
                    self.depth[at] = depth
                    self.pixels[at] = color

    def crop(self):
        ys, xs = [], []
        for i, color in enumerate(self.pixels):
            if color:
                y, x = divmod(i, WIDTH)
                xs.append(x)
                ys.append(y)
        if not xs:
            raise SourceError("UNSUPPORTED_FORMAT", "First-person source base pass has no visible texels")
        left, right = min(xs) & ~7, (max(xs) + 8) & ~7
        top, bottom = min(ys), max(ys) + 1
        cropped = array("H")
        for y in range(top, bottom):
            cropped.extend(self.pixels[y * WIDTH + left:y * WIDTH + right])
        if sys.byteorder == "little":
            cropped.byteswap()
        return (left, top, right - left, bottom - top), cropped.tobytes(), len(xs)


def _source_pose(graph, binding, models, materials, clip_index, frame, cancel, select_shader=None):
    transforms = frame_transforms(graph["data"], binding, models, clip_index, frame)
    triangles, omitted, permutations, shaders = [], Counter(), [], {}
    for datum, transform in transforms.items():
        value = models[datum]["data"]["values"]
        source_uv = value["base map u scale"], value["base map v scale"]
        selected = set()
        for index, region in enumerate(value["regions"]):
            permutation = region["values"]["permutations"][0]["values"]
            geometry = permutation["super high"]
            if geometry >= len(value["geometries"]):
                raise SourceError("MISSING_SOURCE", "First-person source super-high geometry is absent")
            selected.add(geometry)
            permutations.append([datum, index, 0, permutation["name"], geometry])
        for geometry in sorted(selected):
            for part in value["geometries"][geometry]["values"]["parts"]:
                cancel()
                payload = part["payload"]
                reference = value["shaders"][part["values"]["shader index"]]["values"]
                shader = reference["shader"]["datum"]
                texture, unsupported = (select_shader(shader,reference["permutation"]) if select_shader
                                        else materials.shader(shader))
                if unsupported:
                    omitted[unsupported] += payload["strip"]["nondegenerate_windows"]
                    continue
                shaders[shader] = texture.evidence
                uv = tuple(a * b for a, b in zip(texture.uv_scale, source_uv))
                vertices = [(*skin_position(row, transform), *(a * b for a, b in zip(row["uv"], uv)))
                            for row in payload["vertices"]]
                strip = payload["indices"]
                admitted = 0
                for i, (a, b, c) in enumerate(zip(strip, strip[1:], strip[2:])):
                    if a == b or b == c or c == a:
                        continue
                    if i & 1:
                        a, b = b, a
                    triangles.append(((vertices[a], vertices[b], vertices[c]), texture))
                    admitted += 1
                if admitted != payload["strip"]["nondegenerate_windows"]:
                    raise SourceError("INTEGRITY", "First-person original strip coverage differs")
    return triangles, {"model_permutations": permutations, "textured_triangles": len(triangles),
                       "omitted_triangles": dict(sorted(omitted.items())),
                       "source_shaders": [shaders[key] for key in sorted(shaders)]}


def _meter_source(materials, binding, shader_path, add_chunk):
    reader, definitions = materials.reader, materials.definitions
    nodes = [row for row in materials.nodes.values()
             if row["class"] == "smet" and reader.tag(row["datum"]).name == shader_path]
    if len(nodes) != 1:
        raise SourceError("MISSING_SOURCE", "Original first-person gauge shader is missing or ambiguous")
    node = nodes[0]
    datum, kind = node["datum"], "ShaderTransparentMeter"
    raw = reader.read(node["address"], definitions.size(kind))
    if node["structure"] != kind or _sha(raw) != node["root_structure_sha256"]:
        raise SourceError("INTEGRITY", "Original first-person gauge shader changed")
    layout = fields(definitions, kind)
    flags, = struct.unpack_from("<H", raw, layout["meter flags"][0])
    if flags:
        raise SourceError("UNSUPPORTED_FORMAT", "Original first-person gauge flags require another sampling path")
    bitmap_datum = materials.edges.get((datum, "/map"))
    bitmap = materials.bitmap(bitmap_datum)
    if bitmap is None:
        raise SourceError("MISSING_SOURCE", "Original first-person gauge bitmap is missing")
    width, height, rgba, digest = bitmap
    texture = _MeterSamples(width, height, rgba, False, (1, 1), {"two_sided": False})

    weapon = reader.tag(binding["object_datum"])
    if weapon is None or weapon.group_name != "weap" or weapon.name != binding["object_path"]:
        raise SourceError("INTEGRITY", "Original first-person gauge weapon differs from the animation binding")
    layout_weapon = fields(definitions, "Weapon")
    at, field = layout_weapon["functions"]
    stride = definitions.size(field.struct)
    count, address = reader.block(weapon.address + at, stride, maximum=4)
    value_source, = struct.unpack_from("<H", raw, layout["value source"][0])
    if not 1 <= value_source <= count:
        raise SourceError("UNSUPPORTED_FORMAT", "Original first-person gauge value source is unbound")
    inputs = {}
    for name in "abcd":
        offset, _ = layout_weapon[f"weapon {name} in"]
        inputs[name], = struct.unpack("<H", reader.read(weapon.address + offset, 2))
    functions = reader.read(address, count * stride)
    fn_layout = fields(definitions, field.struct)
    offset = (value_source - 1) * stride
    scale, = struct.unpack_from("<H", functions, offset + fn_layout["scale function by"][0])
    if not 1 <= scale <= 4:
        raise SourceError("UNSUPPORTED_FORMAT", "Original first-person gauge does not directly scale from a weapon input")
    controls = {name: struct.unpack_from("<H", raw, field_offset)[0]
                for name, (field_offset, _) in layout.items() if name.endswith(" source")}
    trace = {"shader": shader_path, "shader_datum": datum, "shader_chunk": add_chunk(raw, "tag"),
             "bitmap": reader.tag(bitmap_datum).name, "bitmap_datum": bitmap_datum,
             "bitmap_size": [width, height], "bitmap_chunk": add_chunk(rgba, "rgba"), "bitmap_sha256": digest,
             "weapon": weapon.name, "weapon_datum": weapon.datum, "weapon_inputs": inputs,
             "shader_sources": controls, "value_weapon_input": inputs["abcd"[scale - 1]],
             "functions_chunk": add_chunk(functions, "functions"), "function_stride": stride}
    return datum, texture, trace


def _meter_pose(graph, binding, models, materials, clip, frame, check, datum, texture, viewports):
    def select_shader(shader, _permutation):
        return (texture, None) if shader == datum else (None, "other pass")

    triangles, _ = _source_pose(graph, binding, models, materials, clip, frame, check, select_shader=select_shader)
    if not triangles:
        raise SourceError("MISSING_SOURCE", "Original first-person pose has no gauge geometry")
    for base in viewports:
        raster = _Raster(base.height)
        raster.depth = base.depth.copy()
        raster.pixels = array("Q", [0]) * (WIDTH * base.height)
        for polygon, material in triangles:
            raster.triangle(polygon, material)
        samples = bytearray()
        for index, sample in enumerate(raster.pixels):
            if sample:
                y, x = divmod(index, WIDTH)
                samples.extend(struct.pack(">BHI", y, x, sample - 1))
        yield bytes(samples)


def _source_rows(reader, definitions, *, map_name, resource, palette, actors_root, animations_root, check,
                 actor_only=False):
    if actors_root is not None:
        raw = _retained(actors_root, map_name, ".hcsa", "pack_sha256")
        animation_bytes = _retained(animations_root, map_name, ".json", "output_sha256")
        animation = json.loads(animation_bytes)
    else:
        snapshot = extract_models(reader, definitions, cancel=check)
        animation = extract_animations(reader, definitions, snapshot, cancel=check)
        selected = {component["model_datum"]
                    for graph in animation["graphs"] for binding in graph["bindings"]
                    if ((binding["role"] == "animation graph" and binding["object_path"] == "characters\\cyborg_mp\\cyborg_mp")
                        if actor_only else binding["role"] == "first person animations")
                    for component in binding["qualification"].get("components", ())}
        limits = PackLimits(bytes=MAX_PACK)
        pack = prepare_actor_materials(reader, definitions, snapshot, selected,
                                       resource_path=resource["path"] if resource else None,
                                       expected_resource_sha256=resource["sha256"] if resource else None,
                                       palette=palette, limits=limits, cancel=check)
        raw = encode_pack(pack, limit=MAX_PACK)
        animation_bytes = _json(animation)
    metadata = inspect_pack(raw, limit=MAX_PACK)
    for row in (metadata, animation):
        if (row["source_sha256"] != reader.sha256 or
            row["layout_manifest_sha256"] != definitions.source_manifest_sha256 or
            row["layout_reader_sha256"] != definitions.reader_sha256):
            raise SourceError("INTEGRITY", "First-person source cache or verified definitions differ")
    if (metadata["model_content_sha256"] != animation["model_content_sha256"] or
        metadata["resource_sha256"] != (resource["sha256"] if resource else None)):
        raise SourceError("INTEGRITY", "First-person model, animation or original resource identity differs")
    materials = _Materials(reader, definitions, raw, metadata)
    models = {row["datum"]: row for row in json.loads(materials.chunk("source-models.json"))["models"]}
    return animation, models, materials, {"cache_sha256": reader.sha256, "actor_pack_sha256": _sha(raw),
                                         "animation_sha256": _sha(animation_bytes),
                                         "model_content_sha256": metadata["model_content_sha256"],
                                         "resource_sha256": metadata["resource_sha256"]}


def build_gameplay_sprite_bundle(*, catalogue, definitions, output, palette=None,
                                 actors_root=None, animations_root=None, cancel=None, progress=None):
    """Build original idle, fire and reload keyframes for the source viewmodels."""
    if (actors_root is None) != (animations_root is None):
        raise SourceError("INVALID_ARGUMENT", "Supply both first-person retention roots or neither")
    if palette is not None and not isinstance(palette, bytes):
        palette = load_palette(palette)
    sources = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Gameplay sprite output or staging already exists")
    budget = Budget(900.0, cancel, progress)

    def check():
        budget.check()
        return False

    entries, evidence = [], []
    meter_sources, meter_rows, meter_chunks = [], [], {}

    def add_meter_chunk(data, extension):
        key = f"{_sha(data)}.{extension}"
        meter_chunks[key] = data
        return key

    for edition_id, (map_name, edition, count) in enumerate(SOURCES):
        record = sources[edition + ":" + map_name]
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(record["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != record["sha256"] or reader.header["name"] != map_name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Selected first-person source map changed")
        animation, models, materials, trace = _source_rows(
            reader, definitions, map_name=map_name, resource=sources["pc:bitmaps"] if edition == "pc" else None,
            palette=palette, actors_root=actors_root, animations_root=animations_root, check=check)
        evidence.append({"map": map_name, "edition": edition, **trace})
        for weapon_id, weapon in enumerate(WEAPON_NAMES[:count]):
            budget.check(stage="gameplay-sprites", map=map_name, weapon=weapon)
            path = f"weapons\\{weapon}\\{weapon}"
            matches = [(graph, binding) for graph in animation["graphs"] for binding in graph["bindings"]
                       if binding["role"] == "first person animations" and binding["object_path"] == path]
            if len(matches) != 1:
                raise SourceError("MISSING_SOURCE", "Original first-person weapon graph is missing or ambiguous")
            graph, binding = matches[0]
            values = graph["data"]["values"]
            slots = values["first person weapons"][0]["values"]["animations"]
            rendered = {}
            meter = None
            if weapon in METER_SHADERS:
                datum, texture, meter_trace = _meter_source(materials, binding, METER_SHADERS[weapon], add_meter_chunk)
                meter = datum, texture
                meter_sources.append({"edition": edition_id, "weapon_id": weapon_id, **meter_trace})
            extra = PLASMA_POSES if weapon == "plasma pistol" else SHOTGUN_POSES if weapon == "shotgun" else {}
            for pose in (*BASE_POSES, *extra):
                if pose >= len(slots):
                    raise SourceError("MISSING_SOURCE", "Original first-person animation slot is missing")
                clip = slots[pose]["values"]["animation"]
                if clip == 65535 and pose:
                    if pose in extra:
                        raise SourceError("MISSING_SOURCE", "Original weapon presentation clip is missing")
                    continue
                if not 0 <= clip < len(values["animations"]):
                    raise SourceError("MISSING_SOURCE", "Original first-person clip index is missing")
                source = values["animations"][clip]["values"]
                if pose in extra and (source["type"] != 0 or source["name"] != extra[pose]):
                    raise SourceError("INTEGRITY", "Original weapon presentation binding differs")
                if source["type"] != 0 and pose:
                    continue
                frame = 0 if pose == 0 else source["key frame index"]
                if pose in extra:
                    frame = source["frame count"] // 2
                if not 0 <= frame < source["frame count"]:
                    raise SourceError("INTEGRITY", "Original first-person key frame is out of range")
                if (clip, frame) not in rendered:
                    triangles, receipt = _source_pose(graph, binding, models, materials, clip, frame, check)
                    viewports, base = [], []
                    for height in HEIGHTS:
                        raster = _Raster(height)
                        for polygon, texture in triangles:
                            raster.triangle(polygon, texture)
                        viewports.append(raster.crop())
                        if meter:
                            base.append(raster)
                    samples = ()
                    if meter:
                        samples = tuple(_meter_pose(graph, binding, models, materials, clip, frame, check, *meter, base))
                    rendered[clip, frame] = viewports, receipt, samples
                viewports, receipt, samples = rendered[clip, frame]
                for layout, (bounds, pixels, visible) in enumerate(viewports):
                    key = edition_id, layout, weapon_id, pose
                    entries.append((key, bounds, pixels, clip, frame,
                                    {"edition": edition, "weapon": weapon, "pose_slot": pose,
                                     "graph_datum": graph["datum"], "clip": clip, "clip_name": source["name"],
                                     "frame": frame, "source_frames": source["frame count"], "layout": layout,
                                     "visible_pixels": visible, **receipt}))
                    if meter:
                        data = samples[layout]
                        meter_rows.append({"key": key, "clip": clip, "frame": frame, "pixels": len(data) // 7,
                                           "samples": add_meter_chunk(data, "pixels") if data else None})
    entries.sort(key=lambda row: row[0])
    if not 0 < len(entries) <= 2 * len(HEIGHTS) * (len(WEAPON_NAMES) * len(BASE_POSES) +
                                                 len(PLASMA_POSES) + len(SHOTGUN_POSES)):
        raise SourceError("CAPACITY", "First-person source sprite index exceeds the native key domain")
    index_bytes = (16 + ROW * len(entries) + SECTOR - 1) // SECTOR * SECTOR
    bank = bytearray(index_bytes)
    receipts = []
    for i, (key, bounds, pixels, clip, frame, trace) in enumerate(entries):
        budget.check()
        offset = len(bank)
        crc = zlib.crc32(pixels)
        struct.pack_into(">4B3I6HI", bank, 16 + i * ROW, *key, offset, len(pixels), crc, *bounds, clip, frame, 0)
        bank.extend(pixels)
        bank.extend(bytes(-len(bank) % SECTOR))
        receipts.append({**trace, "bounds": bounds, "offset": offset, "bytes": len(pixels),
                         "crc32": crc, "pixels_sha256": _sha(pixels)})
    struct.pack_into(">4s2H2I", bank, 0, b"HCFP", 3, ROW, len(entries), len(bank))
    compact, compact_manifest = _banded_bank(entries)
    if not meter_rows or not all(any(row["pixels"] for row in meter_rows
                                    if row["key"][0] == source["edition"] and row["key"][2] == source["weapon_id"])
                                 for source in meter_sources):
        raise SourceError("MISSING_SOURCE", "Original first-person gauge has no visible samples for a source weapon")
    meter_data = encode_pack(SourcePack({"schema": "source-pack-v1", "content": "first-person-plasma-meter-inputs-v1",
                                         "sources": evidence, "materials": meter_sources, "rows": meter_rows,
                                         "samples_format": "big-endian y:u8 x:u16 rgba:u8[4]"},
                                        tuple(sorted(meter_chunks.items()))), limit=METER_PACK_LIMIT)
    inspect_pack(meter_data, limit=METER_PACK_LIMIT)
    meter_manifest = {"file": METER_FILE_NAME, "sha256": _sha(meter_data), "bytes": len(meter_data),
                      "poses": len(meter_rows), "visible_poses": sum(bool(row["pixels"]) for row in meter_rows)}
    manifest = {"schema": "saturn-gameplay-sprites-v3", "file": FILE_NAME, "bytes": len(bank), "index_bytes": index_bytes,
                "sha256": _sha(bank), "sources": evidence, "frames": receipts, "banded": compact_manifest,
                "plasma_meter_source": meter_manifest,
                "projection": {"observer_degrees": 70, "overscan": .85, "vertical_reference_aspect": .75,
                               "first_person_near": NEAR_CLIP, "native_viewports": [[WIDTH, h] for h in HEIGHTS]},
                "limitations": ["Idle, primary-fire and reload keyframes where an absolute pose is bound. Additional plasma pistol and shotgun phases use original midpoint samples. Continuous animation and blending are open.",
                                "Unlit source base textures with linear wrap sampling and direct color quantization. Mip selection, shader effects, moving detail/reflection and separate transparent passes are open.",
                                "Xbox stock weapon edition and native PC edition use separate representative owned caches. PC-exclusive weapons use native PC assets."]}
    staging.mkdir(parents=True, exist_ok=False)
    for path, content in ((staging / FILE_NAME, bank), (staging / BANDED_FILE_NAME, compact),
                          (staging / METER_FILE_NAME, meter_data),
                          (staging / "MANIFEST.json", _json(manifest) + b"\n")):
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY", "First-person sprite output failed readback")
    staging.rename(target)
    return manifest

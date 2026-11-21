"""Cook bounded Saturn texture pages from the identified source environment channels."""
from dataclasses import dataclass
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .environment_materials import material_inventory, xbox_environment_authority
from .pc_cache_reader import PcCacheReader
from .source_catalog import MAPS
from .source_pack import inspect_pack
from .source_surface_cache import decode_clut4, encode_clut4
from .source_world import fields
from .xiso import _private_output

SECTOR = 2048
WIDTH, HEIGHT = 16, 8
PATCH_BYTES = 32 + WIDTH * HEIGHT // 2
PATCHES_PER_SECTOR = SECTOR // PATCH_BYTES
HEADER = struct.Struct(">8s8I32s32s8x")
NO_PATCH = 65535


@dataclass(frozen=True)
class RenderCookLimits:
    source_bytes: int = 256 << 20
    output_bytes: int = 64 << 20
    seconds: float = 1800

    def __post_init__(self):
        if any(type(v) is not int or v <= 0 for v in (self.source_bytes, self.output_bytes)):
            raise SourceError("INVALID_ARGUMENT", "Render cook byte limits must be positive integers")
        if not isinstance(self.seconds, (int, float)) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Render cook time bound is invalid")


def _aligned(value, alignment=SECTOR):
    return (value + alignment - 1) & -alignment


def _read(path, limit):
    path = checked_path(path)
    if path.stat().st_size > limit:
        raise SourceError("CAPACITY", "Render source exceeds its byte bound")
    data = path.read_bytes()
    if len(data) > limit:
        raise SourceError("CAPACITY", "Render source grew during read")
    return data


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _expand5(value):
    return (value << 3) | (value >> 2)


# RGB555 conversion minimizes error against the represented eight-bit channel.
NEAREST5 = tuple(min(range(32), key=lambda code: (abs(_expand5(code) - value), code))
                 for value in range(256))


def _nearest555(rgb):
    return 0x8000 | NEAREST5[rgb[0]] | (NEAREST5[rgb[1]] << 5) | (NEAREST5[rgb[2]] << 10)


def _scale(values, extent):
    denominator = math.lcm(*(v.denominator for v in values))
    return tuple(v.numerator * (denominator // v.denominator) * extent for v in values), denominator


def _linear_sample(data, width, height, x, xden, y, yden, wrap):
    # Normalized texture coordinates address texel centers at half-integers.
    ix, fx = divmod(2 * x - xden, 2 * xden)
    iy, fy = divmod(2 * y - yden, 2 * yden)
    if wrap:
        left, right = ix % width, (ix + 1) % width
        top, bottom = iy % height, (iy + 1) % height
    else:
        left, right = min(width - 1, max(0, ix)), min(width - 1, max(0, ix + 1))
        top, bottom = min(height - 1, max(0, iy)), min(height - 1, max(0, iy + 1))
    top, bottom = top * width, bottom * width
    sites = (4 * (top + left), 4 * (top + right), 4 * (bottom + left), 4 * (bottom + right))
    rx, ry = 2 * xden - fx, 2 * yden - fy
    weights = (rx * ry, fx * ry, rx * fy, fx * fy)
    denominator = 4 * xden * yden
    return tuple((sum(data[site + channel] * weight for site, weight in zip(sites, weights)) + denominator // 2)
                 // denominator for channel in range(4))


def _pixels(plane, uv, *, wrap, linear=False):
    width, height, data = plane
    if width <= 0 or height <= 0 or len(data) != width * height * 4:
        raise SourceError("INTEGRITY", "Render plane dimensions disagree with source bytes")
    (x0, x1, x2), xden = _scale(tuple(v[0] for v in uv), width)
    (y0, y1, y2), yden = _scale(tuple(v[1] for v in uv), height)
    factor = 4 * WIDTH * HEIGHT
    xden *= factor
    yden *= factor
    for row in range(HEIGHT):
        b = 2 * row + 1
        front, end = 2 * HEIGHT - b, 2 * WIDTH * b
        x = ((2 * WIDTH - 1) * x0 + x1) * front + end * x2
        y = ((2 * WIDTH - 1) * y0 + y1) * front + end * y2
        dx, dy = 2 * (x1 - x0) * front, 2 * (y1 - y0) * front
        for _ in range(WIDTH):
            if linear:
                yield _linear_sample(data, width, height, x, xden, y, yden, wrap)
                x, y = x + dx, y + dy
                continue
            ix, iy = x // xden, y // yden
            if wrap:
                ix, iy = ix % width, iy % height
            else:
                ix, iy = min(width - 1, max(0, ix)), min(height - 1, max(0, iy))
            at = (iy * width + ix) * 4
            yield data[at], data[at + 1], data[at + 2], data[at + 3]
            x, y = x + dx, y + dy


def _planes(pack, metadata):
    start = _aligned(16 + struct.unpack_from(">I", pack, 8)[0], 16)
    chunks = {chunk["name"]: chunk for chunk in metadata["chunks"]}
    result = {}
    data = memoryview(pack)
    for row in metadata["bitmaps"]:
        key = row["tag_datum"], row["descriptor"]["index"]
        for plane in row["planes"]:
            provenance = plane["provenance"]
            if provenance["source_face"] or provenance["mip"]:
                continue
            if key in result:
                raise SourceError("INTEGRITY", "Duplicate source render plane")
            chunk = chunks[plane["chunk"]]
            at = start + chunk["payload_offset"]
            result[key] = (plane["width"], plane["height"], data[at:at + chunk["bytes"]])
    return result


def _opaque_chicago_base(reader, definitions, shader, planes):
    shader_fields = fields(definitions, "ShaderTransparentChicago")
    for key, width in (("shader transparent chicago flags", 1), ("first map type", 2),
                       ("framebuffer blend function", 2), ("framebuffer fade mode", 2),
                       ("framebuffer fade source", 2), ("extra flags", 4), ("extra layers", 4)):
        if any(reader.read(shader.address + shader_fields[key][0], width)):
            return None
    offset, maps = shader_fields["maps"]
    count, address = reader.block(shader.address + offset, definitions.size(maps.struct))
    if count != 1:
        return None
    stage = fields(definitions, maps.struct)
    if any(any(reader.read(address + stage[key][0], 2)) for key in ("flags", "color function", "alpha function")):
        return None

    # Constant one with no input source adds whole wrap cycles on both axes.
    # The rotation scale is a full turn, preserving the original texture UVs.
    transforms = {"map u scale": 1.0, "map v scale": 1.0, "map u offset": 0.0,
                  "map v offset": 0.0, "map rotation": 0.0, "mipmap bias": 0.0}
    for axis, cycle in (("u", 1.0), ("v", 1.0), ("rotation", 360.0)):
        for key in ("source", "function"):
            if any(reader.read(address + stage[f"{axis} animation {key}"][0], 2)):
                return None
        transforms.update({f"{axis} animation period": 1.0, f"{axis} animation phase": 0.0,
                           f"{axis} animation scale": cycle})
    for key, expected in transforms.items():
        value, = struct.unpack("<f", reader.read(address + stage[key][0], 4))
        if value != expected:
            return None
    bitmap, = struct.unpack("<I", reader.read(address + stage["map"][0] + 12, 4))
    plane = planes.get((bitmap, 0))
    if plane is None or any(a != 255 for a in plane[2][3::4]):
        return None
    return plane


def _plasma_alpha(alpha):
    # Function zero supplies one. Preserve the signed-square and MUX
    # thresholds of the source combiner using a rational intermediate.
    squared = Fraction((2 * alpha - 255) ** 2, 255 ** 2)
    if squared < Fraction(1, 2):
        return 0
    shaped = squared * squared
    if shaped < Fraction(1, 2):
        return 0
    return round(255 * (2 * shaped - 1) ** 2)


PLASMA_STATIC_ALPHA = tuple(_plasma_alpha(alpha) for alpha in range(256))


def _xbox_emission_lanes(illumination, planes, lightmap_page):
    if illumination["environment_flags"] & 1:
        return None, ("bump-alpha-test",)
    if illumination["flags"] & ~1 or any(axis["function"] != 0 for axis in illumination["scroll"].values()):
        return None, ("animated-or-unqualified-sampling",)
    plane = planes.get((illumination["bitmap"], 0))
    if plane is None:
        raise SourceError("MISSING_SOURCE", "A bound environment glow plane is absent")
    channels = illumination["channels"]
    plasma = channels["plasma"]
    # This conservative range keeps both signed combiner alpha selections zero
    # across point samples and their convex linear combinations at this mip.
    q_zero = plasma["function"] == 0 and all(64 <= a <= 191 for a in plane[2][3::4])
    lanes = []
    pending = []
    for name in ("primary", "secondary"):
        channel = channels[name]
        if channel["function"] == 0 or channel["on"] == channel["off"]:
            lanes.append(tuple(round(value * 255) for value in channel["on"]))
        else:
            lanes.append((0, 0, 0))
            pending.append(name + "-wave")
    lanes.append(tuple(round(value * 255) for value in plasma["off"]))
    static_plasma = plasma["function"] == 0
    if not static_plasma and any(plasma["on"]) and any(plane[2][2::4]):
        pending.append("plasma-response")
    if not static_plasma and lightmap_page >= 0 and any(illumination["material_color"]):
        pending.append("bsp-lightmap-attenuation")
    plasma_on = tuple(round(value * 255) for value in plasma["on"]) if static_plasma else (0, 0, 0)
    attenuation = (tuple(round(value * 255) for value in illumination["material_color"])
                   if static_plasma and not q_zero and lightmap_page >= 0 else None)
    return (plane, tuple(lanes), plasma_on, attenuation, static_plasma and not q_zero), tuple(pending)


def _xbox_neutral_base(reader, shader, offsets, planes, default_2d):
    """Admit the original neutral modulation recipe for a missing base."""
    scalar_fields = ("shader environment flags", "shader environment type",
                     "detail map function", "micro detail map function")
    if any(reader.read(shader.address + offsets[name][0], 2) != b"\0\0" for name in scalar_fields):
        return None
    detail_maps = ("primary detail map", "secondary detail map", "micro detail map")
    if any(reader.read(shader.address + offsets[name][0] + 12, 4) != b"\xff" * 4 for name in detail_maps):
        return None
    base = planes.get((default_2d, 1))
    detail = planes.get((default_2d, 2))
    if not base or not detail:
        return None
    if any(c != 255 for c in base[2]) or bytes(detail[2]) != b"\x80\x80\x80\xff" * (detail[0] * detail[1]):
        return None
    return base


def _surface_patches(reader, definitions, world, planes, budget, *, emission, xbox_authority, default_2d):
    starts, surfaces = [], []
    patches, by_bytes = [], {}
    unsupported, passes = {}, {}
    measured = {"opaque_samples": 0, "rgb8_sum": 0, "rgb555_sum": 0,
                "clut4_sum": 0, "old_truncated_rgb555_sum": 0, "alpha_nonbinary_samples": 0,
                "fixed_emission_samples": 0, "fixed_emission_rgb8_delta": 0}
    emission_counts = {"fixed_lane_surfaces": 0, "static_pass_surfaces": 0, "unresolved_surfaces": 0}
    emission_reasons = {}
    offsets = fields(definitions, "ShaderEnvironment")
    for bsp in world["bsps"]:
        starts.append(len(surfaces))
        for material in bsp["materials"]:
            budget.check()
            if material["first_surface"] != len(surfaces) - starts[-1]:
                raise SourceError("INTEGRITY", "Source material surfaces are out of order")
            amount = material["surface_count"]
            shader = reader.tag(material["shader_datum"])
            key = shader.group_name if shader else "absent"
            illumination = emission.get(material["shader_datum"])
            glow = None
            light, flags = None, 0
            if key == "senv":
                bitmap, = struct.unpack("<I", reader.read(shader.address + offsets["base map"][0] + 12, 4))
                page = bsp["lightmaps"][material["lightmap"]]["bitmap_index"]
                base = None
                if bitmap == 0xffffffff and xbox_authority and page >= 0:
                    base = _xbox_neutral_base(reader, shader, offsets, planes, default_2d)
                if illumination:
                    if bitmap == 0xffffffff and base is None:
                        pending = ("base-map-missing",)
                    elif not xbox_authority:
                        pending = ("edition-combiner-unqualified",)
                    else:
                        glow, pending = _xbox_emission_lanes(illumination, planes, page)
                    if pending:
                        emission_counts["unresolved_surfaces"] += amount
                        for reason in pending:
                            emission_reasons[reason] = emission_reasons.get(reason, 0) + amount
                    else:
                        emission_counts["static_pass_surfaces"] += amount
                    if glow:
                        emission_counts["fixed_lane_surfaces"] += amount
                if bitmap == 0xffffffff and base is None:
                    unsupported["senv-no-base"] = unsupported.get("senv-no-base", 0) + amount
                    surfaces.extend([NO_PATCH] * amount)
                    continue
                flags, = struct.unpack("<H", reader.read(shader.address + offsets["shader environment flags"][0], 2))
                source_pass = "environment-neutral-base-lightmap" if base else "environment-base-lightmap"
                base = base or planes.get((bitmap, 0))
                light = planes.get((bsp["lightmaps_bitmap_datum"], page)) if page >= 0 else None
                if base is None or (page >= 0 and light is None):
                    raise SourceError("MISSING_SOURCE", "A bound environment source plane is absent")
            elif key == "schi":
                base = _opaque_chicago_base(reader, definitions, shader, planes)
                source_pass = "chicago-opaque-base"
            else:
                base = None
            if base is None:
                unsupported[key] = unsupported.get(key, 0) + amount
                surfaces.extend([NO_PATCH] * amount)
                continue
            passes[source_pass] = passes.get(source_pass, 0) + amount
            vertices = material["vertices"]
            base_uv = [tuple(Fraction(v) for v in vertex["uv"]) for vertex in vertices]
            glow_uv = None
            if glow:
                scale = tuple(Fraction(v) for v in illumination["bump_scale_xy"])
                shift = tuple(Fraction(illumination["scroll"][axis]["scale"]) for axis in ("u", "v"))
                glow_uv = [tuple((v + delta) * axis_scale for v, delta, axis_scale in zip(uv, shift, scale))
                           for uv in base_uv]
                glow_plane, coefficients, plasma_on, attenuation, fixed_alpha = glow
                attenuation_uv = [tuple(v + delta for v, delta in zip(uv, shift))
                                  for uv in base_uv] if attenuation else None
            light_uv = None
            if light is not None:
                if "lightmap_vertices_packed" in material:
                    light_uv = [tuple(Fraction(v, 32767) for v in row[1:]) for row in material["lightmap_vertices_packed"]]
                else:
                    light_uv = [tuple(Fraction(v) for v in row["uv"]) for row in material["lightmap_vertices"]]
                if len(light_uv) != len(vertices):
                    raise SourceError("INTEGRITY", "Incomplete source lightmap coordinate channel")
            for surface in range(material["first_surface"], material["first_surface"] + amount):
                budget.check()
                indices = bsp["surfaces"][surface]
                colors = []
                base_pixels = _pixels(base, [base_uv[i] for i in indices], wrap=True)
                light_pixels = _pixels(light, [light_uv[i] for i in indices], wrap=False) if light_uv else None
                glow_pixels = (_pixels(glow_plane, [glow_uv[i] for i in indices], wrap=True,
                                       linear=not (illumination["flags"] & 1)) if glow_uv else None)
                attenuation_pixels = (_pixels(light, [attenuation_uv[i] for i in indices], wrap=False, linear=True)
                                      if glow_uv and attenuation_uv else None)
                for pixel in base_pixels:
                    lm = next(light_pixels) if light_pixels else None
                    if flags & 1 and 0 < pixel[3] < 255:
                        measured["alpha_nonbinary_samples"] += 1
                    if flags & 1 and pixel[3] == 0:
                        colors.append(0)
                        continue
                    rgb = tuple(pixel[i] * lm[i] // 255 for i in range(3)) if lm else pixel[:3]
                    if glow_pixels:
                        mask = next(glow_pixels)
                        q = PLASMA_STATIC_ALPHA[mask[3]] if fixed_alpha else 0
                        plasma_rgb = tuple(min(255, off + (on * q + 127) // 255)
                                           for off, on in zip(coefficients[2], plasma_on))
                        emitted = tuple(min(255, (sum(mask[j] * coefficients[j][i] for j in range(2)) + 127) // 255
                                            + (mask[2] * plasma_rgb[i] + 127) // 255) for i in range(3))
                        if attenuation_pixels:
                            att = next(attenuation_pixels)
                            emitted = tuple(min(255, value + (sample * color * q + 32512) // 65025)
                                            for value, sample, color in zip(emitted, att, attenuation))
                        lit = tuple(min(255, value + gain) for value, gain in zip(rgb, emitted))
                        measured["fixed_emission_samples"] += emitted != (0, 0, 0)
                        measured["fixed_emission_rgb8_delta"] += sum(lit) - sum(rgb)
                        rgb = lit
                    color = _nearest555(rgb)
                    colors.append(color)
                    measured["opaque_samples"] += 1
                    measured["rgb8_sum"] += sum(rgb)
                    measured["rgb555_sum"] += sum(_expand5(NEAREST5[v]) for v in rgb)
                    measured["old_truncated_rgb555_sum"] += sum(_expand5(v >> 3) for v in rgb)
                encoded, decoded = encode_clut4(colors, width=WIDTH, height=HEIGHT)
                measured["clut4_sum"] += sum(_expand5(c & 31) + _expand5((c >> 5) & 31) + _expand5((c >> 10) & 31)
                                             for c in decoded if c)
                patch = by_bytes.get(encoded)
                if patch is None:
                    patch = len(patches)
                    if patch >= NO_PATCH:
                        raise SourceError("CAPACITY", "Patch IDs exceed the native texture key")
                    by_bytes[encoded] = patch
                    patches.append(encoded)
                surfaces.append(patch)
        if len(surfaces) - starts[-1] != len(bsp["surfaces"]):
            raise SourceError("INTEGRITY", "Render import omitted source surface records")
    starts.append(len(surfaces))
    emission_counts["pending_components"] = emission_reasons
    return starts, surfaces, patches, unsupported, measured, passes, emission_counts


def death_island_water_trim(world):
    if world["source_header"]["name"] != "deathisland":
        return None
    if len(world["bsps"]) != 1:
        raise SourceError("INTEGRITY", "Death Island water requires its original BSP")
    bsp = world["bsps"][0]
    paths = {node["datum"]: node["name"] for node in world["tag_graph"]["nodes"] if node["class"] == "swat"}
    layers = []
    for path in (r"levels\b30\shaders\water", r"levels\test\deathisland\shaders\distant water"):
        matches = [m for m in bsp["materials"] if paths.get(m["shader_datum"]) == path]
        if len(matches) != 1:
            raise SourceError("INTEGRITY", "Death Island water layer is missing or ambiguous")
        layer = matches[0]
        first, count = layer["first_surface"], layer["surface_count"]
        if first < 0 or count <= 0 or first + count > len(bsp["surfaces"]):
            raise SourceError("INTEGRITY", "Death Island water layer exceeds its BSP")
        layers.append((first, count))
    near, distant = layers
    if near[0] + near[1] > distant[0]:
        raise SourceError("INTEGRITY", "Death Island water layer ranges overlap or differ in order")
    return {"first": distant[0], "count": distant[1], "shore_first": near[0], "shore_count": near[1]}


def _encode(map_index, source_sha, map_sha, starts, surfaces, patches):
    if not patches:
        raise SourceError("NOT_READY", "Map contains no reviewed environment patches")
    offsets = struct.pack(">" + "I" * len(starts), *starts)
    references = struct.pack(">" + "H" * len(surfaces), *surfaces)
    index = offsets + references + bytes(_aligned(len(references), 4) - len(references))
    sectors = []
    for first in range(0, len(patches), PATCHES_PER_SECTOR):
        block = b"".join(patches[first:first + PATCHES_PER_SECTOR])
        sectors.append(block + bytes(SECTOR - len(block)))
    index += b"".join(struct.pack(">I", zlib.crc32(sector)) for sector in sectors)
    index_bytes = _aligned(HEADER.size + len(index))
    file_bytes = index_bytes + len(sectors) * SECTOR
    header = HEADER.pack(b"HCRP0002", 2, map_index, len(starts) - 1, len(surfaces), len(patches),
                         index_bytes, file_bytes, 1, bytes.fromhex(source_sha), bytes.fromhex(map_sha))
    payload = bytearray(header + index + bytes(index_bytes - len(header) - len(index)))
    for sector in sectors:
        payload.extend(sector)
    if len(payload) != file_bytes:
        raise SourceError("INTEGRITY", "Render bank extent differs from admission")
    for i, expected in enumerate(patches):
        sector, slot = divmod(i, PATCHES_PER_SECTOR)
        at = index_bytes + sector * SECTOR + slot * PATCH_BYTES
        patch = payload[at:at + PATCH_BYTES]
        if patch != expected:
            raise SourceError("INTEGRITY", "Render patch bank lost a source patch")
        decode_clut4(patch, width=WIDTH, height=HEIGHT)
    return payload


def cook_render_data(*, catalogue, source_build, map_build, definitions, output, xbox_executable=None,
                     limits=RenderCookLimits(), cancel=None, progress=None):
    """Cook reviewed environment patches for all 19 maps in one private transaction.

    Unresolved source surface IDs remain explicit in every bank. This stage
    supplies texture pages and provenance, with no playable-game promotion.
    """
    selected = _catalogue(catalogue)
    source = Path(source_build)
    maps = Path(map_build)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    source_receipt = _read(source / "SOURCE_BUILD.json", 1 << 20)
    map_receipt = _read(maps / "MAP_BUILD.json", 8 << 20)
    worlds, converted = json.loads(source_receipt), json.loads(map_receipt)
    if (converted.get("source_build_sha256") != _sha(source_receipt)
            or worlds.get("layout_manifest_sha256") != definitions.source_manifest_sha256
            or len(worlds.get("maps", [])) != len(MAPS) or len(converted.get("maps", [])) != len(MAPS)):
        raise SourceError("INTEGRITY", "Render inputs do not share a complete bound source build")
    if target.exists():
        raise SourceError("NOT_READY", "Render build destination already exists")
    staging.mkdir(parents=True, exist_ok=False)
    budget = Budget(limits.seconds, cancel, progress)
    used, rows, shader_rows = 0, [], []
    authority = xbox_environment_authority(_read(xbox_executable, 4 << 20)) if xbox_executable else None

    def stopped():
        budget.check()
        return False

    def write(path, data):
        nonlocal used
        if len(data) > limits.output_bytes - used:
            raise SourceError("CAPACITY", "Render build exceeds output budget")
        with path.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(data):
            raise SourceError("INTEGRITY", "Render build failed readback")
        used += len(data)

    for index, (name, edition) in enumerate(MAPS):
        budget.check(stage="cook-render-data", source=edition + ":" + name, maps_done=index, maps_total=len(MAPS))
        row, map_row = worlds["maps"][index], converted["maps"][index]
        selected_row = selected[edition + ":" + name]
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(selected_row["path"], limits=ReadLimits(), cancel=stopped)
        if (reader.header["name"] != name or reader.header["kind"] != 1 or
                reader.sha256 != selected_row["sha256"] or reader.sha256 != row["source_sha256"] or
                reader.sha256 != map_row["source_sha256"] or row["map"] != name or map_row["map"] != name):
            raise SourceError("INTEGRITY", "Render sources differ from selected map identity")
        canonical = _read(source / "canonical" / (name + ".json"), limits.source_bytes)
        packed = _read(source / "worlds" / (name + ".hcsw"), limits.source_bytes)
        if (_sha(canonical) != row["canonical_sha256"] or _sha(packed) != row["pack_sha256"]
                or map_row["canonical_sha256"] != row["canonical_sha256"]
                or map_row["source_pack_sha256"] != row["pack_sha256"]):
            raise SourceError("INTEGRITY", "Render source payload differs from prior conversion")
        world = json.loads(canonical)
        metadata = inspect_pack(packed, limit=limits.source_bytes)
        if metadata["source_sha256"] != reader.sha256 or world["source_sha256"] != reader.sha256:
            raise SourceError("INTEGRITY", "Render source cache lineage differs")
        if edition == "pc" and metadata["resource_sha256"] != selected["pc:bitmaps"]["sha256"]:
            raise SourceError("INTEGRITY", "PC render bitmap source differs from selected resource")
        xbox_authority = edition == "xbox" and authority is not None
        shaders, rasterizer = material_inventory(reader, definitions, world, metadata, budget, xbox_authority=xbox_authority)
        emission = {row["datum"]: row["self_illumination"] for row in shaders if row.get("self_illumination")}
        shader_rows.append({"map": name, "edition": edition, "source_sha256": reader.sha256,
                            "shaders": shaders, "rasterizer": rasterizer})
        map_name = map_row["map_file"]
        if Path(map_name).name != map_name or not map_name.endswith(".HCM"):
            raise SourceError("INTEGRITY", "Invalid map bank name")
        map_bytes = _read(maps / map_name, limits.source_bytes)
        if _sha(map_bytes) != map_row["map_sha256"]:
            raise SourceError("INTEGRITY", "Map bank differs from its receipt")
        starts, surfaces, patches, unsupported, measured, passes, emission_counts = _surface_patches(
            reader, definitions, world, _planes(packed, metadata), budget, emission=emission,
            xbox_authority=xbox_authority, default_2d=rasterizer["default 2d"]["datum"])
        if len(surfaces) != map_row["triangles"]:
            raise SourceError("INTEGRITY", "Render map surface count differs from streamed geometry")
        payload = _encode(index, reader.sha256, map_row["map_sha256"], starts, surfaces, patches)
        output_name = map_name[:-1] + "R"
        write(staging / output_name, payload)
        rows.append({"map": name, "edition": edition, "source_sha256": reader.sha256,
                     "map_sha256": map_row["map_sha256"], "pack_sha256": row["pack_sha256"],
                     "file": output_name, "sha256": _sha(payload), "bytes": len(payload),
                     "source_surfaces": len(surfaces), "patches": len(patches),
                     "unresolved_surfaces": unsupported, "source_passes": passes,
                     "unresolved_emission_surfaces": emission_counts["unresolved_surfaces"],
                     "emission": emission_counts, "color_sample_sums": measured})
        water_trim = death_island_water_trim(world)
        if water_trim:
            rows[-1]["water_trim"] = water_trim
        del reader, canonical, packed, world, metadata, map_bytes, payload, patches
    material_data = (json.dumps({"schema": "saturn-environment-material-inputs-v1", "maps": shader_rows,
                                "xbox_executable": authority, "layout_sha256": definitions.source_manifest_sha256},
                               sort_keys=True, separators=(",", ":")) + "\n").encode()
    write(staging / "MATERIAL_INPUTS.json", material_data)
    result = {"schema": "saturn-render-runtime-v1", "game_ready": False, "maps": rows,
              "material_inputs_sha256": _sha(material_data),
              "material_input_cooker_sha256": _sha(Path(__file__).with_name("environment_materials.py").read_bytes()),
              "source_build_sha256": _sha(source_receipt), "map_build_sha256": _sha(map_receipt),
              "cook_sha256": _sha(Path(__file__).read_bytes()),
              "recipe": "Source-rational base repeat and lightmap clamp, RGB8 multiply, zero-only alpha test, fixed Xbox RGB emission and static lightmap attenuation at retained mip zero, nearest RGB555, deterministic 14-color lookup",
              "open": ["Original material composition, gamma, remaining shader classes and detail/sky/lens-flare passes",
                       "Native complete-scene texture residency and read scheduling", "Physical hardware performance"]}
    write(staging / "RENDER_BUILD.json", (json.dumps(result, sort_keys=True, indent=2) + "\n").encode())
    budget.check()
    if target.exists():
        raise SourceError("INTEGRITY", "Render output appeared before promotion")
    staging.rename(target)
    return result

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
from .map_runtime import GEOMETRY_HEADER, INDEX_ENTRY, INDEX_HEADER, PROJECTION, RUNTIME_QUAD, VISIBILITY
from .pc_cache_reader import PcCacheReader
from .quad_merge import plan_bsp_quads
from .source_catalog import MAPS
from .source_pack import inspect_pack
from .source_surface_cache import decode_clut4, encode_clut4
from .source_visibility import VisibilityLimits, decode_visibility
from .vista_mask import apply_vista_mask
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


def _pixels(plane, uv, *, wrap, linear=False, patch_size=(WIDTH, HEIGHT)):
    pw, ph = patch_size
    width, height, data = plane
    if width <= 0 or height <= 0 or len(data) != width * height * 4:
        raise SourceError("INTEGRITY", "Render plane dimensions disagree with source bytes")
    (x0, x1, x2), xden = _scale(tuple(v[0] for v in uv), width)
    (y0, y1, y2), yden = _scale(tuple(v[1] for v in uv), height)
    factor = 4 * pw * ph
    xden *= factor
    yden *= factor
    for row in range(ph):
        b = 2 * row + 1
        front, end = 2 * ph - b, 2 * pw * b
        x = ((2 * pw - 1) * x0 + x1) * front + end * x2
        y = ((2 * pw - 1) * y0 + y1) * front + end * y2
        dx, dy = 2 * (x1 - x0) * front, 2 * (y1 - y0) * front
        for _ in range(pw):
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


def _quad_pixels(plane, uv4, *, wrap, linear=False, patch_size=(WIDTH, HEIGHT)):
    """Sample a 4-corner quad (uv_a, uv_b, uv_c, uv_d) using exact VDP1 bilinear UV mapping.

    Corner order matches Saturn VDP1 DISTORTED_SPRITE:
      (s=0,t=0)->a, (s=1,t=0)->b, (s=1,t=1)->c, (s=0,t=1)->d.
    Reduces identically to _pixels() when uv_d == uv_c.
    """
    pw, ph = patch_size
    width, height, data = plane
    if width <= 0 or height <= 0 or len(data) != width * height * 4:
        raise SourceError("INTEGRITY", "Render plane dimensions disagree with source bytes")
    if len(uv4) != 4:
        raise SourceError("INVALID_ARGUMENT", "Quad sampling requires four corner texture coordinates")
    (x0, x1, x2, x3), xden = _scale(tuple(v[0] for v in uv4), width)
    (y0, y1, y2, y3), yden = _scale(tuple(v[1] for v in uv4), height)
    factor = 4 * pw * ph
    xden *= factor
    yden *= factor
    for row in range(ph):
        b = 2 * row + 1
        front = 2 * ph - b
        x = ((2 * pw - 1) * x0 + x1) * front + ((2 * pw - 1) * x3 + x2) * b
        y = ((2 * pw - 1) * y0 + y1) * front + ((2 * pw - 1) * y3 + y2) * b
        dx = 2 * (x1 - x0) * front + 2 * (x2 - x3) * b
        dy = 2 * (y1 - y0) * front + 2 * (y2 - y3) * b
        for _ in range(pw):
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


def _planes(pack, metadata, *, mip_chains=None):
    start = _aligned(16 + struct.unpack_from(">I", pack, 8)[0], 16)
    chunks = {chunk["name"]: chunk for chunk in metadata["chunks"]}
    result = {}
    data = memoryview(pack)
    for row in metadata["bitmaps"]:
        key = row["tag_datum"], row["descriptor"]["index"]
        for plane in row["planes"]:
            provenance = plane["provenance"]
            level = provenance["mip"]
            if provenance["source_face"] or (level and mip_chains is None):
                continue
            chunk = chunks[plane["chunk"]]
            at = start + chunk["payload_offset"]
            value = (plane["width"], plane["height"], data[at:at + chunk["bytes"]])
            if level:
                base = row["descriptor"]
                if (not isinstance(level, int) or not 0 < level <= 16 or
                        value[:2] != (max(1, base["width"] >> level), max(1, base["height"] >> level)) or
                        len(value[2]) != value[0]*value[1]*4 or level in mip_chains.get(key, {})):
                    raise SourceError("INTEGRITY", "Invalid or duplicate source mip level")
                mip_chains.setdefault(key, {})[level] = value
            else:
                if key in result:
                    raise SourceError("INTEGRITY", "Duplicate source render plane")
                result[key] = value
    return result


def _source_mip(base, chain, uv, patch_size=(WIDTH, HEIGHT)):
    """Choose a retained level by UV footprint, retaining one level of fine detail.

    Use the narrowest footprint as a cap to avoid blurring elongated surfaces.
    This is per primitive at conversion time, independent of the camera.
    """
    pw, ph = patch_size
    if not chain:
        return 0, base
    w, h = base[:2]
    points = [(float(u)*w, float(v)*h) for u, v in uv]
    a, b, c = points[:3]
    d = points[-1]
    def vector(p, q):
        return q[0]-p[0], q[1]-p[1]
    # A triangular patch collapses one horizontal edge at its apex.
    x, y = vector(a, b), vector(a, d)
    if len(points) == 4:
        x2, y2 = vector(d, c), vector(b, c)
        x = ((x[0]+x2[0])/2, (x[1]+x2[1])/2)
        y = ((y[0]+y2[0])/2, (y[1]+y2[1])/2)
    else:
        x, y = (x[0]/2, x[1]/2), (y[0]-x[0]/2, y[1]-x[1]/2)
    x = (x[0]/pw, x[1]/pw)
    y = (y[0]/ph, y[1]/ph)
    longest = max(math.hypot(*x), math.hypot(*y))
    if not longest:
        return 0, base
    narrow = abs(x[0]*y[1]-x[1]*y[0])/longest
    level = max((m for m in chain if 2**(m+1) <= narrow), default=0)
    return level, chain.get(level, base)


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


WATER_TRANSPARENT_KEYWORDS = ("waterfall", "stream", "waves")


def _water_shader_spec(reader, definitions, shader, planes):
    """Resolve owned ShaderTransparentWater (swat) bitmaps and view-tint parameters."""
    sf = fields(definitions, "ShaderTransparentWater")
    base_datum, = struct.unpack("<I", reader.read(shader.address + sf["base map"][0] + 12, 4))
    refl_datum, = struct.unpack("<I", reader.read(shader.address + sf["reflection map"][0] + 12, 4))
    ripple_datum, = struct.unpack("<I", reader.read(shader.address + sf["ripple maps"][0] + 12, 4))
    base_plane = planes.get((base_datum, 0))
    refl_plane = planes.get((refl_datum, 0))
    ripple_plane = planes.get((ripple_datum, 0))
    if base_plane is None or refl_plane is None:
        return None
    perp_tint = struct.unpack("<3f", reader.read(shader.address + sf["view perpendicular tint color"][0], 12))
    para_tint = struct.unpack("<3f", reader.read(shader.address + sf["view parallel tint color"][0], 12))
    perp_b, = struct.unpack("<f", reader.read(shader.address + sf["view perpendicular brightness"][0], 4))
    para_b, = struct.unpack("<f", reader.read(shader.address + sf["view parallel brightness"][0], 4))
    ripple_scale, = struct.unpack("<f", reader.read(shader.address + sf["ripple scale"][0], 4))
    if not all(math.isfinite(x) for x in (*perp_tint, *para_tint, perp_b, para_b, ripple_scale)):
        return None
    # Weight dominant viewing-angle water tint over grazing Fresnel reflection so
    # low perpendicular brightness (e.g. ocean swat) keeps its teal-blue hue.
    w_perp = 0.70 + 0.15 * max(0.0, min(1.0, perp_b))
    w_para = 0.30 * max(0.25, min(1.0, para_b))
    w_sum = w_perp + w_para
    tint = tuple(min(1.0, max(0.0, (perp_tint[i] * w_perp + para_tint[i] * w_para) / w_sum)) for i in range(3))
    # Precompute owned reflection cubemap mean RGB so low-tessellation water sheets
    # sample smooth sky tint rather than blocky high-contrast cloud checkerboards.
    rw, rh, rdata = refl_plane
    rn = max(1, rw * rh)
    refl_mean = (sum(rdata[0::4]) / rn, sum(rdata[1::4]) / rn, sum(rdata[2::4]) / rn)
    # Cap ripple tiling cleanly for 16x8 Saturn patches so ripples read as crisp waves, not noise.
    rscale = Fraction(round(max(1.0, min(6.0, ripple_scale)) * 4), 4)
    return ("swat", base_plane, refl_plane, ripple_plane, tint, rscale, refl_mean)


def _water_transparent_spec(reader, definitions, shader, planes):
    """Resolve owned waterfall, stream, and ocean-wave schi/scex shaders."""
    low = shader.name.lower()
    if not any(kw in low for kw in WATER_TRANSPARENT_KEYWORDS):
        return None
    cls = shader.group_name
    kind = definitions.fourcc_struct(shader.group)
    sf = fields(definitions, kind)
    map_field = "maps 4 stage" if cls == "scex" and "maps 4 stage" in sf else "maps"
    if map_field not in sf:
        return None
    offset, maps = sf[map_field]
    count, address = reader.block(shader.address + offset, definitions.size(maps.struct))
    if count <= 0:
        return None
    stride = definitions.size(maps.struct)
    stage_f = fields(definitions, maps.struct)
    stages = []
    for i in range(count):
        at = address + i * stride
        bitmap, = struct.unpack("<I", reader.read(at + stage_f["map"][0] + 12, 4))
        plane = planes.get((bitmap, 0))
        if plane is None:
            return None
        us, = struct.unpack("<f", reader.read(at + stage_f["map u scale"][0], 4))
        vs, = struct.unpack("<f", reader.read(at + stage_f["map v scale"][0], 4))
        cf, = struct.unpack("<H", reader.read(at + stage_f["color function"][0], 2))
        af, = struct.unpack("<H", reader.read(at + stage_f["alpha function"][0], 2))
        if not (math.isfinite(us) and math.isfinite(vs)):
            return None
        us = max(0.25, min(6.0, us if us else 1.0))
        vs = max(0.25, min(6.0, vs if vs else 1.0))
        stages.append((plane, Fraction(round(us * 4), 4), Fraction(round(vs * 4), 4), cf, af))
    is_wave = "waves" in low
    return ("water_stages", tuple(stages), is_wave)


def _swat_rgb(refl_mean, rp, tint, rip):
    # Perturb reflection brightness subtly from owned ripple normal slope.
    slope = ((rip[0] - 128) + (rip[1] - 128)) / 256.0
    shimmer = max(0.75, min(1.30, 1.0 + slope * 0.55))
    rgb = []
    for c in range(3):
        refl_c = ((refl_mean[c] * 0.65 + rp[c] * 0.35) * 0.90 + 48.0) * tint[c] * shimmer
        rgb.append(min(255, max(0, round(refl_c))))
    return tuple(rgb)


def _eval_water_patch_colors(spec, poly_uv, measured):
    """Sample a 16x8 CLUT4 patch for owned swat / waterfall / stream / wave surfaces."""
    kind = spec[0]
    sampler = _quad_pixels if len(poly_uv) == 4 else _pixels
    colors = []
    if kind == "swat":
        _, base_plane, refl_plane, ripple_plane, tint, rscale, refl_mean = spec
        base_it = sampler(base_plane, poly_uv, wrap=True, linear=True)
        refl_uv = [(u * Fraction(2, 1), v * Fraction(2, 1)) for u, v in poly_uv]
        refl_it = sampler(refl_plane, refl_uv, wrap=True, linear=True)
        rip_uv = [(u * rscale, v * rscale) for u, v in poly_uv]
        rip_it = sampler(ripple_plane, rip_uv, wrap=True, linear=True) if ripple_plane else None
        for bp in base_it:
            rp = next(refl_it)
            rip = next(rip_it) if rip_it else (128, 128, 255, 255)
            # Respect source base-map alpha cutout (e.g. island shoreline mask).
            if bp[3] < 16:
                colors.append(0)
                continue
            rgb_t = _swat_rgb(refl_mean, rp, tint, rip)
            colors.append(_nearest555(rgb_t))
            measured["opaque_samples"] += 1
            measured["rgb8_sum"] += sum(rgb_t)
            measured["rgb555_sum"] += sum(_expand5(NEAREST5[v]) for v in rgb_t)
            measured["old_truncated_rgb555_sum"] += sum(_expand5(v >> 3) for v in rgb_t)
        return colors

    _, stages, is_wave = spec
    iters = [sampler(pl, [(u * us, v * vs) for u, v in poly_uv], wrap=True, linear=True)
             for pl, us, vs, _, _ in stages]
    opaque_rgbs = []
    for samples in zip(*iters):
        # Evaluate Halo CE Chicago/ChicagoExtended stages back-to-front so stage 0
        # alpha masks (e.g. waves mask, waterfall mask) modulate downstream stages.
        r, g, b, a = samples[-1]
        for idx in range(len(samples) - 2, -1, -1):
            cr, cg, cb, ca = samples[idx]
            cf, af = stages[idx][3], stages[idx][4]
            if cf == 0:        # current
                r, g, b = cr, cg, cb
            elif cf == 1:      # next map
                pass
            elif cf == 2:      # multiply
                r, g, b = (cr * r) // 255, (cg * g) // 255, (cb * b) // 255
            elif cf == 3:      # double multiply (cascading foam highlights)
                r = min(255, (cr * r * 2) // 255)
                g = min(255, (cg * g * 2) // 255)
                b = min(255, (cb * b * 2) // 255)
            elif cf == 4:      # add
                r, g, b = min(255, cr + r), min(255, cg + g), min(255, cb + b)
            elif cf == 9:      # blend current alpha
                r = (cr * ca + r * (255 - ca)) // 255
                g = (cg * ca + g * (255 - ca)) // 255
                b = (cb * ca + b * (255 - ca)) // 255
            elif cf == 10:     # blend current alpha inverse
                r = (cr * (255 - ca) + r * ca) // 255
                g = (cg * (255 - ca) + g * ca) // 255
                b = (cb * (255 - ca) + b * ca) // 255
            if af == 0:        # current
                a = ca
            elif af == 1:      # next map
                pass
            elif af == 2:      # multiply
                a = (ca * a) // 255
            elif af == 3:      # double multiply
                a = min(255, (ca * a * 2) // 255)
            elif af == 4:      # add
                a = min(255, ca + a)
            elif af == 9:      # blend current alpha
                a = (ca * ca + a * (255 - ca)) // 255
            elif af == 10:     # blend current alpha inverse
                a = (ca * (255 - ca) + a * ca) // 255
        cutoff = 64 if is_wave else 32
        if a < cutoff:
            colors.append(0)
            continue
        rgb_t = (min(255, r), min(255, g), min(255, b))
        colors.append(_nearest555(rgb_t))
        opaque_rgbs.append(rgb_t)
    # Drop sparse fading wave-curl fringes (<= 12.5% fill) so 1-bit Saturn alpha
    # cutout does not leave stray white speckles across dry beach sand.
    if is_wave and len(opaque_rgbs) <= (WIDTH * HEIGHT) // 8:
        return [0] * len(colors)
    for rgb_t in opaque_rgbs:
        _record_measured_rgb(measured, rgb_t)
    return colors


def _plane_rgb_stats(plane, cache):
    """Compute and cache (all_black, black_fraction, low_alpha_fraction) for a decoded RGBA plane."""
    key = id(plane[2])
    cached = cache.get(key)
    if cached is not None:
        return cached
    width, height, data = plane
    total = width * height
    if total <= 0:
        result = (True, 1.0, 1.0)
        cache[key] = result
        return result
    all_black = not (any(data[0::4]) or any(data[1::4]) or any(data[2::4]))
    if all_black:
        low_alpha = sum(1 for a in data[3::4] if a < 64) / total
        result = (True, 1.0, low_alpha)
    else:
        black_count = 0
        low_alpha_count = 0
        for i in range(0, len(data), 4):
            if data[i] < 8 and data[i + 1] < 8 and data[i + 2] < 8:
                black_count += 1
            if data[i + 3] < 64:
                low_alpha_count += 1
        result = (False, black_count / total, low_alpha_count / total)
    cache[key] = result
    return result


def _transform_uvs(poly_uv, us, vs, uo, vo, rot_deg):
    """Apply owned Halo shader stage UV scale, offset, and rotation using exact rationals."""
    if us == 1 and vs == 1 and uo == 0 and vo == 0 and rot_deg == 0:
        return poly_uv
    out = []
    if rot_deg == 0:
        for u, v in poly_uv:
            out.append((u * us + uo, v * vs + vo))
        return out
    rot_mod = rot_deg % 360.0
    if abs(rot_mod - 90.0) < 1e-4:
        c_f, s_f = Fraction(0), Fraction(1)
    elif abs(rot_mod - 180.0) < 1e-4:
        c_f, s_f = Fraction(-1), Fraction(0)
    elif abs(rot_mod - 270.0) < 1e-4:
        c_f, s_f = Fraction(0), Fraction(-1)
    else:
        rad = math.radians(rot_deg)
        c_f = Fraction(round(math.cos(rad) * 1024), 1024)
        s_f = Fraction(round(math.sin(rad) * 1024), 1024)
    for u, v in poly_uv:
        su, sv = u * us + uo, v * vs + vo
        out.append((su * c_f - sv * s_f, su * s_f + sv * c_f))
    return out


def _glass_shader_spec(reader, definitions, shader, planes):
    """Resolve owned ShaderTransparentGlass (sgla) diffuse, reflection, and Fresnel tints."""
    sf = fields(definitions, "ShaderTransparentGlass")
    diff_datum, = struct.unpack("<I", reader.read(shader.address + sf["diffuse map"][0] + 12, 4))
    refl_datum, = struct.unpack("<I", reader.read(shader.address + sf["reflection map"][0] + 12, 4))
    diff_plane = planes.get((diff_datum, 0))
    refl_plane = planes.get((refl_datum, 0))
    if diff_plane is None:
        return None
    dscale_raw, = struct.unpack("<f", reader.read(shader.address + sf["diffuse map scale"][0], 4))
    bg_tint = struct.unpack("<3f", reader.read(shader.address + sf["background tint color"][0], 12))
    perp_b, = struct.unpack("<f", reader.read(shader.address + sf["perpendicular brightness"][0], 4))
    perp_tint = struct.unpack("<3f", reader.read(shader.address + sf["perpendicular tint color"][0], 12))
    para_b, = struct.unpack("<f", reader.read(shader.address + sf["parallel brightness"][0], 4))
    para_tint = struct.unpack("<3f", reader.read(shader.address + sf["parallel tint color"][0], 12))
    if not all(math.isfinite(x) for x in (dscale_raw, *bg_tint, perp_b, *perp_tint, para_b, *para_tint)):
        return None
    dscale_f = dscale_raw if dscale_raw else 1.0
    dscale = Fraction(round(max(0.125, min(8.0, dscale_f)) * 8), 8)
    w_perp = max(0.15, min(1.0, perp_b)) * 0.65
    w_para = max(0.15, min(1.0, para_b)) * 0.35
    w_sum = w_perp + w_para
    refl_tint = tuple(min(1.0, max(0.0, (perp_tint[i] * w_perp + para_tint[i] * w_para) / w_sum)) for i in range(3))
    bg_clamped = tuple(min(1.0, max(0.0, c)) for c in bg_tint)
    return ("sgla", diff_plane, refl_plane, bg_clamped, refl_tint, dscale)


def _transparent_shader_spec(reader, definitions, shader, planes, plane_stats_cache):
    """Resolve owned non-water sotr, schi, and scex shaders directly from their tag maps.

    Returns ("omit-invisible",) for pure additive zero-contribution radiosity emitters
    (null or all-black bitmaps with framebuffer blend == add) so runtime omits them
    instead of drawing opaque fallback walls.
    """
    cls = shader.group_name
    fourcc = getattr(shader, "group", None)
    kind = definitions.fourcc_struct(fourcc) if fourcc is not None else {
        "sotr": "ShaderTransparentGeneric",
        "schi": "ShaderTransparentChicago",
        "scex": "ShaderTransparentChicagoExtended",
    }.get(cls)
    if not kind:
        return None
    sf = fields(definitions, kind)
    fb, = struct.unpack("<H", reader.read(shader.address + sf["framebuffer blend function"][0], 2))
    map_field = "maps 4 stage" if cls == "scex" and "maps 4 stage" in sf else "maps"
    if map_field not in sf:
        return None
    offset, maps_ref = sf[map_field]
    stride = definitions.size(maps_ref.struct)
    count, address = reader.block(shader.address + offset, stride)
    stage_f = fields(definitions, maps_ref.struct)
    has_combiner = "color function" in stage_f and "alpha function" in stage_f
    stages = []
    any_null = False
    for i in range(count):
        at = address + i * stride
        bitmap, = struct.unpack("<I", reader.read(at + stage_f["map"][0] + 12, 4))
        if bitmap == 0xffffffff:
            any_null = True
            continue
        plane = planes.get((bitmap, 0))
        if plane is None:
            return None
        us, = struct.unpack("<f", reader.read(at + stage_f["map u scale"][0], 4))
        vs, = struct.unpack("<f", reader.read(at + stage_f["map v scale"][0], 4))
        uo, = struct.unpack("<f", reader.read(at + stage_f["map u offset"][0], 4))
        vo, = struct.unpack("<f", reader.read(at + stage_f["map v offset"][0], 4))
        rot, = struct.unpack("<f", reader.read(at + stage_f["map rotation"][0], 4))
        if not all(math.isfinite(x) for x in (us, vs, uo, vo, rot)):
            return None
        us_f = Fraction(round((us if us else 1.0) * 16), 16)
        vs_f = Fraction(round((vs if vs else 1.0) * 16), 16)
        uo_f = Fraction(round(uo * 16), 16)
        vo_f = Fraction(round(vo * 16), 16)
        cf, af = 0, 0
        if has_combiner:
            cf, = struct.unpack("<H", reader.read(at + stage_f["color function"][0], 2))
            af, = struct.unpack("<H", reader.read(at + stage_f["alpha function"][0], 2))
        stages.append((plane, us_f, vs_f, uo_f, vo_f, rot, cf, af))

    # Framebuffer blend 3 == add: null or all-black bitmaps add (0, 0, 0) and are invisible.
    if fb == 3 and (not stages or all(_plane_rgb_stats(st[0], plane_stats_cache)[0] for st in stages)):
        return ("omit-invisible",)
    if not stages or (any_null and not stages):
        return None

    if len(stages) == 1:
        st0 = stages[0]
        _, black_frac, low_alpha_frac = _plane_rgb_stats(st0[0], plane_stats_cache)
        # Halo CE additive shaders (fb == 3) ignore alpha; classify before low_alpha_frac
        # so additive light strips and holograms with alpha=0 are not punched with holes.
        if fb == 3:
            if black_frac >= 0.65:
                return ("additive-cutout", st0, 12)
            return ("emissive-opaque", st0)
        if low_alpha_frac > 0.5:
            return ("translucent-single", st0)
        return ("emissive-opaque", st0)

    if cls == "sotr":
        # Multi-stage ShaderTransparentGeneric (e.g., Xbox teleporter_shield):
        # select the last non-black colored map and optional alpha-only mask map.
        color_stage = None
        mask_stage = None
        for st in stages:
            all_black, _, low_alpha_frac = _plane_rgb_stats(st[0], plane_stats_cache)
            if all_black:
                if low_alpha_frac > 0.0:
                    mask_stage = st
            else:
                color_stage = st
        if color_stage is None:
            return ("omit-invisible",) if fb == 3 else None
        return ("sotr-multi", color_stage, mask_stage)

    return ("scex-multi", tuple(stages), fb)


def _record_measured_rgb(measured, rgb_t):
    measured["opaque_samples"] += 1
    measured["rgb8_sum"] += sum(rgb_t)
    measured["rgb555_sum"] += sum(_expand5(NEAREST5[v]) for v in rgb_t)
    measured["old_truncated_rgb555_sum"] += sum(_expand5(v >> 3) for v in rgb_t)


def _eval_transparent_patch_colors(spec, poly_uv, measured, *, glass_size=(WIDTH, HEIGHT)):
    """Sample a 16x8 CLUT4 patch for owned sgla / sotr / schi / scex surfaces."""
    kind = spec[0]
    sampler = _quad_pixels if len(poly_uv) == 4 else _pixels
    colors = []

    if kind == "sgla":
        _, diff_plane, refl_plane, bg_tint, refl_tint, dscale = spec
        diff_uv = [(u * dscale, v * dscale) for u, v in poly_uv]
        # A texture-space checkerboard expands to opaque bars on nearby
        # panes. Estimate the transmitted area from the diffuse alpha.
        # For the resulting number of opaque texels, the strongest source
        # samples minimize squared coverage error in the one-bit mask.
        pw, ph = glass_size
        samples = pw * ph
        weight = [0] * samples
        channel = [[0, 0, 0] for _ in range(samples)]
        for pos, rgba in enumerate(sampler(diff_plane, diff_uv, wrap=True, linear=True,
                                           patch_size=(4 * pw, 4 * ph))):
            y, x = divmod(pos, 4 * pw)
            dest = (y // 4) * pw + x // 4
            weight[dest] += rgba[3]
            for c in range(3):
                channel[dest][c] += rgba[c] * rgba[3]
        count = (sum(weight) + 2040) // 4080
        keep = set(sorted(range(samples), key=weight.__getitem__, reverse=True)[:count])
        refl_it = sampler(refl_plane, poly_uv, wrap=True, linear=True, patch_size=glass_size) if refl_plane else None
        for i, alpha in enumerate(weight):
            rp = next(refl_it) if refl_it else None
            if i not in keep or not alpha:
                colors.append(0)
                continue
            rgb_t = tuple(min(255, (channel[i][c] + alpha // 2) // alpha
                              + (round(rp[c] * refl_tint[c]) if rp else 0)) for c in range(3))
            colors.append(_nearest555(rgb_t))
            _record_measured_rgb(measured, rgb_t)
        return colors

    if kind == "emissive-opaque":
        _, (plane, us, vs, uo, vo, rot, _, _) = spec
        uv = _transform_uvs(poly_uv, us, vs, uo, vo, rot)
        for px in sampler(plane, uv, wrap=True, linear=False):
            rgb_t = (px[0], px[1], px[2])
            colors.append(_nearest555(rgb_t))
            _record_measured_rgb(measured, rgb_t)
        return colors

    if kind == "additive-cutout":
        _, (plane, us, vs, uo, vo, rot, _, _), cutoff = spec
        uv = _transform_uvs(poly_uv, us, vs, uo, vo, rot)
        for px in sampler(plane, uv, wrap=True, linear=True):
            if max(px[0], px[1], px[2]) < cutoff:
                colors.append(0)
                continue
            rgb_t = (px[0], px[1], px[2])
            colors.append(_nearest555(rgb_t))
            _record_measured_rgb(measured, rgb_t)
        return colors

    if kind == "translucent-single":
        _, (plane, us, vs, uo, vo, rot, _, _) = spec
        uv = _transform_uvs(poly_uv, us, vs, uo, vo, rot)
        for idx, px in enumerate(sampler(plane, uv, wrap=True, linear=True)):
            row, col = divmod(idx, WIDTH)
            if px[3] >= 64:
                rgb_t = (px[0], px[1], px[2])
                colors.append(_nearest555(rgb_t))
                _record_measured_rgb(measured, rgb_t)
            elif (row & 1) == 0 and (col & 1) == 0 and max(px[0], px[1], px[2]) >= 12:
                rgb_t = (px[0], px[1], px[2])
                colors.append(_nearest555(rgb_t))
                _record_measured_rgb(measured, rgb_t)
            else:
                colors.append(0)
        return colors

    if kind == "sotr-multi":
        _, color_st, mask_st = spec
        c_pl, c_us, c_vs, c_uo, c_vo, c_rot, _, _ = color_st
        c_it = sampler(c_pl, _transform_uvs(poly_uv, c_us, c_vs, c_uo, c_vo, c_rot), wrap=True, linear=True)
        m_it = None
        if mask_st is not None:
            m_pl, m_us, m_vs, m_uo, m_vo, m_rot, _, _ = mask_st
            m_it = sampler(m_pl, _transform_uvs(poly_uv, m_us, m_vs, m_uo, m_vo, m_rot), wrap=True, linear=True)
        for idx, cp in enumerate(c_it):
            mp = next(m_it) if m_it else (255, 255, 255, 255)
            row, col = divmod(idx, WIDTH)
            mx = max(cp[0], cp[1], cp[2])
            if mx < 12 or mp[3] < 24:
                colors.append(0)
                continue
            if mx >= 96 or ((row + col) & 1) == 0:
                rgb_t = (cp[0], cp[1], cp[2])
                colors.append(_nearest555(rgb_t))
                _record_measured_rgb(measured, rgb_t)
            else:
                colors.append(0)
        return colors

    # Multi-stage scex (e.g., PC teleporter_shield, geph_energy_rope)
    _, stages, fb = spec
    iters = [sampler(pl, _transform_uvs(poly_uv, us, vs, uo, vo, rot), wrap=True, linear=True)
             for pl, us, vs, uo, vo, rot, _, _ in stages]
    for idx, samples in enumerate(zip(*iters)):
        r, g, b, a = samples[0]
        prev_cf, prev_af = stages[0][6], stages[0][7]
        for s_idx in range(1, len(samples)):
            nr, ng, nb, na = samples[s_idx]
            if prev_cf == 0:      # current
                pass
            elif prev_cf == 1:    # next map
                r, g, b = nr, ng, nb
            elif prev_cf == 2:    # multiply
                r, g, b = (r * nr) // 255, (g * ng) // 255, (b * nb) // 255
            elif prev_cf == 3:    # double multiply
                r = min(255, (r * nr * 2) // 255)
                g = min(255, (g * ng * 2) // 255)
                b = min(255, (b * nb * 2) // 255)
            elif prev_cf == 4:    # add
                r, g, b = min(255, r + nr), min(255, g + ng), min(255, b + nb)
            elif prev_cf == 9:    # blend current alpha
                r = (r * a + nr * (255 - a)) // 255
                g = (g * a + ng * (255 - a)) // 255
                b = (b * a + nb * (255 - a)) // 255
            elif prev_cf == 10:   # blend current alpha inverse
                r = (r * (255 - a) + nr * a) // 255
                g = (g * (255 - a) + ng * a) // 255
                b = (b * (255 - a) + nb * a) // 255
            if prev_af == 0:
                pass
            elif prev_af == 1:
                a = na
            elif prev_af == 2:
                a = (a * na) // 255
            elif prev_af == 3:
                a = min(255, (a * na * 2) // 255)
            elif prev_af == 4:
                a = min(255, a + na)
            elif prev_af == 9:
                a = (a * a + na * (255 - a)) // 255
            elif prev_af == 10:
                a = (a * (255 - a) + na * a) // 255
            prev_cf, prev_af = stages[s_idx][6], stages[s_idx][7]
        row, col = divmod(idx, WIDTH)
        mx = max(r, g, b)
        if (mx < 16) if fb == 3 else (a < 16):
            colors.append(0)
            continue
        if mx >= 64 and a >= 64:
            rgb_t = (min(255, r), min(255, g), min(255, b))
            colors.append(_nearest555(rgb_t))
            _record_measured_rgb(measured, rgb_t)
        elif ((row + col) & 1) == 0:
            rgb_t = (min(255, r), min(255, g), min(255, b))
            colors.append(_nearest555(rgb_t))
            _record_measured_rgb(measured, rgb_t)
        else:
            colors.append(0)
    return colors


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
    plasma_on = tuple(round(value * 255) for value in plasma["on"]) if static_plasma else (0, 0, 0)
    material_color = tuple(round(value * 255) for value in illumination["material_color"])
    return (plane, tuple(lanes), plasma_on, material_color, static_plasma and not q_zero), tuple(pending)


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


def _map_quad_plans(world, map_bytes):
    """Derive and cross-verify deterministic BSP quad plans against cooked HCGP v4 pages."""
    if len(map_bytes) < INDEX_HEADER.size:
        raise SourceError("INTEGRITY", "Truncated map bank passed to render cooker")
    header = INDEX_HEADER.unpack_from(map_bytes, 0)
    if header[0] != b"HCMAP001" or header[1] != 1:
        raise SourceError("INTEGRITY", "Unsupported map bank header passed to render cooker")
    entries = header[9]
    proj_by_bsp = {}
    vis_by_bsp = {}
    for index in range(entries):
        kind, bsp, first, count, offset, nbytes, *_ = INDEX_ENTRY.unpack_from(
            map_bytes, INDEX_HEADER.size + index * INDEX_ENTRY.size
        )
        if offset + nbytes > len(map_bytes):
            raise SourceError("INTEGRITY", "Map bank section exceeds file bounds")
        if kind == PROJECTION:
            proj_by_bsp.setdefault(bsp, []).append((first, count, offset, nbytes))
        elif kind == VISIBILITY:
            vis_by_bsp[bsp] = decode_visibility(map_bytes[offset:offset + nbytes], limits=VisibilityLimits())

    plans = []
    for bsp in world["bsps"]:
        bsp_id = bsp["index"]
        proj_pages = proj_by_bsp.get(bsp_id)
        if not proj_pages:
            plans.append(None)
            continue
        first_magic, first_version = struct.unpack_from(">4sI", map_bytes, proj_pages[0][2])
        if first_magic != b"HCGP":
            raise SourceError("INTEGRITY", "Projection page has invalid header magic")
        if first_version < 4:
            plans.append(None)
            continue
        page_ranges = [(first, count) for first, count, _, _ in proj_pages]
        plan = plan_bsp_quads(bsp, page_ranges, visibility=vis_by_bsp.get(bsp_id))
        for (first, count, offset, nbytes), prims in zip(proj_pages, plan.primitives_by_page, strict=True):
            magic, version, p_bsp, p_first, p_count, p_verts, v_stride, t_stride = GEOMETRY_HEADER.unpack_from(
                map_bytes, offset
            )
            if (magic != b"HCGP" or version != 4 or p_bsp != bsp_id or p_first != first
                    or p_count != len(prims) or v_stride != 12 or t_stride != RUNTIME_QUAD.size):
                raise SourceError("INTEGRITY", "Quad plan disagrees with HCGP v4 page header")
            prim_base = offset + GEOMETRY_HEADER.size + p_verts * 12
            if prim_base + p_count * RUNTIME_QUAD.size != offset + nbytes:
                raise SourceError("INTEGRITY", "HCGP v4 page length disagrees with header counts")
            for idx, prim in enumerate(prims):
                _, _, vc, vd, material, delta = RUNTIME_QUAD.unpack_from(
                    map_bytes, prim_base + idx * RUNTIME_QUAD.size
                )
                if material != prim.material or first + delta != prim.surface or (vd != vc) != prim.is_quad:
                    raise SourceError("INTEGRITY", "Quad plan disagrees with HCGP v4 primitive stream")
        plans.append(plan)
    return tuple(plans)


def _surface_patches(reader, definitions, world, planes, budget, *, emission, xbox_authority, default_2d,
                     quad_plans=None, mip_chains=None):
    starts, surfaces = [], []
    patches, by_bytes = [], {}
    unsupported, passes = {}, {}
    measured = {"opaque_samples": 0, "rgb8_sum": 0, "rgb555_sum": 0,
                "clut4_sum": 0, "old_truncated_rgb555_sum": 0, "alpha_nonbinary_samples": 0,
                "fixed_emission_samples": 0, "fixed_emission_rgb8_delta": 0}
    emission_counts = {"fixed_lane_surfaces": 0, "static_pass_surfaces": 0, "unresolved_surfaces": 0}
    emission_reasons = {}
    plane_stats_cache = {}
    mip_counts = measured["source_mip_levels"] = {}
    offsets = fields(definitions, "ShaderEnvironment")
    for bsp_index, bsp in enumerate(world["bsps"]):
        plan = quad_plans[bsp_index] if quad_plans is not None else None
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
            water_spec = None
            transparent_spec = None
            base = None
            light, flags = None, 0
            if key == "senv":
                bitmap, = struct.unpack("<I", reader.read(shader.address + offsets["base map"][0] + 12, 4))
                page = bsp["lightmaps"][material["lightmap"]]["bitmap_index"]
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
                if base is None:
                    water_spec = _water_transparent_spec(reader, definitions, shader, planes)
                    source_pass = "chicago-water-cascade"
                if base is None and water_spec is None:
                    transparent_spec = _transparent_shader_spec(
                        reader, definitions, shader, planes, plane_stats_cache
                    )
                    if transparent_spec is not None and transparent_spec[0] != "omit-invisible":
                        source_pass = "chicago-" + transparent_spec[0]
            elif key == "scex":
                water_spec = _water_transparent_spec(reader, definitions, shader, planes)
                source_pass = "chicago-extended-water"
                if water_spec is None:
                    transparent_spec = _transparent_shader_spec(
                        reader, definitions, shader, planes, plane_stats_cache
                    )
                    if transparent_spec is not None and transparent_spec[0] != "omit-invisible":
                        source_pass = "chicago-extended-" + transparent_spec[0]
            elif key == "sotr":
                transparent_spec = _transparent_shader_spec(
                    reader, definitions, shader, planes, plane_stats_cache
                )
                if transparent_spec is not None and transparent_spec[0] != "omit-invisible":
                    source_pass = "generic-" + transparent_spec[0]
            elif key == "sgla":
                transparent_spec = _glass_shader_spec(reader, definitions, shader, planes)
                source_pass = "glass-diffuse-reflection"
            elif key == "swat":
                water_spec = _water_shader_spec(reader, definitions, shader, planes)
                source_pass = "water-reflection-ripple"
            if transparent_spec is not None and transparent_spec[0] == "omit-invisible":
                omit_key = key + "-omitted-invisible"
                unsupported[omit_key] = unsupported.get(omit_key, 0) + amount
                surfaces.extend([NO_PATCH] * amount)
                continue
            if base is None and water_spec is None and transparent_spec is None:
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
                glow_plane, coefficients, plasma_on, material_color, fixed_alpha = glow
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
                if plan is not None:
                    prim = plan.by_surface.get(surface)
                    if prim is None:
                        surfaces.append(NO_PATCH)
                        continue
                    indices = prim.vertices
                else:
                    indices = bsp["surfaces"][surface]
                if water_spec is not None:
                    colors = _eval_water_patch_colors(water_spec, [base_uv[i] for i in indices], measured)
                elif transparent_spec is not None:
                    colors = _eval_transparent_patch_colors(transparent_spec, [base_uv[i] for i in indices], measured)
                else:
                    sampler = _quad_pixels if len(indices) == 4 else _pixels
                    colors = []
                    uv = [base_uv[i] for i in indices]
                    selected_base = base
                    if (mip_chains and key == "senv" and not flags & 1 and not illumination
                            and bitmap != 0xffffffff):
                        level, selected_base = _source_mip(base, mip_chains.get((bitmap, 0)), uv)
                        mip_counts[str(level)] = mip_counts.get(str(level), 0) + 1
                    base_pixels = sampler(selected_base, uv, wrap=True)
                    light_pixels = sampler(light, [light_uv[i] for i in indices], wrap=False) if light_uv else None
                    glow_pixels = (sampler(glow_plane, [glow_uv[i] for i in indices], wrap=True,
                                           linear=not (illumination["flags"] & 1)) if glow_uv else None)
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
                            # Stage 4 alpha (0x68485) overwrites R0.a with bump-mapped lightmap
                            # attenuation; the final combiner outputs lightmap*material + emitted
                            # before the DST_COLOR base-map multiply pass (0x4d5cc).
                            lm_term = (tuple((lm[i] * material_color[i] + 127) // 255 for i in range(3))
                                       if lm else (0, 0, 0))
                            lighting = tuple(min(255, lm_term[i] + emitted[i]) for i in range(3))
                            lit = tuple(pixel[i] * lighting[i] // 255 for i in range(3))
                            measured["fixed_emission_samples"] += emitted != (0, 0, 0)
                            measured["fixed_emission_rgb8_delta"] += sum(lit) - sum(rgb)
                            rgb = lit
                        color = _nearest555(rgb)
                        colors.append(color)
                        measured["opaque_samples"] += 1
                        measured["rgb8_sum"] += sum(rgb)
                        measured["rgb555_sum"] += sum(_expand5(NEAREST5[v]) for v in rgb)
                        measured["old_truncated_rgb555_sum"] += sum(_expand5(v >> 3) for v in rgb)
                if not any(colors):
                    surfaces.append(NO_PATCH)
                    continue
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
    if near[0] + near[1] != distant[0]:
        raise SourceError("INTEGRITY", "Death Island water layer ranges overlap or differ in order")
    # Both swat sheets sit 0.36 wu above the 100%-watertight underwater+beach BSP
    # with 145..1105 wu triangles that cannot painter-sort cleanly on Saturn.
    return {
        "first": near[0],
        "count": near[1] + distant[1],
        "shore_first": near[0],
        "shore_count": near[1],
        "distant_first": distant[0],
        "distant_count": distant[1],
    }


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
                     limits=RenderCookLimits(), cancel=None, progress=None, source_mips=False):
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
        quad_plans = _map_quad_plans(world, map_bytes)
        mip_chains = {} if source_mips else None
        planes = _planes(packed, metadata, mip_chains=mip_chains)
        starts, surfaces, patches, unsupported, measured, passes, emission_counts = _surface_patches(
            reader, definitions, world, planes, budget, emission=emission,
            xbox_authority=xbox_authority, default_2d=rasterizer["default 2d"]["datum"],
            quad_plans=quad_plans, mip_chains=mip_chains)
        if len(surfaces) != map_row["triangles"]:
            raise SourceError("INTEGRITY", "Render map surface count differs from streamed geometry")
        vista_stats, _ = apply_vista_mask(name, reader, definitions, world, planes, quad_plans,
                                          starts, surfaces, patches, budget)
        del planes, mip_chains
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
        if vista_stats:
            rows[-1]["vista"] = vista_stats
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
              "vista_cooker_sha256": _sha(Path(__file__).with_name("vista_mask.py").read_bytes()),
              "quad_merge_cooker_sha256": _sha(Path(__file__).with_name("quad_merge.py").read_bytes()),
              "source_mips": source_mips,
              "recipe": ("Retained opaque base mip by UV footprint. " if source_mips else "") + "Source-rational base repeat and lightmap clamp, RGB8 multiply, zero-only base alpha test, Timberland tree bump alpha rounded to 1-bit, source glass opacity integrated at 4x4, fixed Xbox two-pass lightmap plus RGB self-illumination modulated by base at retained mip zero, nearest RGB555, deterministic 14-color lookup",
              "open": ["Original material composition, gamma, remaining shader classes and detail/sky/lens-flare passes",
                       "Native complete-scene texture residency and read scheduling", "Physical hardware performance"]}
    write(staging / "RENDER_BUILD.json", (json.dumps(result, sort_keys=True, indent=2) + "\n").encode())
    budget.check()
    if target.exists():
        raise SourceError("INTEGRITY", "Render output appeared before promotion")
    staging.rename(target)
    return result

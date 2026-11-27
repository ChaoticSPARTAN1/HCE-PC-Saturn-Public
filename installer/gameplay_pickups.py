"""Cook owned Halo CE map pickup sprites into the Saturn VDP1 CLUT4 PICKUPS.HCP bank.

Outputs:
- ``PICKUPS.HCP`` (``"HCPU"`` v1) for ``target/saturn/pickup_layer.c``.
- ``MANIFEST.json`` with full source cache, tag, model, shader, and pixel provenance.

All geometry, textures, shader tints, and bounding dimensions trace strictly to
verified owned Xbox (``xbox:beavercreek``) and PC (``pc:icefields``) Halo CE
caches, resolving every ``mod2`` model through its authoritative ``weap`` or
``eqip`` tag ``model`` dependency. Zero invented or synthetic art is emitted.
"""

from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_runtime_sprites import MAX_PACK, _Materials, _Raster, _Texture
from .pc_cache_reader import PcCacheReader
from .source_actor_materials import prepare_actor_materials, source_frame
from .source_bitmaps import load_palette
from .source_models import extract_models
from .source_pack import PackLimits, encode_pack, fixed, inspect_pack
from .source_pose import model_bind, point, vector
from .source_surface_cache import decode_clut4, encode_clut4, rgb555
from .source_world import _dependency, fields
from .xiso import _private_output

PICKUPS_FILENAME = "PICKUPS.HCP"
PICKUPS_MAGIC = b"HCPU"
PICKUPS_VERSION = 1
PICKUPS_SCHEMA = "saturn-pickups-v1"
PICKUPS_SLOTS = 15
PICKUPS_CLUT_BYTES = 32
PICKUPS_SLAB_ROW_BYTES = 128
PICKUPS_MAX_VRAM_BYTES = 9600
PICKUPS_SOURCES = (("xbox", "beavercreek"), ("pc", "icefields"))

PICKUP_FLAG_PRESENT = 1 << 0
PICKUP_FLAG_POWERUP = 1 << 1
PICKUP_FLAG_HALF_TRANS = 1 << 2
PICKUP_FLAG_GRENADE = 1 << 3

# Big-endian header (32 B):
# magic(4s), version(H), slot_count(H), xbox_slab_bytes(I), pc_slab_bytes(I),
# xbox_slab_offset(I), pc_slab_offset(I), file_bytes(I), crc32(I)
PICKUPS_HEADER = struct.Struct(">4s2H6I")
# Big-endian per-(edition, slot) entry (24 B):
# width(B), height(B), frame_count(B), flags(B), clut_div8(H), pix_div8(H),
# world_w_q16(i), world_h_q16(i), anchor_x_q16(i), anchor_y_q16(i)
PICKUPS_ENTRY = struct.Struct(">4B2H4i")
PICKUPS_TABLE_OFFSET = PICKUPS_HEADER.size
PICKUPS_TABLE_BYTES = 2 * PICKUPS_SLOTS * PICKUPS_ENTRY.size
PICKUPS_SLAB_START = (PICKUPS_TABLE_OFFSET + PICKUPS_TABLE_BYTES + 31) & ~31

assert PICKUPS_HEADER.size == 32
assert PICKUPS_ENTRY.size == 24
assert PICKUPS_SLAB_START == 768

# Authoritative 15-slot map pickup inventory:
# (slot, name, tag_group, tag_path, dst_w, dst_h, frames, base_flags, optional_on_xbox)
PICKUP_SPECS = (
    (0, "pistol", "weap", "weapons\\pistol\\pistol", 24, 24, 1, 0, False),
    (1, "assault rifle", "weap", "weapons\\assault rifle\\assault rifle", 40, 24, 1, 0, False),
    (2, "sniper rifle", "weap", "weapons\\sniper rifle\\sniper rifle", 40, 24, 1, 0, False),
    (3, "rocket launcher", "weap", "weapons\\rocket launcher\\rocket launcher", 40, 24, 1, 0, False),
    (4, "needler", "weap", "weapons\\needler\\needler", 24, 24, 1, 0, False),
    (5, "plasma rifle", "weap", "weapons\\plasma rifle\\plasma rifle", 40, 24, 1, 0, False),
    (6, "shotgun", "weap", "weapons\\shotgun\\shotgun", 40, 24, 1, 0, False),
    (7, "plasma pistol", "weap", "weapons\\plasma pistol\\plasma pistol", 24, 24, 1, 0, False),
    (8, "plasma_cannon", "weap", "weapons\\plasma_cannon\\plasma_cannon", 40, 24, 1, 0, True),
    (9, "flamethrower", "weap", "weapons\\flamethrower\\flamethrower", 40, 24, 1, 0, False),
    (10, "frag grenade", "eqip", "weapons\\frag grenade\\frag grenade", 16, 16, 1, PICKUP_FLAG_GRENADE, False),
    (11, "plasma grenade", "eqip", "weapons\\plasma grenade\\plasma grenade", 16, 16, 1, PICKUP_FLAG_GRENADE, False),
    (12, "health pack", "eqip", "powerups\\health pack", 24, 24, 1, 0, False),
    (13, "overshield", "eqip", "powerups\\over shield", 32, 32, 4, PICKUP_FLAG_POWERUP, False),
    (
        14,
        "active camo",
        "eqip",
        "powerups\\active camouflage",
        32,
        32,
        4,
        PICKUP_FLAG_POWERUP | PICKUP_FLAG_HALF_TRANS,
        False,
    ),
)

_POWERUP_YAWS_DEG = (0.0, 45.0, 90.0, 135.0)
_VALID_DIMS = frozenset(((16, 16), (24, 24), (32, 32), (40, 24)))


@dataclass(frozen=True)
class PickupSlotData:
    """One cooked (or intentionally absent) pickup slot for a single edition."""

    slot: int
    width: int
    height: int
    frame_count: int
    flags: int
    clut: bytes
    pixels: bytes
    world_w_q16: int
    world_h_q16: int
    anchor_x_q16: int
    anchor_y_q16: int


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _crc32(data):
    return zlib.crc32(data) & 0xFFFFFFFF


def _valid_pickup_dims(width, height):
    if any(isinstance(v, bool) or not isinstance(v, int) for v in (width, height)):
        return False
    return (width, height) in _VALID_DIMS and ((width * height) // 2) % 32 == 0


def _unit(v):
    length = math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])
    return (v[0] / length, v[1] / length, v[2] / length) if length > 1e-9 else (0.0, 0.0, 1.0)


def _rot_x(a):
    c, s = math.cos(a), math.sin(a)
    return ((1.0, 0.0, 0.0), (0.0, c, -s), (0.0, s, c))


def _rot_y(a):
    c, s = math.cos(a), math.sin(a)
    return ((c, 0.0, s), (0.0, 1.0, 0.0), (-s, 0.0, c))


def _rot_z(a):
    c, s = math.cos(a), math.sin(a)
    return ((c, -s, 0.0), (s, c, 0.0), (0.0, 0.0, 1.0))


def _mat_mul(a, b):
    return tuple(
        tuple(sum(a[i][k] * b[k][j] for k in range(3)) for j in range(3))
        for i in range(3)
    )


def _soso_extra_maps(materials, reader, definitions, shader_datum):
    """Extract owned multipurpose self-illum/specular parameters from a soso shader."""
    node = materials.nodes.get(shader_datum)
    if not node or node["class"] != "soso":
        return None, None
    layout = fields(definitions, node["structure"])
    source = reader.read(node["address"], definitions.size(node["structure"]))
    mp_tex = None
    if (shader_datum, "/multipurpose map") in materials.edges:
        mp_bm = materials.bitmap(materials.edges[shader_datum, "/multipurpose map"])
        if mp_bm is not None:
            mp_tex = _Texture(mp_bm[0], mp_bm[1], mp_bm[2], False, (1.0, 1.0), {})
    lo = struct.unpack_from("<3f", source, layout["animation color lower bound"][0])
    hi = struct.unpack_from("<3f", source, layout["animation color upper bound"][0])
    illum = None
    if any(0.0 < c <= 1.0 for c in hi) and all(math.isfinite(c) and 0.0 <= c <= 1.0 for c in hi):
        illum = hi
    elif any(0.0 < c <= 1.0 for c in lo) and all(math.isfinite(c) and 0.0 <= c <= 1.0 for c in lo):
        illum = lo
    return mp_tex, illum


class _LitPickupMaterial:
    """Directional + rim + owned self-illumination shading wrapper around _Texture."""

    _KEY_DIR = _unit((-0.55, 0.55, 0.63))
    _FILL_DIR = _unit((-0.40, -0.60, 0.35))

    def __init__(self, tex, *, mp_tex=None, illum_rgb=None, lift=1.18, ambient=0.52, spec_gain=0.38):
        self.tex = tex
        self.mp_tex = mp_tex
        self.illum_rgb = illum_rgb
        self.lift = lift
        self.ambient = ambient
        self.spec_gain = spec_gain
        self.evidence = tex.evidence
        self.uv_scale = tex.uv_scale

    def color(self, u, v):
        return self.shade(u, v, (-1.0, 0.0, 0.5), (1.0, 0.0, 0.0))

    def shade(self, u, v, normal, ray):
        r, g, b, a = self.tex.sample(u, v)
        if self.tex.alpha_test and a <= 127:
            return 0
        nx, ny, nz = _unit(normal) if normal else (-1.0, 0.0, 0.3)
        vx, vy, vz = _unit((-ray[0], -ray[1], -ray[2]))
        ndotl = max(0.0, nx * self._KEY_DIR[0] + ny * self._KEY_DIR[1] + nz * self._KEY_DIR[2])
        ndotf = max(0.0, nx * self._FILL_DIR[0] + ny * self._FILL_DIR[1] + nz * self._FILL_DIR[2])
        ndotv = max(0.0, abs(nx * vx + ny * vy + nz * vz))
        rim = (1.0 - ndotv) ** 2

        hx, hy, hz = _unit((self._KEY_DIR[0] + vx, self._KEY_DIR[1] + vy, self._KEY_DIR[2] + vz))
        spec_pow = max(0.0, nx * hx + ny * hy + nz * hz) ** 10
        spec_mask = 0.55
        illum_mask = 0.0
        if self.mp_tex is not None:
            mr, mg, mb, _ = self.mp_tex.sample(u, v)
            spec_mask = 0.25 + 0.75 * (mb / 255.0)
            illum_mask = mg / 255.0

        diffuse = self.ambient + 0.62 * ndotl + 0.22 * ndotf
        spec = self.spec_gain * spec_mask * spec_pow * 255.0
        rim_boost = 0.26 * rim * 255.0

        rr = r * diffuse * self.lift + spec + rim_boost * 0.45
        gg = g * diffuse * self.lift + spec + rim_boost * 0.48
        bb = b * diffuse * self.lift + spec + rim_boost * 0.52

        if illum_mask > 0.01 and self.illum_rgb is not None:
            ir, ig, ib = self.illum_rgb
            rr = max(rr, min(255.0, r + illum_mask * ir * 255.0 * 1.15))
            gg = max(gg, min(255.0, g + illum_mask * ig * 255.0 * 1.15))
            bb = max(bb, min(255.0, b + illum_mask * ib * 255.0 * 1.15))

        c = rgb555(min(255, int(round(rr))), min(255, int(round(gg))), min(255, int(round(bb))))
        return c if (c & 0x7FFF) else (0x8000 | (1 << 10) | (1 << 5) | 1)


class _MeterPickupMaterial:
    """Owned ShaderTransparentMeter (smet) material using its map + gradient color."""

    def __init__(self, tex, tint_rgb, evidence):
        self.tex = tex
        self.tint_rgb = tint_rgb
        self.evidence = evidence
        self.uv_scale = (1.0, 1.0)

    def color(self, u, v):
        return self.shade(u, v, (-1.0, 0.0, 0.0), (1.0, 0.0, 0.0))

    def shade(self, u, v, _normal, _ray):
        r, g, b, a = self.tex.sample(u, v)
        if a <= 32 and max(r, g, b) <= 16:
            return 0
        lum = max(r, g, b) / 255.0
        tr, tg, tb = self.tint_rgb
        rr = min(255, int(round((0.45 * r + 0.55 * lum * tr * 255.0) * 1.25)))
        gg = min(255, int(round((0.45 * g + 0.55 * lum * tg * 255.0) * 1.25)))
        bb = min(255, int(round((0.45 * b + 0.55 * lum * tb * 255.0) * 1.25)))
        c = rgb555(rr, gg, bb)
        return c if (c & 0x7FFF) else (0x8000 | (1 << 10) | (1 << 5) | 1)


class _PowerupGlassMaterial:
    """Wrapper around owned _GlassCrystalShader keeping glass translucent so inner powerup cores pop."""

    blend = "glass"

    def __init__(self, inner):
        self.inner = inner
        self.evidence = inner.evidence
        self.uv_scale = inner.uv_scale

    def shade_rgba(self, u, v, normal, ray):
        r, g, b, a = self.inner.shade_rgba(u, v, normal, ray)
        # Keep crystal facets crisp and tinted without washing out the glowing inner core.
        return int(r * 0.58), int(g * 0.62), int(b * 0.64), min(215, int(a * 0.85))


class _PickupCoreMaterial:
    """Owned sotr/scex/schi glowing core pass with exact ColorARGB decoding."""

    def __init__(self, maps, tint_rgb, blend_mode, evidence, *, use_map_rgb=False, gain=1.45):
        self.maps = maps
        self.tint_rgb = tint_rgb
        self.blend = blend_mode
        self.evidence = evidence
        self.uv_scale = (1.0, 1.0)
        self.use_map_rgb = use_map_rgb
        self.gain = gain

    def shade_rgba(self, u, v, _normal, _ray):
        if not self.maps:
            return 0, 0, 0, 0
        if self.use_map_rgb:
            # PC scex/schi maps encode their authored plasma hue directly in the colored mask map.
            noise_mul = 1.0
            mr = mg = mb = 255.0
            alpha_f = 1.0
            for idx, tex in enumerate(self.maps):
                sr, sg, sb, sa = tex.sample(u, v)
                if idx == len(self.maps) - 1:
                    mr, mg, mb = float(sr), float(sg), float(sb)
                    alpha_f = max(sa / 255.0, max(sr, sg, sb) / 255.0)
                else:
                    lum = (sr + sg + sb) / (3.0 * 255.0)
                    noise_mul *= 0.65 + 0.55 * lum
            intensity = min(1.35, alpha_f * noise_mul * self.gain)
            if intensity <= 0.03:
                return 0, 0, 0, 0
            tr, tg, tb = self.tint_rgb
            rr = min(255, int(round(mr * tr * noise_mul * self.gain)))
            gg = min(255, int(round(mg * tg * noise_mul * self.gain)))
            bb = min(255, int(round(mb * tb * noise_mul * self.gain)))
            aa = min(255, int(round(min(1.0, intensity) * 255.0)))
            return rr, gg, bb, aa

        # Xbox sotr stages apply ColorARGB tint over owned shield noise + shield mask maps.
        intensity = 1.0
        for idx, tex in enumerate(self.maps):
            sr, sg, sb, sa = tex.sample(u, v)
            if idx == len(self.maps) - 1:
                intensity *= max(sa / 255.0, max(sr, sg, sb) / 255.0)
            else:
                lum = (sr + sg + sb) / (3.0 * 255.0)
                intensity *= 0.55 + 0.55 * lum
        if intensity <= 0.04:
            return 0, 0, 0, 0
        tr, tg, tb = self.tint_rgb
        glow = min(1.15, intensity * self.gain)
        rr = min(255, int(round(tr * 255.0 * glow)))
        gg = min(255, int(round(tg * 255.0 * glow)))
        bb = min(255, int(round(tb * 255.0 * glow)))
        aa = min(255, int(round(min(1.0, glow) * 255.0)))
        return rr, gg, bb, aa


def _bind_meter_shader(materials, reader, definitions, shader_datum):
    node = materials.nodes.get(shader_datum)
    if not node or node["class"] != "smet":
        return None
    if (shader_datum, "/map") not in materials.edges:
        return None
    bm_datum = materials.edges[shader_datum, "/map"]
    bm = materials.bitmap(bm_datum)
    if bm is None:
        return None
    layout = fields(definitions, node["structure"])
    source = reader.read(node["address"], definitions.size(node["structure"]))
    gmax = struct.unpack_from("<3f", source, layout["gradient max color"][0])
    gmin = struct.unpack_from("<3f", source, layout["gradient min color"][0])
    tint = gmax if any(0.0 < c <= 1.0 for c in gmax) else (gmin if any(0.0 < c <= 1.0 for c in gmin) else (0.3, 0.85, 1.0))
    tex = _Texture(bm[0], bm[1], bm[2], False, (1.0, 1.0), {"two_sided": False})
    ev = {
        "shader_datum": shader_datum,
        "shader_class": "smet",
        "bitmap_datum": bm_datum,
        "rgba_sha256": bm[3],
        "two_sided": False,
    }
    return _MeterPickupMaterial(tex, tint, ev)


def _bind_translucent_pickup_shader(materials, reader, definitions, shader_datum, *, xbox, is_powerup):
    """Bind sgla/sotr/scex/schi shaders with faithful ColorARGB and PC scex tinting."""
    node = materials.nodes.get(shader_datum)
    if not node:
        return None
    cls = node["class"]
    if cls == "sgla":
        glass, _ = materials.crystal_shader(shader_datum, xbox=xbox)
        if glass is not None and is_powerup:
            return _PowerupGlassMaterial(glass)
        return glass
    if cls not in ("sotr", "scex", "schi"):
        return None

    layout = fields(definitions, node["structure"])
    source = reader.read(node["address"], definitions.size(node["structure"]))
    flag_name = {
        "sotr": "shader transparent generic flags",
        "scex": "shader transparent chicago extended flags",
        "schi": "shader transparent chicago flags",
    }[cls]
    flags = struct.unpack_from("<B", source, layout[flag_name][0])[0]
    blend_fn = struct.unpack_from("<H", source, layout["framebuffer blend function"][0])[0]
    blend_mode = "add" if blend_fn == 3 else "glass"

    group = "maps 4 stage" if cls == "scex" else "maps"
    map_edges = sorted(
        (field, to)
        for (fr, field), to in materials.edges.items()
        if fr == shader_datum and field.startswith(f"/{group}[") and field.endswith("/map")
    )
    if not map_edges and cls == "scex":
        map_edges = sorted(
            (field, to)
            for (fr, field), to in materials.edges.items()
            if fr == shader_datum and field.startswith("/maps 2 stage[") and field.endswith("/map")
        )
    textures = []
    seen = set()
    map_trace = []
    for field, bm_datum in map_edges:
        if bm_datum in seen:
            continue
        bm = materials.bitmap(bm_datum)
        if bm is None:
            continue
        w, h, rgba, sha = bm
        if not any(rgba[c] for i in range(0, len(rgba), 4) for c in (i, i + 1, i + 2)):
            continue
        seen.add(bm_datum)
        textures.append(_Texture(w, h, rgba, False, (1.0, 1.0), {}))
        map_trace.append({"field": field, "datum": bm_datum, "rgba_sha256": sha})
    if not textures:
        return None

    use_map_rgb = False
    tint_rgb = (1.0, 1.0, 1.0)
    if cls == "sotr" and "stages" in layout:
        st_off, st_field = layout["stages"]
        stride = definitions.size(st_field.struct)
        st_count, st_ptr = reader.block(node["address"] + st_off, stride, maximum=16)
        st_lay = fields(definitions, st_field.struct)
        # Halo CE ColorARGB stores (A, R, G, B) as 4 little-endian floats.
        chosen = None
        for idx in range(st_count - 1, -1, -1):
            sraw = reader.read(st_ptr + idx * stride, stride)
            lo_argb = struct.unpack_from("<4f", sraw, st_lay["color0 animation lower bound"][0])
            hi_argb = struct.unpack_from("<4f", sraw, st_lay["color0 animation upper bound"][0])
            lo_rgb = lo_argb[1:4]
            hi_rgb = hi_argb[1:4]
            if all(math.isfinite(c) and 0.0 <= c <= 1.0 for c in lo_rgb) and any(c > 0.02 for c in lo_rgb):
                # Prefer the chromatic stage color (e.g. stage[6] red for Overshield, cyan-blue for Active Camo).
                if lo_rgb != (1.0, 1.0, 1.0):
                    # Preserve rich authored chromatic hue without saturating to flat white under additive blend.
                    peak = max(lo_rgb)
                    if peak > 0.02:
                        chosen = tuple(min(1.0, c / peak) for c in lo_rgb)
                    else:
                        chosen = lo_rgb
                    break
                if chosen is None:
                    chosen = lo_rgb
        if chosen is not None:
            tint_rgb = chosen
    elif cls in ("scex", "schi"):
        # Check whether the final map bitmap already carries chromatic RGB (PC powerups / Needler / lights).
        last_tex = textures[-1]
        max_spread = 0
        for i in range(0, len(last_tex.rgba), 4):
            r, g, b, a = last_tex.rgba[i], last_tex.rgba[i + 1], last_tex.rgba[i + 2], last_tex.rgba[i + 3]
            if a > 32:
                spread = max(r, g, b) - min(r, g, b)
                if spread > max_spread:
                    max_spread = spread
        if max_spread >= 24:
            use_map_rgb = True
            tint_rgb = (1.0, 1.0, 1.0)
        else:
            # Companion soso tint fallback for grayscale schi masks (e.g. Needler luminous 3p).
            prefix = node["name"].rsplit("\\", 1)[0] + "\\" if "\\" in node["name"] else ""
            for sib in materials.nodes.values():
                if sib["class"] == "soso" and sib["name"].startswith(prefix):
                    s_lay = fields(definitions, sib["structure"])
                    s_raw = reader.read(sib["address"], definitions.size(sib["structure"]))
                    up = struct.unpack_from("<3f", s_raw, s_lay["animation color upper bound"][0])
                    if all(math.isfinite(c) and 0.0 <= c <= 1.0 for c in up) and any(c > 0.0 for c in up):
                        tint_rgb = up
                        break

    # Keep powerup inner cores additive so they shine through the sgla glass shell with rich saturated hue.
    gain = 1.65 if (is_powerup and use_map_rgb) else (0.92 if is_powerup else 1.35)
    ev = {
        "shader_datum": shader_datum,
        "shader_class": cls,
        "two_sided": bool(flags & 4) or is_powerup,
        "blend": blend_mode,
        "tint": [round(c, 4) for c in tint_rgb],
        "maps": map_trace,
    }
    return _PickupCoreMaterial(tuple(textures), tint_rgb, blend_mode, ev, use_map_rgb=use_map_rgb, gain=gain)


def _extract_model_triangles(row, materials, reader, definitions, *, slot, xbox, check):
    """Extract opaque + translucent triangles and aligned 3D bounds from one owned mod2."""
    values = row["data"]["values"]
    _, inv_bind = model_bind(row)
    # Flamethrower's root node carries a ~55 deg bind pitch; inv_bind[0] aligns its barrel horizontally along +X.
    align_transform = inv_bind[0] if slot == 9 else None

    is_powerup = slot in (13, 14)
    is_health = slot == 12
    is_grenade = slot in (10, 11)
    lift = 1.12 if is_health else (1.34 if is_grenade else 1.48)
    ambient = 0.66 if is_health else (0.60 if is_grenade else 0.64)
    spec_gain = 0.24 if is_health else 0.52

    opaque_tris = []
    translucent_tris = []
    shader_trace = {}
    xs, ys, zs = [], [], []

    selected = {region["values"]["permutations"][0]["values"]["super high"] for region in values["regions"]}
    for geom_idx in sorted(selected):
        for part in values["geometries"][geom_idx]["values"]["parts"]:
            check()
            source = part["payload"]
            sh_datum = values["shaders"][part["values"]["shader index"]]["values"]["shader"]["datum"]
            sh_tag = reader.tag(sh_datum)
            tex, _ = materials.shader(sh_datum)
            mat = None
            is_trans = False
            if tex is not None:
                mp_tex, illum = _soso_extra_maps(materials, reader, definitions, sh_datum)
                mat = _LitPickupMaterial(tex, mp_tex=mp_tex, illum_rgb=illum, lift=lift, ambient=ambient, spec_gain=spec_gain)
                uv_scale = (values["base map u scale"] * tex.uv_scale[0], values["base map v scale"] * tex.uv_scale[1])
                shader_trace[sh_datum] = {"shader": sh_tag.name if sh_tag else "", **tex.evidence}
            else:
                meter = _bind_meter_shader(materials, reader, definitions, sh_datum)
                if meter is not None:
                    mat = meter
                    uv_scale = (values["base map u scale"], values["base map v scale"])
                    shader_trace[sh_datum] = {"shader": sh_tag.name if sh_tag else "", **meter.evidence}
                else:
                    crys = _bind_translucent_pickup_shader(
                        materials, reader, definitions, sh_datum, xbox=xbox, is_powerup=is_powerup
                    )
                    if crys is not None:
                        mat = crys
                        is_trans = True
                        uv_scale = (
                            values["base map u scale"] * crys.uv_scale[0],
                            values["base map v scale"] * crys.uv_scale[1],
                        )
                        shader_trace[sh_datum] = {"shader": sh_tag.name if sh_tag else "", **crys.evidence}
            if mat is None:
                # Alpha-blended decal overlays without base opaque pass are omitted cleanly.
                continue

            verts = []
            for v in source["vertices"]:
                pos = point(align_transform, v["position"]) if align_transform is not None else v["position"]
                raw_nrm = source_frame(v)[0]
                nrm = vector(align_transform[0], raw_nrm) if align_transform is not None else raw_nrm
                xs.append(pos[0])
                ys.append(pos[1])
                zs.append(pos[2])
                verts.append((pos[0], pos[1], pos[2], v["uv"][0] * uv_scale[0], v["uv"][1] * uv_scale[1], nrm[0], nrm[1], nrm[2]))

            strip = source["indices"]
            target_list = translucent_tris if is_trans else opaque_tris
            for idx, (a, b, c) in enumerate(zip(strip, strip[1:], strip[2:])):
                if len({a, b, c}) == 3:
                    tri = (verts[b], verts[a], verts[c]) if (idx & 1) else (verts[a], verts[b], verts[c])
                    target_list.append((tri, mat))

    if not xs:
        raise SourceError("MISSING_SOURCE", f"Pickup slot {slot} produced zero renderable vertices")
    bounds = (
        (min(xs), max(xs)),
        (min(ys), max(ys)),
        (min(zs), max(zs)),
    )
    return opaque_tris, translucent_tris, bounds, list(shader_trace.values())


def _camera_rotation(slot, yaw_deg):
    """Return a clean 3x3 view rotation matrix placing the pickup facing the camera (+X depth, +Y left, +Z up)."""
    if slot == 12:
        # Health Pack: negative Y pitch tilts the +Z top lid (white case + crisp red cross) toward the camera!
        return _mat_mul(_rot_y(math.radians(-52.0)), _rot_z(math.radians(20.0)))
    if slot in (13, 14):
        # Overshield & Active Camo: 4 spinning yaw angles at subtle 14 deg top-down perspective.
        return _mat_mul(_rot_y(math.radians(-14.0)), _rot_z(math.radians(yaw_deg + 15.0)))
    if slot in (10, 11):
        # Grenades: crisp 3/4 front-top view showing metallic body / glowing blue plasma light.
        return _mat_mul(_rot_y(math.radians(-16.0)), _rot_z(math.radians(-32.0)))
    # All 10 weapons: readable side / subtle 3/4 profile from slightly above (barrel pointing right).
    return _mat_mul(_rot_y(math.radians(-10.0)), _rot_z(math.radians(-76.0)))


def _render_frame_rgb555(opaque_tris, translucent_tris, bounds, *, slot, yaw_deg, dst_w, dst_h, check):
    """Render one high-res supersampled frame via _Raster and box-downsample to (dst_w, dst_h) RGB555."""
    (x0, x1), (y0, y1), (z0, z1) = bounds
    cx, cy, cz = (x0 + x1) * 0.5, (y0 + y1) * 0.5, (z0 + z1) * 0.5
    rot = _camera_rotation(slot, yaw_deg)

    # Measure rotated extents to frame tightly with comfortable perspective.
    corners = [(x - cx, y - cy, z - cz) for x in (x0, x1) for y in (y0, y1) for z in (z0, z1)]
    rcorners = [vector(rot, c) for c in corners]
    half_d = max(abs(p[0]) for p in rcorners)
    half_w = max(abs(p[1]) for p in rcorners)
    half_h = max(abs(p[2]) for p in rcorners)
    radius = max(0.01, math.sqrt(half_d * half_d + half_w * half_w + half_h * half_h))

    # Choose camera distance so the object fills ~75% of _Raster(224) with mild natural perspective.
    raster = _Raster(224)
    target_px = 148.0
    cam_dist = max(radius * 4.2, (max(half_w, half_h) * 2.0 * raster.focal) / target_px + half_d)

    def xform(tri):
        out = []
        for vx, vy, vz, u, v, nx, ny, nz in tri:
            rx, ry, rz = vector(rot, (vx - cx, vy - cy, vz - cz))
            rnx, rny, rnz = vector(rot, (nx, ny, nz))
            out.append((cam_dist + rx, ry, rz, u, v, rnx, rny, rnz))
        return out

    for tri, mat in opaque_tris:
        check()
        raster.triangle(xform(tri), mat)
    if translucent_tris:
        check()
        raster.paint_translucent([(xform(tri), mat) for tri, mat in translucent_tris])

    # Find tight non-zero pixel bounds in the supersampled 320x224 buffer.
    rw, rh = raster.width, raster.height
    pixels = raster.pixels
    min_x, max_x = rw, -1
    min_y, max_y = rh, -1
    for py in range(rh):
        row_off = py * rw
        for px in range(rw):
            if pixels[row_off + px]:
                if px < min_x:
                    min_x = px
                if px > max_x:
                    max_x = px
                if py < min_y:
                    min_y = py
                if py > max_y:
                    max_y = py
    if max_x < min_x or max_y < min_y:
        raise SourceError("INTEGRITY", f"Pickup slot {slot} rendered with zero visible pixels")

    src_w = max_x - min_x + 1
    src_h = max_y - min_y + 1
    # Aspect-preserving fit inside (dst_w, dst_h) with 1px breathing room on >=24px sprites.
    pad = 1 if min(dst_w, dst_h) >= 24 else 0
    avail_w = dst_w - 2 * pad
    avail_h = dst_h - 2 * pad
    scale = min(avail_w / float(src_w), avail_h / float(src_h))
    fit_w = max(1, min(avail_w, int(round(src_w * scale))))
    fit_h = max(1, min(avail_h, int(round(src_h * scale))))
    off_x = (dst_w - fit_w) // 2
    # Bottom-align inside the frame with pad safety margin to eliminate bottom transparent lift.
    off_y = dst_h - pad - fit_h

    out = [0] * (dst_w * dst_h)
    opaque_count = 0
    for dy in range(fit_h):
        sy0 = min_y + (dy * src_h) / float(fit_h)
        sy1 = min_y + ((dy + 1) * src_h) / float(fit_h)
        iy0 = max(min_y, int(math.floor(sy0)))
        iy1 = min(max_y + 1, max(iy0 + 1, int(math.ceil(sy1))))
        for dx in range(fit_w):
            sx0 = min_x + (dx * src_w) / float(fit_w)
            sx1 = min_x + ((dx + 1) * src_w) / float(fit_w)
            ix0 = max(min_x, int(math.floor(sx0)))
            ix1 = min(max_x + 1, max(ix0 + 1, int(math.ceil(sx1))))
            ra = ga = ba = 0
            cov = 0
            total = 0
            for sy in range(iy0, iy1):
                ro = sy * rw
                for sx in range(ix0, ix1):
                    total += 1
                    p = pixels[ro + sx]
                    if p:
                        cov += 1
                        ra += (p & 31) * 255 // 31
                        ga += ((p >> 5) & 31) * 255 // 31
                        ba += ((p >> 10) & 31) * 255 // 31
            # Coverage threshold keeps crisp weapon silhouettes without thin barrel dropouts.
            if cov * 10 >= total * 3:
                c = rgb555(ra // cov, ga // cov, ba // cov)
                if (c & 0x7FFF) == 0:
                    c = 0x8000 | (1 << 10) | (1 << 5) | 1
                out[(off_y + dy) * dst_w + (off_x + dx)] = c
                opaque_count += 1
    if opaque_count == 0:
        raise SourceError("INTEGRITY", f"Downsampled pickup slot {slot} has zero visible pixels")
    return out


def _measure_opaque_bounds(decoded_frames, dst_w, dst_h, frames):
    """Measure exact (min_x, max_x, min_y, max_y) of opaque pixels across all frames of a slot."""
    min_x, max_x = dst_w, -1
    min_y, max_y = dst_h, -1
    frame_len = dst_w * dst_h
    for f in range(frames):
        base = f * frame_len
        for py in range(dst_h):
            row_off = base + py * dst_w
            for px in range(dst_w):
                if decoded_frames[row_off + px] & 0x8000:
                    if px < min_x:
                        min_x = px
                    if px > max_x:
                        max_x = px
                    if py < min_y:
                        min_y = py
                    if py > max_y:
                        max_y = py
    if max_x < min_x or max_y < min_y:
        raise SourceError("INTEGRITY", "Cooked pickup slot has zero opaque pixels")
    return min_x, max_x, min_y, max_y


def _world_extent_for_slot(slot, dst_w, dst_h, bounds, opaque_bounds=None):
    """Derive retail-proportional Q16.16 display dimensions and exact pixel-grounded anchors."""
    (x0, x1), (y0, y1), (z0, z1) = bounds
    span = max(x1 - x0, y1 - y0, z1 - z0)
    if slot in (10, 11):
        # Grenades: readable on 320x224 without oversizing (~0.18-0.20 wu)
        world_w = max(0.18, min(0.22, 0.14 + span * 0.80))
    elif slot == 12:
        # Health Pack: ~0.24 wu (retail 0.200 wu)
        world_w = max(0.22, min(0.28, span * 1.20))
    elif slot in (13, 14):
        # Overshield (~0.28 wu, retail 0.238) & Active Camo (~0.33 wu, retail 0.308)
        world_w = max(0.26, min(0.35, 0.11 + span * 0.72))
    elif dst_w == 24:
        # Compact weapons (Pistol, Needler, Plasma Pistol)
        world_w = max(0.24, min(0.32, 0.20 + span * 0.45))
    else:
        # Long weapons (AR, Sniper, Rocket, Plasma Rifle, Shotgun ~0.42 wu, Fuel Rod, Flamethrower)
        world_w = max(0.34, min(0.54, 0.25 + span * 0.44))
    world_h = world_w * (dst_h / float(dst_w))
    w_q16 = fixed(world_w)
    h_q16 = fixed(world_h)
    if opaque_bounds is not None:
        px_min_x, px_max_x, _px_min_y, px_max_y = opaque_bounds
        ax_q16 = int(round(world_w * (((px_min_x + px_max_x + 1.0) * 0.5) / float(dst_w)) * 65536.0))
        ay_q16 = int(round(world_h * ((px_max_y + 1.0) / float(dst_h)) * 65536.0))
        ax_q16 = max(0, min(w_q16, ax_q16))
        ay_q16 = max(0, min(h_q16, ay_q16))
    else:
        ax_q16 = w_q16 // 2
        ay_q16 = h_q16
    return w_q16, h_q16, ax_q16, ay_q16


def encode_pickup_bank(editions_slots):
    """Encode 2 editions (Xbox, PC) x 15 pickup slots into ``PICKUPS.HCP`` (``"HCPU"`` v1)."""
    if len(editions_slots) != 2:
        raise SourceError("INVALID_ARGUMENT", "PICKUPS.HCP requires exactly 2 editions (Xbox and PC)")
    entries_buf = bytearray()
    slabs = []
    slab_sizes = []

    for ed_idx, ed_slots in enumerate(editions_slots):
        if len(ed_slots) != PICKUPS_SLOTS:
            raise SourceError("INVALID_ARGUMENT", f"Edition {ed_idx} must contain exactly {PICKUPS_SLOTS} slots")
        slab = bytearray()
        for slot_idx, item in enumerate(ed_slots):
            if item.slot != slot_idx:
                raise SourceError("INVALID_ARGUMENT", f"Edition {ed_idx} slot index mismatch at {slot_idx}")
            present = bool(item.flags & PICKUP_FLAG_PRESENT)
            if not present:
                if item.frame_count != 0 or item.clut or item.pixels:
                    raise SourceError("INVALID_ARGUMENT", f"Absent slot {slot_idx} must carry zero payload")
                entries_buf.extend(PICKUPS_ENTRY.pack(0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
                continue
            if not _valid_pickup_dims(item.width, item.height):
                raise SourceError("INVALID_ARGUMENT", f"Slot {slot_idx} invalid dimensions {item.width}x{item.height}")
            if item.frame_count not in (1, 4):
                raise SourceError("INVALID_ARGUMENT", f"Slot {slot_idx} invalid frame_count {item.frame_count}")
            frame_bytes = (item.width * item.height) // 2
            if len(item.clut) != PICKUPS_CLUT_BYTES or len(item.pixels) != frame_bytes * item.frame_count:
                raise SourceError("INTEGRITY", f"Slot {slot_idx} CLUT or pixel payload length mismatch")
            if (
                item.world_w_q16 <= 0
                or item.world_h_q16 <= 0
                or not (0 <= item.anchor_x_q16 <= item.world_w_q16)
                or not (0 <= item.anchor_y_q16 <= item.world_h_q16)
            ):
                raise SourceError("INVALID_ARGUMENT", f"Slot {slot_idx} world extent out of bounds")
            # 32-byte alignment guaranteed before CLUT and pixels.
            if len(slab) & 31:
                slab.extend(bytes((-len(slab)) & 31))
            clut_off = len(slab)
            slab.extend(item.clut)
            pix_off = len(slab)
            slab.extend(item.pixels)
            entries_buf.extend(
                PICKUPS_ENTRY.pack(
                    item.width,
                    item.height,
                    item.frame_count,
                    item.flags,
                    clut_off // 8,
                    pix_off // 8,
                    item.world_w_q16,
                    item.world_h_q16,
                    item.anchor_x_q16,
                    item.anchor_y_q16,
                )
            )
        pad_len = (-len(slab)) % PICKUPS_SLAB_ROW_BYTES
        if pad_len:
            slab.extend(bytes(pad_len))
        if not (PICKUPS_SLAB_ROW_BYTES <= len(slab) <= PICKUPS_MAX_VRAM_BYTES):
            raise SourceError(
                "CAPACITY",
                f"Edition {ed_idx} pickup VRAM slab ({len(slab)} B) exceeds {PICKUPS_MAX_VRAM_BYTES} B budget",
            )
        slabs.append(bytes(slab))
        slab_sizes.append(len(slab))

    table_pad = bytes(PICKUPS_SLAB_START - (PICKUPS_HEADER.size + len(entries_buf)))
    xbox_slab_offset = PICKUPS_SLAB_START
    pc_slab_offset = xbox_slab_offset + slab_sizes[0]
    payload = bytes(entries_buf) + table_pad + slabs[0] + slabs[1]
    file_bytes = PICKUPS_HEADER.size + len(payload)
    crc = _crc32(payload)
    header = PICKUPS_HEADER.pack(
        PICKUPS_MAGIC,
        PICKUPS_VERSION,
        PICKUPS_SLOTS,
        slab_sizes[0],
        slab_sizes[1],
        xbox_slab_offset,
        pc_slab_offset,
        file_bytes,
        crc,
    )
    return header + payload


def validate_pickup_bank(data):
    """Validate ``PICKUPS.HCP`` against every invariant enforced by ``pickup_layer.c``."""
    if not isinstance(data, (bytes, bytearray)) or len(data) < PICKUPS_SLAB_START:
        raise SourceError("INTEGRITY", "PICKUPS.HCP shorter than header + slot table")
    (
        magic,
        version,
        slot_count,
        xbox_slab_bytes,
        pc_slab_bytes,
        xbox_slab_offset,
        pc_slab_offset,
        file_bytes,
        crc,
    ) = PICKUPS_HEADER.unpack_from(data, 0)
    if magic != PICKUPS_MAGIC or version != PICKUPS_VERSION or slot_count != PICKUPS_SLOTS:
        raise SourceError("INTEGRITY", "PICKUPS.HCP magic, version, or slot_count mismatch")
    for name, sz in (("xbox", xbox_slab_bytes), ("pc", pc_slab_bytes)):
        if not (PICKUPS_SLAB_ROW_BYTES <= sz <= PICKUPS_MAX_VRAM_BYTES) or (sz % PICKUPS_SLAB_ROW_BYTES) != 0:
            raise SourceError("INTEGRITY", f"PICKUPS.HCP {name} slab size {sz} invalid or unaligned")
    if xbox_slab_offset != PICKUPS_SLAB_START or (xbox_slab_offset & 31):
        raise SourceError("INTEGRITY", "PICKUPS.HCP xbox slab offset invalid")
    if pc_slab_offset != xbox_slab_offset + xbox_slab_bytes or (pc_slab_offset & 31):
        raise SourceError("INTEGRITY", "PICKUPS.HCP pc slab offset invalid")
    if file_bytes != pc_slab_offset + pc_slab_bytes or file_bytes != len(data):
        raise SourceError("INTEGRITY", "PICKUPS.HCP file_bytes mismatch")
    if _crc32(data[PICKUPS_HEADER.size :]) != crc:
        raise SourceError("INTEGRITY", "PICKUPS.HCP CRC32 mismatch")

    ed_present = []
    pos = PICKUPS_TABLE_OFFSET
    slab_specs = ((xbox_slab_offset, xbox_slab_bytes), (pc_slab_offset, pc_slab_bytes))
    for ed_idx, (slab_off, slab_sz) in enumerate(slab_specs):
        present_slots = []
        for slot_idx in range(PICKUPS_SLOTS):
            w, h, frames, flags, c_div8, p_div8, ww, wh, ax, ay = PICKUPS_ENTRY.unpack_from(data, pos)
            pos += PICKUPS_ENTRY.size
            if not (flags & PICKUP_FLAG_PRESENT):
                if any((w, h, frames, flags, c_div8, p_div8, ww, wh, ax, ay)):
                    raise SourceError("INTEGRITY", f"Absent pickup slot {ed_idx}:{slot_idx} has nonzero fields")
                continue
            if not _valid_pickup_dims(w, h) or frames not in (1, 4):
                raise SourceError("INTEGRITY", f"Pickup slot {ed_idx}:{slot_idx} invalid dims/frames")
            if ww <= 0 or wh <= 0 or not (0 <= ax <= ww) or not (0 <= ay <= wh):
                raise SourceError("INTEGRITY", f"Pickup slot {ed_idx}:{slot_idx} invalid world extent")
            clut_off = c_div8 * 8
            pix_off = p_div8 * 8
            frame_bytes = (w * h) // 2
            if (
                (clut_off & 31)
                or (pix_off & 31)
                or clut_off + PICKUPS_CLUT_BYTES > slab_sz
                or pix_off + frames * frame_bytes > slab_sz
            ):
                raise SourceError("INTEGRITY", f"Pickup slot {ed_idx}:{slot_idx} slab offsets out of bounds")
            clut = data[slab_off + clut_off : slab_off + clut_off + PICKUPS_CLUT_BYTES]
            for f in range(frames):
                f_start = slab_off + pix_off + f * frame_bytes
                pix = data[f_start : f_start + frame_bytes]
                decoded = decode_clut4(clut + pix, width=w, height=h)
                if not any(px & 0x8000 for px in decoded):
                    raise SourceError("INTEGRITY", f"Pickup slot {ed_idx}:{slot_idx} frame {f} has zero opaque pixels")
            present_slots.append(slot_idx)
        ed_present.append(present_slots)

    return {
        "slot_count": slot_count,
        "xbox_slab_bytes": xbox_slab_bytes,
        "pc_slab_bytes": pc_slab_bytes,
        "file_bytes": file_bytes,
        "crc32": crc,
        "present_slots": {"xbox": ed_present[0], "pc": ed_present[1]},
        "jo_sprites_per_edition": 1,
    }


def render_pickup_preview_png(data, output_path, *, scale=4):
    """Write a compact grid contact-sheet PNG of all cooked Xbox & PC pickup frames."""
    validate_pickup_bank(data)
    _, _, _, _, _, xbox_off, pc_off, _, _ = PICKUPS_HEADER.unpack_from(data, 0)
    slab_specs = (("xbox", xbox_off), ("pc", pc_off))

    # 7 columns x 3 rows per edition = 21 tiles (13 static + 4 overshield + 4 camo).
    tile_w, tile_h = 44, 36
    cols, ed_rows = 7, 3
    img_w = cols * tile_w * scale
    img_h = 2 * ed_rows * tile_h * scale
    rgb = bytearray(img_w * img_h * 3)
    for y in range(img_h):
        ty = (y // (8 * scale)) & 1
        row_off = y * img_w * 3
        is_divider = y in (ed_rows * tile_h * scale - 1, ed_rows * tile_h * scale)
        for x in range(img_w):
            tx = (x // (8 * scale)) & 1
            bg = (180, 180, 200) if is_divider else ((26, 30, 38) if (tx ^ ty) else (36, 41, 50))
            o = row_off + x * 3
            rgb[o], rgb[o + 1], rgb[o + 2] = bg

    for ed_idx, (_, slab_off) in enumerate(slab_specs):
        tile_idx = 0
        for slot_idx in range(PICKUPS_SLOTS):
            ent_off = PICKUPS_TABLE_OFFSET + (ed_idx * PICKUPS_SLOTS + slot_idx) * PICKUPS_ENTRY.size
            w, h, frames, flags, c_div8, p_div8, *_ = PICKUPS_ENTRY.unpack_from(data, ent_off)
            if not (flags & PICKUP_FLAG_PRESENT):
                tile_idx += 1
                continue
            clut = data[slab_off + c_div8 * 8 : slab_off + c_div8 * 8 + PICKUPS_CLUT_BYTES]
            frame_bytes = (w * h) // 2
            for f in range(frames):
                pix = data[slab_off + p_div8 * 8 + f * frame_bytes : slab_off + p_div8 * 8 + (f + 1) * frame_bytes]
                decoded = decode_clut4(clut + pix, width=w, height=h)
                col = tile_idx % cols
                row = ed_idx * ed_rows + (tile_idx // cols)
                ox = col * tile_w + (tile_w - w) // 2
                oy = row * tile_h + (tile_h - h) // 2
                for py in range(h):
                    for px in range(w):
                        c555 = decoded[py * w + px]
                        if not c555:
                            continue
                        r8 = (c555 & 31) * 255 // 31
                        g8 = ((c555 >> 5) & 31) * 255 // 31
                        b8 = ((c555 >> 10) & 31) * 255 // 31
                        for sy in range(scale):
                            ro = ((oy + py) * scale + sy) * img_w * 3
                            for sx in range(scale):
                                o = ro + ((ox + px) * scale + sx) * 3
                                rgb[o], rgb[o + 1], rgb[o + 2] = r8, g8, b8
                tile_idx += 1

    # Encode minimal uncompressed-filter PNG via stdlib zlib (zero external deps).
    raw_scan = bytearray()
    stride = img_w * 3
    for y in range(img_h):
        raw_scan.append(0)
        raw_scan.extend(rgb[y * stride : (y + 1) * stride])

    def _chunk(ctype, payload):
        body = ctype + payload
        return struct.pack(">I", len(payload)) + body + struct.pack(">I", _crc32(body))

    png = (
        b"\x89PNG\r\n\x1a\n"
        + _chunk(b"IHDR", struct.pack(">2I5B", img_w, img_h, 8, 2, 0, 0, 0))
        + _chunk(b"IDAT", zlib.compress(bytes(raw_scan), 6))
        + _chunk(b"IEND", b"")
    )
    Path(output_path).write_bytes(png)
    return img_w, img_h


def _cook_edition_slots(reader, definitions, *, edition, resources, palette, check):
    """Cook all 15 pickup slots from one owned Xbox or PC cache."""
    is_xbox = edition == "xbox"
    tag_map = {(t.group_name, t.name): t for t in reader.tags}

    resolved = {}
    model_datums = set()
    for slot, name, grp, tpath, dst_w, dst_h, frames, base_flags, opt_xbox in PICKUP_SPECS:
        tag = tag_map.get((grp, tpath))
        if tag is None:
            if is_xbox and opt_xbox:
                resolved[slot] = None
                continue
            raise SourceError("MISSING_SOURCE", f"Required pickup tag {grp}:{tpath} absent in {edition}")
        struct_name = definitions.fourcc_struct(tag.group)
        model_off = fields(definitions, struct_name)["model"][0]
        model_datum = _dependency(reader, tag.address + model_off)
        model_tag = reader.tag(model_datum)
        if model_tag is None or model_tag.group_name not in ("mode", "mod2"):
            raise SourceError("MISSING_SOURCE", f"Pickup tag {grp}:{tpath} lacks a valid model dependency")
        resolved[slot] = (tag, model_tag)
        model_datums.add(model_datum)

    snapshot = extract_models(reader, definitions, model_datums=model_datums, cancel=check)
    material_pack = prepare_actor_materials(
        reader,
        definitions,
        snapshot,
        model_datums,
        resource_path=resources["path"] if resources else None,
        expected_resource_sha256=resources["sha256"] if resources else None,
        palette=palette,
        limits=PackLimits(bytes=MAX_PACK),
        cancel=check,
    )
    raw_pack = encode_pack(material_pack, limit=MAX_PACK)
    materials = _Materials(reader, definitions, raw_pack, inspect_pack(raw_pack, limit=MAX_PACK))
    models_by_datum = {row["datum"]: row for row in snapshot["models"]}

    slot_items = []
    slot_evidence = []
    for slot, name, grp, tpath, dst_w, dst_h, frames, base_flags, _ in PICKUP_SPECS:
        check()
        pair = resolved[slot]
        if pair is None:
            slot_items.append(PickupSlotData(slot, 0, 0, 0, 0, b"", b"", 0, 0, 0, 0))
            slot_evidence.append({"slot": slot, "name": name, "present": False})
            continue
        tag, model_tag = pair
        row = models_by_datum[model_tag.datum]
        opaque_tris, translucent_tris, bounds, shader_trace = _extract_model_triangles(
            row, materials, reader, definitions, slot=slot, xbox=is_xbox, check=check
        )
        yaws = _POWERUP_YAWS_DEG if frames == 4 else (0.0,)
        all_colors = []
        for yaw_deg in yaws:
            frame_rgb555 = _render_frame_rgb555(
                opaque_tris,
                translucent_tris,
                bounds,
                slot=slot,
                yaw_deg=yaw_deg,
                dst_w=dst_w,
                dst_h=dst_h,
                check=check,
            )
            all_colors.extend(frame_rgb555)

        # Quantize single-frame or 4-frame shared CLUT4 payload cleanly and verify round-trip.
        packed, decoded = encode_clut4(all_colors, width=dst_w, height=dst_h * frames)
        if decode_clut4(packed, width=dst_w, height=dst_h * frames) != decoded:
            raise SourceError("INTEGRITY", f"Pickup slot {slot} CLUT4 round-trip verification failed")
        clut = packed[:PICKUPS_CLUT_BYTES]
        pixels = packed[PICKUPS_CLUT_BYTES:]
        opaque_bounds = _measure_opaque_bounds(decoded, dst_w, dst_h, frames)
        w_q16, h_q16, ax_q16, ay_q16 = _world_extent_for_slot(
            slot, dst_w, dst_h, bounds, opaque_bounds=opaque_bounds
        )

        slot_items.append(
            PickupSlotData(
                slot=slot,
                width=dst_w,
                height=dst_h,
                frame_count=frames,
                flags=base_flags | PICKUP_FLAG_PRESENT,
                clut=clut,
                pixels=pixels,
                world_w_q16=w_q16,
                world_h_q16=h_q16,
                anchor_x_q16=ax_q16,
                anchor_y_q16=ay_q16,
            )
        )
        slot_evidence.append(
            {
                "slot": slot,
                "name": name,
                "present": True,
                "tag_class": grp,
                "tag_path": tag.name,
                "tag_datum": tag.datum,
                "model_path": model_tag.name,
                "model_datum": model_tag.datum,
                "model_sha256": row["retained_sha256"],
                "width": dst_w,
                "height": dst_h,
                "frames": frames,
                "flags": base_flags | PICKUP_FLAG_PRESENT,
                "model_bounds": [[round(a, 5), round(b, 5)] for a, b in bounds],
                "opaque_bounds_px": list(opaque_bounds),
                "world_extent_q16": [w_q16, h_q16, ax_q16, ay_q16],
                "clut_sha256": _sha(clut),
                "pixels_sha256": _sha(pixels),
                "shaders": shader_trace,
            }
        )

    return slot_items, slot_evidence, _sha(raw_pack)


def build_pickup_sprite_bundle(*, catalogue, definitions, output, palette, cancel=None, progress=None):
    """Build private retail-derived ``PICKUPS.HCP`` + ``MANIFEST.json`` for Xbox and PC."""
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR", "Pickup sprite output or staging already exists")
    budget = Budget(240, cancel, progress)

    def check():
        budget.check()
        return False

    pal = load_palette(palette)
    editions_slots = []
    editions_evidence = {}

    for edition, map_name in PICKUPS_SOURCES:
        budget.check(stage="cook-pickups", map=map_name)
        source = sources[f"{edition}:{map_name}"]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(
            source["path"], limits=ReadLimits(), cancel=check
        )
        if reader.sha256 != source["sha256"] or reader.header["name"] != map_name:
            raise SourceError("INTEGRITY", f"Pickup source cache {edition}:{map_name} differs from verified hash")
        pc_res = sources["pc:bitmaps"] if edition == "pc" else None
        slots, slot_ev, pack_sha = _cook_edition_slots(
            reader, definitions, edition=edition, resources=pc_res, palette=pal, check=check
        )
        editions_slots.append(slots)
        editions_evidence[edition] = {
            "map": map_name,
            "cache_sha256": reader.sha256,
            "material_pack_sha256": pack_sha,
            "slots": slot_ev,
        }

    bank = encode_pickup_bank(editions_slots)
    summary = validate_pickup_bank(bank)

    report = {
        "schema": PICKUPS_SCHEMA,
        "file": PICKUPS_FILENAME,
        "version": PICKUPS_VERSION,
        "bytes": len(bank),
        "sha256": _sha(bank),
        "crc32": summary["crc32"],
        "slot_count": summary["slot_count"],
        "vram_bytes": {
            "xbox": summary["xbox_slab_bytes"],
            "pc": summary["pc_slab_bytes"],
        },
        "jo_sprites_per_edition": summary["jo_sprites_per_edition"],
        "editions": editions_evidence,
        "cooker_sha256": _sha(Path(__file__).read_bytes()),
    }

    stage.mkdir(parents=True)
    manifest_bytes = (json.dumps(report, sort_keys=True, indent=2) + "\n").encode("utf-8")
    for filename, payload in ((PICKUPS_FILENAME, bank), ("MANIFEST.json", manifest_bytes)):
        path = stage / filename
        with path.open("xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        if path.read_bytes() != payload:
            raise SourceError("INTEGRITY", f"Pickup bundle file {filename} differs after write")

    budget.check()
    _private_output(target)
    stage.rename(target)
    return report

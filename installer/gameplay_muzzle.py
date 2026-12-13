"""Cook the unified 100% source-owned Saturn WEAPFX.HCS VDP1 CLUT4 atlas.

Outputs:
- ``WEAPFX.HCS`` (``"HCWF"`` v2, with v1 reader support) for ``target/saturn/muzzle_layer.c`` and 3P flashes
  in ``target/saturn/actor_layer.c``.

All pixel payloads, tints, and 3D marker anchors are derived strictly from verified
owned Xbox/PC Halo CE caches and ``WEAPON-FX.hsp``. Zero procedural or synthetic
artwork is emitted.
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
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .gameplay_effects import MAX_WEAPON_EFFECT_PACK
from .gameplay_proj_shield_fx import resample_rgba
from .gameplay_runtime import WEAPON_NAMES
from .gameplay_runtime_sprites import (
    HEIGHTS,
    SOURCES,
    VERTICAL_TANGENT,
    WIDTH,
    _find_fire_clip,
    _select_fire_frame,
    _sha,
    _source_rows,
)
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import load_palette
from .source_pack import inspect_pack
from .source_pose import compose, frame_transforms, matrix, model_bind, point
from .source_surface_cache import decode_clut4, encode_clut4, rgb555
from .xiso import _private_output

# Legacy constants retained for reference imports.
MUZZLE_PACK = "WEAPFX.HCS"
VARIANTS = 2
AR_VARIANTS = 4
MAX_PACK = 2 << 20
FLASH_WEAPONS = tuple(WEAPON_NAMES.index(name) for name in ("pistol", "assault rifle", "shotgun"))

# Unified VDP1 CLUT4 weapon FX atlas ("HCWF" v1).
WEAPFX_FILENAME = "WEAPFX.HCS"
WEAPFX_MAGIC = b"HCWF"
WEAPFX_VERSION = 1
WEAPFX_SCHEMA = "saturn-weap-fx-v1"
WEAPFX_WEAPONS = 10
WEAPFX_FLAMETHROWER = 9
WEAPFX_MAX_SPRITES = 32
WEAPFX_MAX_VRAM_BYTES = 28 * 1024
WEAPFX_CLUT_BYTES = 32
WEAPFX_SLAB_ROW_BYTES = 128

# Per-weapon CLUT4 atlas dimensions (Saturn 32-byte aligned; 24.0 KiB total/edition).
_WEAPON_FLASH_DIMS = (32, 64, 32, 48, 32, 48, 48, 48, 32, 0)
_WEAPON_FLASH_VARIANTS = (2, AR_VARIANTS, 2, 2, 2, 2, 2, 2, 2, 0)
# Owned effe forward offsets (+X along primary trigger barrel axis in world units).
_WEAPON_TRIGGER_FWD_OFFSETS = (0.025, 0.050, 0.013, 0.100, 0.050, 0.042, 0.025, 0.030, 0.035, 0.0)
_PP_CHARGE_FWD_OFFSET = 0.012

WEAPFX_HEADER = struct.Struct(">4s2H3I")
WEAPFX_SPRITE = struct.Struct(">4H")
WEAPFX_SLOTS = struct.Struct(">10B10B6B2x")
WEAPFX_ANCHOR = struct.Struct(">10h4B")
assert WEAPFX_HEADER.size == 20
assert WEAPFX_SPRITE.size == 8
assert WEAPFX_SLOTS.size == 28
assert WEAPFX_ANCHOR.size == 24

_EFFECT_PARTICLE_TINT_LOWER_OFFSET = 176
_EFFECT_PARTICLE_TINT_UPPER_OFFSET = 192
_EFFECT_PARTICLE_MIN_BYTES = 208


@dataclass(frozen=True)
class WeapFxSprite:
    """Single 4-bit CLUT VDP1 weapon FX sprite."""

    width: int
    height: int
    clut: bytes
    pixels: bytes


@dataclass(frozen=True)
class WeapFxAnchor:
    """Cooked screen-space anchor entry for one edition/layout/weapon."""

    trigger_x: int
    trigger_y: int
    charge_x: int
    charge_y: int
    vent_open_x0: int
    vent_open_y0: int
    vent_open_x1: int
    vent_open_y1: int
    vent_idle_x: int
    vent_idle_y: int
    flash_size_px: int
    charge_min_px: int
    charge_max_px: int
    has_vents: int


def _cross(a, b):
    return tuple(a[j] * b[k] - a[k] * b[j] for j, k in ((1, 2), (2, 0), (0, 1)))


def _unit(v):
    length = math.hypot(*v)
    return tuple(x / length for x in v) if length > 1e-9 else None


def _sprite_quad(position, axes, rotation, scale, uv, anchor):
    sn, cs = math.sin(rotation), math.cos(rotation)
    a, b = axes
    result = []
    for u, v in ((0, 0), (1, 0), (1, 1), (0, 1)):
        x, y = (u - anchor[0]) * (uv[2] - uv[0]), (anchor[1] - v) * (uv[3] - uv[1])
        dx, dy = scale * (x * cs - y * sn), scale * (y * cs + x * sn)
        result.append((*[p + dx * i + dy * j for p, i, j in zip(position, a, b)], u, v))
    return result


def _marker_transform(graph, binding, models, model, marker, clip, frame, *, instance_index=0):
    marker_rec, = (r["values"] for r in model["data"]["values"]["markers"] if r["values"]["name"] == marker)
    instances = marker_rec["instances"]
    if not 0 <= instance_index < len(instances):
        raise SourceError("MISSING_SOURCE", f"Marker {marker!r} lacks instance {instance_index}")
    instance = instances[instance_index]["values"]
    bone = instance["node index"]
    bind, _ = model_bind(model)
    skinned = frame_transforms(graph["data"], binding, models, clip, frame)[model["datum"]][bone]
    return compose(compose(skinned, bind[bone]), (matrix(instance["rotation"]), instance["translation"]))


def _crc32(data):
    return zlib.crc32(data) & 0xFFFFFFFF


def _sha256(data):
    return hashlib.sha256(data).hexdigest()


def _valid_sprite_dims(width, height):
    if any(isinstance(v, bool) or not isinstance(v, int) for v in (width, height)):
        return False
    if not (8 <= width <= 64 and (width & 7) == 0 and 8 <= height <= 64):
        return False
    return ((width * height) // 2) % 32 == 0


def _xbox_vent_curve(value, tint):
    """Original Halo CE Xbox combiner tint: white-hot core into tinted outer cloud."""
    sq = value * value
    return (1.0 - tint) * sq * sq + tint * value


def _extract_frame_rgba(chunk_fn, frame):
    """Extract exact RGBA sub-rectangle for a WEAPON-FX sequence frame."""
    left, top, right, bottom = frame["rect"]
    w, h = right - left, bottom - top
    rgba = chunk_fn(frame["chunk"])
    if len(rgba) != w * h * 4:
        raise SourceError("INTEGRITY", "Weapon FX frame RGBA length mismatches rect")
    uv = frame.get("uv")
    if uv is not None and left == 0 and top == 0:
        u0, v0, u1, v1 = uv
        is_pow2 = w > 0 and h > 0 and (w & (w - 1)) == 0 and (h & (h - 1)) == 0
        edges = (u0 * w, v0 * h, u1 * w, v1 * h)
        retained_full_atlas = is_pow2 and (
            u0 > 1e-4 or v0 > 1e-4 or any(abs(e - round(e)) > 1e-5 for e in edges)
        )
        if retained_full_atlas and ((u1 - u0) < 0.99 or (v1 - v0) < 0.99):
            x0 = max(0, min(w - 1, int(round(u0 * w))))
            y0 = max(0, min(h - 1, int(round(v0 * h))))
            x1 = max(x0 + 1, min(w, int(round(u1 * w))))
            y1 = max(y0 + 1, min(h, int(round(v1 * h))))
            cropped = bytearray((x1 - x0) * (y1 - y0) * 4)
            row_bytes = (x1 - x0) * 4
            for row in range(y0, y1):
                src_off = (row * w + x0) * 4
                dst_off = (row - y0) * row_bytes
                cropped[dst_off : dst_off + row_bytes] = rgba[src_off : src_off + row_bytes]
            return bytes(cropped), (x1 - x0), (y1 - y0)
    return rgba, w, h


def quantize_weapfx_clut4(
    rgba,
    src_w,
    src_h,
    dst_w,
    dst_h,
    *,
    tint=(1.0, 1.0, 1.0),
    xbox_vent_tint=False,
    cutoff=18,
    gain=1.20,
):
    """Downsample and quantize an owned RGBA FX bitmap to Saturn VDP1 CLUT4."""
    if not _valid_sprite_dims(dst_w, dst_h):
        raise SourceError("INVALID_ARGUMENT", "WEAPFX sprite dimensions violate Saturn 32-byte alignment")
    scaled = resample_rgba(rgba, src_w, src_h, dst_w, dst_h)
    tr, tg, tb = float(tint[0]), float(tint[1]), float(tint[2])
    colors = []
    opaque = 0
    for idx in range(0, len(scaled), 4):
        r, g, b, a = scaled[idx], scaled[idx + 1], scaled[idx + 2], scaled[idx + 3]
        if xbox_vent_tint:
            lum = max(r, g, b) / 255.0
            r_eff = min(255, int(round(255.0 * _xbox_vent_curve(r / 255.0, tr) * gain)))
            g_eff = min(255, int(round(255.0 * _xbox_vent_curve(g / 255.0, tg) * gain)))
            b_eff = min(255, int(round(255.0 * _xbox_vent_curve(b / 255.0, tb) * gain)))
            if lum * 255.0 < cutoff or max(r_eff, g_eff, b_eff) < cutoff:
                colors.append(0)
                continue
        else:
            af = a / 255.0
            r_eff = min(255, int(round(r * af * tr * gain)))
            g_eff = min(255, int(round(g * af * tg * gain)))
            b_eff = min(255, int(round(b * af * tb * gain)))
            if max(r_eff, g_eff, b_eff) < cutoff:
                colors.append(0)
                continue
        c = rgb555(r_eff, g_eff, b_eff)
        if (c & 0x7FFF) == 0:
            colors.append(0)
        else:
            colors.append(c)
            opaque += 1
    if opaque == 0:
        raise SourceError("INTEGRITY", "Quantized WEAPFX sprite has zero visible pixels")
    payload, decoded = encode_clut4(colors, width=dst_w, height=dst_h)
    if decode_clut4(payload, width=dst_w, height=dst_h) != decoded:
        raise SourceError("INTEGRITY", "WEAPFX CLUT4 round-trip verification failed")
    return WeapFxSprite(
        width=dst_w,
        height=dst_h,
        clut=payload[:WEAPFX_CLUT_BYTES],
        pixels=payload[WEAPFX_CLUT_BYTES:],
    )


def quantize_luminous_hdr_clut4(
    hdr_buf,
    src_sz,
    dst_w,
    dst_h,
    *,
    cutoff=0.14,
    lum_floor=0.70,
    gamma=0.66,
    white_core=1.30,
):
    """Crop, downsample, and quantize an owned HDR additive FX canvas to Saturn VDP1 CLUT4.

    Preserves exact owned source hue while remapping visible energy into ``[lum_floor..1.0]``
    so Saturn VDP1 ``HALF_TRANSPARENT`` (50/50 blend) emits soft glowing translucent edges
    without darkening bright sky pixels into a cartoon black border.
    """
    if not _valid_sprite_dims(dst_w, dst_h):
        raise SourceError("INVALID_ARGUMENT", "WEAPFX sprite dimensions violate Saturn 32-byte alignment")
    cx = cy = src_sz * 0.5
    max_r = 14.0
    for y in range(src_sz):
        row = y * src_sz
        dy = abs((y + 0.5) - cy)
        for x in range(src_sz):
            r, g, b = hdr_buf[row + x]
            if max(r, g, b) >= cutoff:
                dx = abs((x + 0.5) - cx)
                d = dx if dx > dy else dy
                if d > max_r:
                    max_r = d
    half = max(16, min(src_sz // 2, int(math.ceil(max_r * 1.04))))
    x0 = src_sz // 2 - half
    y0 = src_sz // 2 - half
    side = half * 2

    colors = []
    opaque = 0
    for dy in range(dst_h):
        sy0 = y0 + (dy * side) / dst_h
        sy1 = y0 + ((dy + 1) * side) / dst_h
        iy0 = max(0, int(math.floor(sy0)))
        iy1 = min(src_sz, max(iy0 + 1, int(math.ceil(sy1))))
        for dx in range(dst_w):
            sx0 = x0 + (dx * side) / dst_w
            sx1 = x0 + ((dx + 1) * side) / dst_w
            ix0 = max(0, int(math.floor(sx0)))
            ix1 = min(src_sz, max(ix0 + 1, int(math.ceil(sx1))))
            ra = ga = ba = 0.0
            n = 0
            for y in range(iy0, iy1):
                ro = y * src_sz
                for x in range(ix0, ix1):
                    c = hdr_buf[ro + x]
                    ra += c[0]
                    ga += c[1]
                    ba += c[2]
                    n += 1
            r = ra / n
            g = ga / n
            b = ba / n
            peak = max(r, g, b)
            if peak < cutoff:
                colors.append(0)
                continue
            hr, hg, hb = r / peak, g / peak, b / peak
            t = min(1.0, (peak - cutoff) / max(1e-4, white_core - cutoff))
            if peak > white_core:
                wmix = min(1.0, (peak - white_core) / 1.10)
                hr = hr + (1.0 - hr) * wmix
                hg = hg + (1.0 - hg) * wmix
                hb = hb + (1.0 - hb) * wmix
            lum = lum_floor + (1.0 - lum_floor) * (t ** gamma)
            rr = min(255, int(round(hr * lum * 255.0)))
            gg = min(255, int(round(hg * lum * 255.0)))
            bb = min(255, int(round(hb * lum * 255.0)))
            c555 = rgb555(rr, gg, bb)
            if (c555 & 0x7FFF) == 0:
                colors.append(0)
            else:
                colors.append(c555)
                opaque += 1
    if opaque == 0:
        raise SourceError("INTEGRITY", "Quantized luminous WEAPFX sprite has zero visible pixels")
    payload, decoded = encode_clut4(colors, width=dst_w, height=dst_h)
    if decode_clut4(payload, width=dst_w, height=dst_h) != decoded:
        raise SourceError("INTEGRITY", "WEAPFX luminous CLUT4 round-trip verification failed")
    return WeapFxSprite(
        width=dst_w,
        height=dst_h,
        clut=payload[:WEAPFX_CLUT_BYTES],
        pixels=payload[WEAPFX_CLUT_BYTES:],
    )


# HCWF v2 appends two first-person attachment vectors for each edition.
# X is forward, Y left and Z up in the same world units as the source pose.
_LIGHT_MARKERS = struct.Struct(">12h")


def _check_light_markers(values):
    if len(values) != 12 or any(not -32767 <= x <= 32767 for x in values) or min(values[::3]) <= 0:
        raise SourceError("INTEGRITY", "Invalid first-person light offsets")


def encode_weap_fx_bank(editions_sprites, slot_map, anchors, *, light_markers=None):
    """Encode 2 editions of CLUT4 weapon FX sprites + cooked anchors into ``HCWF`` v1.

    Parameters
    ----------
    editions_sprites:
        2-tuple ``(xbox_sprites, pc_sprites)``, each a sequence of ``WeapFxSprite``
        of identical length and per-index dimensions.
    slot_map:
        Dict with keys ``flash_first`` (10), ``flash_count`` (10),
        ``charge_first``, ``charge_count``, ``vent_pp_first``, ``vent_pp_count``,
        ``vent_pr_first``, ``vent_pr_count``.
    anchors:
        Nested structure ``anchors[edition][layout][weapon]`` of ``WeapFxAnchor``
        (2 x 2 x 10 entries).
    """
    if len(editions_sprites) != 2:
        raise SourceError("INVALID_ARGUMENT", "WEAPFX bank requires exactly 2 editions")
    xbox_spr, pc_spr = editions_sprites
    sprite_count = len(xbox_spr)
    if not 1 <= sprite_count <= WEAPFX_MAX_SPRITES or len(pc_spr) != sprite_count:
        raise SourceError("CAPACITY", "WEAPFX sprite count out of bounds or mismatched across editions")

    flash_first = tuple(slot_map["flash_first"])
    flash_count = tuple(slot_map["flash_count"])
    if len(flash_first) != WEAPFX_WEAPONS or len(flash_count) != WEAPFX_WEAPONS:
        raise SourceError("INVALID_ARGUMENT", "WEAPFX slot map must cover 10 weapons")
    if flash_count[WEAPFX_FLAMETHROWER] != 0 or flash_first[WEAPFX_FLAMETHROWER] != 0xFF:
        raise SourceError("INTEGRITY", "HC_FLAMETHROWER must not carry a ballistic muzzle flash")

    for w in range(WEAPFX_WEAPONS):
        cnt = flash_count[w]
        fst = flash_first[w]
        if cnt == 0:
            if fst != 0xFF:
                raise SourceError("INVALID_ARGUMENT", "Empty weapon flash slot must use 0xFF sentinel")
        else:
            if not (1 <= cnt <= 4 and fst + cnt <= sprite_count):
                raise SourceError("INVALID_ARGUMENT", f"Weapon {w} flash slice out of bounds")

    for key_f, key_c in (
        ("charge_first", "charge_count"),
        ("vent_pp_first", "vent_pp_count"),
        ("vent_pr_first", "vent_pr_count"),
    ):
        fst, cnt = int(slot_map[key_f]), int(slot_map[key_c])
        if not (1 <= cnt <= 8 and fst + cnt <= sprite_count):
            raise SourceError("INVALID_ARGUMENT", f"WEAPFX slot {key_f} out of bounds")

    # Build shared sprite descriptor table + per-edition 128-byte-aligned VDP1 slabs.
    sprite_rows = bytearray()
    cursor = 0
    for idx, (sx, sp) in enumerate(zip(xbox_spr, pc_spr)):
        if (sx.width, sx.height) != (sp.width, sp.height) or not _valid_sprite_dims(sx.width, sx.height):
            raise SourceError("INTEGRITY", f"WEAPFX sprite {idx} dimensions invalid or mismatched")
        pix_bytes = (sx.width * sx.height) // 2
        if (
            len(sx.clut) != WEAPFX_CLUT_BYTES
            or len(sp.clut) != WEAPFX_CLUT_BYTES
            or len(sx.pixels) != pix_bytes
            or len(sp.pixels) != pix_bytes
        ):
            raise SourceError("INTEGRITY", f"WEAPFX sprite {idx} payload length mismatch")
        clut_rel = cursor
        pix_rel = cursor + WEAPFX_CLUT_BYTES
        sprite_rows.extend(WEAPFX_SPRITE.pack(sx.width, sx.height, clut_rel // 8, pix_rel // 8))
        cursor = pix_rel + pix_bytes
    slab_bytes = ((cursor + WEAPFX_SLAB_ROW_BYTES - 1) // WEAPFX_SLAB_ROW_BYTES) * WEAPFX_SLAB_ROW_BYTES
    if slab_bytes > WEAPFX_MAX_VRAM_BYTES:
        raise SourceError("CAPACITY", f"WEAPFX VDP1 slab ({slab_bytes} B) exceeds {WEAPFX_MAX_VRAM_BYTES} B budget")

    slot_bytes = WEAPFX_SLOTS.pack(
        *flash_first,
        *flash_count,
        slot_map["charge_first"],
        slot_map["charge_count"],
        slot_map["vent_pp_first"],
        slot_map["vent_pp_count"],
        slot_map["vent_pr_first"],
        slot_map["vent_pr_count"],
    )

    if len(anchors) != 2:
        raise SourceError("INVALID_ARGUMENT", "WEAPFX anchor table must have 2 editions")
    anchor_bytes = bytearray()
    for ed in range(2):
        if len(anchors[ed]) != 2:
            raise SourceError("INVALID_ARGUMENT", "WEAPFX anchor table must have 2 layouts per edition")
        for lay in range(2):
            if len(anchors[ed][lay]) != WEAPFX_WEAPONS:
                raise SourceError("INVALID_ARGUMENT", "WEAPFX anchor table must have 10 weapons per layout")
            for w in range(WEAPFX_WEAPONS):
                a = anchors[ed][lay][w]
                anchor_bytes.extend(
                    WEAPFX_ANCHOR.pack(
                        a.trigger_x,
                        a.trigger_y,
                        a.charge_x,
                        a.charge_y,
                        a.vent_open_x0,
                        a.vent_open_y0,
                        a.vent_open_x1,
                        a.vent_open_y1,
                        a.vent_idle_x,
                        a.vent_idle_y,
                        a.flash_size_px,
                        a.charge_min_px,
                        a.charge_max_px,
                        a.has_vents,
                    )
                )

    slabs = bytearray()
    for ed_spr in editions_sprites:
        slab = bytearray()
        for spr in ed_spr:
            slab.extend(spr.clut)
            slab.extend(spr.pixels)
        slab.extend(bytes(slab_bytes - len(slab)))
        slabs.extend(slab)

    payload = bytes(sprite_rows) + slot_bytes + bytes(anchor_bytes) + bytes(slabs)
    version = WEAPFX_VERSION
    if light_markers is not None:
        _check_light_markers(light_markers)
        payload += _LIGHT_MARKERS.pack(*light_markers)
        version = 2
    file_bytes = WEAPFX_HEADER.size + len(payload)
    crc = _crc32(payload)
    header = WEAPFX_HEADER.pack(WEAPFX_MAGIC, version, sprite_count, slab_bytes, file_bytes, crc)
    return header + payload


def validate_weap_fx_bank(data):
    """Validate ``WEAPFX.HCS`` against every rule enforced by ``muzzle_layer.c``."""
    if not isinstance(data, (bytes, bytearray)) or len(data) < WEAPFX_HEADER.size:
        raise SourceError("INTEGRITY", "WEAPFX bank shorter than header")
    magic, version, sprite_count, slab_bytes, file_bytes, crc = WEAPFX_HEADER.unpack_from(data, 0)
    if magic != WEAPFX_MAGIC or version not in (WEAPFX_VERSION, 2) or file_bytes != len(data):
        raise SourceError("INTEGRITY", "WEAPFX header magic, version, or file_bytes mismatch")
    if not 1 <= sprite_count <= WEAPFX_MAX_SPRITES:
        raise SourceError("INTEGRITY", "WEAPFX sprite count out of bounds")
    if not (WEAPFX_SLAB_ROW_BYTES <= slab_bytes <= WEAPFX_MAX_VRAM_BYTES) or (slab_bytes % WEAPFX_SLAB_ROW_BYTES) != 0:
        raise SourceError("INTEGRITY", "WEAPFX slab_bytes out of bounds or unaligned")

    anchor_table_bytes = 2 * 2 * WEAPFX_WEAPONS * WEAPFX_ANCHOR.size
    expected_bytes = (
        WEAPFX_HEADER.size
        + sprite_count * WEAPFX_SPRITE.size
        + WEAPFX_SLOTS.size
        + anchor_table_bytes
        + 2 * slab_bytes
    )
    if version == 2:
        expected_bytes += _LIGHT_MARKERS.size
    if file_bytes != expected_bytes:
        raise SourceError("INTEGRITY", "WEAPFX file_bytes disagrees with table + slab extents")
    if _crc32(data[WEAPFX_HEADER.size :]) != crc:
        raise SourceError("INTEGRITY", "WEAPFX payload CRC32 mismatch")

    if version == 2:
        _check_light_markers(_LIGHT_MARKERS.unpack_from(data, len(data) - _LIGHT_MARKERS.size))
    pos = WEAPFX_HEADER.size
    sprites = []
    for idx in range(sprite_count):
        w, h, clut_div8, pix_div8 = WEAPFX_SPRITE.unpack_from(data, pos)
        pos += WEAPFX_SPRITE.size
        if not _valid_sprite_dims(w, h):
            raise SourceError("INTEGRITY", f"WEAPFX sprite {idx} invalid dimensions")
        clut_off = clut_div8 * 8
        pix_off = pix_div8 * 8
        pix_len = (w * h) // 2
        if (clut_off & 31) or (pix_off & 31) or clut_off + WEAPFX_CLUT_BYTES > slab_bytes or pix_off + pix_len > slab_bytes:
            raise SourceError("INTEGRITY", f"WEAPFX sprite {idx} slab offsets invalid")
        sprites.append((w, h, clut_off, pix_off, pix_len))

    unpacked_slots = WEAPFX_SLOTS.unpack_from(data, pos)
    pos += WEAPFX_SLOTS.size
    flash_first = unpacked_slots[:WEAPFX_WEAPONS]
    flash_count = unpacked_slots[WEAPFX_WEAPONS : 2 * WEAPFX_WEAPONS]
    charge_first, charge_count, vent_pp_first, vent_pp_count, vent_pr_first, vent_pr_count = unpacked_slots[2 * WEAPFX_WEAPONS :]
    if flash_count[WEAPFX_FLAMETHROWER] != 0 or flash_first[WEAPFX_FLAMETHROWER] != 0xFF:
        raise SourceError("INTEGRITY", "WEAPFX Flamethrower slot must have zero firing flashes")
    for w in range(WEAPFX_WEAPONS):
        if flash_count[w]:
            if flash_first[w] + flash_count[w] > sprite_count:
                raise SourceError("INTEGRITY", f"WEAPFX weapon {w} flash slice out of bounds")
        elif flash_first[w] != 0xFF:
            raise SourceError("INTEGRITY", f"WEAPFX empty weapon {w} flash slot must be 0xFF")
    for fst, cnt in ((charge_first, charge_count), (vent_pp_first, vent_pp_count), (vent_pr_first, vent_pr_count)):
        if not cnt or fst + cnt > sprite_count:
            raise SourceError("INTEGRITY", "WEAPFX charge/vent slot slice out of bounds")

    pos += anchor_table_bytes
    for ed in range(2):
        slab_base = pos + ed * slab_bytes
        for w, h, clut_off, pix_off, pix_len in sprites:
            clut = data[slab_base + clut_off : slab_base + clut_off + WEAPFX_CLUT_BYTES]
            pix = data[slab_base + pix_off : slab_base + pix_off + pix_len]
            decoded = decode_clut4(clut + pix, width=w, height=h)
            if not any(px & 0x8000 for px in decoded):
                raise SourceError("INTEGRITY", "WEAPFX CLUT4 sprite decoded with zero opaque pixels")

    return {
        "sprite_count": sprite_count,
        "slab_bytes": slab_bytes,
        "file_bytes": file_bytes,
        "crc32": crc,
        "flash_weapons": [w for w in range(WEAPFX_WEAPONS) if flash_count[w] > 0],
        "charge_count": charge_count,
        "vent_pp_count": vent_pp_count,
        "vent_pr_count": vent_pr_count,
    }


def _particle_tint(raw_hex):
    raw = bytes.fromhex(raw_hex)
    if len(raw) < _EFFECT_PARTICLE_MIN_BYTES:
        raise SourceError("INTEGRITY", "EffectParticle raw block shorter than tint bounds")
    _, r0, g0, b0 = struct.unpack_from("<4f", raw, _EFFECT_PARTICLE_TINT_LOWER_OFFSET)
    _, r1, g1, b1 = struct.unpack_from("<4f", raw, _EFFECT_PARTICLE_TINT_UPPER_OFFSET)
    return ((r0 + r1) * 0.5, (g0 + g1) * 0.5, (b0 + b1) * 0.5)


def _find_weapon_page(page, wid):
    matches = [w for w in page.get("weapons", ()) if w.get("weapon") == wid]
    if len(matches) != 1:
        raise SourceError("MISSING_SOURCE", f"Weapon {wid} missing from WEAPON-FX page")
    return matches[0]


def _find_seq_by_tag(page, tag, seq_idx):
    for key, seq in sorted(page.get("sequences", {}).items()):
        if seq.get("tag") == tag and seq.get("sequence") == seq_idx:
            return key, seq
    return None, None


def _seq_has_pixels(chunk_fn, seq):
    """Return True when sequence frame 0 contains visible flash pixels (skipping blank atlas cells)."""
    rgba, _, _ = _extract_frame_rgba(chunk_fn, seq["frames"][0])
    peak = 0
    for idx in range(0, len(rgba), 4):
        v = (max(rgba[idx], rgba[idx + 1], rgba[idx + 2]) * rgba[idx + 3]) // 255
        if v > peak:
            peak = v
            if peak >= 96:
                return True
    return False


def _splat_rgba_additive(buf, canvas_sz, rgba, sw, sh, qcx, qcy, ux, uy, half_len, half_wid, tint, weight=1.0):
    """Bilinearly composite an owned additive (blend=3) RGBA sprite onto an HDR canvas."""
    vx, vy = -uy, ux
    r_bound = int(math.ceil(math.hypot(half_len, half_wid))) + 1
    x0 = max(0, int(qcx) - r_bound)
    x1 = min(canvas_sz - 1, int(qcx) + r_bound)
    y0 = max(0, int(qcy) - r_bound)
    y1 = min(canvas_sz - 1, int(qcy) + r_bound)
    tr, tg, tb = tint[0] * weight, tint[1] * weight, tint[2] * weight
    inv_hl = 1.0 / max(1e-6, half_len)
    inv_hw = 1.0 / max(1e-6, half_wid)
    for y in range(y0, y1 + 1):
        ry = (y + 0.5) - qcy
        row_off = y * canvas_sz
        for x in range(x0, x1 + 1):
            rx = (x + 0.5) - qcx
            lu = (rx * ux + ry * uy) * inv_hl
            if lu < -1.0 or lu > 1.0:
                continue
            lv = (rx * vx + ry * vy) * inv_hw
            if lv < -1.0 or lv > 1.0:
                continue
            su = (lu + 1.0) * 0.5 * (sw - 1)
            sv = (lv + 1.0) * 0.5 * (sh - 1)
            ix = int(su)
            iy = int(sv)
            fx = su - ix
            fy = sv - iy
            ix1 = sw - 1 if ix + 1 >= sw else ix + 1
            iy1 = sh - 1 if iy + 1 >= sh else iy + 1
            w00 = (1.0 - fx) * (1.0 - fy)
            w10 = fx * (1.0 - fy)
            w01 = (1.0 - fx) * fy
            w11 = fx * fy
            r_acc = g_acc = b_acc = 0.0
            for sx, sy, wt in ((ix, iy, w00), (ix1, iy, w10), (ix, iy1, w01), (ix1, iy1, w11)):
                o = (sy * sw + sx) * 4
                a = (rgba[o + 3] / 255.0) * wt
                r_acc += (rgba[o] / 255.0) * a
                g_acc += (rgba[o + 1] / 255.0) * a
                b_acc += (rgba[o + 2] / 255.0) * a
            cell = buf[row_off + x]
            cell[0] += r_acc * tr
            cell[1] += g_acc * tg
            cell[2] += b_acc * tb


def _crop_centered_hdr(buf, canvas_sz, thresh=0.07):
    """Trim unused outer black border symmetrically around the muzzle center (1:1 aspect)."""
    cx = canvas_sz * 0.5
    cy = canvas_sz * 0.5
    max_r = 12.0
    for y in range(canvas_sz):
        row_off = y * canvas_sz
        dy = abs((y + 0.5) - cy)
        for x in range(canvas_sz):
            r, g, b = buf[row_off + x]
            if max(r, g, b) >= thresh:
                dx = abs((x + 0.5) - cx)
                d = dx if dx > dy else dy
                if d > max_r:
                    max_r = d
    half = max(16, min(canvas_sz // 2, int(math.ceil(max_r * 1.06))))
    x0 = canvas_sz // 2 - half
    y0 = canvas_sz // 2 - half
    side = half * 2
    out = bytearray(side * side * 4)
    for y in range(side):
        src_row = (y0 + y) * canvas_sz + x0
        dst_row = y * side
        for x in range(side):
            r, g, b = buf[src_row + x]
            rr = min(255, int(round(r * 255.0)))
            gg = min(255, int(round(g * 255.0)))
            bb = min(255, int(round(b * 255.0)))
            aa = max(rr, gg, bb)
            o = (dst_row + x) * 4
            out[o] = rr
            out[o + 1] = gg
            out[o + 2] = bb
            out[o + 3] = 255 if aa > 0 else 0
    return bytes(out), side, side


def _extract_firing_flash_variants(page, pc_page, chunk_fn, wid):
    """Composite owned high-fidelity CLUT4 firing flash variants from weapon ``wid``'s real firing effe."""
    src_page = pc_page if wid == 8 else page
    wdoc = _find_weapon_page(src_page, wid)
    firing = wdoc["triggers"][0].get("firing", ())
    if not firing:
        raise SourceError("MISSING_SOURCE", f"Weapon {wid} has no triggers[0].firing effect")

    eff = firing[0]
    raw_parts = []
    for ev in eff.get("events", ()):
        for part in ev.get("particles", ()):
            if part.get("blend") != 3:
                continue
            rb = bytes.fromhex(part["emitter"]["raw"])
            if len(rb) < _EFFECT_PARTICLE_MIN_BYTES:
                raise SourceError("INTEGRITY", "EffectParticle raw block shorter than emitter header")
            _, _, mode, _, loc, _ = struct.unpack_from("<6h", rb, 0)
            _, c1 = struct.unpack_from("<2h", rb, 108)
            if mode == 2 or loc != 0 or c1 <= 0:
                continue
            bpath = part["emitter"]["bitmap"]["path"]
            if wid != 8 and any(k in bpath for k in ("smoke", "sparks", "tracers", "shield")):
                continue
            if wid == 8 and any(k in bpath for k in ("sparks", "tracers", "shield")):
                continue
            yaw, pitch = struct.unpack_from("<2f", rb, 12)
            ox, oy, oz = struct.unpack_from("<3f", rb, 20)
            r0, r1 = struct.unpack_from("<2f", rb, 160)
            tint = _particle_tint(part["emitter"]["raw"])
            seqs = [
                (sk, src_page["sequences"][sk])
                for sk in part.get("sequences", ())
                if _seq_has_pixels(chunk_fn, src_page["sequences"][sk])
            ]
            if not seqs:
                continue
            if wid == 0 and bpath.endswith("flash h pistol"):
                filled = [item for item in seqs if item[1]["sequence"] not in (8, 9)]
                if filled:
                    seqs = filled
            raw_parts.append((yaw, pitch, (ox, oy, oz), (r0 + r1) * 0.5, tint, bpath, seqs))

    if not raw_parts:
        raise SourceError("MISSING_SOURCE", f"Weapon {wid} firing effect lacks supported owned flash bitmaps")

    dst = _WEAPON_FLASH_DIMS[wid]
    n_variants = _WEAPON_FLASH_VARIANTS[wid]
    canvas_sz = 192 if dst >= 64 else (160 if dst >= 48 else 128)
    cx = cy = canvas_sz * 0.5
    sprites = []
    provenance = []

    for variant in range(n_variants):
        buf = [[0.0, 0.0, 0.0] for _ in range(canvas_sz * canvas_sz)]
        used_sources = []
        seen_sources = set()

        def _record(sk, seq, tint_rgb):
            key = (sk, seq["tag"], seq["sequence"])
            if key not in seen_sources:
                seen_sources.add(key)
                used_sources.append((sk, seq["tag"], seq["sequence"], [round(c, 4) for c in tint_rgb]))

        if wid == 1:
            # Assault Rifle: 4 high-res 64x64 variants compositing all 6 directional
            # flash h ar fp seq0..5 flame tongues + seq6..8 blazing central fireball.
            scale_px = 450.0
            rot_jitter = (0.0, 0.24, -0.20, 0.48)[variant % 4]
            spoke_scales = (
                (1.12, 0.92, 1.08, 0.86, 1.04, 0.96),
                (0.90, 1.15, 0.88, 1.10, 0.94, 1.06),
                (1.06, 0.86, 1.14, 0.94, 1.10, 0.88),
                (0.94, 1.08, 0.92, 1.14, 0.86, 1.12),
            )[variant % 4]
            for idx, (yaw, pitch, (_, oy, oz), rad, tint, _, seqs) in enumerate(raw_parts):
                sk, seq = seqs[(idx + variant * 2) % len(seqs)]
                rgba, sw, sh = _extract_frame_rgba(chunk_fn, seq["frames"][0])
                aspect = sw / float(sh)
                px = cx + (-oy) * scale_px * 0.85
                py = cy + (-oz) * scale_px * 0.85
                dy = math.cos(pitch) * math.sin(yaw)
                dz = math.sin(pitch)
                sdx, sdy = -dy, -dz
                slen = math.hypot(sdx, sdy)
                if aspect > 1.35 and slen > 0.05:
                    ang = math.atan2(sdy, sdx) + rot_jitter + (0.08 if ((idx + variant) & 1) else -0.06)
                    len_var = spoke_scales[idx % len(spoke_scales)]
                    half_len = rad * scale_px * 1.38 * len_var
                    half_wid = (half_len / aspect) * 1.12
                    qcx = px + math.cos(ang) * (half_len * 0.60)
                    qcy = py + math.sin(ang) * (half_len * 0.60)
                    _splat_rgba_additive(
                        buf, canvas_sz, rgba, sw, sh, qcx, qcy,
                        math.cos(ang), math.sin(ang), half_len, half_wid, tint, 1.25,
                    )
                else:
                    ang = variant * 0.95
                    hl = rad * scale_px * 1.75
                    _splat_rgba_additive(
                        buf, canvas_sz, rgba, sw, sh, px, py,
                        math.cos(ang), math.sin(ang), hl, hl, tint, 1.30,
                    )
                _record(sk, seq, tint)
        elif wid == 2:
            # Sniper Rifle: twin +-115 deg muzzle-brake fire cloud jets + bright flash h generic muzzle core.
            scale_px = 320.0
            for idx, (yaw, pitch, _, rad, _, _, seqs) in enumerate(raw_parts):
                sk, seq = seqs[0]
                fr_idx = min(len(seq["frames"]) - 1, variant * 3 + 2)
                rgba, sw, sh = _extract_frame_rgba(chunk_fn, seq["frames"][fr_idx])
                dy = math.cos(pitch) * math.sin(yaw)
                dz = math.sin(pitch)
                sdx, sdy = -dy, -dz
                slen = math.hypot(sdx, sdy)
                if slen > 0.2:
                    ux, uy = sdx / slen, sdy / slen
                    jet_tint = (1.0, 0.88, 0.62)
                    for step, (dist, sc, wt) in enumerate(((10.0, 0.52, 0.85), (22.0, 0.68, 0.72), (34.0, 0.56, 0.52))):
                        qcx = cx + ux * dist
                        qcy = cy + uy * dist + ((-2.0 if step & 1 else 2.0) if variant else 0.0)
                        hl = rad * scale_px * sc
                        _splat_rgba_additive(buf, canvas_sz, rgba, sw, sh, qcx, qcy, ux, uy, hl, hl * 0.72, jet_tint, wt)
                    _record(sk, seq, jet_tint)
                else:
                    hl = rad * scale_px * 1.15
                    core_tint = (1.0, 0.95, 0.75)
                    _splat_rgba_additive(buf, canvas_sz, rgba, sw, sh, cx, cy, 1.0, 0.0, hl, hl, core_tint, 1.0)
                    _record(sk, seq, core_tint)
            csk, cseq = _find_seq_by_tag(src_page, "effects\\particles\\flash\\bitmaps\\flash h generic muzzle", variant)
            if cseq is not None:
                rgba, sw, sh = _extract_frame_rgba(chunk_fn, cseq["frames"][0])
                ctint = (1.0, 0.95, 0.78)
                _splat_rgba_additive(buf, canvas_sz, rgba, sw, sh, cx, cy, 1.0, 0.0, 26.0, 26.0, ctint, 1.10)
                _record(csk, cseq, ctint)
        elif wid == 3:
            # Rocket Launcher: fiery orange-gold blast from owned flash h generic muzzle + radial flash h ar fp plumes.
            rocket_tint = (1.0, 0.76, 0.34)
            cscale = canvas_sz / 128.0
            csk, cseq = _find_seq_by_tag(src_page, "effects\\particles\\flash\\bitmaps\\flash h generic muzzle", variant)
            if cseq is not None:
                rgba, sw, sh = _extract_frame_rgba(chunk_fn, cseq["frames"][0])
                ang = variant * 0.7
                _splat_rgba_additive(
                    buf, canvas_sz, rgba, sw, sh, cx, cy, math.cos(ang), math.sin(ang),
                    44.0 * cscale, 44.0 * cscale, rocket_tint, 1.25,
                )
                _record(csk, cseq, rocket_tint)
            seqs = raw_parts[0][6]
            for k in range(5):
                ang = (k * 2.0 * math.pi / 5.0) + (0.32 if variant else 0.0)
                sk, seq = seqs[(k + variant) % len(seqs)]
                rgba, sw, sh = _extract_frame_rgba(chunk_fn, seq["frames"][0])
                qcx = cx + math.cos(ang) * (18.0 * cscale)
                qcy = cy + math.sin(ang) * (18.0 * cscale)
                _splat_rgba_additive(
                    buf, canvas_sz, rgba, sw, sh, qcx, qcy, math.cos(ang), math.sin(ang),
                    34.0 * cscale, 18.0 * cscale, rocket_tint, 1.00,
                )
                _record(sk, seq, rocket_tint)
        elif wid == 6:
            # Shotgun: massive owned flash h generic muzzle blast + radial rays.
            shot_tint = (1.0, 0.96, 0.80)
            cscale = canvas_sz / 128.0
            csk, cseq = _find_seq_by_tag(src_page, "effects\\particles\\flash\\bitmaps\\flash h generic muzzle", variant)
            if cseq is None:
                csk, cseq = raw_parts[0][6][variant % len(raw_parts[0][6])]
            rgba, sw, sh = _extract_frame_rgba(chunk_fn, cseq["frames"][0])
            ang = variant * 0.8
            _splat_rgba_additive(
                buf, canvas_sz, rgba, sw, sh, cx, cy, math.cos(ang), math.sin(ang),
                46.0 * cscale, 46.0 * cscale, shot_tint, 1.25,
            )
            _record(csk, cseq, shot_tint)
            ray_tint = (1.0, 0.92, 0.70)
            for k in range(4):
                rsk, rseq = _find_seq_by_tag(
                    src_page, "effects\\particles\\flash\\bitmaps\\flash h generic muzzle", 3 + ((k + variant) % 3)
                )
                if rseq is not None:
                    rgba, sw, sh = _extract_frame_rgba(chunk_fn, rseq["frames"][0])
                    rang = k * (math.pi * 0.5) + (math.pi * 0.25 if variant else 0.12)
                    _splat_rgba_additive(
                        buf, canvas_sz, rgba, sw, sh,
                        cx + math.cos(rang) * (16.0 * cscale), cy + math.sin(rang) * (16.0 * cscale),
                        math.cos(rang), math.sin(rang), 30.0 * cscale, 16.0 * cscale, ray_tint, 0.90,
                    )
                    _record(rsk, rseq, ray_tint)
        elif wid == 8:
            # Fuel Rod Gun: radioactive green charge c energy + green plasma cloud + sparks from fire.effe.
            green_tint = (0.28, 1.0, 0.26)
            for idx, (_, _, _, _, tint, bpath, seqs) in enumerate(raw_parts):
                sk, seq = seqs[(idx + variant) % len(seqs)]
                fr = seq["frames"][min(len(seq["frames"]) - 1, variant * 2)]
                rgba, sw, sh = _extract_frame_rgba(chunk_fn, fr)
                if "charge c energy" in bpath:
                    _splat_rgba_additive(
                        buf, canvas_sz, rgba, sw, sh, cx, cy, math.cos(variant), math.sin(variant), 34.0, 34.0, tint, 1.35,
                    )
                    _record(sk, seq, tint)
                elif "smoke c generic" in bpath:
                    ang = idx + variant
                    _splat_rgba_additive(
                        buf, canvas_sz, rgba, sw, sh, cx, cy, math.cos(ang), math.sin(ang), 40.0, 40.0, tint, 0.70,
                    )
                    _record(sk, seq, tint)
                elif "flash c generic muzzle" in bpath:
                    if seq["sequence"] == 0:
                        ang = variant * 0.7
                        _splat_rgba_additive(
                            buf, canvas_sz, rgba, sw, sh, cx, cy, math.cos(ang), math.sin(ang), 38.0, 38.0, green_tint, 0.95,
                        )
                    else:
                        for k in range(4):
                            rang = k * (math.pi * 0.5) + (0.45 if variant else 0.1)
                            _splat_rgba_additive(
                                buf, canvas_sz, rgba, sw, sh,
                                cx + math.cos(rang) * 14.0, cy + math.sin(rang) * 14.0,
                                math.cos(rang), math.sin(rang), 22.0, 18.0, green_tint, 0.90,
                            )
                    _record(sk, seq, green_tint)
        else:
            # Pistol (0), Needler (4), Plasma Rifle (5), Plasma Pistol (7): direct 1P effe emitter composite.
            max_ext = 0.001
            for _, _, (_, oy, oz), rad, _, _, _ in raw_parts:
                s = math.hypot(oy, oz) + min(rad, 0.14) * 1.45
                if s > max_ext:
                    max_ext = s
            scale_px = (canvas_sz * 0.40) / max_ext
            for idx, (yaw, pitch, (_, oy, oz), rad, tint, _, seqs) in enumerate(raw_parts):
                sk, seq = seqs[(idx + variant) % len(seqs)]
                rgba, sw, sh = _extract_frame_rgba(chunk_fn, seq["frames"][0])
                aspect = sw / float(sh)
                px = cx + (-oy) * scale_px
                py = cy + (-oz) * scale_px
                dy = math.cos(pitch) * math.sin(yaw)
                dz = math.sin(pitch)
                sdx, sdy = -dy, -dz
                slen = math.hypot(sdx, sdy)
                eff_rad = min(rad, 0.14)
                if (aspect > 1.35 or slen > 0.25) and slen > 0.05:
                    ang = math.atan2(sdy, sdx) + ((0.12 if variant else -0.08) if wid in (5, 7) else 0.0)
                    hl = eff_rad * scale_px * 1.30
                    hw = (hl / max(1.0, aspect)) * 1.10
                    qcx = px + math.cos(ang) * (hl * (0.42 if wid in (5, 7) else 0.52))
                    qcy = py + math.sin(ang) * (hl * (0.42 if wid in (5, 7) else 0.52))
                    _splat_rgba_additive(
                        buf, canvas_sz, rgba, sw, sh, qcx, qcy, math.cos(ang), math.sin(ang), hl, hw, tint, 1.25,
                    )
                else:
                    ang = variant * 0.85 + idx * 0.6
                    hl = eff_rad * scale_px * 1.25
                    _splat_rgba_additive(
                        buf, canvas_sz, rgba, sw, sh, px, py, math.cos(ang), math.sin(ang), hl, hl, tint, 1.20,
                    )
                _record(sk, seq, tint)

        spr = quantize_luminous_hdr_clut4(
            buf,
            canvas_sz,
            dst,
            dst,
            cutoff=0.14,
            lum_floor=0.70,
            gamma=0.68 if wid == 1 else 0.62,
            white_core=1.35 if wid == 1 else 1.05,
        )
        sprites.append(spr)
        primary_sk, primary_tag, primary_seq, primary_tint = used_sources[0]
        provenance.append({
            "sequence_key": primary_sk,
            "bitmap_tag": primary_tag,
            "sequence": primary_seq,
            "tint_rgb": primary_tint,
            "composite_sources": [
                {"sequence_key": u[0], "bitmap_tag": u[1], "sequence": u[2], "tint_rgb": u[3]}
                for u in used_sources
            ],
            "width": dst,
            "height": dst,
            "sha256": _sha256(spr.clut + spr.pixels),
        })
    return sprites, provenance


def _extract_overheat_vent_frames(page, chunk_fn, wid):
    """Extract 4 compact 16x16 CLUT4 frames from weapon's owned overheated effe."""
    wdoc = _find_weapon_page(page, wid)
    oh_ref = wdoc.get("overheated")
    if not isinstance(oh_ref, str) or oh_ref not in page.get("surface_effects", {}):
        raise SourceError("MISSING_SOURCE", f"Weapon {wid} overheated effect missing from WEAPON-FX")
    oh = page["surface_effects"][oh_ref]
    seq_key = None
    tint = None
    for ev in oh.get("events", ()):
        for part in ev.get("particles", ()):
            for sk in part.get("sequences", ()):
                seq = page["sequences"][sk]
                if "smoke white c generic" in seq["tag"]:
                    seq_key = sk
                    tint = _particle_tint(part["emitter"]["raw"])
                    break
            if seq_key is not None:
                break
        if seq_key is not None:
            break
    if seq_key is None or tint is None:
        raise SourceError("MISSING_SOURCE", f"Weapon {wid} overheated effect lacks smoke white c generic sequence")
    seq = page["sequences"][seq_key]
    raw_frames = seq["frames"]
    if len(raw_frames) < 4:
        raise SourceError("INTEGRITY", f"Weapon {wid} overheated smoke sequence has fewer than 4 frames")
    # Pick 4 evenly spaced cropped frames (skipping frame 0 when atlas-retained if enough frames exist).
    indices = (1, 3, 6, 9) if len(raw_frames) >= 10 else tuple(range(4))
    sprites = []
    provenance = []
    for fi in indices:
        rgba, sw, sh = _extract_frame_rgba(chunk_fn, raw_frames[fi])
        spr = quantize_weapfx_clut4(
            rgba,
            sw,
            sh,
            16,
            16,
            tint=tint,
            xbox_vent_tint=True,
            cutoff=22,
            gain=1.25,
        )
        sprites.append(spr)
        provenance.append({
            "sequence_key": seq_key,
            "bitmap_tag": seq["tag"],
            "frame": fi,
            "tint_rgb": [round(c, 4) for c in tint],
            "width": 16,
            "height": 16,
            "sha256": _sha256(spr.clut + spr.pixels),
        })
    return sprites, provenance


def _extract_overcharge_frames(pc_page, chunk_fn):
    """Extract 2 owned 32x32 luminous CLUT4 Plasma Pistol overcharge glow frames from charge c energy."""
    sk, seq = _find_seq_by_tag(pc_page, "effects\\particles\\energy\\bitmaps\\charge c energy", 0)
    if seq is None or not seq.get("frames"):
        raise SourceError("MISSING_SOURCE", "Owned charge c energy sequence missing from WEAPON-FX")
    tint = (0.24, 1.00, 0.34)
    indices = (0, 3) if len(seq["frames"]) >= 4 else (0, 0)
    sprites = []
    provenance = []
    canvas_sz = 96
    for fi in indices:
        rgba, sw, sh = _extract_frame_rgba(chunk_fn, seq["frames"][fi])
        buf = [[0.0, 0.0, 0.0] for _ in range(canvas_sz * canvas_sz)]
        _splat_rgba_additive(buf, canvas_sz, rgba, sw, sh, 48.0, 48.0, 1.0, 0.0, 42.0, 42.0, tint, 1.45)
        spr = quantize_luminous_hdr_clut4(buf, canvas_sz, 32, 32, cutoff=0.14, lum_floor=0.70, gamma=0.65, white_core=1.20)
        sprites.append(spr)
        provenance.append({
            "sequence_key": sk,
            "bitmap_tag": seq["tag"],
            "frame": fi,
            "tint_rgb": list(tint),
            "width": 32,
            "height": 32,
            "sha256": _sha256(spr.clut + spr.pixels),
        })
    return sprites, provenance


def _project_point(p3d, height):
    if p3d[0] <= 1e-4:
        return (WIDTH // 2, height // 2)
    focal = (height / 2.0) / VERTICAL_TANGENT
    sx = int(round(WIDTH / 2.0 - (p3d[1] / p3d[0]) * focal))
    sy = int(round(height / 2.0 - (p3d[2] / p3d[0]) * focal))
    return (max(0, min(WIDTH - 1, sx)), max(0, min(height - 1, sy)))


def _weapon_marker_position(
    graph,
    binding,
    models,
    model,
    marker_name,
    pose_idx,
    height,
    *,
    weapon_name="",
    fwd_offset=0.0,
    instance_index=0,
):
    """Project a 3D weapon marker using the exact clip & frame baked into MATCHFP.HCB."""
    values = graph["data"]["values"]
    slots = values["first person weapons"][0]["values"]["animations"]
    anims = values["animations"]
    idle_clip = slots[0]["values"]["animation"]
    if pose_idx == 2:
        clip = _find_fire_clip(values, slots)
        if clip == 65535 or anims[clip]["values"]["type"] != 0 or anims[clip]["values"]["frame count"] <= 0:
            clip = idle_clip
            frame = 0
        elif weapon_name == "plasma pistol":
            frame = 0
        else:
            idle_tf = frame_transforms(graph["data"], binding, models, idle_clip, 0)
            frame = _select_fire_frame(
                graph, binding, models, clip, anims[clip]["values"]["frame count"], idle_tf,
            )
    else:
        clip = slots[pose_idx]["values"]["animation"] if pose_idx < len(slots) else 65535
        if clip == 65535 or anims[clip]["values"]["type"] != 0:
            clip = idle_clip
            frame = 0
        else:
            c = anims[clip]["values"]
            if pose_idx in (9, 12):
                frame = c["frame count"] // 2
            else:
                frame = 0
    xf = _marker_transform(graph, binding, models, model, marker_name, clip, frame, instance_index=instance_index)
    return point(xf, (fwd_offset, 0.0, 0.0))


def _project_weapon_marker(graph, binding, models, model, marker_name, pose_idx, height, **kwargs):
    xyz = _weapon_marker_position(graph, binding, models, model, marker_name, pose_idx, height, **kwargs)
    return _project_point(xyz, height)


def _plasma_light_markers(reader, definitions, animation, models):
    from .source_world import _block, _dependency, fields
    from .relief import _index_lights
    tags = _index_lights(reader)
    gun = tags.get(("weapons/plasma pistol/plasma pistol", "weap"))
    if gun is None:
        raise SourceError("MISSING_SOURCE", "Plasma pistol light owner missing")
    n, ptr, stride, kind = _block(reader, definitions, gun.address,
                                   definitions.fourcc_struct(gun.group), "attachments")
    if n > 64:
        raise SourceError("INTEGRITY", "Too many weapon attachments")
    offsets = fields(definitions, kind)
    graph, binding = next((g, b) for g in animation["graphs"] for b in g["bindings"]
                          if b["role"] == "first person animations" and b["object_path"] == gun.name)
    model = models[binding["qualification"]["components"][0]["model_datum"]]
    result = []
    for path, pose in (("weapons/plasma pistol/muzzle flash", 2), ("weapons/plasma rifle/overcharge", 12)):
        tag = tags.get((path, "ligh"))
        matches = [ptr + j * stride for j in range(n) if tag is not None and
                   _dependency(reader, ptr + j * stride + offsets["type"][0]) == tag.datum]
        if len(matches) != 1:
            raise SourceError("MISSING_SOURCE", "Expected one plasma light attachment")
        name = reader.read(matches[0] + offsets["marker"][0], 32).split(bytes(1))[0].decode("ascii")
        if not any(r["values"]["name"] == name for r in model["data"]["values"]["markers"]):
            raise SourceError("MISSING_SOURCE", "Plasma light attachment marker missing")
        xyz = _weapon_marker_position(graph, binding, models, model, name, pose, HEIGHTS[0], weapon_name=WEAPON_NAMES[7])
        if not all(math.isfinite(x) for x in xyz):
            raise SourceError("INTEGRITY", "Nonfinite plasma light position")
        result.extend(round(x * 65536) for x in xyz)
    return result


def _cook_weapon_anchors(animation, models, wid, layout_height):
    """Project real 3D primary trigger, overcharge, and vent markers matching MATCHFP.HCB."""
    wname = WEAPON_NAMES[wid]
    path = f"weapons\\{wname}\\{wname}"
    gb = next(
        (
            (g, b)
            for g in animation["graphs"]
            for b in g["bindings"]
            if b["role"] == "first person animations" and b["object_path"] == path
        ),
        None,
    )
    if gb is None:
        return None
    graph, binding = gb
    model = models[binding["qualification"]["components"][0]["model_datum"]]
    mnames = {m["values"]["name"] for m in model["data"]["values"]["markers"]}
    split = layout_height <= 112

    if "primary trigger" in mnames:
        tx, ty = _project_weapon_marker(
            graph,
            binding,
            models,
            model,
            "primary trigger",
            2,
            layout_height,
            weapon_name=wname,
            fwd_offset=_WEAPON_TRIGGER_FWD_OFFSETS[wid],
        )
    else:
        tx, ty = (WIDTH // 2, layout_height // 2)

    cx, cy = tx, ty
    if wid == 7 and "secondary trigger" in mnames:
        cx, cy = _project_weapon_marker(
            graph,
            binding,
            models,
            model,
            "secondary trigger",
            12,
            layout_height,
            weapon_name=wname,
            fwd_offset=_PP_CHARGE_FWD_OFFSET,
        )

    vx0 = vy0 = vx1 = vy1 = vix = viy = 0
    has_vents = 0
    if wid == 7 and "vent_front" in mnames and "vent_mid" in mnames:
        vx0, vy0 = _project_weapon_marker(graph, binding, models, model, "vent_front", 9, layout_height)
        vx1, vy1 = _project_weapon_marker(graph, binding, models, model, "vent_mid", 9, layout_height)
        vix, viy = _project_weapon_marker(graph, binding, models, model, "vent_mid", 0, layout_height)
        has_vents = 1
    elif wid == 5 and "vent" in mnames:
        vx0, vy0 = _project_weapon_marker(graph, binding, models, model, "vent", 9, layout_height, instance_index=0)
        vx1, vy1 = _project_weapon_marker(graph, binding, models, model, "vent", 9, layout_height, instance_index=1)
        vix, viy = _project_weapon_marker(graph, binding, models, model, "vent", 0, layout_height, instance_index=0)
        has_vents = 1
    elif wid == 8 and "steam vent01" in mnames and "steam vent02" in mnames:
        vx0, vy0 = _project_weapon_marker(graph, binding, models, model, "steam vent01", 9, layout_height)
        vx1, vy1 = _project_weapon_marker(graph, binding, models, model, "steam vent02", 9, layout_height)
        vix, viy = _project_weapon_marker(graph, binding, models, model, "steam vent01", 0, layout_height)
        has_vents = 1

    # Authentic Open CE projected screen flash sizes (320x224 solo / 320x112 split).
    flash_sizes_solo = (44, 74, 58, 64, 42, 54, 64, 48, 58, 0)
    flash_sizes_split = (28, 44, 36, 40, 26, 34, 40, 30, 36, 0)
    flash_px = flash_sizes_split[wid] if split else flash_sizes_solo[wid]
    charge_min = 10 if split else 16
    charge_max = 28 if split else 42
    return WeapFxAnchor(
        trigger_x=tx,
        trigger_y=ty,
        charge_x=cx,
        charge_y=cy,
        vent_open_x0=vx0,
        vent_open_y0=vy0,
        vent_open_x1=vx1,
        vent_open_y1=vy1,
        vent_idle_x=vix,
        vent_idle_y=viy,
        flash_size_px=flash_px,
        charge_min_px=charge_min,
        charge_max_px=charge_max,
        has_vents=has_vents,
    )


def build_weap_fx_pack(
    *,
    catalogue,
    definitions,
    effect_pack,
    expected_effect_sha=None,
    output,
    palette,
    cancel=None,
    progress=None,
):
    """Cook unified ``WEAPFX.HCS`` (``HCWF`` v1) and ``MANIFEST.json`` from owned sources."""
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Weapon FX output or staging already exists")
    source = checked_path(effect_pack)
    if source.stat().st_size > MAX_WEAPON_EFFECT_PACK:
        raise SourceError("CAPACITY", "Weapon effects pack exceeds its source budget")
    raw = source.read_bytes()
    effect_sha = _sha(raw)
    if expected_effect_sha is not None and effect_sha != expected_effect_sha:
        raise SourceError("INTEGRITY", "Weapon effects pack does not match the verified cook")
    meta = inspect_pack(raw, limit=MAX_WEAPON_EFFECT_PACK)
    if meta.get("content") != "weapon-firing-sprites-v1":
        raise SourceError("INTEGRITY", "Weapon effects pack has unexpected content tag")
    if (
        meta.get("layout_sha256") != definitions.source_manifest_sha256
        or meta.get("layout_reader_sha256") != definitions.reader_sha256
    ):
        raise SourceError("INTEGRITY", "Weapon FX source uses different cache layouts")

    chunks = {r["name"]: r for r in meta["chunks"]}
    start = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) & ~15

    def chunk(name):
        r = chunks[name]
        offset = start + r["payload_offset"]
        return raw[offset : offset + r["bytes"]]

    sources = _catalogue(catalogue)
    palette = load_palette(palette)
    budget = Budget(300, cancel, progress)

    def check():
        budget.check()
        return False

    pages = []
    anchors_by_ed = []
    light_markers = []
    for edition_id, (name, edition, _) in enumerate(SOURCES):
        budget.check(stage="weap-fx-atlas", edition=edition, map=name)
        page_entry, = (r for r in meta["maps"] if (r["map"], r["edition"]) == (name, edition))
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(sources[f"{edition}:{name}"]["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != page_entry["source_sha256"] or reader.sha256 != sources[f"{edition}:{name}"]["sha256"]:
            raise SourceError("INTEGRITY", "First-person source map differs from the effect bank")
        page = json.loads(chunk(page_entry["chunk"]))
        pages.append((page_entry, page))
        animation, models, _, _ = _source_rows(
            reader,
            definitions,
            map_name=name,
            resource=sources["pc:bitmaps"] if edition_id else None,
            palette=palette,
            actors_root=None,
            animations_root=None,
            check=check,
        )
        light_markers.extend(_plasma_light_markers(reader, definitions, animation, models))
        ed_anchors = []
        for height in HEIGHTS:
            lay_anchors = [_cook_weapon_anchors(animation, models, wid, height) for wid in range(WEAPFX_WEAPONS)]
            ed_anchors.append(lay_anchors)
        anchors_by_ed.append(ed_anchors)

    # Fill Xbox PC-imported weapon anchors (e.g. weapon 8 Fuel Rod Gun) from PC dangercanyon.
    for lay in range(len(HEIGHTS)):
        for wid in range(WEAPFX_WEAPONS):
            if anchors_by_ed[0][lay][wid] is None:
                if anchors_by_ed[1][lay][wid] is None:
                    raise SourceError("MISSING_SOURCE", f"Weapon {wid} anchors missing in both editions")
                anchors_by_ed[0][lay][wid] = anchors_by_ed[1][lay][wid]

    pc_page = pages[1][1]
    editions_sprites = []
    slot_map = None
    evidence = []

    for ed_id, (page_entry, page) in enumerate(pages):
        ed_name = SOURCES[ed_id][1]
        ed_sprites = []
        flash_first = [0xFF] * WEAPFX_WEAPONS
        flash_count = [0] * WEAPFX_WEAPONS
        ed_prov = {"edition": ed_name, "map": SOURCES[ed_id][0], "source_sha256": page_entry["source_sha256"], "weapons": {}}

        for wid in range(WEAPFX_WEAPONS):
            if wid == WEAPFX_FLAMETHROWER:
                continue
            check()
            sprs, prov = _extract_firing_flash_variants(page, pc_page, chunk, wid)
            flash_first[wid] = len(ed_sprites)
            flash_count[wid] = len(sprs)
            ed_sprites.extend(sprs)
            ed_prov["weapons"][WEAPON_NAMES[wid]] = prov

        charge_first = len(ed_sprites)
        chg_sprs, chg_prov = _extract_overcharge_frames(pc_page, chunk)
        ed_sprites.extend(chg_sprs)
        ed_prov["plasma_pistol_charge"] = chg_prov

        vent_pp_first = len(ed_sprites)
        vpp_sprs, vpp_prov = _extract_overheat_vent_frames(page, chunk, 7)
        ed_sprites.extend(vpp_sprs)
        ed_prov["plasma_pistol_vent"] = vpp_prov

        vent_pr_first = len(ed_sprites)
        vpr_sprs, vpr_prov = _extract_overheat_vent_frames(page, chunk, 5)
        ed_sprites.extend(vpr_sprs)
        ed_prov["plasma_rifle_vent"] = vpr_prov

        editions_sprites.append(tuple(ed_sprites))
        slot_map = {
            "flash_first": tuple(flash_first),
            "flash_count": tuple(flash_count),
            "charge_first": charge_first,
            "charge_count": len(chg_sprs),
            "vent_pp_first": vent_pp_first,
            "vent_pp_count": len(vpp_sprs),
            "vent_pr_first": vent_pr_first,
            "vent_pr_count": len(vpr_sprs),
        }
        evidence.append(ed_prov)

    bank = encode_weap_fx_bank(tuple(editions_sprites), slot_map, anchors_by_ed, light_markers=light_markers)
    summary = validate_weap_fx_bank(bank)
    receipt = {
        "schema": WEAPFX_SCHEMA,
        "file": WEAPFX_FILENAME,
        "sha256": _sha(bank),
        "bytes": len(bank),
        "source_sha256": effect_sha,
        "sprite_count": summary["sprite_count"],
        "vram_bytes_per_edition": summary["slab_bytes"],
        "crc32": summary["crc32"],
        "flash_weapons": summary["flash_weapons"],
        "editions": evidence,
        "cooker_sha256": _sha(Path(__file__).read_bytes()),
    }
    manifest = (json.dumps(receipt, sort_keys=True, indent=2) + "\n").encode("ascii")

    staging.mkdir(parents=True, exist_ok=False)
    for name, data in ((WEAPFX_FILENAME, bank), ("MANIFEST.json", manifest)):
        check()
        path = staging / name
        with path.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(data):
            raise SourceError("INTEGRITY", f"Weapon FX output failed readback: {name}")
    check()
    staging.rename(target)
    return receipt


def build_muzzle_pack(*, catalogue, definitions, effect_pack, expected_effect_sha, output, palette, cancel=None, progress=None):
    """Unified entry point cooking ``WEAPFX.HCS`` (replaces legacy MUZZLE0/1.BIN spans)."""
    return build_weap_fx_pack(
        catalogue=catalogue,
        definitions=definitions,
        effect_pack=effect_pack,
        expected_effect_sha=expected_effect_sha,
        output=output,
        palette=palette,
        cancel=cancel,
        progress=progress,
    )

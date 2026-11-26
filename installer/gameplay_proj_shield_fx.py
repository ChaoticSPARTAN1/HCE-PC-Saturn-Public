"""Cook owned-source Saturn disc banks for projectile sprites and shield effects.

Outputs:
- ``PROJFX.HCP`` (``"HCPF"`` v1) for ``target/saturn/tracer_layer.c``
- ``SHIELDFX.HCS`` (``"HCSF"`` v1) for ``target/saturn/shield_fx_layer.c``

All pixel payloads are derived strictly from verified Xbox/PC Halo CE bitmaps
decoded into ``WEAPON-FX.hsp`` and cross-checked against ``gameplay/*.json``.
No synthetic or procedural artwork is emitted.
"""

from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import zlib

from .cache_reader import Budget, Cancelled, SourceError, checked_path
from .gameplay_effects import MAX_WEAPON_EFFECT_PACK
from .source_pack import inspect_pack
from .source_surface_cache import decode_clut4, encode_clut4, rgb555
from .xiso import _private_output


SECTOR_BYTES = 2048
CLUT4_BYTES = 32
Q16_ONE = 65536

EDITION_XBOX = 0
EDITION_PC = 1
EDITION_SOURCES = (
    (EDITION_XBOX, "xbox", "beavercreek"),
    (EDITION_PC, "pc", "dangercanyon"),
)

# Projectile disc bank ("HCPF" v1) constants matching target/saturn/tracer_layer.{h,c}.
PROJ_FILENAME = "PROJFX.HCP"
PROJ_MAGIC = b"HCPF"
PROJ_VERSION = 1
PROJ_SCHEMA = "saturn-proj-fx-v1"
PROJ_HEADER = struct.Struct(">4sIHHI")
PROJ_SLOT = struct.Struct(">5BBHHHiiiiiI")
PROJ_FRAME = struct.Struct(">HHBBHIII")
assert PROJ_HEADER.size == 16 and PROJ_SLOT.size == 36 and PROJ_FRAME.size == 20

PROJ_VISUAL_PLASMA_PISTOL_TAP = 0
PROJ_VISUAL_PLASMA_PISTOL_CHARGED = 1
PROJ_VISUAL_PLASMA_RIFLE = 2
PROJ_VISUAL_NEEDLER = 3
PROJ_VISUAL_FUEL_ROD = 4
PROJ_VISUAL_FLAMETHROWER = 5
PROJ_VISUAL_ROCKET = 6
PROJ_VISUAL_TANK_SHELL = 7
PROJ_VISUAL_GUN_TURRET = 8
PROJ_VISUAL_COUNT = 9
PROJ_VISUAL_NAMES = (
    "plasma_pistol_tap",
    "plasma_pistol_charged",
    "plasma_rifle",
    "needler",
    "fuel_rod",
    "flamethrower",
    "rocket",
    "tank_shell",
    "gun_turret",
)

PROJ_TEX_RGB555 = 0
PROJ_TEX_CLUT4 = 1

PROJ_BLEND_OPAQUE = 0
PROJ_BLEND_HALF = 1
PROJ_BLEND_MESH = 2

PROJ_FLAG_AGE_INDEXED = 1
PROJ_FLAG_STREAK = 2
PROJ_FLAG_HEAD_ORB = 4

PROJ_FLAME_MAX_FRAMES = 60
PROJ_FLAME_COOKED_FRAMES = 30
PROJ_SLOT_MAX_FRAMES = 16
PROJ_TOTAL_FRAMES_PER_EDITION = 112

# Shield FX disc bank ("HCSF" v1) constants matching target/saturn/shield_fx_layer.{h,c}.
SHIELD_FILENAME = "SHIELDFX.HCS"
SHIELD_MAGIC = b"HCSF"
SHIELD_VERSION = 1
SHIELD_SCHEMA = "saturn-shield-fx-v1"
SHIELD_HEADER = struct.Struct(">4sIHHI")
SHIELD_SLOT = struct.Struct(">4BHHH6x")
SHIELD_FRAME = struct.Struct(">HHBBHIII")
assert SHIELD_HEADER.size == 16 and SHIELD_SLOT.size == 16 and SHIELD_FRAME.size == 20

SHIELD_FX_HIT = 0
SHIELD_FX_DEPLETE = 1
SHIELD_FX_OVERSHIELD = 2
SHIELD_FX_COUNT = 3
SHIELD_FX_NAMES = ("hit", "deplete", "overshield")

SHIELD_TEX_RGB555 = 0
SHIELD_TEX_CLUT4 = 1

SHIELD_BLEND_HALF = 0
SHIELD_BLEND_MESH = 1
SHIELD_BLEND_OPAQUE = 2

SHIELD_SLOT_MAX_FRAMES = 16
SHIELD_TOTAL_FRAMES_PER_EDITION = 32

# Offset of EffectParticle tint lower/upper bounds (ARGB float4 each) in raw tag block.
_EFFECT_PARTICLE_TINT_LOWER_OFFSET = 176
_EFFECT_PARTICLE_MIN_BYTES = 208


@dataclass(frozen=True)
class EncodedFrame:
    """Single Saturn VDP1 texture frame ready for disc bank packing."""

    width: int
    height: int
    tex_format: int
    blend: int
    payload: bytes
    crc32: int


@dataclass(frozen=True)
class ProjSlotSpec:
    """Slot descriptor for a single edition + projectile species."""

    edition: int
    kind: int
    frame_ticks: int
    blend: int
    flags: int
    scale_end_q8: int
    trail_length_q16: int
    extent_q16: tuple
    frames: tuple


@dataclass(frozen=True)
class ShieldSlotSpec:
    """Slot descriptor for a single edition + shield effect kind."""

    edition: int
    kind: int
    frame_ticks: int
    blend: int
    scale_q8: int
    frames: tuple


def _sha256(data):
    return hashlib.sha256(data).hexdigest()


def _crc32(data):
    return zlib.crc32(data) & 0xFFFFFFFF


def _sector_pad(size):
    return (-size) % SECTOR_BYTES


def _q16(value):
    return int(round(value * Q16_ONE))


def _valid_dims(width, height, tex_format):
    if not (isinstance(width, int) and isinstance(height, int) and isinstance(tex_format, int)):
        return False
    if any(isinstance(v, bool) for v in (width, height, tex_format)):
        return False
    if not (8 <= width <= 64 and (width & 7) == 0 and 8 <= height <= 64):
        return False
    return tex_format in (PROJ_TEX_RGB555, PROJ_TEX_CLUT4)


def _payload_bytes(width, height, tex_format):
    if tex_format == PROJ_TEX_CLUT4:
        return CLUT4_BYTES + (width * height // 2)
    return width * height * 2


def _vram_bytes(width, height, tex_format):
    raw = _payload_bytes(width, height, tex_format)
    return (raw + 31) & ~31


def _valid_proj_extent(extent):
    if not isinstance(extent, tuple) or len(extent) != 4:
        return False
    w, h, ax, ay = extent
    return (
        all(isinstance(v, int) and not isinstance(v, bool) for v in extent)
        and 0 < w <= 4 * Q16_ONE
        and 0 < h <= 4 * Q16_ONE
        and 0 <= ax <= w
        and 0 <= ay <= h
    )


def resample_rgba(rgba, src_w, src_h, dst_w, dst_h):
    """Deterministic area-averaged RGBA resampler using source pixels only."""
    if not (isinstance(src_w, int) and isinstance(src_h, int) and src_w > 0 and src_h > 0):
        raise SourceError("INVALID_ARGUMENT", "Source texture dimensions must be positive")
    if not (isinstance(dst_w, int) and isinstance(dst_h, int) and dst_w > 0 and dst_h > 0):
        raise SourceError("INVALID_ARGUMENT", "Destination texture dimensions must be positive")
    if len(rgba) != src_w * src_h * 4:
        raise SourceError("INTEGRITY", "Source RGBA byte count disagrees with dimensions")
    if src_w == dst_w and src_h == dst_h:
        return bytes(rgba)

    out = bytearray(dst_w * dst_h * 4)
    # Use exact rational-grid box sampling over [y0, y1) x [x0, x1) in src*dst integer coordinates.
    for dy in range(dst_h):
        sy_start = dy * src_h
        sy_end = (dy + 1) * src_h
        y_first = sy_start // dst_h
        y_last = (sy_end - 1) // dst_h
        y_weights = []
        for sy in range(y_first, y_last + 1):
            lo = max(sy_start, sy * dst_h)
            hi = min(sy_end, (sy + 1) * dst_h)
            y_weights.append((sy, hi - lo))
        for dx in range(dst_w):
            sx_start = dx * src_w
            sx_end = (dx + 1) * src_w
            x_first = sx_start // dst_w
            x_last = (sx_end - 1) // dst_w
            r_acc = g_acc = b_acc = a_acc = w_acc = 0
            for sy, wy in y_weights:
                row_base = sy * src_w * 4
                for sx in range(x_first, x_last + 1):
                    lo = max(sx_start, sx * dst_w)
                    hi = min(sx_end, (sx + 1) * dst_w)
                    weight = wy * (hi - lo)
                    idx = row_base + sx * 4
                    r_acc += rgba[idx] * weight
                    g_acc += rgba[idx + 1] * weight
                    b_acc += rgba[idx + 2] * weight
                    a_acc += rgba[idx + 3] * weight
                    w_acc += weight
            out_idx = (dy * dst_w + dx) * 4
            half = w_acc // 2
            out[out_idx] = (r_acc + half) // w_acc
            out[out_idx + 1] = (g_acc + half) // w_acc
            out[out_idx + 2] = (b_acc + half) // w_acc
            out[out_idx + 3] = (a_acc + half) // w_acc
    return bytes(out)


def quantize_clut4_frame(
    rgba,
    src_w,
    src_h,
    dst_w,
    dst_h,
    *,
    blend,
    additive=True,
    tint=(1.0, 1.0, 1.0),
    cutoff=16,
    gain=1.0,
):
    """Downsample and quantize an original RGBA bitmap to Saturn VDP1 CLUT4."""
    if not _valid_dims(dst_w, dst_h, PROJ_TEX_CLUT4):
        raise SourceError("INVALID_ARGUMENT", "CLUT4 target dimensions exceed Saturn bounds")
    if (
        not isinstance(tint, (tuple, list))
        or len(tint) != 3
        or any(not isinstance(c, (int, float)) or isinstance(c, bool) or not math.isfinite(c) or not 0.0 <= c <= 1.0 for c in tint)
    ):
        raise SourceError("INVALID_ARGUMENT", "Source tint channels must be finite in [0, 1]")
    if not isinstance(cutoff, int) or isinstance(cutoff, bool) or not 1 <= cutoff <= 255:
        raise SourceError("INVALID_ARGUMENT", "Transparency cutoff must be in 1..255")
    if not isinstance(gain, (int, float)) or isinstance(gain, bool) or not math.isfinite(gain) or not 0.1 <= gain <= 4.0:
        raise SourceError("INVALID_ARGUMENT", "Source brightness gain must be finite in [0.1, 4.0]")

    scaled = resample_rgba(rgba, src_w, src_h, dst_w, dst_h)
    tr, tg, tb = float(tint[0]) * float(gain), float(tint[1]) * float(gain), float(tint[2]) * float(gain)
    colors = []
    opaque_count = 0
    for idx in range(0, len(scaled), 4):
        r, g, b, a = scaled[idx], scaled[idx + 1], scaled[idx + 2], scaled[idx + 3]
        if additive:
            # Halo additive (blend=3) sprites use black/low-luminance pixels as transparent.
            r_eff = min(255, int(round(r * (a / 255.0) * tr)))
            g_eff = min(255, int(round(g * (a / 255.0) * tg)))
            b_eff = min(255, int(round(b * (a / 255.0) * tb)))
            if max(r_eff, g_eff, b_eff) < cutoff:
                colors.append(0)
            else:
                color = rgb555(r_eff, g_eff, b_eff)
                if (color & 0x7FFF) == 0:
                    colors.append(0)
                else:
                    colors.append(color)
                    opaque_count += 1
        else:
            if a < cutoff:
                colors.append(0)
            else:
                r_eff = min(255, int(round(r * tr)))
                g_eff = min(255, int(round(g * tg)))
                b_eff = min(255, int(round(b * tb)))
                colors.append(rgb555(r_eff, g_eff, b_eff))
                opaque_count += 1

    if opaque_count == 0:
        raise SourceError("INTEGRITY", "Quantized source frame has zero visible pixels")

    payload, decoded = encode_clut4(colors, width=dst_w, height=dst_h)
    if decode_clut4(payload, width=dst_w, height=dst_h) != decoded:
        raise SourceError("INTEGRITY", "CLUT4 round-trip verification failed")
    return EncodedFrame(
        width=dst_w,
        height=dst_h,
        tex_format=PROJ_TEX_CLUT4,
        blend=blend,
        payload=payload,
        crc32=_crc32(payload),
    )


def _dedup_frames_for_slots(slots):
    """Deduplicate identical contiguous frame sequences across editions deterministically."""
    global_frames = []
    seq_index = {}
    slot_refs = []
    for slot in slots:
        key = tuple(
            (fr.width, fr.height, fr.tex_format, fr.blend, fr.crc32, fr.payload)
            for fr in slot.frames
        )
        if key in seq_index:
            first = seq_index[key]
        else:
            first = len(global_frames)
            seq_index[key] = first
            global_frames.extend(slot.frames)
        slot_refs.append((slot, first, len(slot.frames)))
    return slot_refs, tuple(global_frames)


def encode_projectile_fx_bank(slots):
    """Encode projectile slot specs into a sector-aligned ``HCPF`` v1 binary bank."""
    if not slots or len(slots) > 2 * PROJ_VISUAL_COUNT:
        raise SourceError("CAPACITY", "Projectile slot row count exceeds HCPF v1 limit")

    seen = set()
    per_edition = {EDITION_XBOX: 0, EDITION_PC: 0}
    for slot in slots:
        if slot.edition not in (EDITION_XBOX, EDITION_PC):
            raise SourceError("INVALID_ARGUMENT", "Invalid projectile slot edition")
        if not 0 <= slot.kind < PROJ_VISUAL_COUNT:
            raise SourceError("INVALID_ARGUMENT", "Invalid projectile visual kind")
        if (slot.edition, slot.kind) in seen:
            raise SourceError("INTEGRITY", "Duplicate projectile slot for edition")
        seen.add((slot.edition, slot.kind))
        max_frames = PROJ_FLAME_MAX_FRAMES if slot.kind == PROJ_VISUAL_FLAMETHROWER else PROJ_SLOT_MAX_FRAMES
        if not 1 <= len(slot.frames) <= max_frames:
            raise SourceError("CAPACITY", "Projectile slot frame count exceeds HCPF v1 limit")
        if not 1 <= slot.frame_ticks <= 30:
            raise SourceError("INVALID_ARGUMENT", "Projectile frame_ticks out of bounds")
        if not 0 <= slot.blend <= PROJ_BLEND_MESH:
            raise SourceError("INVALID_ARGUMENT", "Projectile blend mode out of bounds")
        if not 0 <= slot.flags <= (PROJ_FLAG_AGE_INDEXED | PROJ_FLAG_STREAK | PROJ_FLAG_HEAD_ORB):
            raise SourceError("INVALID_ARGUMENT", "Projectile flags out of bounds")
        if (slot.flags & PROJ_FLAG_HEAD_ORB) and len(slot.frames) < 2:
            raise SourceError("INVALID_ARGUMENT", "PROJ_FLAG_HEAD_ORB slot requires at least 2 frames")
        if not 0 <= slot.scale_end_q8 <= 0xFFFF:
            raise SourceError("INVALID_ARGUMENT", "Projectile scale_end_q8 out of bounds")
        if slot.trail_length_q16 < 0:
            raise SourceError("INVALID_ARGUMENT", "Projectile trail length must be non-negative")
        if not _valid_proj_extent(slot.extent_q16):
            raise SourceError("INVALID_ARGUMENT", "Projectile billboard extent out of bounds")
        per_edition[slot.edition] += len(slot.frames)
        if per_edition[slot.edition] > PROJ_TOTAL_FRAMES_PER_EDITION:
            raise SourceError("CAPACITY", "Edition projectile frame count exceeds Saturn VDP1 bound")

    slot_refs, global_frames = _dedup_frames_for_slots(slots)
    if not global_frames or len(global_frames) > 2 * PROJ_TOTAL_FRAMES_PER_EDITION:
        raise SourceError("CAPACITY", "Total projectile frame rows exceed HCPF v1 limit")

    table_bytes = PROJ_HEADER.size + len(slot_refs) * PROJ_SLOT.size + len(global_frames) * PROJ_FRAME.size
    index_bytes = table_bytes + _sector_pad(table_bytes)

    offsets = []
    byte_offset = index_bytes
    for fr in global_frames:
        if not _valid_dims(fr.width, fr.height, fr.tex_format) or not 0 <= fr.blend <= PROJ_BLEND_MESH:
            raise SourceError("INTEGRITY", "Invalid projectile frame metadata")
        if len(fr.payload) != _payload_bytes(fr.width, fr.height, fr.tex_format):
            raise SourceError("INTEGRITY", "Projectile frame payload size mismatch")
        if fr.crc32 != _crc32(fr.payload):
            raise SourceError("INTEGRITY", "Projectile frame CRC mismatch")
        offsets.append(byte_offset)
        byte_offset += len(fr.payload) + _sector_pad(len(fr.payload))
    file_bytes = byte_offset

    out = bytearray(index_bytes)
    PROJ_HEADER.pack_into(out, 0, PROJ_MAGIC, PROJ_VERSION, len(slot_refs), len(global_frames), file_bytes)
    pos = PROJ_HEADER.size
    for slot, first, count in slot_refs:
        w, h, ax, ay = slot.extent_q16
        PROJ_SLOT.pack_into(
            out,
            pos,
            slot.edition,
            slot.kind,
            slot.frame_ticks,
            slot.blend,
            slot.flags,
            0,
            first,
            count,
            slot.scale_end_q8,
            slot.trail_length_q16,
            w,
            h,
            ax,
            ay,
            0,
        )
        pos += PROJ_SLOT.size
    for fr, off in zip(global_frames, offsets):
        PROJ_FRAME.pack_into(
            out,
            pos,
            fr.width,
            fr.height,
            fr.tex_format,
            fr.blend,
            0,
            off,
            len(fr.payload),
            fr.crc32,
        )
        pos += PROJ_FRAME.size

    for fr, off in zip(global_frames, offsets):
        if len(out) != off:
            raise SourceError("INTEGRITY", "Projectile frame sector offset misaligned")
        out.extend(fr.payload)
        out.extend(bytes(_sector_pad(len(fr.payload))))
    if len(out) != file_bytes:
        raise SourceError("INTEGRITY", "Projectile bank final byte size mismatch")
    return bytes(out)


def validate_projectile_fx_bank(data):
    """Validate ``PROJFX.HCP`` against every rule in ``tracer_layer.c::read_proj_disc_index``."""
    if not isinstance(data, (bytes, bytearray)) or len(data) < SECTOR_BYTES:
        raise SourceError("INTEGRITY", "PROJFX bank is shorter than one disc sector")
    magic, version, slot_rows, frame_rows, file_bytes = PROJ_HEADER.unpack_from(data, 0)
    if magic != PROJ_MAGIC or version != PROJ_VERSION or file_bytes != len(data):
        raise SourceError("INTEGRITY", "PROJFX header magic, version, or file_bytes mismatch")
    if not 1 <= slot_rows <= 2 * PROJ_VISUAL_COUNT or not 1 <= frame_rows <= 2 * PROJ_TOTAL_FRAMES_PER_EDITION:
        raise SourceError("INTEGRITY", "PROJFX header row counts out of bounds")

    table_bytes = PROJ_HEADER.size + slot_rows * PROJ_SLOT.size + frame_rows * PROJ_FRAME.size
    index_bytes = table_bytes + _sector_pad(table_bytes)
    if index_bytes > len(data):
        raise SourceError("CAPACITY", "PROJFX index exceeds file size")

    slot_off = PROJ_HEADER.size
    frame_off = slot_off + slot_rows * PROJ_SLOT.size
    expected_offset = index_bytes
    frames = []
    for f in range(frame_rows):
        w, h, fmt, blend, _pad, off, length, crc = PROJ_FRAME.unpack_from(data, frame_off + f * PROJ_FRAME.size)
        if (
            not _valid_dims(w, h, fmt)
            or blend > PROJ_BLEND_MESH
            or length != _payload_bytes(w, h, fmt)
            or off != expected_offset
            or off > len(data)
            or length > len(data) - off
        ):
            raise SourceError("INTEGRITY", f"PROJFX frame {f} header invalid")
        payload = bytes(data[off : off + length])
        if _crc32(payload) != crc:
            raise SourceError("INTEGRITY", f"PROJFX frame {f} CRC32 mismatch")
        if fmt == PROJ_TEX_CLUT4:
            decode_clut4(payload, width=w, height=h)
        sectors = (length + SECTOR_BYTES - 1) // SECTOR_BYTES
        expected_offset += sectors * SECTOR_BYTES
        frames.append({"width": w, "height": h, "format": fmt, "blend": blend, "offset": off, "bytes": length, "crc32": crc})
    if expected_offset != len(data):
        raise SourceError("INTEGRITY", "PROJFX frame payload extents do not match file_bytes")

    editions = {EDITION_XBOX: {"slots": {}, "frames": 0, "vram_bytes": 0}, EDITION_PC: {"slots": {}, "frames": 0, "vram_bytes": 0}}
    for s in range(slot_rows):
        (
            row_ed,
            kind,
            frame_ticks,
            blend,
            flags,
            _pad0,
            first,
            count,
            scale_end,
            trail_len,
            ew,
            eh,
            eax,
            eay,
            _pad1,
        ) = PROJ_SLOT.unpack_from(data, slot_off + s * PROJ_SLOT.size)
        max_count = PROJ_FLAME_MAX_FRAMES if kind == PROJ_VISUAL_FLAMETHROWER else PROJ_SLOT_MAX_FRAMES
        valid_flags = PROJ_FLAG_AGE_INDEXED | PROJ_FLAG_STREAK | PROJ_FLAG_HEAD_ORB
        if (
            row_ed > EDITION_PC
            or kind >= PROJ_VISUAL_COUNT
            or not 1 <= frame_ticks <= 30
            or blend > PROJ_BLEND_MESH
            or (flags & ~valid_flags)
            or not 1 <= count <= max_count
            or ((flags & PROJ_FLAG_HEAD_ORB) and count < 2)
            or first + count > frame_rows
            or trail_len < 0
            or not _valid_proj_extent((ew, eh, eax, eay))
        ):
            raise SourceError("INTEGRITY", f"PROJFX slot {s} fields invalid")
        ed_info = editions[row_ed]
        if kind in ed_info["slots"] or ed_info["frames"] + count > PROJ_TOTAL_FRAMES_PER_EDITION:
            raise SourceError("INTEGRITY", f"PROJFX slot {s} duplicates kind or exceeds edition frame limit")
        ed_info["slots"][kind] = {
            "first": first,
            "count": count,
            "frame_ticks": frame_ticks,
            "blend": blend,
            "flags": flags,
            "scale_end_q8": scale_end or 256,
            "trail_length_q16": trail_len,
            "extent_q16": [ew, eh, eax, eay],
        }
        ed_info["frames"] += count
        for j in range(count):
            fr = frames[first + j]
            ed_info["vram_bytes"] += _vram_bytes(fr["width"], fr["height"], fr["format"])

    for ed_id, ed_info in editions.items():
        if not ed_info["frames"]:
            raise SourceError("MISSING_SOURCE", f"PROJFX edition {ed_id} has zero frames")

    return {
        "slot_rows": slot_rows,
        "frame_rows": frame_rows,
        "index_bytes": index_bytes,
        "file_bytes": file_bytes,
        "editions": editions,
    }


def encode_shield_fx_bank(slots):
    """Encode shield effect slot specs into a sector-aligned ``HCSF`` v1 binary bank."""
    if not slots or len(slots) > 2 * SHIELD_FX_COUNT:
        raise SourceError("CAPACITY", "Shield FX slot row count exceeds HCSF v1 limit")

    seen = set()
    per_edition = {EDITION_XBOX: 0, EDITION_PC: 0}
    for slot in slots:
        if slot.edition not in (EDITION_XBOX, EDITION_PC):
            raise SourceError("INVALID_ARGUMENT", "Invalid shield slot edition")
        if not 0 <= slot.kind < SHIELD_FX_COUNT:
            raise SourceError("INVALID_ARGUMENT", "Invalid shield effect kind")
        if (slot.edition, slot.kind) in seen:
            raise SourceError("INTEGRITY", "Duplicate shield slot for edition")
        seen.add((slot.edition, slot.kind))
        if not 1 <= len(slot.frames) <= SHIELD_SLOT_MAX_FRAMES:
            raise SourceError("CAPACITY", "Shield slot frame count exceeds HCSF v1 limit")
        if not 1 <= slot.frame_ticks <= 30:
            raise SourceError("INVALID_ARGUMENT", "Shield frame_ticks out of bounds")
        if not 0 <= slot.blend <= SHIELD_BLEND_OPAQUE:
            raise SourceError("INVALID_ARGUMENT", "Shield blend mode out of bounds")
        if not 0 <= slot.scale_q8 <= 0xFFFF:
            raise SourceError("INVALID_ARGUMENT", "Shield scale_q8 out of bounds")
        per_edition[slot.edition] += len(slot.frames)
        if per_edition[slot.edition] > SHIELD_TOTAL_FRAMES_PER_EDITION:
            raise SourceError("CAPACITY", "Edition shield frame count exceeds Saturn VDP1 bound")

    slot_refs, global_frames = _dedup_frames_for_slots(slots)
    if not global_frames or len(global_frames) > 2 * SHIELD_TOTAL_FRAMES_PER_EDITION:
        raise SourceError("CAPACITY", "Total shield frame rows exceed HCSF v1 limit")

    table_bytes = SHIELD_HEADER.size + len(slot_refs) * SHIELD_SLOT.size + len(global_frames) * SHIELD_FRAME.size
    index_bytes = table_bytes + _sector_pad(table_bytes)

    offsets = []
    byte_offset = index_bytes
    for fr in global_frames:
        if not _valid_dims(fr.width, fr.height, fr.tex_format) or not 0 <= fr.blend <= SHIELD_BLEND_OPAQUE:
            raise SourceError("INTEGRITY", "Invalid shield frame metadata")
        if len(fr.payload) != _payload_bytes(fr.width, fr.height, fr.tex_format):
            raise SourceError("INTEGRITY", "Shield frame payload size mismatch")
        if fr.crc32 != _crc32(fr.payload):
            raise SourceError("INTEGRITY", "Shield frame CRC mismatch")
        offsets.append(byte_offset)
        byte_offset += len(fr.payload) + _sector_pad(len(fr.payload))
    file_bytes = byte_offset

    out = bytearray(index_bytes)
    SHIELD_HEADER.pack_into(out, 0, SHIELD_MAGIC, SHIELD_VERSION, len(slot_refs), len(global_frames), file_bytes)
    pos = SHIELD_HEADER.size
    for slot, first, count in slot_refs:
        SHIELD_SLOT.pack_into(
            out,
            pos,
            slot.edition,
            slot.kind,
            slot.frame_ticks,
            slot.blend,
            first,
            count,
            slot.scale_q8,
        )
        pos += SHIELD_SLOT.size
    for fr, off in zip(global_frames, offsets):
        SHIELD_FRAME.pack_into(
            out,
            pos,
            fr.width,
            fr.height,
            fr.tex_format,
            fr.blend,
            0,
            off,
            len(fr.payload),
            fr.crc32,
        )
        pos += SHIELD_FRAME.size

    for fr, off in zip(global_frames, offsets):
        if len(out) != off:
            raise SourceError("INTEGRITY", "Shield frame sector offset misaligned")
        out.extend(fr.payload)
        out.extend(bytes(_sector_pad(len(fr.payload))))
    if len(out) != file_bytes:
        raise SourceError("INTEGRITY", "Shield bank final byte size mismatch")
    return bytes(out)


def validate_shield_fx_bank(data):
    """Validate ``SHIELDFX.HCS`` against every rule in ``shield_fx_layer.c::read_disc_index``."""
    if not isinstance(data, (bytes, bytearray)) or len(data) < SECTOR_BYTES:
        raise SourceError("INTEGRITY", "SHIELDFX bank is shorter than one disc sector")
    magic, version, slot_rows, frame_rows, file_bytes = SHIELD_HEADER.unpack_from(data, 0)
    if magic != SHIELD_MAGIC or version != SHIELD_VERSION or file_bytes != len(data):
        raise SourceError("INTEGRITY", "SHIELDFX header magic, version, or file_bytes mismatch")
    if not 1 <= slot_rows <= 2 * SHIELD_FX_COUNT or not 1 <= frame_rows <= 2 * SHIELD_TOTAL_FRAMES_PER_EDITION:
        raise SourceError("INTEGRITY", "SHIELDFX header row counts out of bounds")

    table_bytes = SHIELD_HEADER.size + slot_rows * SHIELD_SLOT.size + frame_rows * SHIELD_FRAME.size
    index_bytes = table_bytes + _sector_pad(table_bytes)
    if index_bytes > len(data):
        raise SourceError("CAPACITY", "SHIELDFX index exceeds file size")

    slot_off = SHIELD_HEADER.size
    frame_off = slot_off + slot_rows * SHIELD_SLOT.size
    expected_offset = index_bytes
    frames = []
    for f in range(frame_rows):
        w, h, fmt, blend, _pad, off, length, crc = SHIELD_FRAME.unpack_from(data, frame_off + f * SHIELD_FRAME.size)
        if (
            not _valid_dims(w, h, fmt)
            or blend > SHIELD_BLEND_OPAQUE
            or length != _payload_bytes(w, h, fmt)
            or off != expected_offset
            or off > len(data)
            or length > len(data) - off
        ):
            raise SourceError("INTEGRITY", f"SHIELDFX frame {f} header invalid")
        payload = bytes(data[off : off + length])
        if _crc32(payload) != crc:
            raise SourceError("INTEGRITY", f"SHIELDFX frame {f} CRC32 mismatch")
        if fmt == SHIELD_TEX_CLUT4:
            decode_clut4(payload, width=w, height=h)
        sectors = (length + SECTOR_BYTES - 1) // SECTOR_BYTES
        expected_offset += sectors * SECTOR_BYTES
        frames.append({"width": w, "height": h, "format": fmt, "blend": blend, "offset": off, "bytes": length, "crc32": crc})
    if expected_offset != len(data):
        raise SourceError("INTEGRITY", "SHIELDFX frame payload extents do not match file_bytes")

    editions = {EDITION_XBOX: {"slots": {}, "frames": 0, "vram_bytes": 0}, EDITION_PC: {"slots": {}, "frames": 0, "vram_bytes": 0}}
    for s in range(slot_rows):
        row_ed, kind, frame_ticks, blend, first, count, scale_q8 = SHIELD_SLOT.unpack_from(
            data, slot_off + s * SHIELD_SLOT.size
        )
        if (
            row_ed > EDITION_PC
            or kind >= SHIELD_FX_COUNT
            or not 1 <= frame_ticks <= 30
            or blend > SHIELD_BLEND_OPAQUE
            or not 1 <= count <= SHIELD_SLOT_MAX_FRAMES
            or first + count > frame_rows
        ):
            raise SourceError("INTEGRITY", f"SHIELDFX slot {s} fields invalid")
        ed_info = editions[row_ed]
        if kind in ed_info["slots"] or ed_info["frames"] + count > SHIELD_TOTAL_FRAMES_PER_EDITION:
            raise SourceError("INTEGRITY", f"SHIELDFX slot {s} duplicates kind or exceeds edition frame limit")
        ed_info["slots"][kind] = {
            "first": first,
            "count": count,
            "frame_ticks": frame_ticks,
            "blend": blend,
            "scale_q8": scale_q8 or 256,
        }
        ed_info["frames"] += count
        for j in range(count):
            fr = frames[first + j]
            ed_info["vram_bytes"] += _vram_bytes(fr["width"], fr["height"], fr["format"])

    for ed_id, ed_info in editions.items():
        if not ed_info["frames"]:
            raise SourceError("MISSING_SOURCE", f"SHIELDFX edition {ed_id} has zero frames")

    return {
        "slot_rows": slot_rows,
        "frame_rows": frame_rows,
        "index_bytes": index_bytes,
        "file_bytes": file_bytes,
        "editions": editions,
    }


class _WeaponEffectSource:
    """Verified reader over an already-cooked ``WEAPON-FX.hsp`` source pack."""

    def __init__(self, effect_pack, *, expected_effect_sha=None):
        source = checked_path(effect_pack)
        if source.stat().st_size > MAX_WEAPON_EFFECT_PACK:
            raise SourceError("CAPACITY", "Weapon effects pack exceeds source budget")
        raw = source.read_bytes()
        sha = _sha256(raw)
        if expected_effect_sha is not None and sha != expected_effect_sha:
            raise SourceError("INTEGRITY", "Weapon effects pack differs from verified receipt")
        doc = inspect_pack(raw, limit=MAX_WEAPON_EFFECT_PACK)
        if doc.get("content") != "weapon-firing-sprites-v1":
            raise SourceError("INTEGRITY", "Weapon effects pack has unexpected content tag")
        self.sha256 = sha
        self.doc = doc
        self._raw = raw
        self._start = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) & ~15
        self._chunks = {row["name"]: row for row in doc["chunks"]}
        self._pages = {}

    def chunk(self, name):
        row = self._chunks.get(name)
        if row is None:
            raise SourceError("MISSING_SOURCE", f"Required chunk missing from WEAPON-FX.hsp: {name}")
        offset = self._start + row["payload_offset"]
        return self._raw[offset : offset + row["bytes"]]

    def page(self, edition, map_name):
        key = (edition, map_name)
        if key not in self._pages:
            matches = [row for row in self.doc.get("maps", ()) if row["edition"] == edition and row["map"] == map_name]
            if len(matches) != 1:
                raise SourceError("MISSING_SOURCE", f"Source map page missing in WEAPON-FX.hsp: {edition}:{map_name}")
            entry = matches[0]
            data = json.loads(self.chunk(entry["chunk"]))
            self._pages[key] = (entry, data)
        return self._pages[key]


def _find_sequence_by_tag(page, tag_path, *, sequence_index=0):
    matches = [
        (key, seq)
        for key, seq in sorted(page.get("sequences", {}).items())
        if seq.get("tag") == tag_path and seq.get("sequence") == sequence_index
    ]
    if len(matches) != 1:
        raise SourceError("MISSING_SOURCE", f"Expected unique bitmap sequence for {tag_path}")
    return matches[0]


def _find_sequence_first_of(page, tag_candidates, *, sequence_index=0):
    for tag_path in tag_candidates:
        matches = [
            (key, seq)
            for key, seq in sorted(page.get("sequences", {}).items())
            if seq.get("tag") == tag_path and seq.get("sequence") == sequence_index
        ]
        if len(matches) == 1:
            return matches[0]
    raise SourceError(
        "MISSING_SOURCE",
        f"Expected owned bitmap sequence from candidates: {', '.join(tag_candidates)}",
    )


def _find_weapon_trigger(page, weapon_id, trigger_index):
    weapons = [w for w in page.get("weapons", ()) if w.get("weapon") == weapon_id]
    if len(weapons) != 1:
        raise SourceError("MISSING_SOURCE", f"Expected weapon {weapon_id} in WEAPON-FX page")
    triggers = weapons[0].get("triggers", ())
    if not 0 <= trigger_index < len(triggers):
        raise SourceError("MISSING_SOURCE", f"Expected trigger {trigger_index} on weapon {weapon_id}")
    return triggers[trigger_index]


def _find_contrail_attachment(trigger, expected_path):
    for att in trigger.get("attachments", ()):
        tag = att.get("tag") or {}
        if tag.get("class") == "cont" and tag.get("path") == expected_path and att.get("contrail"):
            return att["contrail"]
    raise SourceError("MISSING_SOURCE", f"Expected contrail attachment {expected_path}")


def _extract_effect_particle_tint(raw_hex):
    raw = bytes.fromhex(raw_hex)
    if len(raw) < _EFFECT_PARTICLE_MIN_BYTES:
        raise SourceError("INTEGRITY", "EffectParticle raw block shorter than tint fields")
    a, r, g, b = struct.unpack_from("<4f", raw, _EFFECT_PARTICLE_TINT_LOWER_OFFSET)
    if any(not math.isfinite(v) or not 0.0 <= v <= 1.0 for v in (a, r, g, b)):
        raise SourceError("INTEGRITY", "EffectParticle tint contains out-of-range values")
    return (r, g, b)


def _decode_sequence_frames(
    source,
    seq,
    *,
    dst_w,
    dst_h,
    blend,
    additive,
    tint=(1.0, 1.0, 1.0),
    cutoff=16,
    gain=1.0,
    expected_frames=None,
    frame_indices=None,
):
    raw_frames = seq.get("frames") or ()
    if not raw_frames:
        raise SourceError("MISSING_SOURCE", f"Source bitmap sequence has zero frames: {seq.get('tag')}")
    if expected_frames is not None and len(raw_frames) != expected_frames:
        raise SourceError(
            "INTEGRITY",
            f"Source bitmap sequence {seq.get('tag')} has {len(raw_frames)} frames, expected {expected_frames}",
        )
    selected = range(len(raw_frames)) if frame_indices is None else frame_indices
    encoded = []
    provenance = []
    for index in selected:
        if not 0 <= index < len(raw_frames):
            raise SourceError("INTEGRITY", f"Frame index {index} out of bounds for {seq.get('tag')}")
        frame = raw_frames[index]
        left, top, right, bottom = frame["rect"]
        src_w, src_h = right - left, bottom - top
        rgba = source.chunk(frame["chunk"])
        item = quantize_clut4_frame(
            rgba,
            src_w,
            src_h,
            dst_w,
            dst_h,
            blend=blend,
            additive=additive,
            tint=tint,
            cutoff=cutoff,
            gain=gain,
        )
        encoded.append(item)
        provenance.append(
            {
                "frame": index,
                "source_rect": [left, top, right, bottom],
                "source_rgba_sha256": _sha256(rgba),
                "width": item.width,
                "height": item.height,
                "clut4_sha256": _sha256(item.payload),
                "crc32": item.crc32,
            }
        )
    return tuple(encoded), provenance


def _flamethrower_stage_params(stage_idx, total_stages):
    """Derive per-stage fire luminance, cutoff, and Saturn VDP1 blend for cloud fire.

    Owned PC ``weapons\\flamethrower\\bitmaps\\cloud fire`` is authored for additive
    blending (blend=3). Young/mid stages use textured OPAQUE CLUT4 with controlled gain
    so swirling orange-to-yellow-to-white fire gradients stay crisp without blowing out
    into flat yellow discs. Outer expanding stages switch to VDP1 HALF_TRANSPARENT with
    warm fiery orange-amber tint (R >> G) and high alpha cutoff so overlapping billows
    blend smoothly into volumetric fire without olive-green tinting or mesh checkerboards.
    """
    t = stage_idx / float(max(1, total_stages - 1))
    if t < 0.22:
        u = t / 0.22
        tint = (1.0, 0.96 - 0.06 * u, 0.90 - 0.28 * u)
        gain = 1.82 - 0.10 * u
        cutoff = int(round(112 - 6 * u))
        blend = PROJ_BLEND_OPAQUE
    elif t < 0.54:
        u = (t - 0.22) / 0.32
        tint = (1.0, 0.88 - 0.16 * u, 0.58 - 0.34 * u)
        gain = 1.72 - 0.08 * u
        cutoff = int(round(106 + 8 * u))
        blend = PROJ_BLEND_OPAQUE
    else:
        u = (t - 0.54) / 0.46
        tint = (1.0, 0.58 - 0.18 * u, 0.18 - 0.10 * u)
        gain = 2.55 - 0.45 * u
        cutoff = int(round(118 + 26 * u))
        blend = PROJ_BLEND_HALF
    return tint, gain, cutoff, blend


def _decode_flamethrower_frames(source, seq):
    """Cook 30 crisp 24x24 CLUT4 multi-stage frames from the 60-frame owned PC cloud fire."""
    raw_frames = seq.get("frames") or ()
    if len(raw_frames) != PROJ_FLAME_MAX_FRAMES:
        raise SourceError(
            "INTEGRITY",
            f"Source bitmap sequence {seq.get('tag')} has {len(raw_frames)} frames, expected {PROJ_FLAME_MAX_FRAMES}",
        )
    encoded = []
    provenance = []
    for stage_idx in range(PROJ_FLAME_COOKED_FRAMES):
        src_index = stage_idx * 2
        frame = raw_frames[src_index]
        left, top, right, bottom = frame["rect"]
        src_w, src_h = right - left, bottom - top
        rgba = source.chunk(frame["chunk"])
        tint, gain, cutoff, blend = _flamethrower_stage_params(stage_idx, PROJ_FLAME_COOKED_FRAMES)
        item = quantize_clut4_frame(
            rgba,
            src_w,
            src_h,
            24,
            24,
            blend=blend,
            additive=True,
            tint=tint,
            cutoff=cutoff,
            gain=gain,
        )
        encoded.append(item)
        provenance.append(
            {
                "frame": src_index,
                "stage": stage_idx,
                "blend": blend,
                "source_rect": [left, top, right, bottom],
                "source_rgba_sha256": _sha256(rgba),
                "width": item.width,
                "height": item.height,
                "clut4_sha256": _sha256(item.payload),
                "crc32": item.crc32,
            }
        )
    return tuple(encoded), provenance


def _write_private_bundle(output, files, *, check=None):
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", f"Output or staging already exists: {target.name}")
    staging.mkdir(parents=True, exist_ok=False)
    for filename, payload in files:
        if check:
            check()
        path = staging / filename
        with path.open("xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha256(path.read_bytes()) != _sha256(payload):
            raise SourceError("INTEGRITY", f"Output failed readback verification: {filename}")
    if check:
        check()
    _private_output(target)
    staging.rename(target)
    return target


def build_projectile_fx_pack(*, effect_pack, expected_effect_sha=None, output, cancel=None, progress=None):
    """Cook ``PROJFX.HCP`` (``HCPF`` v1) and ``MANIFEST.json`` from verified ``WEAPON-FX.hsp``."""
    if cancel and cancel():
        raise Cancelled()
    budget = Budget(180, cancel, progress)

    def check():
        budget.check()
        return False

    budget.check(stage="cook-proj-fx")
    source = _WeaponEffectSource(effect_pack, expected_effect_sha=expected_effect_sha)
    _, xbox_page = source.page("xbox", "beavercreek")
    pc_entry, pc_page = source.page("pc", "dangercanyon")

    # Verify PC-imported weapon coverage for Xbox edition (Fuel Rod Gun=8, Flamethrower=9).
    imported = {
        row["weapon"] if isinstance(row, dict) else row
        for row in xbox_page.get("imported_weapons", ())
    }
    if not {8, 9}.issubset(imported):
        raise SourceError("MISSING_SOURCE", "Xbox WEAPON-FX page must record PC imports for weapons 8 and 9")

    slots = []
    evidence = []

    for ed_id, ed_name, map_name in EDITION_SOURCES:
        budget.check(stage="cook-proj-fx", edition=ed_name, map=map_name)
        page_entry, page = source.page(ed_name, map_name)

        # Shared owned Plasma Pistol contrail sequence (horizontal along U).
        pp_charged_trig = _find_weapon_trigger(page, 7, 1)
        pp_charged_cont = _find_contrail_attachment(pp_charged_trig, "weapons\\plasma rifle\\plasma charged bolt")
        pp_charged_seq = page["sequences"][pp_charged_cont["sequences"][0]]

        # 0: Plasma Pistol tap bolt (elongated bright emerald plasma bolt streak, not hollow decal).
        tap_tint = (0.40, 1.00, 0.47)
        tap_frames, tap_prov = _decode_sequence_frames(
            source,
            pp_charged_seq,
            dst_w=32,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=tap_tint,
            cutoff=48,
            gain=1.25,
            expected_frames=1,
        )
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_PLASMA_PISTOL_TAP,
                frame_ticks=1,
                blend=PROJ_BLEND_HALF,
                flags=PROJ_FLAG_STREAK,
                scale_end_q8=256,
                trail_length_q16=_q16(0.42),
                extent_q16=(_q16(0.24), _q16(0.24), _q16(0.12), _q16(0.12)),
                frames=tap_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_PLASMA_PISTOL_TAP,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_PLASMA_PISTOL_TAP],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "bitmap_tag": pp_charged_seq["tag"],
                "bitmap_datum": pp_charged_seq["datum"],
                "sequence_key": pp_charged_cont["sequences"][0],
                "source_tint_rgb": list(tap_tint),
                "frames": tap_prov,
            }
        )

        # 1: Plasma Pistol overcharged bolt (2-part: big pulsing solid neon-green head orb + energy tail).
        pp_orb_key, pp_orb_seq = _find_sequence_first_of(
            pc_page,
            (
                "effects\\particles\\energy\\bitmaps\\charge c energy",
                "effects\\particles\\lens flare\\bitmaps\\flares pr overcharge",
                "effects\\particles\\lens flare\\bitmaps\\flares_generic",
            ),
        )
        pp_orb_tint = (0.15, 1.00, 0.25)
        pp_orb_frames, pp_orb_prov = _decode_sequence_frames(
            source,
            pp_orb_seq,
            dst_w=24,
            dst_h=24,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=pp_orb_tint,
            cutoff=32,
            gain=1.35,
            frame_indices=(0,),
        )
        pp_tail_tint = (0.30, 1.00, 0.35)
        pp_tail_frames, pp_tail_prov = _decode_sequence_frames(
            source,
            pp_charged_seq,
            dst_w=32,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=pp_tail_tint,
            cutoff=48,
            gain=1.25,
            expected_frames=1,
        )
        pp_charged_w = 0.45
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_PLASMA_PISTOL_CHARGED,
                frame_ticks=1,
                blend=PROJ_BLEND_HALF,
                flags=PROJ_FLAG_STREAK | PROJ_FLAG_HEAD_ORB,
                scale_end_q8=256,
                trail_length_q16=_q16(0.65),
                extent_q16=(_q16(pp_charged_w), _q16(pp_charged_w), _q16(pp_charged_w * 0.5), _q16(pp_charged_w * 0.5)),
                frames=pp_orb_frames + pp_tail_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_PLASMA_PISTOL_CHARGED,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_PLASMA_PISTOL_CHARGED],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "head_orb_tag": pp_orb_seq["tag"],
                "head_orb_datum": pp_orb_seq["datum"],
                "head_orb_sequence_key": pp_orb_key,
                "bitmap_tag": pp_charged_seq["tag"],
                "bitmap_datum": pp_charged_seq["datum"],
                "sequence_key": pp_charged_cont["sequences"][0],
                "frames": pp_orb_prov + pp_tail_prov,
            }
        )

        # 2: Plasma Rifle / Ghost / Banshee primary bolt (electric-cyan glowing head orb + streak tail).
        pr_trig = _find_weapon_trigger(page, 5, 0)
        pr_cont = _find_contrail_attachment(pr_trig, "weapons\\plasma rifle\\plasma")
        pr_seq = page["sequences"][pr_cont["sequences"][0]]
        pr_w = max(0.24, min(0.50, float(pr_cont["states"][0]["width"]) * 2.6))
        pr_orb_tint = (0.35, 0.92, 1.00)
        pr_orb_frames, pr_orb_prov = _decode_sequence_frames(
            source,
            pp_orb_seq,
            dst_w=16,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=pr_orb_tint,
            cutoff=32,
            gain=1.35,
            frame_indices=(0,),
        )
        pr_tint = (0.70, 1.00, 1.00)
        pr_frames, pr_prov = _decode_sequence_frames(
            source,
            pr_seq,
            dst_w=32,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=pr_tint,
            cutoff=56,
            gain=1.45,
            expected_frames=1,
        )
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_PLASMA_RIFLE,
                frame_ticks=1,
                blend=PROJ_BLEND_HALF,
                flags=PROJ_FLAG_STREAK | PROJ_FLAG_HEAD_ORB,
                scale_end_q8=256,
                trail_length_q16=_q16(0.68),
                extent_q16=(_q16(pr_w), _q16(pr_w), _q16(pr_w * 0.5), _q16(pr_w * 0.5)),
                frames=pr_orb_frames + pr_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_PLASMA_RIFLE,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_PLASMA_RIFLE],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "head_orb_tag": pp_orb_seq["tag"],
                "head_orb_datum": pp_orb_seq["datum"],
                "head_orb_sequence_key": pp_orb_key,
                "bitmap_tag": pr_seq["tag"],
                "bitmap_datum": pr_seq["datum"],
                "sequence_key": pr_cont["sequences"][0],
                "source_tint_rgb": list(pr_tint),
                "frames": pr_orb_prov + pr_prov,
            }
        )

        # 3: Needler needle (vivid pink-magenta glowing needle tip + crystal streak tail).
        nd_trig = _find_weapon_trigger(page, 4, 0)
        nd_cont = _find_contrail_attachment(nd_trig, "weapons\\needler\\needler")
        nd_seq = page["sequences"][nd_cont["sequences"][0]]
        nd_w = max(0.18, min(0.40, float(nd_cont["states"][0]["width"]) * 4.5))
        nd_orb_tint = (1.00, 0.35, 1.00)
        nd_orb_frames, nd_orb_prov = _decode_sequence_frames(
            source,
            pp_orb_seq,
            dst_w=16,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=nd_orb_tint,
            cutoff=32,
            gain=1.40,
            frame_indices=(0,),
        )
        nd_tint = (1.00, 0.45, 1.00)
        nd_frames, nd_prov = _decode_sequence_frames(
            source,
            nd_seq,
            dst_w=32,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=nd_tint,
            cutoff=64,
            gain=1.75,
            expected_frames=1,
        )
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_NEEDLER,
                frame_ticks=1,
                blend=PROJ_BLEND_HALF,
                flags=PROJ_FLAG_STREAK | PROJ_FLAG_HEAD_ORB,
                scale_end_q8=256,
                trail_length_q16=_q16(0.50),
                extent_q16=(_q16(nd_w), _q16(nd_w), _q16(nd_w * 0.5), _q16(nd_w * 0.5)),
                frames=nd_orb_frames + nd_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_NEEDLER,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_NEEDLER],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "head_orb_tag": pp_orb_seq["tag"],
                "head_orb_datum": pp_orb_seq["datum"],
                "head_orb_sequence_key": pp_orb_key,
                "bitmap_tag": nd_seq["tag"],
                "bitmap_datum": nd_seq["datum"],
                "sequence_key": nd_cont["sequences"][0],
                "source_tint_rgb": list(nd_tint),
                "frames": nd_orb_prov + nd_prov,
            }
        )

        # 4: Fuel Rod Gun & Banshee Fuel Rod (2-part: neon-green head orb + neon-green beam trail).
        fr_trig = _find_weapon_trigger(pc_page, 8, 0)
        fr_cont = _find_contrail_attachment(fr_trig, "weapons\\plasma_cannon\\plasma_cannon_tail")
        fr_seq = pc_page["sequences"][fr_cont["sequences"][0]]
        fr_orb_key, fr_orb_seq = _find_sequence_first_of(
            pc_page,
            (
                "effects\\particles\\lens flare\\bitmaps\\flares pr overcharge",
                "effects\\particles\\energy\\bitmaps\\charge c energy",
                "effects\\particles\\lens flare\\bitmaps\\flares_generic",
            ),
        )
        fr_tint = (0.15, 1.00, 0.15)
        fr_orb_frames, fr_orb_prov = _decode_sequence_frames(
            source,
            fr_orb_seq,
            dst_w=24,
            dst_h=24,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=fr_tint,
            cutoff=32,
            gain=1.35,
            frame_indices=(0,),
        )
        fr_tail_frames, fr_tail_prov = _decode_sequence_frames(
            source,
            fr_seq,
            dst_w=32,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=fr_tint,
            cutoff=48,
            gain=1.30,
            expected_frames=1,
        )
        fr_w = max(0.38, min(0.60, float(fr_cont["states"][0]["width"]) * 2.6))
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_FUEL_ROD,
                frame_ticks=1,
                blend=PROJ_BLEND_HALF,
                flags=PROJ_FLAG_STREAK | PROJ_FLAG_HEAD_ORB,
                scale_end_q8=256,
                trail_length_q16=_q16(0.85),
                extent_q16=(_q16(fr_w), _q16(fr_w), _q16(fr_w * 0.5), _q16(fr_w * 0.5)),
                frames=fr_orb_frames + fr_tail_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_FUEL_ROD,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_FUEL_ROD],
                "source_map": "dangercanyon",
                "source_sha256": pc_entry["source_sha256"],
                "head_orb_tag": fr_orb_seq["tag"],
                "head_orb_datum": fr_orb_seq["datum"],
                "head_orb_sequence_key": fr_orb_key,
                "bitmap_tag": fr_seq["tag"],
                "bitmap_datum": fr_seq["datum"],
                "sequence_key": fr_cont["sequences"][0],
                "source_tint_rgb": list(fr_tint),
                "frames": fr_orb_prov + fr_tail_prov,
            }
        )

        # 5: Flamethrower 30-frame 24x24 multi-stage cloud fire flipbook (PC weapon 9; imported into Xbox).
        # Uses identical 9,600 B VDP1 VRAM as 60x16x16 with 2.25x higher texel detail and OPAQUE->HALF stages.
        fl_key, fl_seq = _find_sequence_by_tag(pc_page, "weapons\\flamethrower\\bitmaps\\cloud fire")
        fl_frames, fl_prov = _decode_flamethrower_frames(source, fl_seq)
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_FLAMETHROWER,
                frame_ticks=1,
                blend=PROJ_BLEND_OPAQUE,
                flags=PROJ_FLAG_AGE_INDEXED,
                scale_end_q8=560,
                trail_length_q16=_q16(0.32),
                extent_q16=(_q16(0.48), _q16(0.48), _q16(0.24), _q16(0.24)),
                frames=fl_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_FLAMETHROWER,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_FLAMETHROWER],
                "source_map": "dangercanyon",
                "source_sha256": pc_entry["source_sha256"],
                "bitmap_tag": fl_seq["tag"],
                "bitmap_datum": fl_seq["datum"],
                "sequence_key": fl_key,
                "frames": fl_prov,
            }
        )

        # 6: Rocket Launcher & Rocket Warthog (owned exhaust flare + contrail tail + 3 expanding smoke puffs).
        rk_trig = _find_weapon_trigger(page, 3, 0)
        rk_cont = _find_contrail_attachment(rk_trig, "weapons\\rocket launcher\\exhaust")
        rk_seq = page["sequences"][rk_cont["sequences"][0]]
        rk_state = rk_cont["states"][0]
        lo = rk_state["color_lower"]
        hi = rk_state["color_upper"]
        rk_tint = tuple((float(lo[i]) + float(hi[i])) * 0.5 for i in (1, 2, 3))
        rk_w = max(0.36, min(0.60, float(rk_state["width"]) * 2.4))
        rk_orb_key, rk_orb_seq = _find_sequence_first_of(
            page,
            (
                "effects\\particles\\lens flare\\bitmaps\\flares_generic",
                "effects\\particles\\flash\\bitmaps\\flash h generic muzzle",
            ),
        )
        rk_orb_tint = (1.00, 0.78, 0.35)
        rk_orb_frames, rk_orb_prov = _decode_sequence_frames(
            source,
            rk_orb_seq,
            dst_w=16,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=rk_orb_tint,
            cutoff=14,
            gain=1.45,
            frame_indices=(0,),
        )
        rk_tail_frames, rk_tail_prov = _decode_sequence_frames(
            source,
            rk_seq,
            dst_w=32,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=False,
            tint=rk_tint,
            cutoff=24,
            gain=1.25,
            expected_frames=1,
        )
        rk_smoke_key, rk_smoke_seq = _find_sequence_first_of(
            page,
            (
                "effects\\particles\\solid\\bitmaps\\smoke",
                "effects\\particles\\air\\bitmaps\\smoke cloud",
                "effects\\particles\\air\\bitmaps\\smoke tank cannon",
            ),
        )
        smoke_len = len(rk_smoke_seq.get("frames") or ())
        if smoke_len >= 12:
            smoke_pick = (0, 5, 11)
        elif smoke_len >= 3:
            smoke_pick = (0, 1, 2)
        else:
            smoke_pick = (0, 0, 0)
        smoke_tints = ((0.94, 0.86, 0.72), (0.78, 0.76, 0.74), (0.64, 0.64, 0.66))
        rk_smoke_frames = []
        rk_smoke_prov = []
        for s_idx, s_tint in zip(smoke_pick, smoke_tints):
            s_fr, s_pr = _decode_sequence_frames(
                source,
                rk_smoke_seq,
                dst_w=16,
                dst_h=16,
                blend=PROJ_BLEND_HALF,
                additive=False,
                tint=s_tint,
                cutoff=32,
                gain=1.15,
                frame_indices=(s_idx,),
            )
            rk_smoke_frames.extend(s_fr)
            rk_smoke_prov.extend(s_pr)
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_ROCKET,
                frame_ticks=1,
                blend=PROJ_BLEND_HALF,
                flags=PROJ_FLAG_STREAK | PROJ_FLAG_HEAD_ORB,
                scale_end_q8=256,
                trail_length_q16=_q16(1.10),
                extent_q16=(_q16(rk_w), _q16(rk_w), _q16(rk_w * 0.5), _q16(rk_w * 0.5)),
                frames=rk_orb_frames + rk_tail_frames + tuple(rk_smoke_frames),
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_ROCKET,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_ROCKET],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "head_orb_tag": rk_orb_seq["tag"],
                "head_orb_datum": rk_orb_seq["datum"],
                "head_orb_sequence_key": rk_orb_key,
                "bitmap_tag": rk_seq["tag"],
                "bitmap_datum": rk_seq["datum"],
                "sequence_key": rk_cont["sequences"][0],
                "smoke_tag": rk_smoke_seq["tag"],
                "smoke_datum": rk_smoke_seq["datum"],
                "smoke_sequence_key": rk_smoke_key,
                "source_tint_rgb": [round(v, 6) for v in rk_tint],
                "frames": rk_orb_prov + rk_tail_prov + rk_smoke_prov,
            }
        )

        # 7: Scorpion Tank Shell (2-part: fiery orange-gold glowing head orb + owned contrail).
        tk_key, tk_seq = _find_sequence_by_tag(page, "weapons\\sniper rifle\\bitmaps\\sniper contrail")
        tk_orb_key, tk_orb_seq = _find_sequence_first_of(
            page,
            (
                "effects\\particles\\energy\\bitmaps\\charge c energy",
                "effects\\particles\\flash\\bitmaps\\flash h generic muzzle",
                "effects\\particles\\lens flare\\bitmaps\\flares_generic",
            ),
        )
        tk_orb_tint = (1.00, 0.68, 0.22)
        tk_orb_frames, tk_orb_prov = _decode_sequence_frames(
            source,
            tk_orb_seq,
            dst_w=24,
            dst_h=24,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=tk_orb_tint,
            cutoff=20,
            gain=1.45,
            frame_indices=(0,),
        )
        tk_tint = (0.95, 0.85, 0.59)
        tk_frames, tk_prov = _decode_sequence_frames(
            source,
            tk_seq,
            dst_w=32,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=tk_tint,
            cutoff=48,
            gain=1.40,
            expected_frames=1,
        )
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_TANK_SHELL,
                frame_ticks=1,
                blend=PROJ_BLEND_HALF,
                flags=PROJ_FLAG_STREAK | PROJ_FLAG_HEAD_ORB,
                scale_end_q8=256,
                trail_length_q16=_q16(1.30),
                extent_q16=(_q16(0.48), _q16(0.48), _q16(0.24), _q16(0.24)),
                frames=tk_orb_frames + tk_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_TANK_SHELL,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_TANK_SHELL],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "head_orb_tag": tk_orb_seq["tag"],
                "head_orb_datum": tk_orb_seq["datum"],
                "head_orb_sequence_key": tk_orb_key,
                "bitmap_tag": tk_seq["tag"],
                "bitmap_datum": tk_seq["datum"],
                "sequence_key": tk_key,
                "source_tint_rgb": list(tk_tint),
                "frames": tk_orb_prov + tk_prov,
            }
        )

        # 8: Covenant Shade Gun Turret (owned turret/plasma contrail tinted vivid pink-magenta).
        gt_key, gt_seq = _find_sequence_first_of(
            page,
            (
                "vehicles\\c_gun_turret\\bitmaps\\c_gun_turret_contrail",
                "weapons\\plasma rifle\\bitmaps\\plasma rifle contrail",
            ),
        )
        gt_tint = (1.00, 0.59, 0.59)
        gt_frames, gt_prov = _decode_sequence_frames(
            source,
            gt_seq,
            dst_w=32,
            dst_h=16,
            blend=PROJ_BLEND_HALF,
            additive=True,
            tint=gt_tint,
            cutoff=48,
            gain=1.50,
            expected_frames=1,
        )
        slots.append(
            ProjSlotSpec(
                edition=ed_id,
                kind=PROJ_VISUAL_GUN_TURRET,
                frame_ticks=1,
                blend=PROJ_BLEND_HALF,
                flags=PROJ_FLAG_STREAK,
                scale_end_q8=256,
                trail_length_q16=_q16(0.75),
                extent_q16=(_q16(0.32), _q16(0.32), _q16(0.16), _q16(0.16)),
                frames=gt_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": PROJ_VISUAL_GUN_TURRET,
                "name": PROJ_VISUAL_NAMES[PROJ_VISUAL_GUN_TURRET],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "bitmap_tag": gt_seq["tag"],
                "bitmap_datum": gt_seq["datum"],
                "sequence_key": gt_key,
                "source_tint_rgb": list(gt_tint),
                "frames": gt_prov,
            }
        )

    bank = encode_projectile_fx_bank(slots)
    summary = validate_projectile_fx_bank(bank)
    receipt = {
        "schema": PROJ_SCHEMA,
        "file": PROJ_FILENAME,
        "sha256": _sha256(bank),
        "bytes": len(bank),
        "effect_pack_sha256": source.sha256,
        "slot_rows": summary["slot_rows"],
        "frame_rows": summary["frame_rows"],
        "index_bytes": summary["index_bytes"],
        "vram_bytes_per_edition": {
            "xbox": summary["editions"][EDITION_XBOX]["vram_bytes"],
            "pc": summary["editions"][EDITION_PC]["vram_bytes"],
        },
        "frames_per_edition": {
            "xbox": summary["editions"][EDITION_XBOX]["frames"],
            "pc": summary["editions"][EDITION_PC]["frames"],
        },
        "slots": evidence,
        "cooker_sha256": _sha256(Path(__file__).read_bytes()),
    }
    manifest = (json.dumps(receipt, sort_keys=True, indent=2) + "\n").encode("ascii")
    _write_private_bundle(output, ((PROJ_FILENAME, bank), ("MANIFEST.json", manifest)), check=check)
    return receipt


def _load_gameplay_shield_binding(gameplay_root, map_name, expected_edition, expected_source_sha):
    path = checked_path(Path(gameplay_root) / f"{map_name}.json")
    doc = json.loads(path.read_text(encoding="utf-8"))
    if doc.get("edition") != expected_edition or doc.get("source_sha256") != expected_source_sha:
        raise SourceError("INTEGRITY", f"Gameplay rules for {map_name} disagree with WEAPON-FX source hash")
    shield_effects = doc.get("source", {}).get("health", {}).get("shield_effects")
    if not isinstance(shield_effects, dict) or not isinstance(shield_effects.get("depleted"), dict):
        raise SourceError("MISSING_SOURCE", f"Cyborg shield depletion effect missing in gameplay/{map_name}.json")
    return shield_effects


def _find_surface_effect_tint(page, effect_path, bitmap_path):
    for eff in page.get("surface_effects", {}).values():
        if eff.get("source", {}).get("path") != effect_path:
            continue
        for ev in eff.get("events", ()):
            for part in ev.get("particles", ()):
                em = part.get("emitter") or {}
                bm = em.get("bitmap") or {}
                if bm.get("path") == bitmap_path and em.get("raw"):
                    return _extract_effect_particle_tint(em["raw"])
    raise SourceError("MISSING_SOURCE", f"Expected particle tint in {effect_path} for {bitmap_path}")


def build_shield_fx_pack(
    *,
    effect_pack,
    gameplay_root,
    expected_effect_sha=None,
    output,
    cancel=None,
    progress=None,
):
    """Cook ``SHIELDFX.HCS`` (``HCSF`` v1) and ``MANIFEST.json`` from verified owned sources."""
    if cancel and cancel():
        raise Cancelled()
    budget = Budget(180, cancel, progress)

    def check():
        budget.check()
        return False

    budget.check(stage="cook-shield-fx")
    source = _WeaponEffectSource(effect_pack, expected_effect_sha=expected_effect_sha)
    slots = []
    evidence = []

    for ed_id, ed_name, map_name in EDITION_SOURCES:
        budget.check(stage="cook-shield-fx", edition=ed_name, map=map_name)
        page_entry, page = source.page(ed_name, map_name)
        shield_effects = _load_gameplay_shield_binding(
            gameplay_root, map_name, ed_name, page_entry["source_sha256"]
        )

        # Verify cyborg shield depletion emitter 1 bitmap & extract its exact original golden tint.
        depleted = shield_effects["depleted"]
        spark_emitter = None
        for ev in depleted.get("events", ()):
            for part in ev.get("particles", ()):
                bm = part.get("bitmap") or {}
                if bm.get("path") == "effects\\particles\\energy\\bitmaps\\shield jackal spark":
                    spark_emitter = part
                    break
            if spark_emitter is not None:
                break
        if spark_emitter is None:
            raise SourceError(
                "MISSING_SOURCE",
                f"Cyborg shield depletion spark emitter missing in gameplay/{map_name}.json",
            )
        deplete_tint = _extract_effect_particle_tint(spark_emitter["raw"])
        hit_tint = _find_surface_effect_tint(
            page,
            "weapons\\assault rifle\\effects\\impact cyborg shield",
            "effects\\particles\\energy\\bitmaps\\shield jackal spark",
        )

        # 0: Shield hit flash/ripple (shield c generic 8-frame energy ring with cyborg shield tint).
        hit_key, hit_seq = _find_sequence_by_tag(page, "effects\\particles\\energy\\bitmaps\\shield c generic")
        hit_frames, hit_prov = _decode_sequence_frames(
            source,
            hit_seq,
            dst_w=24,
            dst_h=24,
            blend=SHIELD_BLEND_HALF,
            additive=True,
            tint=hit_tint,
            cutoff=16,
            expected_frames=8,
        )
        slots.append(
            ShieldSlotSpec(
                edition=ed_id,
                kind=SHIELD_FX_HIT,
                frame_ticks=2,
                blend=SHIELD_BLEND_HALF,
                scale_q8=320,
                frames=hit_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": SHIELD_FX_HIT,
                "name": SHIELD_FX_NAMES[SHIELD_FX_HIT],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "bitmap_tag": hit_seq["tag"],
                "bitmap_datum": hit_seq["datum"],
                "sequence_key": hit_key,
                "source_tint_rgb": [round(v, 6) for v in hit_tint],
                "tint_source_effect": "weapons\\assault rifle\\effects\\impact cyborg shield",
                "frames": hit_prov,
            }
        )

        # 1: Shield depleted burst (shield jackal spark 4-frame burst bound in cyborg shield depletion).
        dep_key, dep_seq = _find_sequence_by_tag(page, "effects\\particles\\energy\\bitmaps\\shield jackal spark")
        if dep_seq["datum"] != spark_emitter["bitmap"]["datum"]:
            raise SourceError("INTEGRITY", "Shield depletion spark datum disagrees between gameplay and WEAPON-FX")
        dep_frames, dep_prov = _decode_sequence_frames(
            source,
            dep_seq,
            dst_w=32,
            dst_h=24,
            blend=SHIELD_BLEND_HALF,
            additive=True,
            tint=deplete_tint,
            cutoff=16,
            expected_frames=4,
        )
        slots.append(
            ShieldSlotSpec(
                edition=ed_id,
                kind=SHIELD_FX_DEPLETE,
                frame_ticks=3,
                blend=SHIELD_BLEND_HALF,
                scale_q8=384,
                frames=dep_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": SHIELD_FX_DEPLETE,
                "name": SHIELD_FX_NAMES[SHIELD_FX_DEPLETE],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "bitmap_tag": dep_seq["tag"],
                "bitmap_datum": dep_seq["datum"],
                "sequence_key": dep_key,
                "source_tint_rgb": [round(v, 6) for v in deplete_tint],
                "tint_source_effect": depleted["source"]["path"],
                "frames": dep_prov,
            }
        )

        # 2: Overshield energy shimmer (shield jackal bolt 5-frame electric arcs, native source RGB).
        os_key, os_seq = _find_sequence_by_tag(page, "effects\\particles\\energy\\bitmaps\\shield jackal bolt")
        os_frames, os_prov = _decode_sequence_frames(
            source,
            os_seq,
            dst_w=32,
            dst_h=24,
            blend=SHIELD_BLEND_HALF,
            additive=True,
            tint=(1.0, 1.0, 1.0),
            cutoff=16,
            expected_frames=5,
        )
        slots.append(
            ShieldSlotSpec(
                edition=ed_id,
                kind=SHIELD_FX_OVERSHIELD,
                frame_ticks=3,
                blend=SHIELD_BLEND_HALF,
                scale_q8=320,
                frames=os_frames,
            )
        )
        evidence.append(
            {
                "edition": ed_name,
                "kind": SHIELD_FX_OVERSHIELD,
                "name": SHIELD_FX_NAMES[SHIELD_FX_OVERSHIELD],
                "source_map": map_name,
                "source_sha256": page_entry["source_sha256"],
                "bitmap_tag": os_seq["tag"],
                "bitmap_datum": os_seq["datum"],
                "sequence_key": os_key,
                "source_tint_rgb": [1.0, 1.0, 1.0],
                "frames": os_prov,
            }
        )

    bank = encode_shield_fx_bank(slots)
    summary = validate_shield_fx_bank(bank)
    receipt = {
        "schema": SHIELD_SCHEMA,
        "file": SHIELD_FILENAME,
        "sha256": _sha256(bank),
        "bytes": len(bank),
        "effect_pack_sha256": source.sha256,
        "slot_rows": summary["slot_rows"],
        "frame_rows": summary["frame_rows"],
        "index_bytes": summary["index_bytes"],
        "vram_bytes_per_edition": {
            "xbox": summary["editions"][EDITION_XBOX]["vram_bytes"],
            "pc": summary["editions"][EDITION_PC]["vram_bytes"],
        },
        "frames_per_edition": {
            "xbox": summary["editions"][EDITION_XBOX]["frames"],
            "pc": summary["editions"][EDITION_PC]["frames"],
        },
        "slots": evidence,
        "cooker_sha256": _sha256(Path(__file__).read_bytes()),
    }
    manifest = (json.dumps(receipt, sort_keys=True, indent=2) + "\n").encode("ascii")
    _write_private_bundle(output, ((SHIELD_FILENAME, bank), ("MANIFEST.json", manifest)), check=check)
    return receipt

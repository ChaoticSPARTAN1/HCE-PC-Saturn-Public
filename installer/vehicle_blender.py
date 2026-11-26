"""Saturn headless Blender articulated hybrid vehicle cooker (owned backups and verified blend modes).

When imported from host Python, exposes deterministic cooker functions that stage
private inputs under ``.private/installer/vehicle-blender-work/``, invoke Blender
with ``--background --factory-startup --python``, validate all invariants against
``target/saturn/vehicle_layer.h`` / ``vehicle_layer.c``, and emit:

- ``vehicle_hybrid_source.h`` (``HcSaturnVehicleHybridModel`` & ``HcSaturnVehicleHybridBank``)
- ``VEHHYBR.HCB`` (big-endian CRC32-verified HCVH v3 CLUT4 atlas + articulated hybrid bank)
- ``MANIFEST.json`` (schema ``saturn-vehicle-hybrid-v1``, ``binary_version = 3``)

When executed directly by Blender (``-- --worker-mode <backups|blend> <job> <out>``),
performs deterministic per-component decimation, native quad joining, 16x8/8x8
face-patch sampling, and optional Cycles wheel-sprite baking without ever modifying
read-only source inputs.
"""

from collections import Counter
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import zlib


FIXED = 65536
SCALE = 16
Q16_SCALE = FIXED * SCALE

HC_SATURN_VEHICLE_MAX_VERTS = 256
HC_SATURN_VEHICLE_MAX_FACES = 256
HC_SATURN_VEHICLE_MAX_PARTS = 3
HC_SATURN_VEHICLE_MAX_PALETTES = 8
HC_SATURN_VEHICLE_WHEELS = 4
HC_SATURN_VEHICLE_WHEEL_VIEWS = 16
HC_SATURN_VEHICLE_WHEEL_SPINS = 8
HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES = 72
HC_SATURN_VEHICLE_HYBRID_VRAM_CAP = 164 * 1024
HC_SATURN_VEHICLE_HYBRID_SPRITE_CAP = 100
HC_VEHICLE_AXES_Y_UP_Z_FWD = 0
HC_VEHICLE_AXES_NATIVE = 1
HC_VEHICLE_COUNT = 11

FACE_FLAG_TWO_SIDED = 1 << 0
FACE_FLAG_IS_TRI = 1 << 1
FACE_FLAG_EMISSIVE = 1 << 2
PATCH_SIZE_8X8 = 0
PATCH_SIZE_16X8 = 1
PATCH_SIZE_MASK = 1
PATCH_FLAG_HALF_TRANS = 1 << 1

DEFAULT_PATCH_SIZE = 8
DEFAULT_WHEEL_CELL = 24
MAX_CLUT4_PATCH_COLORS = 14
MAX_SHARED_PALETTES = 6
YAWS_16 = tuple(i * 22.5 for i in range(HC_SATURN_VEHICLE_WHEEL_VIEWS))
WHEEL_RENDER_YAWS = tuple(i * 22.5 for i in range(9))  # 0..180 deg inclusive (9 * 8 = 72 frames)
WHEEL_PITCH_DEG = 30.0

MANIFEST_SCHEMA = "saturn-vehicle-hybrid-v1"
HEADER_FILENAME = "vehicle_hybrid_source.h"
BINARY_FILENAME = "VEHHYBR.HCB"
BINARY_VERSION = 3
BINARY_HEADER = struct.Struct(">4sIIII")
BINARY_ROW = struct.Struct(">3H4BH3i4I")  # 40 bytes
PARTS_HEADER_BYTES = 44  # 3*u16 + 2 pad + 3*3*i32
FACE_RECORD_BYTES = 12   # 4*u16 + u16 + u8 + u8

# Canonical multiplayer vehicle slots matching include/hc/core.h HcVehicleId.
VEHICLE_SPECS = (
    {
        "id": 0, "enum": "HC_WARTHOG_XBOX", "c_name": "warthog_xbox", "key": "warthog",
        "blend_collection": "warthog_low", "blend_object": "WARTHOG_LOW",
        "edition": "xbox", "map": "bloodgulch", "has_wheels": True, "target_faces": 210,
    },
    {
        "id": 1, "enum": "HC_WARTHOG_PC", "c_name": "warthog_pc", "key": "warthog",
        "blend_collection": "warthog_low", "blend_object": "WARTHOG_LOW",
        "edition": "pc", "map": "deathisland", "has_wheels": True, "target_faces": 210,
    },
    {
        "id": 2, "enum": "HC_ROCKET_WARTHOG", "c_name": "rocket_warthog", "key": "rwarthog",
        "blend_collection": "rwarthog_low", "blend_object": "RWARTHOG_LOW",
        "edition": "pc", "map": "deathisland", "has_wheels": True, "target_faces": 216,
    },
    {
        "id": 3, "enum": "HC_GHOST_XBOX", "c_name": "ghost_xbox", "key": "ghost",
        "blend_collection": "ghost_low", "blend_object": "GHOST_LOW",
        "edition": "xbox", "map": "bloodgulch", "has_wheels": False, "target_faces": 164,
    },
    {
        "id": 4, "enum": "HC_GHOST_PC", "c_name": "ghost_pc", "key": "ghost",
        "blend_collection": "ghost_low", "blend_object": "GHOST_LOW",
        "edition": "pc", "map": "deathisland", "has_wheels": False, "target_faces": 164,
    },
    {
        "id": 5, "enum": "HC_SCORPION", "c_name": "scorpion", "key": "scorpion",
        "blend_collection": "scorpion_low", "blend_object": "SCORPION_LOW",
        "edition": "pc", "map": "deathisland", "has_wheels": False, "target_faces": 240,
    },
    {
        "id": 6, "enum": "HC_BANSHEE", "c_name": "banshee", "key": "banshee",
        "blend_collection": "banshee_low", "blend_object": "BANSHEE_LOW",
        "edition": "pc", "map": "deathisland", "has_wheels": False, "target_faces": 192,
    },
    {
        "id": 7, "enum": "HC_GUN_TURRET", "c_name": "gun_turret", "key": "turret",
        "blend_collection": "turret_low", "blend_object": "TURRET_LOW",
        "edition": "pc", "map": "deathisland", "has_wheels": False, "target_faces": 176,
    },
)

BLEND_MULTIPLAYER_KEYS = ("warthog", "rwarthog", "ghost", "scorpion", "banshee", "turret")
WHEEL_NODE_ORDER = (
    ("right", "frame right front tire"),
    ("right", "frame right back tire"),
    ("left", "frame left front tire"),
    ("left", "frame left back tire"),
)


def _sha_bytes(data):
    return hashlib.sha256(data).hexdigest()


def _file_sha256(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _q16_scale(value):
    return round(value * Q16_SCALE)


def _rgb555_channels(color):
    return (color & 31, (color >> 5) & 31, (color >> 10) & 31)


def rgb555_from_float(rgba, alpha_test=True):
    """Encode float RGBA [0, 1] into Saturn RGB555 (1BBBBBGGGGGRRRRR)."""
    if alpha_test and rgba[3] < 0.5:
        return 0
    r = min(31, max(0, round(rgba[0] * 31.0)))
    g = min(31, max(0, round(rgba[1] * 31.0)))
    b = min(31, max(0, round(rgba[2] * 31.0)))
    return 0x8000 | r | (g << 5) | (b << 10)


def _median_cut_palette(color_counts, max_colors=MAX_CLUT4_PATCH_COLORS):
    """Deterministically build up to max_colors opaque RGB555 palette entries."""
    if not color_counts:
        return [0x8000]
    if len(color_counts) <= max_colors:
        return sorted(color_counts.keys())

    buckets = [sorted(color_counts.items())]
    while len(buckets) < max_colors:
        best_idx = -1
        best_key = (-1, -1, -1)
        for idx, bucket in enumerate(buckets):
            if len(bucket) <= 1:
                continue
            chans = [_rgb555_channels(col) for col, _ in bucket]
            ranges = [max(c[a] for c in chans) - min(c[a] for c in chans) for a in range(3)]
            span = max(ranges)
            if span == 0:
                continue
            weight = sum(cnt for _, cnt in bucket)
            key = (span, weight, -idx)
            if key > best_key:
                best_key = key
                best_idx = idx
        if best_idx < 0:
            break
        bucket = buckets.pop(best_idx)
        chans = [_rgb555_channels(col) for col, _ in bucket]
        ranges = [max(c[a] for c in chans) - min(c[a] for c in chans) for a in range(3)]
        axis = max(range(3), key=lambda a: (ranges[a], -a))
        bucket.sort(key=lambda item: (_rgb555_channels(item[0])[axis], item[0]))
        total_w = sum(cnt for _, cnt in bucket)
        acc = 0
        split = 1
        for pos, (_, cnt) in enumerate(bucket[:-1], start=1):
            acc += cnt
            split = pos
            if acc * 2 >= total_w:
                break
        buckets.append(bucket[:split])
        buckets.append(bucket[split:])

    palette = []
    for bucket in buckets:
        total_w = sum(cnt for _, cnt in bucket)
        r = round(sum(_rgb555_channels(c)[0] * cnt for c, cnt in bucket) / total_w)
        g = round(sum(_rgb555_channels(c)[1] * cnt for c, cnt in bucket) / total_w)
        b = round(sum(_rgb555_channels(c)[2] * cnt for c, cnt in bucket) / total_w)
        palette.append(0x8000 | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10))
    return sorted(set(palette))[:max_colors]


def quantize_patch_clut4(patch, max_colors=MAX_CLUT4_PATCH_COLORS):
    """Deterministically quantize a pixel buffer to <= 14 unique RGB555 colors for VDP1 CLUT4."""
    counts = Counter(c for c in patch if c != 0)
    if len(counts) <= max_colors:
        return list(patch)

    palette = _median_cut_palette(counts, max_colors=max_colors)
    pal_chans = [_rgb555_channels(c) for c in palette]
    cache = {}

    def map_color(col):
        if col == 0:
            return 0
        hit = cache.get(col)
        if hit is not None:
            return hit
        r, g, b = _rgb555_channels(col)
        best = palette[0]
        best_d = 1 << 30
        for pcol, (pr, pg, pb) in zip(palette, pal_chans):
            dr, dg, db = r - pr, g - pg, b - pb
            d = dr * dr * 3 + dg * dg * 4 + db * db * 2
            if d < best_d:
                best_d = d
                best = pcol
        cache[col] = best
        return best

    return [map_color(c) for c in patch]


def pack_vehicle_clut4_atlas(face_records, *, max_palettes=MAX_SHARED_PALETTES):
    """Group faces by Halo shader into 2..6 shared 16-color CLUT4 palettes and pack 8-byte aligned patches.

    Each item in ``face_records`` is a dict with:
      ``verts``: [v0, v1, v2, v3]
      ``flags``: int (FACE_FLAG_*)
      ``part_id``: int (0..2)
      ``shader_group``: int
      ``size_code``: int (PATCH_SIZE_8X8 or PATCH_SIZE_16X8)
      ``pixels``: list[int] RGB555 (64 for 8x8, 128 for 16x8)

    Returns ``(palettes, atlas_bytes, packed_faces)``.
    """
    if not face_records:
        raise ValueError("Cannot pack CLUT4 atlas with zero faces")

    # Group face indices by source shader group.
    groups = {}
    for idx, rec in enumerate(face_records):
        groups.setdefault(int(rec.get("shader_group", 0)), []).append(idx)

    group_list = [groups[k] for k in sorted(groups)]

    # Split color-rich shader groups along their widest per-face RGB variance axis
    # so every vehicle utilizes up to max_palettes (6) shared CLUT4 palettes (~84 simultaneous colors)
    # without merging distinct armor/metal/emissive hues into a single 14-color table.
    def _face_mean_rgb(fidx):
        px = [c for c in face_records[fidx]["pixels"] if c != 0]
        if not px:
            return (0.0, 0.0, 0.0)
        inv = 1.0 / len(px)
        mr = sum(c & 31 for c in px) * inv
        mg = sum((c >> 5) & 31 for c in px) * inv
        mb = sum((c >> 10) & 31 for c in px) * inv
        return (mr, mg, mb)

    while len(group_list) < max_palettes:
        best_gidx = -1
        best_score = (-1, -1.0, -1)
        best_axis = 0
        for gidx, fidxs in enumerate(group_list):
            if len(fidxs) < 6:
                continue
            uniq = {c for idx in fidxs for c in face_records[idx]["pixels"] if c != 0}
            if len(uniq) <= MAX_CLUT4_PATCH_COLORS:
                continue
            means = [_face_mean_rgb(idx) for idx in fidxs]
            spans = [max(m[a] for m in means) - min(m[a] for m in means) for a in range(3)]
            axis = max(range(3), key=lambda a: (spans[a], -a))
            if spans[axis] <= 0.5:
                continue
            score = (len(uniq), spans[axis], -gidx)
            if score > best_score:
                best_score = score
                best_gidx = gidx
                best_axis = axis
        if best_gidx < 0:
            break
        fidxs = group_list.pop(best_gidx)
        ranked = sorted(fidxs, key=lambda i: (_face_mean_rgb(i)[best_axis], i))
        mid = len(ranked) // 2
        group_list.append(ranked[:mid])
        group_list.append(ranked[mid:])

    # Merge smallest shader groups if there are more than max_palettes.
    while len(group_list) > max_palettes:
        group_list.sort(key=lambda g: (len(g), g[0]))
        a = group_list.pop(0)
        b = group_list.pop(0)
        group_list.append(sorted(a + b))
    group_list.sort(key=lambda g: g[0])

    face_to_pal = {}
    palettes = []
    pal_maps = []
    for pid, fidxs in enumerate(group_list):
        counts = Counter()
        for fidx in fidxs:
            face_to_pal[fidx] = pid
            for c in face_records[fidx]["pixels"]:
                if c != 0:
                    counts[c] += 1
        colors = _median_cut_palette(counts, max_colors=MAX_CLUT4_PATCH_COLORS)
        # Index 0 = transparent (0x0000), indices 1..14 = opaque RGB555, index 15 = 0x0000 (end-code safe).
        lut = [0] + colors + [0] * (15 - len(colors))
        palettes.append(lut)
        pal_chans = [_rgb555_channels(c) for c in colors]
        pal_maps.append((colors, pal_chans, {}))

    def encode_patch(pid, pixels):
        colors, pal_chans, cache = pal_maps[pid]
        indices = []
        for col in pixels:
            if col == 0:
                indices.append(0)
                continue
            hit = cache.get(col)
            if hit is None:
                r, g, b = _rgb555_channels(col)
                best_i = 1
                best_d = 1 << 30
                for idx1, (pr, pg, pb) in enumerate(pal_chans, start=1):
                    dr, dg, db = r - pr, g - pg, b - pb
                    d = dr * dr * 3 + dg * dg * 4 + db * db * 2
                    if d < best_d:
                        best_d = d
                        best_i = idx1
                cache[col] = best_i
                hit = best_i
            indices.append(hit)
        # Saturn 4-bit CLUT: high nibble = even x pixel, low nibble = odd x pixel.
        packed = bytearray(len(indices) // 2)
        for i in range(0, len(indices), 2):
            packed[i // 2] = ((indices[i] & 0x0F) << 4) | (indices[i + 1] & 0x0F)
        return bytes(packed)

    atlas = bytearray()
    dedup = {}
    packed_faces = []
    for fidx, rec in enumerate(face_records):
        pid = face_to_pal[fidx]
        sc = int(rec["size_code"])
        sc_size = sc & PATCH_SIZE_MASK
        patch_bytes = encode_patch(pid, rec["pixels"])
        key = (sc_size, pid, patch_bytes)
        off_div8 = dedup.get(key)
        if off_div8 is None:
            if len(atlas) % 8 != 0:
                atlas.extend(b"\x00" * (8 - (len(atlas) % 8)))
            off_div8 = len(atlas) // 8
            dedup[key] = off_div8
            atlas.extend(patch_bytes)
        flags = int(rec["flags"]) & 0x07
        part_id = int(rec["part_id"]) & 0x03
        meta = flags | (part_id << 3) | ((pid & 0x07) << 5)
        v = rec["verts"]
        packed_faces.append([int(v[0]), int(v[1]), int(v[2]), int(v[3]), int(off_div8), sc, meta])

    if len(atlas) % 8 != 0:
        atlas.extend(b"\x00" * (8 - (len(atlas) % 8)))
    return palettes, bytes(atlas), packed_faces


def build_symmetric_wheel_table():
    """Return the [16 * 16] wheel lookup table for 9 rendered yaws (0..180 deg) x 8 spins."""
    table = []
    for yaw in YAWS_16:
        for spin in range(HC_SATURN_VEHICLE_WHEEL_SPINS):
            for side in ("right", "left"):
                mirrored = side == "left"
                eff_yaw = (-yaw) % 360.0 if mirrored else yaw
                eff_spin = (-spin) % 8 if mirrored else spin
                if eff_yaw > 180.0:
                    eff_yaw = 360.0 - eff_yaw
                    eff_spin = (-eff_spin) % 8
                    mirrored = not mirrored
                yaw_idx = round(eff_yaw / 22.5)
                frame_idx = yaw_idx * HC_SATURN_VEHICLE_WHEEL_SPINS + eff_spin
                table.append(frame_idx * 2 + (1 if mirrored else 0))
    return table


def _sprite_cell_from_meta(meta, side, yaw, pitch, spin, cell_size=DEFAULT_WHEEL_CELL):
    mirrored = side == "left"
    if mirrored:
        yaw = (-yaw) % 360.0
        spin = (-spin) % 8
    if yaw > 180.0:
        if not meta.get("mirror", {}).get("self_symmetric"):
            raise ValueError("Requested wheel direction is absent without qualified reflection")
        yaw = 360.0 - yaw
        spin = (-spin) % 8
        mirrored = not mirrored
    matches = [
        cell for cell in meta["cells"]
        if (cell["w"], cell["yaw"], cell["pitch"], cell["spin"]) == (cell_size, yaw, pitch, spin)
    ]
    if len(matches) != 1:
        raise ValueError(f"Missing wheel sprite cell for yaw={yaw}, pitch={pitch}, spin={spin}")
    return matches[0], mirrored


def validate_hybrid_model(model, *, max_faces=HC_SATURN_VEHICLE_MAX_FACES, max_verts=HC_SATURN_VEHICLE_MAX_VERTS):
    """Validate one articulated v3 hybrid model dictionary against target/saturn/vehicle_layer.c constraints."""
    from .cache_reader import SourceError

    verts = model.get("vertices")
    faces = model.get("faces")
    palettes = model.get("palettes")
    atlas_bytes = model.get("atlas_bytes")
    part_vert_end = model.get("part_vert_end")
    part_pivots = model.get("part_pivots")
    axes = model.get("axes")
    bounding_radius = model.get("bounding_radius")

    if not isinstance(verts, list) or not 1 <= len(verts) <= max_verts:
        raise SourceError("CAPACITY", f"Hybrid vehicle vertex count {len(verts) if isinstance(verts, list) else 0} exceeds limit {max_verts}")
    if not isinstance(faces, list) or not 1 <= len(faces) <= max_faces:
        raise SourceError("CAPACITY", f"Hybrid vehicle face count {len(faces) if isinstance(faces, list) else 0} exceeds limit {max_faces}")
    if not isinstance(palettes, list) or not 1 <= len(palettes) <= HC_SATURN_VEHICLE_MAX_PALETTES:
        raise SourceError("INTEGRITY", "Hybrid vehicle palette_count must be in 1..8")
    for lut in palettes:
        if not isinstance(lut, list) or len(lut) != 16:
            raise SourceError("INTEGRITY", "Hybrid vehicle CLUT4 palette must have exactly 16 entries")
    if isinstance(atlas_bytes, (bytes, bytearray)):
        atlas_len = len(atlas_bytes)
    else:
        raise SourceError("INTEGRITY", "Hybrid vehicle atlas_bytes must be bytes")
    if atlas_len == 0 or atlas_len % 8 != 0:
        raise SourceError("INTEGRITY", "Hybrid vehicle atlas_bytes must be non-empty and 8-byte aligned")
    if (not isinstance(part_vert_end, list) or len(part_vert_end) != HC_SATURN_VEHICLE_MAX_PARTS or
            not (0 <= part_vert_end[0] <= part_vert_end[1] <= part_vert_end[2] == len(verts))):
        raise SourceError("INTEGRITY", "Hybrid vehicle part_vert_end table is invalid")
    if (not isinstance(part_pivots, list) or len(part_pivots) != HC_SATURN_VEHICLE_MAX_PARTS or
            any(not isinstance(p, list) or len(p) != 3 for p in part_pivots)):
        raise SourceError("INTEGRITY", "Hybrid vehicle part_pivots table is invalid")
    if axes not in (HC_VEHICLE_AXES_Y_UP_Z_FWD, HC_VEHICLE_AXES_NATIVE):
        raise SourceError("INTEGRITY", "Hybrid vehicle axes convention is invalid")
    if not isinstance(bounding_radius, int) or bounding_radius <= 0:
        raise SourceError("INTEGRITY", "Hybrid vehicle bounding_radius must be positive")

    nverts = len(verts)
    atlas_units = atlas_len // 8
    npals = len(palettes)
    for f in faces:
        if len(f) != 7:
            raise SourceError("INTEGRITY", "Hybrid vehicle v3 face record must have 7 fields")
        v0, v1, v2, v3, off8, sc, meta = f
        if any(not isinstance(idx, int) or not 0 <= idx < nverts for idx in (v0, v1, v2, v3)):
            raise SourceError("INTEGRITY", "Hybrid vehicle face references an out-of-range vertex")
        if sc & ~(PATCH_SIZE_MASK | PATCH_FLAG_HALF_TRANS):
            raise SourceError("INTEGRITY", "Hybrid vehicle face size_code is invalid")
        patch_units = 8 if (sc & PATCH_SIZE_MASK) == PATCH_SIZE_16X8 else 4
        if not isinstance(off8, int) or off8 < 0 or off8 + patch_units > atlas_units:
            raise SourceError("INTEGRITY", "Hybrid vehicle face atlas offset escapes atlas bounds")
        pal_id = (meta >> 5) & 7
        part_id = (meta >> 3) & 3
        if pal_id >= npals or part_id >= HC_SATURN_VEHICLE_MAX_PARTS:
            raise SourceError("INTEGRITY", "Hybrid vehicle face palette or part index is out of range")

    if model.get("has_wheels"):
        centers = model.get("wheel_centers")
        wcell = model.get("wheel_cell")
        wradius = model.get("wheel_radius")
        wframes = model.get("wheel_frames")
        wtable = model.get("wheel_table")
        if not isinstance(centers, list) or len(centers) != HC_SATURN_VEHICLE_WHEELS:
            raise SourceError("INTEGRITY", "Wheeled hybrid vehicle requires exactly 4 wheel centers")
        if not isinstance(wcell, int) or not (8 <= wcell <= 64 and wcell % 8 == 0):
            raise SourceError("INTEGRITY", "Hybrid vehicle wheel_cell must be a multiple of 8 in 8..64")
        if not isinstance(wradius, int) or wradius <= 0:
            raise SourceError("INTEGRITY", "Hybrid vehicle wheel_radius must be positive")
        if not isinstance(wframes, list) or not 1 <= len(wframes) <= HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES:
            raise SourceError("CAPACITY", "Hybrid vehicle wheel_frame_count exceeds Saturn limit")
        if any(len(frame) != wcell * wcell for frame in wframes):
            raise SourceError("INTEGRITY", "Hybrid vehicle wheel frame dimensions differ from wheel_cell")
        if not isinstance(wtable, list) or len(wtable) != HC_SATURN_VEHICLE_WHEEL_VIEWS * HC_SATURN_VEHICLE_WHEEL_SPINS * 2:
            raise SourceError("INTEGRITY", "Hybrid vehicle wheel_table must have 256 entries")
        if any(not isinstance(entry, int) or not 0 <= (entry >> 1) < len(wframes) for entry in wtable):
            raise SourceError("INTEGRITY", "Hybrid vehicle wheel_table references an out-of-range frame")


def _model_vram_stats(model):
    pal_bytes = len(model["palettes"]) * 32
    atlas_bytes = len(model["atlas_bytes"])
    hull_vram = ((pal_bytes + atlas_bytes) + 127) & ~127
    wheel_vram = 0
    wheel_sprites = 0
    if model["has_wheels"]:
        cell = model["wheel_cell"]
        wheel_bytes = ((cell * cell // 2) + 32 + 31) & ~31
        wheel_raw = len(model["wheel_frames"]) * wheel_bytes
        align = 512 if wheel_raw > 511 * 128 else 128
        wheel_vram = (wheel_raw + align - 1) & ~(align - 1)
        wheel_sprites = 1
    quad_faces = sum(1 for f in model["faces"] if not (f[6] & FACE_FLAG_IS_TRI))
    tri_faces = len(model["faces"]) - quad_faces
    hero_faces = sum(1 for f in model["faces"] if (f[5] & PATCH_SIZE_MASK) == PATCH_SIZE_16X8)
    two_sided_faces = sum(1 for f in model["faces"] if f[6] & FACE_FLAG_TWO_SIDED)
    unique_patches = len({(f[4], f[5] & PATCH_SIZE_MASK, (f[6] >> 5) & 7) for f in model["faces"]})
    return {
        "palette_count": len(model["palettes"]),
        "atlas_bytes": atlas_bytes,
        "unique_patches": unique_patches,
        "quad_faces": quad_faces,
        "tri_faces": tri_faces,
        "hero_16x8_faces": hero_faces,
        "two_sided_faces": two_sided_faces,
        "hull_sprites": 1,
        "wheel_sprites": wheel_sprites,
        "clut4_hull_vram_bytes": hull_vram,
        "wheel_vram_bytes": wheel_vram,
        "total_vram_bytes": hull_vram + wheel_vram,
    }


def _pack_model_payload(model):
    out = bytearray()
    pve = model["part_vert_end"]
    out.extend(struct.pack(">3HH", pve[0], pve[1], pve[2], 0))
    for piv in model["part_pivots"]:
        out.extend(struct.pack(">3i", piv[0], piv[1], piv[2]))
    for x, y, z in model["vertices"]:
        out.extend(struct.pack(">3i", x, y, z))
    for v0, v1, v2, v3, off8, sc, meta in model["faces"]:
        out.extend(struct.pack(">4HHBB", v0, v1, v2, v3, off8, sc, meta))
    for lut in model["palettes"]:
        out.extend(struct.pack(">16H", *lut))
    out.extend(model["atlas_bytes"])
    if model["has_wheels"]:
        for x, y, z in model["wheel_centers"]:
            out.extend(struct.pack(">3i", x, y, z))
        for frame in model["wheel_frames"]:
            out.extend(struct.pack(f">{len(frame)}H", *frame))
        out.extend(bytes(model["wheel_table"]))
    return bytes(out)


def encode_hybrid_bank(models_by_id, *, max_faces=HC_SATURN_VEHICLE_MAX_FACES):
    """Encode verified articulated hybrid models into the big-endian HCVH v3 binary bank (VEHHYBR.HCB)."""
    ordered = sorted(models_by_id.items())
    if not ordered:
        from .cache_reader import SourceError
        raise SourceError("MISSING_SOURCE", "Hybrid vehicle bank has no models")
    rows = []
    payloads = bytearray()
    data_start = BINARY_HEADER.size + len(ordered) * BINARY_ROW.size
    for vehicle_id, model in ordered:
        validate_hybrid_model(model, max_faces=max_faces)
        blob = _pack_model_payload(model)
        crc = zlib.crc32(blob) & 0xFFFFFFFF
        rows.append(BINARY_ROW.pack(
            vehicle_id,
            len(model["vertices"]),
            len(model["faces"]),
            len(model["palettes"]),
            model["axes"],
            1 if model["has_wheels"] else 0,
            model["wheel_cell"] if model["has_wheels"] else 0,
            len(model["wheel_frames"]) if model["has_wheels"] else 0,
            model["wheel_radius"] if model["has_wheels"] else 0,
            model["bounding_radius"],
            model.get("ground_offset", 0),
            len(model["atlas_bytes"]),
            data_start + len(payloads),
            len(blob),
            crc,
        ))
        payloads.extend(blob)
    total_bytes = data_start + len(payloads)
    header = BINARY_HEADER.pack(b"HCVH", BINARY_VERSION, len(ordered), data_start, total_bytes)
    data = header + b"".join(rows) + bytes(payloads)
    verify_hybrid_bank(data, max_faces=max_faces)
    return data


def verify_hybrid_bank(data, *, max_faces=HC_SATURN_VEHICLE_MAX_FACES):
    """Verify an HCVH v3 binary bank's header, bounds, and per-model CRC32."""
    from .cache_reader import SourceError

    if len(data) < BINARY_HEADER.size:
        raise SourceError("INTEGRITY", "Hybrid vehicle binary bank is truncated")
    magic, version, count, data_start, total_bytes = BINARY_HEADER.unpack_from(data, 0)
    if magic != b"HCVH" or version != BINARY_VERSION or total_bytes != len(data):
        raise SourceError("INTEGRITY", "Hybrid vehicle binary header is invalid")
    if count == 0 or count > HC_VEHICLE_COUNT or data_start != BINARY_HEADER.size + count * BINARY_ROW.size:
        raise SourceError("INTEGRITY", "Hybrid vehicle directory count or offset is invalid")

    expected_offset = data_start
    seen = set()
    summary = []
    for idx in range(count):
        row = BINARY_ROW.unpack_from(data, BINARY_HEADER.size + idx * BINARY_ROW.size)
        (
            vehicle_id, vcount, fcount, palette_count, axes, has_wheels, wheel_cell,
            wheel_frames, wheel_radius, bounding_radius, ground_offset, atlas_bytes,
            offset, nbytes, crc,
        ) = row
        if vehicle_id >= HC_VEHICLE_COUNT or vehicle_id in seen:
            raise SourceError("INTEGRITY", "Hybrid vehicle ID is invalid or duplicated")
        seen.add(vehicle_id)
        if not (1 <= vcount <= HC_SATURN_VEHICLE_MAX_VERTS and 1 <= fcount <= max_faces):
            raise SourceError("CAPACITY", "Hybrid vehicle binary model exceeds vertex or face cap")
        if (not 1 <= palette_count <= HC_SATURN_VEHICLE_MAX_PALETTES or
                atlas_bytes == 0 or atlas_bytes % 8 != 0 or
                axes > HC_VEHICLE_AXES_NATIVE or bounding_radius <= 0 or has_wheels > 1):
            raise SourceError("INTEGRITY", "Hybrid vehicle binary model descriptor is invalid")
        expected_size = (
            PARTS_HEADER_BYTES + vcount * 12 + fcount * FACE_RECORD_BYTES +
            palette_count * 32 + atlas_bytes
        )
        if has_wheels:
            if not (8 <= wheel_cell <= 64 and wheel_cell % 8 == 0 and wheel_radius > 0):
                raise SourceError("INTEGRITY", "Hybrid vehicle wheel descriptor is invalid")
            if not 1 <= wheel_frames <= HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES:
                raise SourceError("CAPACITY", "Hybrid vehicle wheel frame count exceeds Saturn limit")
            expected_size += HC_SATURN_VEHICLE_WHEELS * 12 + wheel_frames * wheel_cell * wheel_cell * 2 + 256
        if nbytes != expected_size or offset != expected_offset or offset % 4 != 0 or offset + nbytes > len(data):
            raise SourceError("INTEGRITY", "Hybrid vehicle binary payload size or offset differs")
        blob = data[offset:offset + nbytes]
        if (zlib.crc32(blob) & 0xFFFFFFFF) != crc:
            raise SourceError("INTEGRITY", "Hybrid vehicle binary payload CRC32 mismatch")
        p0, p1, p2, _ = struct.unpack_from(">3HH", blob, 0)
        if not (0 <= p0 <= p1 <= p2 == vcount):
            raise SourceError("INTEGRITY", "Hybrid vehicle binary part_vert_end table is invalid")
        expected_offset += nbytes
        summary.append({
            "vehicle_id": vehicle_id, "vertices": vcount, "faces": fcount,
            "palettes": palette_count, "atlas_bytes": atlas_bytes,
            "has_wheels": bool(has_wheels), "wheel_frames": wheel_frames,
            "bytes": nbytes, "crc32": crc,
        })
    if expected_offset != len(data):
        raise SourceError("INTEGRITY", "Hybrid vehicle binary has unexpected trailing bytes")
    return {"version": version, "count": count, "bytes": len(data), "models": summary}


def emit_hybrid_header(models_by_id, *, max_faces=HC_SATURN_VEHICLE_MAX_FACES):
    """Emit a self-contained C99 header defining HcSaturnVehicleHybridBank (v3 atlas format)."""
    spec_by_id = {spec["id"]: spec for spec in VEHICLE_SPECS}
    lines = [
        "/* Source-derived Saturn articulated hybrid 3D vehicle bank (v3 CLUT4 atlas). */",
        "#ifndef HC_SATURN_VEHICLE_HYBRID_SOURCE_H",
        "#define HC_SATURN_VEHICLE_HYBRID_SOURCE_H",
        "",
        '#include "vehicle_layer.h"',
        "",
    ]

    def emit_rows(name, ctype, rows, *, width=None, row_fmt=None):
        dims = f"[{len(rows)}]" if width is None else f"[{len(rows)}][{width}]"
        lines.append(f"static const {ctype} {name}{dims} = {{")
        for row in rows:
            if row_fmt is not None:
                lines.append("    " + row_fmt(row) + ",")
            else:
                lines.append("    {" + ",".join(str(x) for x in row) + "},")
        lines.append("};")

    bank_slots = []
    for vehicle_id in sorted(models_by_id):
        model = models_by_id[vehicle_id]
        validate_hybrid_model(model, max_faces=max_faces)
        spec = spec_by_id[vehicle_id]
        cname = spec["c_name"]

        emit_rows(f"hc_vh_{cname}_verts", "jo_pos3D_fixed", model["vertices"])
        emit_rows(
            f"hc_vh_{cname}_faces",
            "HcSaturnVehicleFace",
            model["faces"],
            row_fmt=lambda f: "{{" + f"{f[0]},{f[1]},{f[2]},{f[3]}" + "}," + f"{f[4]}u,{f[5]}u,{f[6]}u" + "}",
        )
        emit_rows(f"hc_vh_{cname}_pals", "jo_color", model["palettes"], width=16)

        atlas = model["atlas_bytes"]
        atlas_rows = [list(atlas[i:i + 16]) for i in range(0, len(atlas), 16)]
        lines.append(f"static const uint8_t hc_vh_{cname}_atlas[{len(atlas)}] = {{")
        for r in atlas_rows:
            lines.append("    " + ",".join(str(b) for b in r) + ",")
        lines.append("};")

        if model["has_wheels"]:
            wtexels = model["wheel_cell"] * model["wheel_cell"]
            emit_rows(f"hc_vh_{cname}_wcenters", "jo_pos3D_fixed", model["wheel_centers"])
            emit_rows(f"hc_vh_{cname}_wpixels", "jo_color", model["wheel_frames"], width=wtexels)
            wtable_rows = [
                model["wheel_table"][i:i + 16] for i in range(0, len(model["wheel_table"]), 16)
            ]
            emit_rows(f"hc_vh_{cname}_wtable", "uint8_t", wtable_rows, width=16)

        pve = model["part_vert_end"]
        pivs = model["part_pivots"]
        piv_s = ", ".join("{" + ",".join(str(c) for c in p) + "}" for p in pivs)
        lines.append(f"static const HcSaturnVehicleHybridModel hc_vh_{cname}_model = {{")
        lines.append(f"    .vertices = hc_vh_{cname}_verts,")
        lines.append(f"    .faces = hc_vh_{cname}_faces,")
        lines.append(f"    .palettes = hc_vh_{cname}_pals[0],")
        lines.append(f"    .atlas_bytes = hc_vh_{cname}_atlas,")
        lines.append(f"    .atlas_size = {len(atlas)}u,")
        lines.append(f"    .vertices_count = {len(model['vertices'])}u,")
        lines.append(f"    .faces_count = {len(model['faces'])}u,")
        lines.append(f"    .part_vert_end = {{{pve[0]}u, {pve[1]}u, {pve[2]}u}},")
        lines.append(f"    .part_pivots = {{{piv_s}}},")
        lines.append(f"    .palette_count = {len(model['palettes'])}u,")
        axes_enum = "HC_VEHICLE_AXES_Y_UP_Z_FWD" if model["axes"] == HC_VEHICLE_AXES_Y_UP_Z_FWD else "HC_VEHICLE_AXES_NATIVE"
        lines.append(f"    .axes = {axes_enum},")
        if model["has_wheels"]:
            lines.append("    .has_wheels = 1u,")
            lines.append(f"    .wheel_cell = {model['wheel_cell']}u,")
            lines.append(f"    .wheel_centers = hc_vh_{cname}_wcenters,")
            lines.append(f"    .wheel_radius = {model['wheel_radius']},")
            lines.append(f"    .wheel_pixels = hc_vh_{cname}_wpixels[0],")
            lines.append(f"    .wheel_frame_count = {len(model['wheel_frames'])}u,")
            lines.append(f"    .wheel_table = hc_vh_{cname}_wtable[0],")
        else:
            lines.append("    .has_wheels = 0u,")
            lines.append("    .wheel_cell = 0u,")
            lines.append("    .wheel_centers = NULL,")
            lines.append("    .wheel_radius = 0,")
            lines.append("    .wheel_pixels = NULL,")
            lines.append("    .wheel_frame_count = 0u,")
            lines.append("    .wheel_table = NULL,")
        lines.append(f"    .bounding_radius = {model['bounding_radius']},")
        lines.append(f"    .ground_offset = {model.get('ground_offset', 0)},")
        lines.append("};")
        lines.append("")
        bank_slots.append(f"        [{spec['enum']}] = &hc_vh_{cname}_model,")

    lines.append("static const HcSaturnVehicleHybridBank hc_saturn_vehicle_hybrid_bank = {")
    lines.append("    .models = {")
    lines.extend(bank_slots)
    lines.append("    },")
    lines.append("};")
    lines.append("")
    lines.append("#endif")
    lines.append("")
    return "\n".join(lines).encode("ascii")


def _private_work_dir(path):
    """Verify a reusable private staging directory stays under ignored .private/ with no symlinks."""
    from .cache_reader import SourceError

    root = Path(__file__).resolve().parents[1]
    target = Path(path).absolute()
    if not target.is_relative_to(root):
        raise SourceError("INVALID_ARGUMENT", "Blender staging directory must be inside the project")
    resolved = target.resolve()
    if not any(resolved.is_relative_to(root / folder) for folder in (".private", "build")):
        raise SourceError("INVALID_ARGUMENT", "Blender staging directory must stay in private project output")
    cursor = target
    while cursor != root:
        if cursor.exists() and (cursor.is_symlink() or getattr(cursor.stat(), "st_file_attributes", 0) & 0x400):
            raise SourceError("INVALID_ARGUMENT", "Staging reparse points are not accepted")
        cursor = cursor.parent
    return target


def _resolve_blender(blender_path=None):
    from .cache_reader import SourceError
    from .dependencies import _verify_blender, find_blender

    if blender_path is not None:
        return _verify_blender(blender_path)
    detected = find_blender()
    if not detected:
        raise SourceError("MISSING_DEPENDENCY", "Blender executable is required for hybrid vehicle cooking")
    return _verify_blender(detected)


def _run_blender_worker(blender_exe, worker_mode, job_path, result_path, *, timeout=600):
    from .cache_reader import SourceError

    script = Path(__file__).resolve()
    cmd = [
        str(blender_exe),
        "--background",
        "--factory-startup",
        "--python-exit-code",
        "1",
        "--python",
        str(script),
        "--",
        "--worker-mode",
        worker_mode,
        str(job_path),
        str(result_path),
    ]
    flags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
    try:
        completed = subprocess.run(
            cmd,
            check=False,
            capture_output=True,
            text=True,
            timeout=timeout,
            creationflags=flags,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        raise SourceError("IO_ERROR", f"Headless Blender vehicle cook failed to run: {error}") from error
    if completed.returncode != 0 or not result_path.is_file():
        stderr_tail = (completed.stderr or completed.stdout or "").strip()[-400:]
        raise SourceError("INTEGRITY", f"Headless Blender vehicle cook failed (rc={completed.returncode}): {stderr_tail}")
    return json.loads(result_path.read_text(encoding="utf-8"))


def _solid_rgba_from_rgb(rgb, alpha=255):
    r = min(255, max(0, round(rgb[0] * 255.0)))
    g = min(255, max(0, round(rgb[1] * 255.0)))
    b = min(255, max(0, round(rgb[2] * 255.0)))
    return bytes((r, g, b, alpha))


def _tint_rgba(rgba, rgb_tint, *, force_opaque=False):
    out = bytearray(len(rgba))
    tr, tg, tb = (max(0.0, min(1.0, float(c))) for c in rgb_tint)
    for i in range(0, len(rgba), 4):
        out[i] = min(255, round(rgba[i] * tr))
        out[i + 1] = min(255, round(rgba[i + 1] * tg))
        out[i + 2] = min(255, round(rgba[i + 2] * tb))
        out[i + 3] = 255 if force_opaque else rgba[i + 3]
    return bytes(out)


def _mean_rgb_from_rgba(rgba):
    n = len(rgba) // 4
    if n <= 0:
        return (0.5, 0.5, 0.5)
    sr = sum(rgba[0::4]) / (255.0 * n)
    sg = sum(rgba[1::4]) / (255.0 * n)
    sb = sum(rgba[2::4]) / (255.0 * n)
    return (sr, sg, sb)


def _decode_any_bitmap(materials, datum):
    """Decode a 2D bitmap or cubemap face 0 from an owned Halo CE material pack."""
    bmp = materials.bitmap(datum)
    if bmp is not None:
        return bmp
    for image_type in (2, 1, 3):
        bmp = materials.bitmap_plane(datum, image_type=image_type, face=0)
        if bmp is not None:
            return bmp
    return None


def _read_vehicle_change_colors(reader, definitions, vehicle_tag):
    """Read owned Vehicle tag change_colors permutations (weighted midpoint RGB)."""
    from .source_world import fields

    vlayout = fields(definitions, "Vehicle")
    if "change colors" not in vlayout:
        return ()
    off, fld = vlayout["change colors"]
    stride = definitions.size(fld.struct)
    cnt, ptr = reader.block(vehicle_tag.address + off, stride, maximum=16)
    clayout = fields(definitions, fld.struct)
    out = []
    for ci in range(cnt):
        poff, pfld = clayout["permutations"]
        pstride = definitions.size(pfld.struct)
        pcnt, pptr = reader.block(ptr + ci * stride + poff, pstride, maximum=16)
        if pcnt == 0:
            out.append(None)
            continue
        play = fields(definitions, pfld.struct)
        wsum = 0.0
        rgb = [0.0, 0.0, 0.0]
        for pi in range(pcnt):
            praw = reader.read(pptr + pi * pstride, pstride)
            w = struct.unpack_from("<f", praw, play["weight"][0])[0]
            if not math.isfinite(w) or w <= 0.0:
                w = 1.0
            lo = struct.unpack_from("<3f", praw, play["color lower bound"][0])
            hi = struct.unpack_from("<3f", praw, play["color upper bound"][0])
            if all(math.isfinite(x) for x in lo) and all(math.isfinite(x) for x in hi):
                for c in range(3):
                    rgb[c] += w * 0.5 * (lo[c] + hi[c])
                wsum += w
        out.append(tuple(max(0.0, min(1.0, rgb[c] / wsum)) for c in range(3)) if wsum > 0.0 else None)
    return tuple(out)


def _cubemap_mean_rgb(materials, datum):
    """Compute exact mean RGB across all 6 faces of an owned Halo CE reflection cubemap."""
    if datum is None:
        return None
    acc = [0.0, 0.0, 0.0]
    faces = 0
    for face in range(6):
        bmp = materials.bitmap_plane(datum, image_type=2, face=face)
        if bmp is not None:
            mr, mg, mb = _mean_rgb_from_rgba(bmp[2])
            acc[0] += mr
            acc[1] += mg
            acc[2] += mb
            faces += 1
    if faces == 0:
        bmp = _decode_any_bitmap(materials, datum)
        return _mean_rgb_from_rgba(bmp[2]) if bmp is not None else None
    return (acc[0] / faces, acc[1] / faces, acc[2] / faces)


def _resize_rgba(w, h, rgba, dst_w, dst_h):
    if (w, h) == (dst_w, dst_h):
        return rgba
    from PIL import Image
    return Image.frombytes("RGBA", (w, h), rgba).resize((dst_w, dst_h), Image.BILINEAR).tobytes()


def _composite_soso_rgba(base_w, base_h, base_rgba, mp_rgba, *, use_xbox_mp,
                         change_color=None, refl_rgb=None, refl_strength=None, illum_rgb=None):
    """Evaluate Halo CE ShaderModel (soso) change-color, cubemap reflection, and self-illumination."""
    if mp_rgba is None and change_color is None:
        return base_rgba
    out = bytearray(base_rgba)
    nbytes = len(out)
    has_cc = change_color is not None
    cc_r, cc_g, cc_b = change_color if has_cc else (1.0, 1.0, 1.0)
    has_refl = refl_rgb is not None and mp_rgba is not None
    rf_r, rf_g, rf_b = (refl_rgb[0] * 255.0, refl_rgb[1] * 255.0, refl_rgb[2] * 255.0) if has_refl else (0.0, 0.0, 0.0)
    r_str = (
        max(0.0, min(0.85, float(refl_strength)))
        if refl_strength is not None
        else (max(0.0, min(0.85, max(refl_rgb))) if has_refl else 0.0)
    )
    has_illum = illum_rgb is not None and mp_rgba is not None
    il_r, il_g, il_b = (illum_rgb[0] * 255.0, illum_rgb[1] * 255.0, illum_rgb[2] * 255.0) if has_illum else (0.0, 0.0, 0.0)

    # Halo CE Xbox vs PC multipurpose channel layout:
    # Xbox (or flag 0x40): R = reflection, G = self-illum, B = color-change, A = detail
    # PC:                  R = detail,     G = self-illum, B = reflection,   A = color-change
    refl_ch = 0 if use_xbox_mp else 2
    cc_ch = 2 if use_xbox_mp else 3
    inv255 = 1.0 / 255.0

    for i in range(0, nbytes, 4):
        r = float(out[i])
        g = float(out[i + 1])
        b = float(out[i + 2])
        if has_cc:
            if mp_rgba is not None:
                mc = mp_rgba[i + cc_ch] * inv255
                if mc > 0.0:
                    om = 1.0 - mc
                    r *= om + mc * cc_r
                    g *= om + mc * cc_g
                    b *= om + mc * cc_b
            else:
                r *= cc_r
                g *= cc_g
                b *= cc_b
        if has_refl:
            mr = mp_rgba[i + refl_ch] * inv255
            if mr > 0.0:
                # Energy-conserving Fresnel reflection: metallic reflection replaces diffuse
                # reflectance proportionally to the shader's own Fresnel strength and mask.
                att = max(0.15, 1.0 - mr * r_str)
                r = r * att + mr * rf_r
                g = g * att + mr * rf_g
                b = b * att + mr * rf_b
        if has_illum:
            mi = mp_rgba[i + 1] * inv255
            if mi > 0.0:
                r += mi * il_r
                g += mi * il_g
                b += mi * il_b
        out[i] = 255 if r >= 255.0 else (0 if r <= 0.0 else round(r))
        out[i + 1] = 255 if g >= 255.0 else (0 if g <= 0.0 else round(g))
        out[i + 2] = 255 if b >= 255.0 else (0 if b <= 0.0 else round(b))
    return bytes(out)


def _composite_chicago_stages(stages, fb_blend):
    """Composite owned multi-stage ShaderTransparentChicago/Extended maps into RGBA."""
    w, h, cur_rgba, _ = stages[0]
    cur = bytearray(cur_rgba)
    inv255 = 1.0 / 255.0
    for idx in range(1, len(stages)):
        nw, nh, nrgba, _ = stages[idx]
        if (nw, nh) != (w, h):
            nrgba = _resize_rgba(nw, nh, nrgba, w, h)
        cfn = stages[idx - 1][3]
        for i in range(0, len(cur), 4):
            cr, cg, cb, ca = cur[i], cur[i + 1], cur[i + 2], cur[i + 3]
            nr, ng, nb, na = nrgba[i], nrgba[i + 1], nrgba[i + 2], nrgba[i + 3]
            if cfn == 1:  # next map
                r, g, b = nr, ng, nb
            elif cfn == 2:  # multiply
                r = round(cr * nr * inv255)
                g = round(cg * ng * inv255)
                b = round(cb * nb * inv255)
            elif cfn == 3:  # double multiply
                r = min(255, round(cr * nr * (2.0 * inv255)))
                g = min(255, round(cg * ng * (2.0 * inv255)))
                b = min(255, round(cb * nb * (2.0 * inv255)))
            elif cfn == 4:  # add
                r = min(255, cr + nr)
                g = min(255, cg + ng)
                b = min(255, cb + nb)
            elif cfn == 9:  # blend current alpha
                f = ca * inv255
                r = round(cr * f + nr * (1.0 - f))
                g = round(cg * f + ng * (1.0 - f))
                b = round(cb * f + nb * (1.0 - f))
            elif cfn == 11:  # blend next map alpha
                f = na * inv255
                r = round(nr * f + cr * (1.0 - f))
                g = round(ng * f + cg * (1.0 - f))
                b = round(nb * f + cb * (1.0 - f))
            else:  # 0 = current or fallback
                r, g, b = cr, cg, cb
            cur[i] = r
            cur[i + 1] = g
            cur[i + 2] = b
            cur[i + 3] = max(na, r, g, b) if fb_blend == 3 else na

    if fb_blend == 3:
        # Additive plasma/energy pass (e.g. Shade Turret beam tendril): cut out dark background
        # cleanly for Saturn VDP1 1-bit transparency and preserve luminous energy hues for half-trans.
        for i in range(0, len(cur), 4):
            lum = max(cur[i], cur[i + 1], cur[i + 2])
            if lum <= 36:
                cur[i] = cur[i + 1] = cur[i + 2] = cur[i + 3] = 0
            else:
                cur[i] = min(255, round(cur[i] * 1.35))
                cur[i + 1] = min(255, round(cur[i + 1] * 1.35))
                cur[i + 2] = min(255, round(cur[i + 2] * 1.35))
                cur[i + 3] = 255
    return w, h, bytes(cur)


def _resolve_vehicle_shader(materials, shader_datum, *, edition="pc", vehicle_change_colors=()):
    """Resolve soso, sgla, schi, scex, senv, and smet shaders strictly from owned Halo CE tags."""
    from .source_world import fields

    reader = materials.reader
    definitions = materials.definitions
    node = materials.nodes[shader_datum]
    sclass = node["class"]
    stag = reader.tag(shader_datum)
    sname_lower = (stag.name if stag else "").lower()

    layout = fields(definitions, node["structure"])
    raw = reader.read(node["address"], definitions.size(node["structure"]))

    def read_rgb(field_name, default=(0.5, 0.5, 0.5)):
        if field_name not in layout:
            return default
        vals = struct.unpack_from("<3f", raw, layout[field_name][0])
        if all(math.isfinite(x) for x in vals):
            return vals
        return default

    def read_f32(field_name, default=0.0):
        if field_name not in layout:
            return default
        val = struct.unpack_from("<f", raw, layout[field_name][0])[0]
        return val if math.isfinite(val) else default

    if sclass == "soso":
        flags = struct.unpack_from("<H", raw, layout["shader model flags"][0])[0]
        two_sided = bool(flags & 2)
        alpha_test = not bool(flags & 4)
        scales = tuple(struct.unpack_from("<f", raw, layout[f"map {a} scale"][0])[0] for a in "uv")
        scales = tuple(s if math.isfinite(s) and s > 0 else 1.0 for s in scales)
        emissive = any(k in sname_lower for k in ("self illuminated", "headlight", "emiss"))
        bdat = materials.edges.get((shader_datum, "/base map"))
        bmp = _decode_any_bitmap(materials, bdat) if bdat is not None else None
        if bmp is not None:
            w, h, rgba, _ = bmp
            mp_rgba = None
            mdat = materials.edges.get((shader_datum, "/multipurpose map"))
            if mdat is not None:
                mbmp = _decode_any_bitmap(materials, mdat)
                if mbmp is not None:
                    mp_rgba = _resize_rgba(mbmp[0], mbmp[1], mbmp[2], w, h)

            use_xbox_mp = (edition == "xbox") or bool(flags & 0x40)

            # 1. Vehicle change color (e.g. Scorpion hull_darkened CC[0] = 0.45).
            change_color = None
            if "change color source" in layout:
                cc_src = struct.unpack_from("<H", raw, layout["change color source"][0])[0]
                if cc_src > 0 and cc_src - 1 < len(vehicle_change_colors):
                    change_color = vehicle_change_colors[cc_src - 1]

            # 2. Owned reflection cubemap modulated by Fresnel brightness/tint & multipurpose reflection mask.
            refl_rgb = None
            refl_strength = None
            cdat = materials.edges.get((shader_datum, "/reflection cube map"))
            if cdat is not None and mp_rgba is not None:
                perp_b = max(0.0, min(1.0, read_f32("perpendicular brightness", 0.0)))
                para_b = max(0.0, min(1.0, read_f32("parallel brightness", 0.0)))
                if perp_b > 0.0 or para_b > 0.0:
                    cube_rgb = _cubemap_mean_rgb(materials, cdat)
                    if cube_rgb is not None:
                        perp_t = read_rgb("perpendicular tint color", (1.0, 1.0, 1.0))
                        para_t = read_rgb("parallel tint color", (1.0, 1.0, 1.0))
                        fresnel_rgb = tuple(
                            0.60 * perp_b * perp_t[c] + 0.40 * para_b * para_t[c]
                            for c in range(3)
                        )
                        refl_strength = max(fresnel_rgb)
                        refl_rgb = tuple(cube_rgb[c] * fresnel_rgb[c] for c in range(3))

            # 3. Owned self-illumination (midpoint when animated between lower and upper bounds).
            illum_rgb = None
            if mp_rgba is not None:
                anim_lo = read_rgb("animation color lower bound", (0.0, 0.0, 0.0))
                anim_hi = read_rgb("animation color upper bound", (0.0, 0.0, 0.0))
                has_lo = any(0.0 < c <= 1.0 for c in anim_lo)
                has_hi = any(0.0 < c <= 1.0 for c in anim_hi)
                if has_lo and has_hi:
                    illum_rgb = tuple(0.5 * (anim_lo[c] + anim_hi[c]) for c in range(3))
                elif has_hi:
                    illum_rgb = anim_hi
                elif has_lo:
                    illum_rgb = anim_lo

            rgba = _composite_soso_rgba(
                w, h, rgba, mp_rgba,
                use_xbox_mp=use_xbox_mp,
                change_color=change_color,
                refl_rgb=refl_rgb,
                refl_strength=refl_strength,
                illum_rgb=illum_rgb,
            )
            return {
                "width": w, "height": h, "rgba": rgba, "alpha_test": alpha_test,
                "uv_scale": scales, "two_sided": two_sided, "emissive": emissive,
                "half_trans": False,
                "shader_class": sclass, "shader_name": stag.name if stag else "",
            }
        tint = read_rgb("tint color", read_rgb("color of emitted light", (0.4, 0.4, 0.4)))
        return {
            "width": 1, "height": 1, "rgba": _solid_rgba_from_rgb(tint), "alpha_test": False,
            "uv_scale": scales, "two_sided": two_sided, "emissive": emissive,
            "half_trans": False,
            "shader_class": sclass, "shader_name": stag.name if stag else "",
        }

    if sclass == "sgla":
        gflags = struct.unpack_from("<H", raw, layout["shader transparent glass flags"][0])[0]
        two_sided = True if (gflags & 4) else True  # Glass canopies/windshields are thin sheets.
        bg_tint = read_rgb("background tint color", (0.5, 0.6, 0.65))
        perp_tint = read_rgb("perpendicular tint color", bg_tint)
        para_tint = read_rgb("parallel tint color", perp_tint)
        perp_b = max(0.0, min(1.0, read_f32("perpendicular brightness", 0.5)))
        para_b = max(0.0, min(1.0, read_f32("parallel brightness", 0.8)))
        diff_scale = read_f32("diffuse map scale", 1.0)
        if not (diff_scale > 0.0):
            diff_scale = 1.0
        refl_dat = materials.edges.get((shader_datum, "/reflection map"))
        refl_bmp = _decode_any_bitmap(materials, refl_dat) if refl_dat is not None else None
        refl_mean = _cubemap_mean_rgb(materials, refl_dat) if refl_dat is not None else None
        f_rgb = tuple(0.55 * perp_b * perp_tint[c] + 0.45 * para_b * para_tint[c] for c in range(3))
        if not any(f_rgb):
            f_rgb = tuple(0.65 * p for p in perp_tint)
        for edge_field in ("/diffuse map", "/background tint map"):
            bdat = materials.edges.get((shader_datum, edge_field))
            if bdat is not None:
                bmp = _decode_any_bitmap(materials, bdat)
                if bmp is not None:
                    w, h, rgba, _ = bmp
                    # Owned glass diffuse maps like warthog reflection mask can carry RGB=(0,0,0) with
                    # frame opacity in alpha while specular glass color comes from reflection cubemap.
                    refl_face = _resize_rgba(refl_bmp[0], refl_bmp[1], refl_bmp[2], w, h) if refl_bmp is not None else None
                    rm_r, rm_g, rm_b = refl_mean if refl_mean is not None else bg_tint
                    out = bytearray(len(rgba))
                    inv255 = 1.0 / 255.0
                    for i in range(0, len(rgba), 4):
                        dr, dg, db, da = rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]
                        frame = da * inv255
                        if refl_face is not None:
                            rr = 0.65 * rm_r + 0.35 * (refl_face[i] * inv255)
                            rg = 0.65 * rm_g + 0.35 * (refl_face[i + 1] * inv255)
                            rb = 0.65 * rm_b + 0.35 * (refl_face[i + 2] * inv255)
                        else:
                            rr, rg, rb = rm_r, rm_g, rm_b
                        glass_att = 1.0 - 0.55 * frame
                        r = (rr * f_rgb[0] * glass_att + (dr * inv255) * frame) * 255.0
                        g = (rg * f_rgb[1] * glass_att + (dg * inv255) * frame) * 255.0
                        b = (rb * f_rgb[2] * glass_att + (db * inv255) * frame) * 255.0
                        out[i] = min(255, max(0, round(r)))
                        out[i + 1] = min(255, max(0, round(g)))
                        out[i + 2] = min(255, max(0, round(b)))
                        out[i + 3] = 255
                    return {
                        "width": w, "height": h, "rgba": bytes(out), "alpha_test": False,
                        "uv_scale": (diff_scale, diff_scale), "two_sided": two_sided,
                        "emissive": False, "half_trans": True,
                        "shader_class": sclass, "shader_name": stag.name if stag else "",
                    }
        if refl_bmp is not None:
            w, h, rgba, _ = refl_bmp
            return {
                "width": w, "height": h, "rgba": _tint_rgba(rgba, f_rgb, force_opaque=True),
                "alpha_test": False, "uv_scale": (1.0, 1.0), "two_sided": two_sided,
                "emissive": False, "half_trans": True,
                "shader_class": sclass, "shader_name": stag.name if stag else "",
            }
        glass_col = tuple(min(1.0, (refl_mean[c] if refl_mean else bg_tint[c]) * f_rgb[c]) for c in range(3))
        return {
            "width": 1, "height": 1, "rgba": _solid_rgba_from_rgb(glass_col), "alpha_test": False,
            "uv_scale": (1.0, 1.0), "two_sided": two_sided, "emissive": False, "half_trans": True,
            "shader_class": sclass, "shader_name": stag.name if stag else "",
        }

    if sclass in ("schi", "scex"):
        fkey = "shader transparent chicago flags" if sclass == "schi" else "shader transparent chicago extended flags"
        # ShaderTransparentGenericFlags is a 1-byte bitfield at offset +41 in both schi and scex.
        cflags = raw[layout[fkey][0]]
        fb_blend = struct.unpack_from("<H", raw, layout["framebuffer blend function"][0])[0] if "framebuffer blend function" in layout else 0
        two_sided = bool(cflags & 4)
        alpha_tested = bool(cflags & 1) or (fb_blend == 3)
        half_trans = (fb_blend == 3)
        emissive = True
        stage_fields = ("maps",) if sclass == "schi" else ("maps 4 stage", "maps 2 stage")
        for sfield in stage_fields:
            if sfield not in layout:
                continue
            off, fld = layout[sfield]
            stride = definitions.size(fld.struct)
            cnt, ptr = reader.block(node["address"] + off, stride, maximum=16)
            stages = []
            uv_s = (1.0, 1.0)
            rlay = fields(definitions, fld.struct)
            for ri in range(cnt):
                rraw = reader.read(ptr + ri * stride, stride)
                if ri == 0:
                    us = struct.unpack_from("<f", rraw, rlay["map u scale"][0])[0]
                    vs = struct.unpack_from("<f", rraw, rlay["map v scale"][0])[0]
                    uv_s = (us if math.isfinite(us) and us > 0 else 1.0, vs if math.isfinite(vs) and vs > 0 else 1.0)
                cfn = struct.unpack_from("<H", rraw, rlay["color function"][0])[0] if "color function" in rlay else 0
                _, _, _, bdat = struct.unpack_from("<4I", rraw, rlay["map"][0])
                if bdat != 0xFFFFFFFF:
                    bmp = _decode_any_bitmap(materials, bdat)
                    if bmp is not None:
                        stages.append((bmp[0], bmp[1], bmp[2], cfn))
            if stages:
                w, h, rgba = _composite_chicago_stages(stages, fb_blend)
                return {
                    "width": w, "height": h, "rgba": rgba, "alpha_test": alpha_tested,
                    "uv_scale": uv_s, "two_sided": two_sided, "emissive": emissive,
                    "half_trans": half_trans,
                    "shader_class": sclass, "shader_name": stag.name if stag else "",
                }
        col = read_rgb("color of emitted light", read_rgb("tint color", (0.5, 0.7, 1.0)))
        if not any(col):
            col = read_rgb("tint color", (0.5, 0.7, 1.0))
        return {
            "width": 1, "height": 1, "rgba": _solid_rgba_from_rgb(col), "alpha_test": False,
            "uv_scale": (1.0, 1.0), "two_sided": two_sided, "emissive": emissive,
            "half_trans": half_trans,
            "shader_class": sclass, "shader_name": stag.name if stag else "",
        }

    if sclass == "senv":
        eflags = struct.unpack_from("<H", raw, layout["shader environment flags"][0])[0]
        bdat = materials.edges.get((shader_datum, "/base map"))
        bmp = _decode_any_bitmap(materials, bdat) if bdat is not None else None
        if bmp is not None:
            w, h, rgba, _ = bmp
            return {
                "width": w, "height": h, "rgba": rgba, "alpha_test": bool(eflags & 1),
                "uv_scale": (1.0, 1.0), "two_sided": False, "emissive": False, "half_trans": False,
                "shader_class": sclass, "shader_name": stag.name if stag else "",
            }
        col = read_rgb("material color", (0.5, 0.5, 0.5))
        return {
            "width": 1, "height": 1, "rgba": _solid_rgba_from_rgb(col), "alpha_test": False,
            "uv_scale": (1.0, 1.0), "two_sided": False, "emissive": False, "half_trans": False,
            "shader_class": sclass, "shader_name": stag.name if stag else "",
        }

    if sclass == "smet":
        mflags = struct.unpack_from("<H", raw, layout["meter flags"][0])[0]
        two_sided = bool(mflags & 2)
        bdat = materials.edges.get((shader_datum, "/map"))
        bmp = _decode_any_bitmap(materials, bdat) if bdat is not None else None
        tint = read_rgb("meter tint color", read_rgb("gradient max color", (0.3, 0.85, 0.4)))
        if bmp is not None:
            w, h, rgba, _ = bmp
            return {
                "width": w, "height": h, "rgba": _tint_rgba(rgba, tint, force_opaque=False),
                "alpha_test": False, "uv_scale": (1.0, 1.0), "two_sided": two_sided,
                "emissive": True, "half_trans": False,
                "shader_class": sclass, "shader_name": stag.name if stag else "",
            }
        return {
            "width": 1, "height": 1, "rgba": _solid_rgba_from_rgb(tint), "alpha_test": False,
            "uv_scale": (1.0, 1.0), "two_sided": two_sided, "emissive": True, "half_trans": False,
            "shader_class": sclass, "shader_name": stag.name if stag else "",
        }

    from .cache_reader import SourceError
    raise SourceError("UNSUPPORTED_FORMAT", f"Unsupported vehicle shader class '{sclass}'")


def _vehicle_node_layout(model_row, vehicle_key):
    """Derive articulated part_id (0..2), Q16 pivots, and protected component budgets from owned mod2 nodes."""
    from .source_pose import model_bind, point

    world, _ = model_bind(model_row)
    nodes = model_row["data"]["values"]["nodes"]
    n_nodes = len(nodes)
    names = [n["values"]["name"].lower() for n in nodes]
    parents = [n["values"]["parent node index"] for n in nodes]

    def node_pos_y_up_z_fwd(idx):
        hx, hy, hz = point(world[idx], (0.0, 0.0, 0.0))
        return (hy, hz, hx)

    def descendants_of(root_names):
        roots = {i for i, nm in enumerate(names) if nm in root_names}
        result = set(roots)
        changed = True
        while changed:
            changed = False
            for i in range(n_nodes):
                if i not in result and parents[i] in result:
                    result.add(i)
                    changed = True
        return result

    def find_pivot(pref_names):
        for target in pref_names:
            for i, nm in enumerate(names):
                if nm == target:
                    return list(node_pos_y_up_z_fwd(i))
        return [0.0, 0.0, 0.0]

    node_to_part = {i: 0 for i in range(n_nodes)}
    node_to_comp = {i: "hull" for i in range(n_nodes)}
    pivots = [[0.0, 0.0, 0.0], [0.0, 0.0, 0.0], [0.0, 0.0, 0.0]]

    if vehicle_key == "scorpion":
        p1_nodes = descendants_of({"frame turret rotator", "frame turret"})
        p2_nodes = descendants_of({"frame cannon", "frame aiming gun"})
        p1_only = p1_nodes - p2_nodes
        for i in p1_only:
            node_to_part[i] = 1
            node_to_comp[i] = "turret"
        for i in p2_nodes:
            node_to_part[i] = 2
            node_to_comp[i] = "cannon"
        tread_map = {
            "frame left front tread": "tread_lf",
            "frame left back tread": "tread_lb",
            "frame right front tread": "tread_rf",
            "frame right back tread": "tread_rb",
        }
        for tname, cname in tread_map.items():
            for i in descendants_of({tname}):
                node_to_part[i] = 0
                node_to_comp[i] = cname
        pivots[1] = find_pivot(("frame turret rotator", "frame turret"))
        pivots[2] = find_pivot(("frame cannon", "frame turret"))
        budgets = {
            "tread_lf": (0, 22, True),
            "tread_lb": (0, 22, True),
            "tread_rf": (0, 22, True),
            "tread_rb": (0, 22, True),
            "hull": (0, 64, True),
            "turret": (1, 56, True),
            "cannon": (2, 32, True),
        }
    elif vehicle_key in ("warthog", "rwarthog"):
        p1_nodes = descendants_of({"frame gun mount base"})
        p2_nodes = descendants_of({"frame gun", "frame barrels"})
        p1_only = p1_nodes - p2_nodes
        for i in p1_only:
            node_to_part[i] = 1
            node_to_comp[i] = "turret"
        for i in p2_nodes:
            node_to_part[i] = 2
            node_to_comp[i] = "gun"
        pivots[1] = find_pivot(("frame gun mount base",))
        pivots[2] = find_pivot(("frame gun", "frame barrels"))
        gun_budget = 48 if vehicle_key == "rwarthog" else 42
        budgets = {
            "hull": (0, 140, False),
            "turret": (1, 28, False),
            "gun": (2, gun_budget, False),
        }
    elif vehicle_key == "turret":
        p1_nodes = descendants_of({"frame turret"})
        p2_nodes = descendants_of({"frame turret end"})
        p1_only = p1_nodes - p2_nodes
        for i in p1_only:
            node_to_part[i] = 1
            node_to_comp[i] = "ring"
        for i in p2_nodes:
            node_to_part[i] = 2
            node_to_comp[i] = "pod"
        pivots[1] = find_pivot(("frame turret",))
        pivots[2] = find_pivot(("frame turret end", "frame turret"))
        budgets = {
            "hull": (0, 88, False),
            "tendril": (0, 16, False),
            "ring": (1, 16, False),
            "pod": (2, 72, False),
        }
    elif vehicle_key == "banshee":
        budgets = {
            "hull": (0, 156, False),
            "pilot": (0, 36, True),
        }
    else:  # ghost
        budgets = {
            "hull": (0, 164, False),
        }

    return node_to_part, node_to_comp, pivots, budgets


def _select_lod_geometry(perm_values, geometries, lod_key="medium"):
    """Resolve geometry index with medium -> low -> high -> super low fallback."""
    order = (lod_key, "medium", "low", "high", "super low")
    seen = set()
    for key in order:
        if key in seen or key not in perm_values:
            continue
        seen.add(key)
        idx = perm_values[key]
        if isinstance(idx, int) and 0 <= idx < len(geometries):
            return idx
    return None


def _extract_vehicle_mesh_from_cache(model_row, materials, *, include_regions=None, exclude_regions=None,
                                     lod_key="medium", transforms=None,
                                     node_to_part=None, node_to_comp=None,
                                     default_comp="hull", edition="pc",
                                     vehicle_change_colors=(), vehicle_key="", check=None):
    """Extract posed or bind-pose triangles, shaders, and articulated part tags from an owned Halo CE model."""
    from .source_pose import compose, model_bind, skin_position

    if transforms is None:
        world, inverse = model_bind(model_row)
        transforms = [compose(node, bind) for node, bind in zip(world, inverse)]
    values = model_row["data"]["values"]
    source_uv = (values["base map u scale"], values["base map v scale"])
    triangles = []
    textures = {}
    tex_index = {}

    selected_geometries = set()
    for region in values["regions"]:
        rname = region["values"]["name"]
        if include_regions is not None and rname not in include_regions:
            continue
        if exclude_regions is not None and rname in exclude_regions:
            continue
        if not region["values"]["permutations"]:
            continue
        geom_idx = _select_lod_geometry(region["values"]["permutations"][0]["values"], values["geometries"], lod_key)
        if geom_idx is None or geom_idx in selected_geometries:
            continue
        selected_geometries.add(geom_idx)

    for geom_idx in sorted(selected_geometries):
        for part in values["geometries"][geom_idx]["values"]["parts"]:
            if check:
                check()
            payload = part["payload"]
            shader_datum = values["shaders"][part["values"]["shader index"]]["values"]["shader"]["datum"]
            sh = _resolve_vehicle_shader(
                materials, shader_datum, edition=edition,
                vehicle_change_colors=vehicle_change_colors,
            )
            tex_sha = _sha_bytes(sh["rgba"])
            tex_key = (tex_sha, sh["two_sided"], sh["emissive"], bool(sh.get("half_trans", False)))
            if tex_key not in tex_index:
                tid = len(tex_index)
                tex_index[tex_key] = tid
                textures[tid] = {
                    "sha256": tex_sha,
                    "width": sh["width"],
                    "height": sh["height"],
                    "rgba": sh["rgba"],
                    "alpha_test": sh["alpha_test"],
                    "two_sided": sh["two_sided"],
                    "emissive": sh["emissive"],
                    "half_trans": bool(sh.get("half_trans", False)),
                    "shader_class": sh["shader_class"],
                    "shader_name": sh["shader_name"],
                }
            tid = tex_index[tex_key]
            uv_scale = (sh["uv_scale"][0] * source_uv[0], sh["uv_scale"][1] * source_uv[1])
            force_comp = "tendril" if (vehicle_key == "turret" and sh["shader_class"] in ("schi", "scex")) else None
            verts = []
            vert_parts = []
            vert_comps = []
            for vrow in payload["vertices"]:
                hx, hy, hz = skin_position(vrow, transforms)
                u = vrow["uv"][0] * uv_scale[0]
                v = vrow["uv"][1] * uv_scale[1]
                # Map Halo (+X fwd, +Y left, +Z up) -> HC_VEHICLE_AXES_Y_UP_Z_FWD (+X left, +Y up, +Z fwd).
                verts.append((hy, hz, hx, u, 1.0 - v))
                dom_node = max(zip(vrow["weights"], vrow["node_indices"]))[1]
                vert_parts.append(node_to_part.get(dom_node, 0) if node_to_part is not None else 0)
                if force_comp is not None:
                    vert_comps.append(force_comp)
                else:
                    vert_comps.append(node_to_comp.get(dom_node, default_comp) if node_to_comp is not None else default_comp)
            strip = payload["indices"]
            for i, (a, b, c) in enumerate(zip(strip, strip[1:], strip[2:])):
                if a == b or b == c or c == a:
                    continue
                if i & 1:
                    a, b = b, a
                # Classify triangle component/part deterministically by majority (tie -> higher part_id).
                tri_comps = (vert_comps[a], vert_comps[b], vert_comps[c])
                tri_parts = (vert_parts[a], vert_parts[b], vert_parts[c])
                comp_counts = Counter(tri_comps)
                comp = max(comp_counts.items(), key=lambda item: (item[1], max(p for p, cm in zip(tri_parts, tri_comps) if cm == item[0]), item[0]))[0]
                part_id = max(p for p, cm in zip(tri_parts, tri_comps) if cm == comp)
                # Halo strips are CW front-facing; flip to CCW for Blender outward normals.
                triangles.append((verts[a], verts[c], verts[b], tid, part_id, comp))
    return triangles, textures


def _merge_mesh_tris_and_textures(base_tris, base_textures, extra_tris, extra_textures):
    """Merge two extracted mesh triangle/texture tables with SHA-256 + flag deduplication."""
    textures = dict(base_textures)
    key_to_id = {
        (tex["sha256"], tex.get("two_sided", False), tex.get("emissive", False), tex.get("half_trans", False)): tid
        for tid, tex in textures.items()
    }
    remap = {}
    for old_tid, tex in sorted(extra_textures.items()):
        tkey = (tex["sha256"], tex.get("two_sided", False), tex.get("emissive", False), tex.get("half_trans", False))
        tid = key_to_id.get(tkey)
        if tid is None:
            tid = len(textures)
            key_to_id[tkey] = tid
            textures[tid] = tex
        remap[old_tid] = tid
    merged = list(base_tris)
    for row in extra_tris:
        v0, v1, v2, old_tid, part_id, comp = row
        merged.append((v0, v1, v2, remap[old_tid], part_id, comp))
    return merged, textures


def _resolve_banshee_closed_pilot_pose(reader, definitions, resolver, snapshot, models_by_datum,
                                       banshee_vtag, banshee_mtag, check):
    """Resolve owned Banshee closed-canopy ('stand closing' final frame) + Cyborg pilot ('B-driver unarmed idle')."""
    from .cache_reader import SourceError
    from .gameplay_vehicle_sources import MODEL_CLASSES
    from .source_animations import extract_animations
    from .source_pose import compose, frame_transforms, matrix as qmatrix, model_bind

    atag = resolver.tag(banshee_vtag.address, "Vehicle", "animation graph", {"antr"})
    cyborg_tags = [
        t for t in reader.tags
        if t.group_name == "bipd" and t.name in ("characters\\cyborg_mp\\cyborg_mp", "characters\\cyborg\\cyborg")
    ]
    if not cyborg_tags:
        raise SourceError("MISSING_SOURCE", "Owned Banshee map is missing multiplayer Cyborg biped tag")
    cyborg_vtag = sorted(cyborg_tags, key=lambda t: (t.name != "characters\\cyborg_mp\\cyborg_mp", t.name))[0]
    cyborg_mtag = resolver.tag(cyborg_vtag.address, "Biped", "model", MODEL_CLASSES)
    cyborg_atag = resolver.tag(cyborg_vtag.address, "Biped", "animation graph", {"antr"})

    anim_snap = extract_animations(reader, definitions, snapshot, cancel=check)
    graphs = {g["datum"]: g for g in anim_snap["graphs"]}

    bg = graphs.get(atag.datum)
    if bg is None:
        raise SourceError("MISSING_SOURCE", "Owned Banshee animation graph is missing")
    bbind = next((b for b in bg["bindings"] if b["qualification"]["qualified"]), None)
    if bbind is None:
        raise SourceError("MISSING_SOURCE", "Owned Banshee animation binding is unqualified")
    close_clips = [
        (idx, a["values"]["frame count"])
        for idx, a in enumerate(bg["data"]["values"]["animations"])
        if a["values"]["name"] == "stand closing"
    ]
    if not close_clips or close_clips[0][1] <= 0:
        raise SourceError("MISSING_SOURCE", "Owned Banshee 'stand closing' animation is missing")
    close_idx, close_fc = close_clips[0]
    banshee_tfs = frame_transforms(bg["data"], bbind, models_by_datum, close_idx, close_fc - 1)[banshee_mtag.datum]

    bm = models_by_datum[banshee_mtag.datum]
    b_world, _ = model_bind(bm)
    driver_markers = [m for m in bm["data"]["values"]["markers"] if m["values"]["name"] == "driver"]
    if not driver_markers or not driver_markers[0]["values"]["instances"]:
        raise SourceError("MISSING_SOURCE", "Owned Banshee 'driver' marker is missing")
    mk = driver_markers[0]["values"]["instances"][0]["values"]
    m_node = mk["node index"]
    node_pose = compose(banshee_tfs[m_node], b_world[m_node])
    marker_world = compose(node_pose, (qmatrix(mk["rotation"]), tuple(mk["translation"])))

    cg = graphs.get(cyborg_atag.datum)
    if cg is None:
        raise SourceError("MISSING_SOURCE", "Owned Cyborg animation graph is missing")
    cbind = next(
        (b for b in cg["bindings"] if b["qualification"]["qualified"] and b["object_path"] == cyborg_vtag.name),
        None,
    ) or next((b for b in cg["bindings"] if b["qualification"]["qualified"]), None)
    if cbind is None:
        raise SourceError("MISSING_SOURCE", "Owned Cyborg animation binding is unqualified")
    pilot_clips = [
        idx for idx, a in enumerate(cg["data"]["values"]["animations"])
        if a["values"]["name"] == "B-driver unarmed idle"
    ]
    if not pilot_clips:
        raise SourceError("MISSING_SOURCE", "Owned Cyborg 'B-driver unarmed idle' animation is missing")
    raw_cyborg_tfs = frame_transforms(cg["data"], cbind, models_by_datum, pilot_clips[0], 0)[cyborg_mtag.datum]
    cyborg_tfs = [compose(marker_world, tf) for tf in raw_cyborg_tfs]
    return banshee_tfs, cyborg_mtag, cyborg_tfs, {
        "banshee_canopy_anim": "stand closing",
        "banshee_canopy_frame": close_fc - 1,
        "banshee_pilot_biped": cyborg_vtag.name,
        "banshee_pilot_model": cyborg_mtag.name,
        "banshee_pilot_anim": "B-driver unarmed idle",
    }


def _extract_wheel_mounts_and_tire_mesh(model_row, materials, check, *, edition="pc"):
    """Extract the 4 wheel mount centers and the isolated right-front tire mesh."""
    from .cache_reader import SourceError
    from .source_pose import model_bind, point

    world, _ = model_bind(model_row)
    values = model_row["data"]["values"]
    node_pos = {}
    for idx, node in enumerate(values["nodes"]):
        hx, hy, hz = point(world[idx], (0.0, 0.0, 0.0))
        node_pos[node["values"]["name"].lower()] = (hy, hz, hx)

    mounts = []
    for side, node_name in WHEEL_NODE_ORDER:
        if node_name not in node_pos:
            raise SourceError("MISSING_SOURCE", f"Vehicle wheel mount node {node_name!r} is missing")
        mounts.append({"side": side, "node": node_name, "center": list(node_pos[node_name])})

    tire_tris, tire_textures = _extract_vehicle_mesh_from_cache(
        model_row, materials, include_regions={"tire"}, lod_key="super high",
        edition=edition, check=check
    )
    if not tire_tris:
        raise SourceError("MISSING_SOURCE", "Wheeled vehicle has no extracted tire geometry")

    rf = mounts[0]["center"]
    isolated = []
    for v0, v1, v2, tid, _, _ in tire_tris:
        cx = (v0[0] + v1[0] + v2[0]) / 3.0
        cy = (v0[1] + v1[1] + v2[1]) / 3.0
        cz = (v0[2] + v1[2] + v2[2]) / 3.0
        nearest = min(
            range(len(mounts)),
            key=lambda m: sum((c - mc) ** 2 for c, mc in zip((cx, cy, cz), mounts[m]["center"])),
        )
        if nearest == 0:
            isolated.append((
                (v0[0] - rf[0], v0[1] - rf[1], v0[2] - rf[2], v0[3], v0[4]),
                (v1[0] - rf[0], v1[1] - rf[1], v1[2] - rf[2], v1[3], v1[4]),
                (v2[0] - rf[0], v2[1] - rf[1], v2[2] - rf[2], v2[3], v2[4]),
                tid,
            ))
    if not isolated:
        raise SourceError("INTEGRITY", "Could not isolate right-front tire geometry from vehicle model")

    radius_wu = max(math.hypot(v[1], v[2]) for tri in isolated for v in tri[:3])
    return mounts, isolated, tire_textures, radius_wu


def _write_staged_textures(textures_by_id, tex_dir):
    from PIL import Image

    tex_dir.mkdir(parents=True, exist_ok=True)
    paths = {}
    for tid, tex in sorted(textures_by_id.items()):
        png_path = tex_dir / f"tex_{tex['sha256'][:16]}.png"
        if not png_path.exists():
            img = Image.frombytes("RGBA", (tex["width"], tex["height"]), tex["rgba"])
            img.save(png_path, format="PNG", compress_level=6)
        paths[str(tid)] = {
            "path": str(png_path.resolve()),
            "width": tex["width"],
            "height": tex["height"],
            "sha256": tex["sha256"],
            "alpha_test": bool(tex.get("alpha_test", False)),
            "two_sided": bool(tex.get("two_sided", False)),
            "emissive": bool(tex.get("emissive", False)),
            "half_trans": bool(tex.get("half_trans", False)),
            "shader_class": tex.get("shader_class", "soso"),
            "shader_name": tex.get("shader_name", ""),
        }
    return paths


def _finalize_hybrid_outputs(models_by_id, manifest_extra, target, staging, *, max_faces, budget):
    from .cache_reader import SourceError
    from .xiso import _private_output

    header_bytes = emit_hybrid_header(models_by_id, max_faces=max_faces)
    binary_bytes = encode_hybrid_bank(models_by_id, max_faces=max_faces)
    spec_by_id = {spec["id"]: spec for spec in VEHICLE_SPECS}

    model_reports = []
    for vehicle_id in sorted(models_by_id):
        model = models_by_id[vehicle_id]
        spec = spec_by_id[vehicle_id]
        vram = _model_vram_stats(model)
        model_reports.append({
            "vehicle_id": vehicle_id,
            "enum": spec["enum"],
            "key": spec["key"],
            "vertices": len(model["vertices"]),
            "faces": len(model["faces"]),
            "source_faces": model.get("source_faces", len(model["faces"])),
            "decimated": bool(model.get("decimated", False)),
            "part_vert_end": model["part_vert_end"],
            "part_pivots": model["part_pivots"],
            "axes": model["axes"],
            "has_wheels": bool(model["has_wheels"]),
            "wheel_cell": model["wheel_cell"] if model["has_wheels"] else 0,
            "wheel_frames": len(model["wheel_frames"]) if model["has_wheels"] else 0,
            "bounding_radius": model["bounding_radius"],
            "ground_offset": model.get("ground_offset", 0),
            "provenance": model.get("provenance", {}),
            **vram,
        })

    manifest = {
        "schema": MANIFEST_SCHEMA,
        "binary_version": BINARY_VERSION,
        "header_file": HEADER_FILENAME,
        "header_sha256": _sha_bytes(header_bytes),
        "header_bytes": len(header_bytes),
        "binary_file": BINARY_FILENAME,
        "binary_sha256": _sha_bytes(binary_bytes),
        "binary_bytes": len(binary_bytes),
        "max_faces": max_faces,
        "max_verts": HC_SATURN_VEHICLE_MAX_VERTS,
        "model_count": len(model_reports),
        "cooker_sha256": _sha_bytes(Path(__file__).read_bytes()),
        "models": model_reports,
        **manifest_extra,
    }
    manifest_bytes = (json.dumps(manifest, sort_keys=True, indent=2) + "\n").encode("utf-8")

    staging.mkdir(parents=True, exist_ok=False)
    for name, contents in (
        (HEADER_FILENAME, header_bytes),
        (BINARY_FILENAME, binary_bytes),
        ("MANIFEST.json", manifest_bytes),
    ):
        budget.check()
        path = staging / name
        with path.open("xb") as stream:
            stream.write(contents)
            stream.flush()
            os.fsync(stream.fileno())
        if path.read_bytes() != contents:
            raise SourceError("INTEGRITY", f"Hybrid vehicle output {name} failed readback verification")
    budget.check()
    _private_output(target)
    staging.rename(target)
    return manifest


def _pack_worker_model_to_v3(row):
    """Convert raw Blender worker face/pixel samples into v3 CLUT4 shared-palette atlas format."""
    palettes, atlas_bytes, packed_faces = pack_vehicle_clut4_atlas(row["raw_faces"])
    model = {
        "vehicle_id": row.get("vehicle_id", 0),
        "enum": row.get("enum", ""),
        "key": row["key"],
        "vertices": row["vertices"],
        "faces": packed_faces,
        "palettes": palettes,
        "atlas_bytes": atlas_bytes,
        "part_vert_end": row["part_vert_end"],
        "part_pivots": row["part_pivots"],
        "source_faces": row.get("source_faces", len(packed_faces)),
        "decimated": bool(row.get("decimated", False)),
        "axes": row["axes"],
        "has_wheels": bool(row.get("has_wheels", False)),
        "wheel_cell": row.get("wheel_cell", 0),
        "bounding_radius": row["bounding_radius"],
        "ground_offset": row.get("ground_offset", 0),
        "provenance": row.get("provenance", {}),
    }
    if model["has_wheels"]:
        model["wheel_centers"] = row["wheel_centers"]
        model["wheel_radius"] = row["wheel_radius"]
        model["wheel_frames"] = [quantize_patch_clut4(wf) for wf in row["wheel_frames"]]
        model["wheel_table"] = row["wheel_table"]
    return model


def build_vehicle_hybrid_from_backups(*, catalogue, definitions, output, palette,
                                      blender=None, work_root=None,
                                      max_faces=HC_SATURN_VEHICLE_MAX_FACES,
                                      patch_size=DEFAULT_PATCH_SIZE,
                                      wheel_cell=DEFAULT_WHEEL_CELL,
                                      cancel=None, progress=None):
    """Mode A: Extract owned Xbox+PC vehicle meshes/textures (medium LOD + all shaders) and cook v3 atlas hulls."""
    from .build_sources import _catalogue
    from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
    from .gameplay_runtime_sprites import MAX_PACK, _Materials
    from .gameplay_vehicle_sources import MODEL_CLASSES, VehicleSource
    from .map_runtime_vehicle import SOURCES
    from .pc_cache_reader import PcCacheReader
    from .source_actor_materials import prepare_actor_materials
    from .source_bitmaps import load_palette
    from .source_models import extract_models
    from .source_pack import PackLimits, encode_pack, inspect_pack
    from .xiso import _private_output

    if not 1 <= max_faces <= HC_SATURN_VEHICLE_MAX_FACES:
        raise SourceError("INVALID_ARGUMENT", f"max_faces must be in 1..{HC_SATURN_VEHICLE_MAX_FACES}")
    if not (8 <= patch_size <= 32 and patch_size % 8 == 0):
        raise SourceError("INVALID_ARGUMENT", "patch_size must be a multiple of 8 in 8..32")
    if not (8 <= wheel_cell <= 64 and wheel_cell % 8 == 0):
        raise SourceError("INVALID_ARGUMENT", "wheel_cell must be a multiple of 8 in 8..64")

    blender_exe = _resolve_blender(blender)
    sources = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Hybrid vehicle output or staging already exists")

    budget = Budget(600, cancel, progress)

    def check():
        budget.check()
        return False

    colors = load_palette(palette)
    by_rep = {}
    for spec in VEHICLE_SPECS:
        by_rep.setdefault((spec["edition"], spec["map"]), []).append(spec)

    extracted_jobs = []
    source_hashes = {}
    for (edition, map_name), specs in sorted(by_rep.items()):
        budget.check(stage="vehicle-blender-extract", map=map_name)
        src = sources[f"{edition}:{map_name}"]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(
            src["path"], limits=ReadLimits(), cancel=check
        )
        if reader.sha256 != src["sha256"] or reader.header["name"] != map_name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Original vehicle backup differs from selected catalogue")
        source_hashes[f"{edition}:{map_name}"] = reader.sha256
        resolver = VehicleSource(reader, definitions)
        tags = {}
        for tag in reader.tags:
            variant = SOURCES.get((edition, tag.name)) if tag.group_name == "vehi" else None
            if variant is not None:
                if variant in tags:
                    raise SourceError("INTEGRITY", "Original multiplayer vehicle identity is ambiguous")
                tags[variant] = (tag, resolver.tag(tag.address, "Vehicle", "model", MODEL_CLASSES))
        has_banshee = any(spec["enum"] == "HC_BANSHEE" for spec in specs)
        datums = sorted({model.datum for _, model in tags.values()})
        if has_banshee:
            snapshot = extract_models(reader, definitions, cancel=check)
            models_by_datum = {m["datum"]: m for m in snapshot["models"]}
            bvtag, bmtag = tags["HC_BANSHEE"]
            banshee_tfs, cyborg_mtag, cyborg_tfs, banshee_pose_prov = _resolve_banshee_closed_pilot_pose(
                reader, definitions, resolver, snapshot, models_by_datum, bvtag, bmtag, check
            )
            datums = sorted(set(datums) | {cyborg_mtag.datum})
        else:
            snapshot = extract_models(reader, definitions, model_datums=datums, cancel=check)
            models_by_datum = {m["datum"]: m for m in snapshot["models"]}
            banshee_tfs = cyborg_mtag = cyborg_tfs = banshee_pose_prov = None
        pc_res = sources["pc:bitmaps"] if edition == "pc" else None
        if pc_res:
            source_hashes["pc:bitmaps"] = pc_res["sha256"]
        retained = prepare_actor_materials(
            reader, definitions, snapshot, datums, palette=colors,
            resource_path=pc_res["path"] if pc_res else None,
            expected_resource_sha256=pc_res["sha256"] if pc_res else None,
            limits=PackLimits(bytes=MAX_PACK), cancel=check,
        )
        encoded_pack = encode_pack(retained, limit=MAX_PACK)
        pack_meta = inspect_pack(encoded_pack, limit=MAX_PACK)
        materials = _Materials(reader, definitions, encoded_pack, pack_meta)

        for spec in specs:
            variant = spec["enum"]
            if variant not in tags:
                raise SourceError("MISSING_SOURCE", f"Owned map {map_name} is missing {variant}")
            vtag, mtag = tags[variant]
            mrow = models_by_datum[mtag.datum]
            exclude = {"tire"} if spec["has_wheels"] else None
            pose_tfs = banshee_tfs if variant == "HC_BANSHEE" else None
            node_to_part, node_to_comp, pivots_wu, comp_budgets = _vehicle_node_layout(mrow, spec["key"])
            veh_cc = _read_vehicle_change_colors(reader, definitions, vtag)
            hull_tris, hull_textures = _extract_vehicle_mesh_from_cache(
                mrow, materials, exclude_regions=exclude, lod_key="medium",
                transforms=pose_tfs, node_to_part=node_to_part, node_to_comp=node_to_comp,
                default_comp="hull", edition=edition, vehicle_change_colors=veh_cc,
                vehicle_key=spec["key"], check=check
            )
            extra_prov = {}
            if variant == "HC_BANSHEE" and cyborg_mtag is not None:
                pilot_tris, pilot_textures = _extract_vehicle_mesh_from_cache(
                    models_by_datum[cyborg_mtag.datum], materials,
                    lod_key="super low", transforms=cyborg_tfs,
                    default_comp="pilot", edition=edition, check=check
                )
                hull_tris, hull_textures = _merge_mesh_tris_and_textures(
                    hull_tris, hull_textures, pilot_tris, pilot_textures
                )
                extra_prov = dict(banshee_pose_prov)
            if not hull_tris:
                raise SourceError("INTEGRITY", f"Vehicle {variant} extracted zero hull triangles")

            shader_classes = sorted({t["shader_class"] for t in hull_textures.values()})
            item = {
                "vehicle_id": spec["id"],
                "enum": variant,
                "key": spec["key"],
                "target_faces": min(max_faces, spec["target_faces"]),
                "max_faces": max_faces,
                "max_verts": HC_SATURN_VEHICLE_MAX_VERTS,
                "has_wheels": spec["has_wheels"],
                "wheel_cell": wheel_cell,
                "hull_tris": hull_tris,
                "hull_textures": hull_textures,
                "part_pivots_wu": pivots_wu,
                "component_budgets": {k: list(v) for k, v in comp_budgets.items()},
                "provenance": {
                    "edition": edition,
                    "map": map_name,
                    "lod": "medium",
                    "shader_classes": shader_classes,
                    "source_cache_sha256": reader.sha256,
                    "pc_bitmaps_sha256": pack_meta["resource_sha256"],
                    "vehicle_tag": vtag.name,
                    "vehicle_datum": vtag.datum,
                    "model_tag": mtag.name,
                    "model_datum": mtag.datum,
                    "model_retained_sha256": mrow["retained_sha256"],
                    **extra_prov,
                },
            }
            if spec["has_wheels"]:
                mounts, tire_tris, tire_textures, tire_radius = _extract_wheel_mounts_and_tire_mesh(
                    mrow, materials, check, edition=edition
                )
                item["wheel_mounts"] = mounts
                item["tire_tris"] = tire_tris
                item["tire_textures"] = tire_textures
                item["tire_radius_wu"] = tire_radius
            extracted_jobs.append(item)

    key_material = json.dumps(
        {
            "mode": "owned-backups-v3",
            "sources": source_hashes,
            "max_faces": max_faces,
            "wheel_cell": wheel_cell,
            "cooker": _sha_bytes(Path(__file__).read_bytes()),
        },
        sort_keys=True,
        separators=(",", ":"),
    ).encode("utf-8")
    stage_key = _sha_bytes(key_material)[:16]
    base_work = (
        _private_work_dir(work_root)
        if work_root is not None
        else _private_work_dir(Path(__file__).resolve().parents[1] / ".private/installer/vehicle-blender-work")
    )
    job_dir = _private_work_dir(base_work / f"backups-{stage_key}")
    tex_dir = job_dir / "textures"
    job_dir.mkdir(parents=True, exist_ok=True)

    worker_items = []
    for item in extracted_jobs:
        tex_map = _write_staged_textures(item["hull_textures"], tex_dir)
        entry = {
            "vehicle_id": item["vehicle_id"],
            "enum": item["enum"],
            "key": item["key"],
            "target_faces": item["target_faces"],
            "max_faces": item["max_faces"],
            "max_verts": item["max_verts"],
            "has_wheels": item["has_wheels"],
            "wheel_cell": item["wheel_cell"],
            "hull_tris": item["hull_tris"],
            "hull_textures": tex_map,
            "part_pivots_wu": item["part_pivots_wu"],
            "component_budgets": item["component_budgets"],
            "provenance": item["provenance"],
        }
        if item["has_wheels"]:
            entry["wheel_mounts"] = item["wheel_mounts"]
            entry["tire_tris"] = item["tire_tris"]
            entry["tire_textures"] = _write_staged_textures(item["tire_textures"], tex_dir)
            entry["tire_radius_wu"] = item["tire_radius_wu"]
        worker_items.append(entry)

    job_payload = {
        "schema": "saturn-vehicle-blender-job-v3",
        "mode": "backups",
        "work_dir": str(job_dir.resolve()),
        "items": worker_items,
    }
    job_path = job_dir / "job.json"
    result_path = job_dir / "result.json"
    job_path.write_text(json.dumps(job_payload, sort_keys=True), encoding="utf-8")
    if result_path.exists():
        result_path.unlink()

    budget.check(stage="vehicle-blender-cook")
    worker_result = _run_blender_worker(blender_exe, "backups", job_path, result_path)

    models_by_id = {}
    for row in worker_result["models"]:
        model = _pack_worker_model_to_v3(row)
        models_by_id[model["vehicle_id"]] = model

    extra = {
        "mode": "owned-backups",
        "blender_version": worker_result["blender_version"],
        "layout_manifest_sha256": definitions.source_manifest_sha256,
        "layout_reader_sha256": definitions.reader_sha256,
        "source_hashes": source_hashes,
        "staging_key": stage_key,
    }
    return _finalize_hybrid_outputs(models_by_id, extra, target, staging, max_faces=max_faces, budget=budget)


def build_vehicle_hybrid_from_blend(*, blend_path, output, sprites_dir=None,
                                    blender=None, work_root=None,
                                    expected_blend_sha256=None,
                                    max_faces=HC_SATURN_VEHICLE_MAX_FACES,
                                    patch_size=DEFAULT_PATCH_SIZE,
                                    wheel_cell=DEFAULT_WHEEL_CELL,
                                    cancel=None, progress=None):
    """Mode B: Open a verified read-only .blend + optional sprite library and cook all 6 multiplayer hulls (v3)."""
    from .cache_reader import Budget, SourceError, checked_path
    from .xiso import _private_output

    if not 1 <= max_faces <= HC_SATURN_VEHICLE_MAX_FACES:
        raise SourceError("INVALID_ARGUMENT", f"max_faces must be in 1..{HC_SATURN_VEHICLE_MAX_FACES}")
    if not (8 <= patch_size <= 32 and patch_size % 8 == 0):
        raise SourceError("INVALID_ARGUMENT", "patch_size must be a multiple of 8 in 8..32")
    if not (8 <= wheel_cell <= 64 and wheel_cell % 8 == 0):
        raise SourceError("INVALID_ARGUMENT", "wheel_cell must be a multiple of 8 in 8..64")

    blender_exe = _resolve_blender(blender)
    blend_checked = checked_path(blend_path)
    before_sha = _file_sha256(blend_checked)
    if expected_blend_sha256 is not None and before_sha != expected_blend_sha256:
        raise SourceError("INTEGRITY", "Verified .blend input differs from expected SHA-256")

    sprites_resolved = None
    if sprites_dir is not None:
        sprites_path = Path(sprites_dir)
        if not sprites_path.is_dir():
            raise SourceError("MISSING_SOURCE", "Vehicle sprite library directory is missing")
        sprites_resolved = str(sprites_path.resolve(strict=True))

    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Hybrid vehicle output or staging already exists")

    budget = Budget(300, cancel, progress)
    budget.check(stage="vehicle-blender-blend")

    stage_key = _sha_bytes(
        json.dumps(
            {
                "mode": "verified-blend-v3",
                "blend_sha256": before_sha,
                "max_faces": max_faces,
                "wheel_cell": wheel_cell,
                "has_sprites": sprites_resolved is not None,
                "cooker": _sha_bytes(Path(__file__).read_bytes()),
            },
            sort_keys=True,
            separators=(",", ":"),
        ).encode("utf-8")
    )[:16]
    base_work = (
        _private_work_dir(work_root)
        if work_root is not None
        else _private_work_dir(Path(__file__).resolve().parents[1] / ".private/installer/vehicle-blender-work")
    )
    job_dir = _private_work_dir(base_work / f"blend-{stage_key}")
    job_dir.mkdir(parents=True, exist_ok=True)

    job_payload = {
        "schema": "saturn-vehicle-blender-job-v3",
        "mode": "blend",
        "blend_path": str(blend_checked),
        "blend_sha256": before_sha,
        "sprites_dir": sprites_resolved,
        "max_faces": max_faces,
        "max_verts": HC_SATURN_VEHICLE_MAX_VERTS,
        "wheel_cell": wheel_cell,
        "keys": list(BLEND_MULTIPLAYER_KEYS),
    }
    job_path = job_dir / "job.json"
    result_path = job_dir / "result.json"
    job_path.write_text(json.dumps(job_payload, sort_keys=True), encoding="utf-8")
    if result_path.exists():
        result_path.unlink()

    worker_result = _run_blender_worker(blender_exe, "blend", job_path, result_path)

    after_sha = _file_sha256(blend_checked)
    if after_sha != before_sha or worker_result.get("blend_sha256_after") != before_sha:
        raise SourceError("INTEGRITY", "Read-only .blend input was unexpectedly modified during cooking")

    by_key = {}
    for row in worker_result["models"]:
        by_key[row["key"]] = _pack_worker_model_to_v3(row)

    models_by_id = {}
    for spec in VEHICLE_SPECS:
        src_row = by_key.get(spec["key"])
        if src_row is None:
            raise SourceError("MISSING_SOURCE", f"Verified .blend is missing multiplayer hull {spec['blend_object']}")
        copied = dict(src_row)
        copied["vehicle_id"] = spec["id"]
        copied["enum"] = spec["enum"]
        models_by_id[spec["id"]] = copied

    extra = {
        "mode": "verified-blend",
        "blender_version": worker_result["blender_version"],
        "blend_sha256": before_sha,
        "staging_key": stage_key,
    }
    return _finalize_hybrid_outputs(models_by_id, extra, target, staging, max_faces=max_faces, budget=budget)


# ---------------------------------------------------------------------------
# Headless Blender worker implementation (executed only inside Blender)
# ---------------------------------------------------------------------------

def _blender_pixel_from_tex(tex, x, y):
    width, height, pixels = tex
    start = ((height - 1 - y) * width + x) * 4
    return pixels[start:start + 4]


def _blender_sample_tri_patch(tex, face_uvs, patch_w, patch_h, alpha_test=False):
    a, b, c = face_uvs
    width, height, _ = tex
    result = []
    for row in range(patch_h):
        v = (row + 0.5) / patch_h
        for col in range(patch_w):
            u = (col + 0.5) / patch_w
            s = (1.0 - v) * ((1.0 - u) * a[0] + u * b[0]) + v * c[0]
            t = (1.0 - v) * ((1.0 - u) * a[1] + u * b[1]) + v * c[1]
            px = math.floor(s * width) % width
            py = (height - 1 - math.floor(t * height)) % height
            result.append(rgb555_from_float(_blender_pixel_from_tex(tex, px, py), alpha_test=alpha_test))
    return result


def _blender_sample_quad_patch(tex, face_uvs, patch_w, patch_h, alpha_test=False):
    # VDP1 distorted sprite corners: (0,0)=a, (1,0)=b, (1,1)=c, (0,1)=d.
    a, b, c, d = face_uvs
    width, height, _ = tex
    result = []
    for row in range(patch_h):
        v = (row + 0.5) / patch_h
        for col in range(patch_w):
            u = (col + 0.5) / patch_w
            s_top = (1.0 - u) * a[0] + u * b[0]
            t_top = (1.0 - u) * a[1] + u * b[1]
            s_bot = (1.0 - u) * d[0] + u * c[0]
            t_bot = (1.0 - u) * d[1] + u * c[1]
            s = (1.0 - v) * s_top + v * s_bot
            t = (1.0 - v) * t_top + v * t_bot
            px = math.floor(s * width) % width
            py = (height - 1 - math.floor(t * height)) % height
            result.append(rgb555_from_float(_blender_pixel_from_tex(tex, px, py), alpha_test=alpha_test))
    return result


def _blender_sprite_pixels(tex, cell, cell_size, flip=False):
    x, y, w, h = cell["x"], cell["y"], cell["w"], cell["h"]
    if (w, h) != (cell_size, cell_size) or not (0 <= x <= tex[0] - w and 0 <= y <= tex[1] - h):
        raise ValueError("Wheel sprite cell exceeds source sheet bounds")
    return [
        rgb555_from_float(_blender_pixel_from_tex(tex, x + (w - 1 - i if flip else i), y + j), alpha_test=True)
        for j in range(h)
        for i in range(w)
    ]


def _blender_join_quads_bmesh(bmesh, mesh):
    """Join coplanar triangles into native Saturn 4-vertex quads while preserving UVs and materials."""
    bm = bmesh.new()
    bm.from_mesh(mesh)
    bm.faces.ensure_lookup_table()
    if bm.faces:
        bmesh.ops.join_triangles(
            bm,
            faces=list(bm.faces),
            angle_face_threshold=math.radians(15.0),
            angle_shape_threshold=math.radians(40.0),
            cmp_uvs=True,
            cmp_materials=True,
        )
        ngons = [f for f in bm.faces if len(f.verts) > 4]
        if ngons:
            bmesh.ops.triangulate(bm, faces=ngons)
    return bm


def _blender_recalc_closed_islands(bmesh, bm):
    """Recalculate outward face normals strictly on closed manifold components/islands."""
    visited = set()
    bm.faces.ensure_lookup_table()
    for start in bm.faces:
        if start in visited:
            continue
        island = []
        stack = [start]
        visited.add(start)
        closed = True
        while stack:
            f = stack.pop()
            island.append(f)
            for e in f.edges:
                if len(e.link_faces) != 2:
                    closed = False
                for nf in e.link_faces:
                    if nf not in visited:
                        visited.add(nf)
                        stack.append(nf)
        if closed and len(island) >= 4:
            bmesh.ops.recalc_face_normals(bm, faces=island)


def _blender_decimate_and_quad(bpy, bmesh, obj, target_faces, max_faces, max_verts=None):
    """Deterministically decimate with UV/MATERIAL/SEAM/SHARP delimit and join native quads."""
    bm_init = _blender_join_quads_bmesh(bmesh, obj.data)
    initial_tris = len(obj.data.polygons)
    init_polys = len(bm_init.faces)
    init_verts = len(bm_init.verts)
    if init_polys <= target_faces and init_polys <= max_faces and (max_verts is None or init_verts <= max_verts):
        bm_init.to_mesh(obj.data)
        bm_init.free()
        return initial_tris, False
    bm_init.free()

    def eval_poly_and_vert_count(ratio, delimit_set):
        mod = obj.modifiers.new(name="SaturnDecimate", type="DECIMATE")
        mod.decimate_type = "COLLAPSE"
        mod.ratio = ratio
        mod.use_collapse_triangulate = True
        if delimit_set:
            mod.delimit = delimit_set
        deps = bpy.context.evaluated_depsgraph_get()
        eval_obj = obj.evaluated_get(deps)
        tmp = eval_obj.to_mesh()
        bm_tmp = _blender_join_quads_bmesh(bmesh, tmp)
        pcount = len(bm_tmp.faces)
        vcount = len(bm_tmp.verts)
        bm_tmp.free()
        eval_obj.to_mesh_clear()
        obj.modifiers.remove(mod)
        return pcount, vcount

    def fits(pcount, vcount, flimit):
        if pcount == 0 or pcount > flimit:
            return False
        if max_verts is not None and vcount > max_verts:
            return False
        return True

    delimit_chosen = {"UV", "MATERIAL", "SEAM", "SHARP"}
    p_lo, v_lo = eval_poly_and_vert_count(0.02, delimit_chosen)
    if not fits(p_lo, v_lo, max_faces):
        delimit_chosen = {"MATERIAL"}
        p_lo, v_lo = eval_poly_and_vert_count(0.02, delimit_chosen)
    if not fits(p_lo, v_lo, max_faces):
        delimit_chosen = set()
        p_lo, v_lo = eval_poly_and_vert_count(0.01, delimit_chosen)

    lo, hi = 0.01 if not delimit_chosen else 0.02, 1.0
    best_ratio = lo
    best_count = p_lo
    best_verts = v_lo
    for _ in range(11):
        mid = 0.5 * (lo + hi)
        cnt, vcnt = eval_poly_and_vert_count(mid, delimit_chosen)
        if fits(cnt, vcnt, target_faces):
            best_ratio = mid
            best_count = cnt
            best_verts = vcnt
            lo = mid
        else:
            hi = mid

    if not fits(best_count, best_verts, max_faces):
        lo, hi = 0.005, best_ratio
        for _ in range(11):
            mid = 0.5 * (lo + hi)
            cnt, vcnt = eval_poly_and_vert_count(mid, delimit_chosen)
            if fits(cnt, vcnt, max_faces):
                best_ratio = mid
                best_count = cnt
                best_verts = vcnt
                lo = mid
            else:
                hi = mid

    if best_count == 0 or best_count > max_faces:
        raise ValueError(f"Decimation failed to bring face count within 1..{max_faces} (got {best_count})")

    mod = obj.modifiers.new(name="SaturnDecimate", type="DECIMATE")
    mod.decimate_type = "COLLAPSE"
    mod.ratio = best_ratio
    mod.use_collapse_triangulate = True
    if delimit_chosen:
        mod.delimit = delimit_chosen
    deps = bpy.context.evaluated_depsgraph_get()
    eval_obj = obj.evaluated_get(deps)
    new_mesh = bpy.data.meshes.new_from_object(eval_obj)
    obj.modifiers.remove(mod)
    old_mesh = obj.data
    obj.data = new_mesh
    bpy.data.meshes.remove(old_mesh)

    bm_final = _blender_join_quads_bmesh(bmesh, obj.data)
    bm_final.to_mesh(obj.data)
    bm_final.free()
    return initial_tris, True


def _blender_build_mesh_from_tris(bpy, name, tris, textures_meta, *, closed_hint=False):
    """Build a Blender mesh with safe per-material vertex welding, UV layer, and outward closed normals."""
    import bmesh

    mesh = bpy.data.meshes.new(name)
    obj = bpy.data.objects.new(name, mesh)
    bpy.context.scene.collection.objects.link(obj)

    loaded_tex = {}
    mat_slots = {}
    slot_to_tid = {}
    for tid_str, meta in sorted(textures_meta.items(), key=lambda item: int(item[0])):
        tid = int(tid_str)
        img = bpy.data.images.load(meta["path"], check_existing=True)
        img.colorspace_settings.name = "sRGB"
        loaded_tex[tid] = (img.size[0], img.size[1], img.pixels[:])
        mat = bpy.data.materials.new(f"{name}_mat_{tid}")
        mat.use_nodes = True
        tree = mat.node_tree
        tree.nodes.clear()
        tex_node = tree.nodes.new("ShaderNodeTexImage")
        tex_node.image = img
        tex_node.interpolation = "Closest"
        emit = tree.nodes.new("ShaderNodeEmission")
        out = tree.nodes.new("ShaderNodeOutputMaterial")
        tree.links.new(tex_node.outputs["Color"], emit.inputs["Color"])
        tree.links.new(emit.outputs["Emission"], out.inputs["Surface"])
        slot = len(mesh.materials)
        mat_slots[tid] = slot
        slot_to_tid[slot] = tid
        mesh.materials.append(mat)

    bm = bmesh.new()
    uv_layer = bm.loops.layers.uv.new("UVMap")
    # Weld coincident vertices within the component so adjacent shaders share seams without cracks
    # (material_index is per-face and UVs are per-loop in bmesh, and DECIMATE delimit preserves seams).
    vert_map = {}
    for row in tris:
        v0, v1, v2, tid = row[0], row[1], row[2], row[3]
        bverts = []
        for v in (v0, v1, v2):
            key = (round(v[0], 4), round(v[1], 4), round(v[2], 4))
            bv = vert_map.get(key)
            if bv is None:
                bv = bm.verts.new((v[0], v[1], v[2]))
                vert_map[key] = bv
            bverts.append(bv)
        if len({bverts[0], bverts[1], bverts[2]}) < 3:
            continue
        try:
            face = bm.faces.new(bverts)
        except ValueError:
            # Back-to-back coplanar thin sheet face: allocate fresh vertices so it is preserved.
            fresh = [bm.verts.new((v[0], v[1], v[2])) for v in (v0, v1, v2)]
            try:
                face = bm.faces.new(fresh)
            except ValueError:
                continue
        face.material_index = mat_slots[tid]
        for loop, v in zip(face.loops, (v0, v1, v2)):
            loop[uv_layer].uv = (v[3], v[4])

    if closed_hint:
        _blender_recalc_closed_islands(bmesh, bm)

    bm.to_mesh(mesh)
    bm.free()
    return obj, loaded_tex, slot_to_tid


def _blender_extract_component_polys(bmesh, mesh, part_id, slot_to_tid, textures_meta):
    """Extract welded vertices and quad/triangle polygon descriptors from a processed component mesh."""
    bm = bmesh.new()
    bm.from_mesh(mesh)
    bm.verts.ensure_lookup_table()
    bm.faces.ensure_lookup_table()
    bm.verts.index_update()
    uv_layer = bm.loops.layers.uv.active

    verts = [(v.co.x, v.co.y, v.co.z) for v in bm.verts]
    polys = []
    for f in bm.faces:
        n = len(f.verts)
        if n not in (3, 4):
            continue
        tid = slot_to_tid.get(f.material_index, 0)
        tmeta = textures_meta.get(str(tid), {})
        open_shell = any(len(e.link_faces) == 1 for e in f.edges)
        flags = 0
        if tmeta.get("two_sided", False) or open_shell:
            flags |= FACE_FLAG_TWO_SIDED
        if tmeta.get("emissive", False):
            flags |= FACE_FLAG_EMISSIVE
        if n == 3:
            flags |= FACE_FLAG_IS_TRI
            # Flip Blender CCW (0,1,2) -> VDP1 CW (0,2,1,1).
            order = (0, 2, 1)
            v_idx = [f.verts[i].index for i in order]
            v_idx.append(v_idx[2])
            uvs = [tuple(f.loops[i][uv_layer].uv) for i in order]
        else:
            # Flip Blender CCW quad (0,1,2,3) -> VDP1 CW quad (0,3,2,1).
            order = (0, 3, 2, 1)
            v_idx = [f.verts[i].index for i in order]
            uvs = [tuple(f.loops[i][uv_layer].uv) for i in order]
        polys.append({
            "verts": v_idx,
            "uvs": uvs,
            "is_tri": n == 3,
            "flags": flags,
            "part_id": part_id,
            "tid": tid,
            "alpha_test": bool(tmeta.get("alpha_test", False)),
            "half_trans": bool(tmeta.get("half_trans", False)),
            "area": float(f.calc_area()),
        })
    bm.free()
    return verts, polys


def _blender_assign_patch_sizes_and_sample(polys, loaded_tex):
    """Assign 16x8 patches to large hero faces and 8x8 to small trim faces, then sample RGB555 texels."""
    if not polys:
        return []
    # Top 55% faces by surface area (preferring native quads) receive 16x8 high-detail patches.
    ranked = sorted(range(len(polys)), key=lambda i: (polys[i]["area"], not polys[i]["is_tri"], -i), reverse=True)
    hero_quota = min(len(polys), max(1, (len(polys) * 55) // 100))
    hero_set = set(ranked[:hero_quota])

    raw_faces = []
    for idx, poly in enumerate(polys):
        is_hero = idx in hero_set
        sc = (PATCH_SIZE_16X8 if is_hero else PATCH_SIZE_8X8) | (PATCH_FLAG_HALF_TRANS if poly.get("half_trans") else 0)
        pw = 16 if is_hero else 8
        ph = 8
        tex = loaded_tex[poly["tid"]]
        if poly["is_tri"]:
            pixels = _blender_sample_tri_patch(tex, poly["uvs"], pw, ph, alpha_test=poly["alpha_test"])
        else:
            pixels = _blender_sample_quad_patch(tex, poly["uvs"], pw, ph, alpha_test=poly["alpha_test"])
        raw_faces.append({
            "verts": poly["verts"],
            "flags": poly["flags"],
            "part_id": poly["part_id"],
            "shader_group": poly["tid"],
            "size_code": sc,
            "pixels": pixels,
        })
    return raw_faces


def _blender_render_wheel_frames(bpy, tire_tris, tire_textures_meta, radius_wu, cell_size, render_dir):
    """Render 72 deterministic spinning wheel sprites (9 yaws x 8 spins) via CPU Cycles."""
    from mathutils import Euler, Vector

    scene = bpy.data.scenes.new("WheelBake")
    scene.render.engine = "CYCLES"
    scene.cycles.device = "CPU"
    scene.cycles.samples = 4
    scene.cycles.use_adaptive_sampling = False
    scene.cycles.use_denoising = False
    scene.cycles.seed = 0
    scene.cycles.use_animated_seed = False
    scene.render.threads_mode = "FIXED"
    scene.render.threads = 1
    scene.render.resolution_x = cell_size
    scene.render.resolution_y = cell_size
    scene.render.resolution_percentage = 100
    scene.render.film_transparent = True
    scene.render.image_settings.color_mode = "RGBA"
    scene.render.image_settings.file_format = "PNG"
    scene.view_settings.view_transform = "Standard"

    cam_data = bpy.data.cameras.new("WheelCam")
    cam_data.type = "ORTHO"
    cam_data.ortho_scale = radius_wu * 2.0
    cam_obj = bpy.data.objects.new("WheelCam", cam_data)
    scene.collection.objects.link(cam_obj)
    scene.camera = cam_obj

    blender_tris = [
        (
            (v0[0], v0[2], v0[1], v0[3], v0[4]),
            (v1[0], v1[2], v1[1], v1[3], v1[4]),
            (v2[0], v2[2], v2[1], v2[3], v2[4]),
            tid,
        )
        for v0, v1, v2, tid in tire_tris
    ]
    prev_scene = bpy.context.window.scene
    bpy.context.window.scene = scene
    tire_obj, _, _ = _blender_build_mesh_from_tris(bpy, "TireBake", blender_tris, tire_textures_meta)

    render_dir.mkdir(parents=True, exist_ok=True)
    frame_path = render_dir / "wheel_frame.png"
    frames = []
    pitch_rad = math.radians(WHEEL_PITCH_DEG)
    dist = radius_wu * 6.0

    for yaw_deg in WHEEL_RENDER_YAWS:
        yaw_rad = math.radians(yaw_deg)
        cam_dir = Vector((
            math.sin(yaw_rad) * math.cos(pitch_rad),
            math.cos(yaw_rad) * math.cos(pitch_rad),
            math.sin(pitch_rad),
        ))
        cam_obj.location = cam_dir * dist
        cam_obj.rotation_euler = (-cam_dir).to_track_quat("-Z", "Y").to_euler()
        for spin in range(HC_SATURN_VEHICLE_WHEEL_SPINS):
            tire_obj.rotation_euler = Euler((spin * (math.tau / 8.0), 0.0, 0.0), "XYZ")
            scene.render.filepath = str(frame_path)
            bpy.ops.render.render(scene=scene.name, write_still=True)
            img = bpy.data.images.load(str(frame_path), check_existing=False)
            tex = (img.size[0], img.size[1], img.pixels[:])
            bpy.data.images.remove(img)
            pixels = [
                rgb555_from_float(_blender_pixel_from_tex(tex, x, y), alpha_test=True)
                for y in range(cell_size)
                for x in range(cell_size)
            ]
            frames.append(pixels)

    bpy.data.objects.remove(tire_obj, do_unlink=True)
    bpy.data.objects.remove(cam_obj, do_unlink=True)
    bpy.context.window.scene = prev_scene
    bpy.data.scenes.remove(scene)
    if frame_path.exists():
        frame_path.unlink()
    return frames


def _worker_run_backups(bpy, job):
    import bmesh

    work_dir = Path(job["work_dir"])
    models = []
    wheel_cache = {}
    for item in job["items"]:
        max_faces = int(item["max_faces"])
        max_verts = int(item.get("max_verts", HC_SATURN_VEHICLE_MAX_VERTS))
        comp_budgets = item["component_budgets"]

        # Partition extracted triangles by component key so treads/turrets/barrels decimate independently.
        by_comp = {}
        for tri in item["hull_tris"]:
            comp = tri[5]
            by_comp.setdefault(comp, []).append(tri)

        comp_order = sorted(
            by_comp.keys(),
            key=lambda c: (comp_budgets.get(c, [0, 64, False])[0], c),
        )
        # Scale component budgets if overall max_faces is tighter than the sum of component budgets.
        raw_budgets = {}
        for comp in comp_order:
            part_id, b_faces, is_closed = comp_budgets.get(comp, [0, max_faces, False])
            raw_budgets[comp] = [int(part_id), int(b_faces), bool(is_closed)]
        budget_sum = sum(v[1] for v in raw_budgets.values())
        if budget_sum > item["target_faces"]:
            scale = item["target_faces"] / float(budget_sum)
            for comp in comp_order:
                raw_budgets[comp][1] = max(4, int(round(raw_budgets[comp][1] * scale)))

        # Build each component once and iteratively tighten if combined verts/faces exceed 256.
        scale_factor = 1.0
        merged_verts = []
        merged_polys = []
        part_vert_end = [0, 0, 0]
        loaded_tex_global = {}
        source_faces_total = 0
        any_decimated = False

        for attempt in range(8):
            comp_results = {}
            source_faces_total = 0
            any_decimated = False
            for comp in comp_order:
                part_id, base_target, is_closed = raw_budgets[comp]
                comp_target = max(4, int(round(base_target * scale_factor)))
                comp_tris = by_comp[comp]
                obj, loaded_tex, slot_to_tid = _blender_build_mesh_from_tris(
                    bpy, f"{item['enum']}_{comp}_{attempt}", comp_tris, item["hull_textures"],
                    closed_hint=is_closed,
                )
                loaded_tex_global.update(loaded_tex)
                src_f, dec = _blender_decimate_and_quad(
                    bpy, bmesh, obj, comp_target, comp_target
                )
                source_faces_total += src_f
                any_decimated = any_decimated or dec
                c_verts, c_polys = _blender_extract_component_polys(
                    bmesh, obj.data, part_id, slot_to_tid, item["hull_textures"]
                )
                comp_results[comp] = (part_id, c_verts, c_polys)
                bpy.data.objects.remove(obj, do_unlink=True)

            # Merge components in strict part_id order (0, 1, 2) so vertices are partitioned cleanly!
            merged_verts = []
            merged_polys = []
            part_vert_end = [0, 0, 0]
            for pid in range(HC_SATURN_VEHICLE_MAX_PARTS):
                for comp in comp_order:
                    c_pid, c_verts, c_polys = comp_results[comp]
                    if c_pid != pid:
                        continue
                    v_off = len(merged_verts)
                    merged_verts.extend(c_verts)
                    for p in c_polys:
                        cp = dict(p)
                        cp["verts"] = [idx + v_off for idx in p["verts"]]
                        merged_polys.append(cp)
                part_vert_end[pid] = len(merged_verts)

            if len(merged_verts) <= max_verts and len(merged_polys) <= max_faces:
                break
            ratio_v = max_verts / float(max(1, len(merged_verts)))
            ratio_f = max_faces / float(max(1, len(merged_polys)))
            scale_factor *= min(ratio_v, ratio_f) * 0.90

        if len(merged_verts) > max_verts or len(merged_polys) > max_faces:
            raise ValueError(
                f"Vehicle {item['enum']} exceeded Saturn cap: {len(merged_verts)} verts, {len(merged_polys)} faces"
            )

        points = [[_q16_scale(x), _q16_scale(y), _q16_scale(z)] for x, y, z in merged_verts]
        radius_wu = max(math.sqrt(x * x + y * y + z * z) for x, y, z in merged_verts)
        part_pivots = [[_q16_scale(c) for c in piv] for piv in item["part_pivots_wu"]]
        raw_faces = _blender_assign_patch_sizes_and_sample(merged_polys, loaded_tex_global)

        model_out = {
            "vehicle_id": item["vehicle_id"],
            "enum": item["enum"],
            "key": item["key"],
            "vertices": points,
            "raw_faces": raw_faces,
            "part_vert_end": part_vert_end,
            "part_pivots": part_pivots,
            "source_faces": source_faces_total,
            "decimated": any_decimated,
            "axes": HC_VEHICLE_AXES_Y_UP_Z_FWD,
            "has_wheels": bool(item["has_wheels"]),
            "wheel_cell": item["wheel_cell"] if item["has_wheels"] else 0,
            "bounding_radius": max(1, _q16_scale(radius_wu)),
            "ground_offset": 0,
            "provenance": item["provenance"],
        }

        if item["has_wheels"]:
            tire_sig = _sha_bytes(
                json.dumps(
                    {
                        "tris": item["tire_tris"],
                        "textures": {k: v["sha256"] for k, v in item["tire_textures"].items()},
                        "radius": round(item["tire_radius_wu"], 6),
                        "cell": item["wheel_cell"],
                    },
                    sort_keys=True,
                ).encode("utf-8")
            )
            if tire_sig not in wheel_cache:
                wheel_cache[tire_sig] = _blender_render_wheel_frames(
                    bpy,
                    item["tire_tris"],
                    item["tire_textures"],
                    item["tire_radius_wu"],
                    item["wheel_cell"],
                    work_dir / f"wheel_render_{tire_sig[:12]}",
                )
            model_out["wheel_centers"] = [
                [_q16_scale(c) for c in mount["center"]] for mount in item["wheel_mounts"]
            ]
            model_out["wheel_radius"] = max(1, _q16_scale(item["tire_radius_wu"]))
            model_out["wheel_frames"] = wheel_cache[tire_sig]
            model_out["wheel_table"] = build_symmetric_wheel_table()

        models.append(model_out)

    return {
        "blender_version": bpy.app.version_string,
        "models": models,
    }


def _blender_atlas_from_material(bpy, obj):
    mats = obj.data.materials
    if len(mats) != 1 or not mats[0].use_nodes:
        raise ValueError(f"{obj.name} must have exactly one node-based atlas material")
    tree = mats[0].node_tree
    tex_nodes = [n for n in tree.nodes if n.type == "TEX_IMAGE"]
    if len(tex_nodes) != 1:
        raise ValueError(f"{obj.name} must have a single TEX_IMAGE atlas node")
    tex_node = tex_nodes[0]
    image = tex_node.image
    if tex_node.interpolation != "Closest" or image is None or image.source != "FILE":
        raise ValueError(f"{obj.name} must use a nearest-filtered FILE texture atlas")
    if image.colorspace_settings.name != "sRGB":
        raise ValueError(f"{obj.name} atlas must be sRGB")
    if image.packed_file:
        atlas_sha = _sha_bytes(image.packed_file.data)
        atlas_name = image.name
        tex = (image.size[0], image.size[1], image.pixels[:])
    else:
        path = Path(bpy.path.abspath(image.filepath, library=image.library))
        atlas_sha = _file_sha256(path)
        atlas_name = path.name
        loaded = bpy.data.images.load(str(path), check_existing=True)
        tex = (loaded.size[0], loaded.size[1], loaded.pixels[:])
    return atlas_name, atlas_sha, tex


def _worker_run_blend(bpy, job):
    import bmesh

    blend_path = Path(job["blend_path"])
    expected_sha = job["blend_sha256"]
    if _file_sha256(blend_path) != expected_sha:
        raise ValueError("Source .blend hash differs before opening")

    bpy.ops.wm.open_mainfile(filepath=str(blend_path), load_ui=False, use_scripts=False)

    sprites_dir = Path(job["sprites_dir"]) if job.get("sprites_dir") else None
    max_faces = int(job["max_faces"])
    max_verts = int(job.get("max_verts", HC_SATURN_VEHICLE_MAX_VERTS))
    wheel_cell = int(job["wheel_cell"])

    spec_by_key = {}
    for spec in VEHICLE_SPECS:
        spec_by_key.setdefault(spec["key"], spec)

    models = []
    for key in job["keys"]:
        spec = spec_by_key[key]
        col_name = spec["blend_collection"]
        if col_name not in bpy.data.collections:
            raise ValueError(f"Missing required collection {col_name} in .blend")
        collection = bpy.data.collections[col_name]
        meshes = [ob for ob in collection.objects if ob.type == "MESH"]
        if len(meshes) != 1:
            raise ValueError(f"Collection {col_name} must contain exactly one mesh object")
        original = meshes[0]
        if original.name != spec["blend_object"]:
            raise ValueError(f"Expected object {spec['blend_object']}, got {original.name}")

        atlas_name, atlas_sha, tex = _blender_atlas_from_material(bpy, original)
        work_obj = original.copy()
        work_obj.data = original.data.copy()
        bpy.context.scene.collection.objects.link(work_obj)
        source_faces, decimated = _blender_decimate_and_quad(
            bpy, bmesh, work_obj, min(max_faces, spec["target_faces"]), max_faces, max_verts=max_verts
        )

        verts_raw, polys = _blender_extract_component_polys(
            bmesh, work_obj.data, 0, {0: 0}, {"0": {"two_sided": False, "emissive": False, "alpha_test": False}}
        )
        # Blend file uses Blender axes (+X left/right, -Y fwd, +Z up) -> Y-up Z-fwd: (x, z, -y).
        raw_points = [(x, z, -y) for x, y, z in verts_raw]

        pivot = (0.0, 0.0, 0.0)
        far_radius_wu = None
        provenance = {
            "blend_collection": col_name,
            "blend_object": original.name,
            "atlas": atlas_name,
            "atlas_sha256": atlas_sha,
        }

        if sprites_dir is not None:
            far_meta_path = sprites_dir / f"{key}_far.json"
            if far_meta_path.is_file():
                far_meta = json.loads(far_meta_path.read_bytes())
                pivot = tuple(far_meta["centre"])
                far_radius_wu = float(far_meta["radius"])
                provenance["far_meta_sha256"] = _file_sha256(far_meta_path)

        points = [
            [_q16_scale(p[0] - pivot[0]), _q16_scale(p[1] - pivot[1]), _q16_scale(p[2] - pivot[2])]
            for p in raw_points
        ]
        if far_radius_wu is None:
            far_radius_wu = max(
                math.sqrt((p[0] - pivot[0]) ** 2 + (p[1] - pivot[1]) ** 2 + (p[2] - pivot[2]) ** 2)
                for p in raw_points
            )

        raw_faces = _blender_assign_patch_sizes_and_sample(polys, {0: tex})
        nverts = len(points)
        model_out = {
            "key": key,
            "vertices": points,
            "raw_faces": raw_faces,
            "part_vert_end": [nverts, nverts, nverts],
            "part_pivots": [[0, 0, 0], [0, 0, 0], [0, 0, 0]],
            "source_faces": source_faces,
            "decimated": decimated,
            "axes": HC_VEHICLE_AXES_Y_UP_Z_FWD,
            "has_wheels": False,
            "wheel_cell": 0,
            "bounding_radius": max(1, _q16_scale(far_radius_wu)),
            "ground_offset": 0,
            "provenance": provenance,
        }

        if spec["has_wheels"] and sprites_dir is not None:
            wheel_meta_path = sprites_dir / f"{key}_tyre.json"
            wheel_sheet_path = sprites_dir / f"{key}_tyre{wheel_cell}.png"
            if not wheel_meta_path.is_file() or not wheel_sheet_path.is_file():
                raise ValueError(f"Missing required wheel sprite assets for {key}")
            wheel_meta = json.loads(wheel_meta_path.read_bytes())
            if Counter(w["side"] for w in wheel_meta["tyres"]) != {"left": 2, "right": 2}:
                raise ValueError(f"Wheel metadata for {key} does not bind four mount points")
            wheel_img = bpy.data.images.load(str(wheel_sheet_path), check_existing=True)
            wheel_tex = (wheel_img.size[0], wheel_img.size[1], wheel_img.pixels[:])
            wheel_cells = {
                cell["index"]: cell
                for cell in wheel_meta["cells"]
                if (cell["w"], cell["pitch"]) == (wheel_cell, int(WHEEL_PITCH_DEG))
            }
            wheel_lookup = {idx: i for i, idx in enumerate(sorted(wheel_cells))}
            if len(wheel_lookup) != HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES:
                raise ValueError(f"Expected 72 wheel frames for {key}, got {len(wheel_lookup)}")
            wheel_frames = [_blender_sprite_pixels(wheel_tex, wheel_cells[idx], wheel_cell) for idx in wheel_lookup]
            wheel_table = []
            for angle in YAWS_16:
                for spin in range(HC_SATURN_VEHICLE_WHEEL_SPINS):
                    for side in ("right", "left"):
                        cell, flip = _sprite_cell_from_meta(wheel_meta, side, angle, int(WHEEL_PITCH_DEG), spin, wheel_cell)
                        wheel_table.append(wheel_lookup[cell["index"]] * 2 + (1 if flip else 0))

            ordered_tyres = (
                [w for w in wheel_meta["tyres"] if w["side"] == "right"]
                + [w for w in wheel_meta["tyres"] if w["side"] == "left"]
            )
            model_out["has_wheels"] = True
            model_out["wheel_cell"] = wheel_cell
            model_out["wheel_centers"] = [
                [_q16_scale(w["centre"][i] - pivot[i]) for i in range(3)] for w in ordered_tyres
            ]
            model_out["wheel_radius"] = max(1, _q16_scale(float(wheel_meta["radius_wu"])))
            model_out["wheel_frames"] = wheel_frames
            model_out["wheel_table"] = wheel_table
            provenance["wheel_meta_sha256"] = _file_sha256(wheel_meta_path)
            provenance["wheel_sheet_sha256"] = _file_sha256(wheel_sheet_path)

        models.append(model_out)
        bpy.data.objects.remove(work_obj, do_unlink=True)

    after_sha = _file_sha256(blend_path)
    if after_sha != expected_sha:
        raise ValueError("Source .blend was modified during headless export")
    return {
        "blender_version": bpy.app.version_string,
        "blend_sha256_after": after_sha,
        "models": models,
    }


def _blender_main():
    import bpy

    args = sys.argv[sys.argv.index("--") + 1:]
    if len(args) != 4 or args[0] != "--worker-mode":
        raise SystemExit("Usage: blender --background --factory-startup --python vehicle_blender.py -- --worker-mode <backups|blend> <job.json> <result.json>")
    mode, job_path, result_path = args[1], Path(args[2]), Path(args[3])
    job = json.loads(job_path.read_text(encoding="utf-8"))
    if mode == "backups":
        result = _worker_run_backups(bpy, job)
    elif mode == "blend":
        result = _worker_run_blend(bpy, job)
    else:
        raise SystemExit(f"Unsupported worker mode: {mode}")
    result_path.write_text(json.dumps(result, sort_keys=True), encoding="utf-8")


if __name__ == "__main__":
    _blender_main()

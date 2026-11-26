"""Cook the authentic green teleporter shield shimmer pack (TELEPORT.HCT) from owned caches."""

from collections import Counter
from contextlib import nullcontext
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import PixelLimits, bitmap_records, decode_image, load_palette
from .source_models import extract_models
from .source_pack import fixed
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_world import _block, _dependency, fields
from .xiso import _private_output


FILENAME = "TELEPORT.HCT"
MANIFEST_SCHEMA = "saturn-teleporter-fx-v1"
SECTOR_BYTES = 2048
HEADER = struct.Struct(">4sIII")
ROW = struct.Struct(">4H4B4i3I")
CLUT_STRUCT = struct.Struct(">16H")

FORMAT_RGB555 = 0
FORMAT_CLUT4 = 1
BLEND_HALF = 0
BLEND_MESH = 1
BLEND_OPAQUE = 2
FLAG_PINGPONG_FLIP = 1 << 0
FLAG_ENTRANCES_ONLY = 1 << 1

MAX_FRAMES = 16
DEFAULT_FRAMES = 8
DEFAULT_WIDTH = 32
DEFAULT_HEIGHT = 32
DEFAULT_FRAME_TICKS = 3
DEFAULT_FLAGS = FLAG_PINGPONG_FLIP
MAX_CLUT_COLORS = 14  # Reserve index 0 (transparent) and index 15 (VDP1 end-code safety).

TELEPORTER_SCENERY_PATH = "scenery\\teleporter_shield\\teleporter"
TELEPORTER_SHADER_PATH = "scenery\\teleporter_shield\\shaders\\teleporter_shield"
TELEPORTER_SOURCES = (("xbox", "putput"), ("pc", "gephyrophobia"))
PIXELS = PixelLimits(dimension=512, images=16)


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _clamp01(value):
    return 0.0 if value <= 0.0 else (1.0 if value >= 1.0 else value)


def _rgb555(r, g, b):
    """Encode normalized [0, 1] RGB into Saturn VDP1 15-bit RGB555 (1BBBBBGGGGGRRRRR)."""
    r5 = min(31, max(0, round(_clamp01(r) * 31.0)))
    g5 = min(31, max(0, round(_clamp01(g) * 31.0)))
    b5 = min(31, max(0, round(_clamp01(b) * 31.0)))
    return 0x8000 | r5 | (g5 << 5) | (b5 << 10)


def _rgb555_channels(color):
    return (color & 31, (color >> 5) & 31, (color >> 10) & 31)


def _sample_rgba(image, u, v, u_clamped=False, v_clamped=False):
    if u_clamped:
        u = _clamp01(u)
        x = min(image.width - 1, int(u * image.width))
    else:
        x = int(math.floor((u % 1.0) * image.width)) % image.width
    if v_clamped:
        v = _clamp01(v)
        y = min(image.height - 1, int(v * image.height))
    else:
        y = int(math.floor((v % 1.0) * image.height)) % image.height
    offset = (y * image.width + x) * 4
    rgba = image.rgba
    return (
        rgba[offset] / 255.0,
        rgba[offset + 1] / 255.0,
        rgba[offset + 2] / 255.0,
        rgba[offset + 3] / 255.0,
    )


def _wave(function_id, phase):
    """Evaluate Halo CE WaveFunction enum deterministically for shader UV animation."""
    frac = phase % 1.0
    if function_id == 0:  # one
        return 1.0
    if function_id == 1:  # zero
        return 0.0
    if function_id in (2, 3):  # cosine
        return 0.5 * (1.0 + math.cos(math.tau * frac))
    if function_id in (4, 5):  # diagonal wave
        return 1.0 - abs(2.0 * frac - 1.0)
    if function_id in (6, 7):  # slide
        return frac
    return frac


def _animated_uv(map_desc, u, v, time_s):
    su = u * map_desc["u_scale"] + map_desc["u_offset"]
    sv = v * map_desc["v_scale"] + map_desc["v_offset"]
    u_fn = map_desc["u_anim_function"]
    if u_fn != 0 and map_desc["u_anim_period"] > 0.0:
        su += map_desc["u_anim_scale"] * _wave(u_fn, time_s / map_desc["u_anim_period"] + map_desc["u_anim_phase"])
    v_fn = map_desc["v_anim_function"]
    if v_fn != 0 and map_desc["v_anim_period"] > 0.0:
        sv += map_desc["v_anim_scale"] * _wave(v_fn, time_s / map_desc["v_anim_period"] + map_desc["v_anim_phase"])
    return su, sv


def _combiner_map_in(value, mode):
    c = _clamp01(value)
    if mode == 0:
        return c
    if mode == 1:
        return 1.0 - c
    if mode == 2:
        return 2.0 * c - 1.0
    if mode == 3:
        return 1.0 - 2.0 * c
    if mode == 4:
        return c - 0.5
    if mode == 5:
        return 0.5 - c
    if mode == 6:
        return value
    if mode == 7:
        return -value
    raise SourceError("UNSUPPORTED_FORMAT", f"Unsupported generic shader input mapping {mode}")


def _combiner_map_out(value, mode):
    if mode == 0:
        out = value
    elif mode == 1:
        out = value * 0.5
    elif mode == 2:
        out = value * 2.0
    elif mode == 3:
        out = value * 4.0
    elif mode == 4:
        out = value - 0.5
    elif mode == 5:
        out = 2.0 * value - 1.0
    else:
        raise SourceError("UNSUPPORTED_FORMAT", f"Unsupported generic shader output mapping {mode}")
    return max(-1.0, min(1.0, out))


def _evaluate_generic_shader_pixel(maps, stages, u, v, time_s, anim_value):
    """Evaluate an authored Halo CE Xbox ShaderTransparentGeneric register combiner graph."""
    samples = []
    for desc in maps:
        su, sv = _animated_uv(desc, u, v, time_s)
        samples.append(_sample_rgba(desc["image"], su, sv, desc["u_clamped"], desc["v_clamped"]))
    while len(samples) < 4:
        samples.append((0.0, 0.0, 0.0, 0.0))

    r0 = [0.0, 0.0, 0.0, 0.0]
    r1 = [0.0, 0.0, 0.0, 0.0]

    for stage in stages:
        lo = stage["color0_lower"]  # (a, r, g, b)
        hi = stage["color0_upper"]
        t = anim_value if (stage["flags"] & 4) else 0.0
        c0 = (
            lo[0] + (hi[0] - lo[0]) * t,
            lo[1] + (hi[1] - lo[1]) * t,
            lo[2] + (hi[2] - lo[2]) * t,
            lo[3] + (hi[3] - lo[3]) * t,
        )
        c1 = stage["color1"]

        def read_color(idx):
            if idx == 0:
                return (0.0, 0.0, 0.0)
            if idx == 1:
                return (1.0, 1.0, 1.0)
            if idx == 2:
                return (0.5, 0.5, 0.5)
            if idx == 3:
                return (-1.0, -1.0, -1.0)
            if idx == 4:
                return (-0.5, -0.5, -0.5)
            if 5 <= idx <= 8:
                return samples[idx - 5][:3]
            if idx == 11:
                return (r0[0], r0[1], r0[2])
            if idx == 12:
                return (r1[0], r1[1], r1[2])
            if idx == 13:
                return (c0[1], c0[2], c0[3])
            if idx == 14:
                return (c1[1], c1[2], c1[3])
            if 15 <= idx <= 18:
                a = samples[idx - 15][3]
                return (a, a, a)
            if idx == 21:
                return (r0[3], r0[3], r0[3])
            if idx == 22:
                return (r1[3], r1[3], r1[3])
            if idx == 23:
                return (c0[0], c0[0], c0[0])
            if idx == 24:
                return (c1[0], c1[0], c1[0])
            return (0.0, 0.0, 0.0)

        def read_alpha(idx):
            if idx == 0:
                return 0.0
            if idx == 1:
                return 1.0
            if idx == 2:
                return 0.5
            if idx == 3:
                return -1.0
            if idx == 4:
                return -0.5
            if 5 <= idx <= 8:
                return samples[idx - 5][3]
            if idx == 11:
                return r0[3]
            if idx == 12:
                return r1[3]
            if idx == 13:
                return c0[0]
            if idx == 14:
                return c1[0]
            if 15 <= idx <= 18:
                return samples[idx - 15][2]
            if idx == 21:
                return r0[2]
            if idx == 22:
                return r1[2]
            if idx == 23:
                return c0[3]
            if idx == 24:
                return c1[3]
            return 0.0

        ac = tuple(_combiner_map_in(x, stage["in_a_map"]) for x in read_color(stage["in_a"]))
        bc = tuple(_combiner_map_in(x, stage["in_b_map"]) for x in read_color(stage["in_b"]))
        cc = tuple(_combiner_map_in(x, stage["in_c_map"]) for x in read_color(stage["in_c"]))
        dc = tuple(_combiner_map_in(x, stage["in_d_map"]) for x in read_color(stage["in_d"]))
        if stage["out_ab_fn"] == 1:
            dot_ab = ac[0] * bc[0] + ac[1] * bc[1] + ac[2] * bc[2]
            ab_c = (dot_ab, dot_ab, dot_ab)
        else:
            ab_c = (ac[0] * bc[0], ac[1] * bc[1], ac[2] * bc[2])
        if stage["out_cd_fn"] == 1:
            dot_cd = cc[0] * dc[0] + cc[1] * dc[1] + cc[2] * dc[2]
            cd_c = (dot_cd, dot_cd, dot_cd)
        else:
            cd_c = (cc[0] * dc[0], cc[1] * dc[1], cc[2] * dc[2])
        if stage["flags"] & 1:
            sum_c = cd_c if r0[3] >= 0.5 else ab_c
        else:
            sum_c = (ab_c[0] + cd_c[0], ab_c[1] + cd_c[1], ab_c[2] + cd_c[2])
        ab_c = tuple(_combiner_map_out(x, stage["out_map_color"]) for x in ab_c)
        cd_c = tuple(_combiner_map_out(x, stage["out_map_color"]) for x in cd_c)
        sum_c = tuple(_combiner_map_out(x, stage["out_map_color"]) for x in sum_c)

        aa = _combiner_map_in(read_alpha(stage["in_a_alpha"]), stage["in_a_map_alpha"])
        ba = _combiner_map_in(read_alpha(stage["in_b_alpha"]), stage["in_b_map_alpha"])
        ca = _combiner_map_in(read_alpha(stage["in_c_alpha"]), stage["in_c_map_alpha"])
        da = _combiner_map_in(read_alpha(stage["in_d_alpha"]), stage["in_d_map_alpha"])
        ab_a = aa * ba
        cd_a = ca * da
        sum_a = (cd_a if r0[3] >= 0.5 else ab_a) if (stage["flags"] & 2) else (ab_a + cd_a)
        ab_a = _combiner_map_out(ab_a, stage["out_map_alpha"])
        cd_a = _combiner_map_out(cd_a, stage["out_map_alpha"])
        sum_a = _combiner_map_out(sum_a, stage["out_map_alpha"])

        for dest, val in ((stage["out_ab"], ab_c), (stage["out_cd"], cd_c), (stage["out_mux_sum"], sum_c)):
            if dest == 1:
                r0[0], r0[1], r0[2] = val
            elif dest == 2:
                r1[0], r1[1], r1[2] = val
        for dest, val in (
            (stage["out_ab_alpha"], ab_a),
            (stage["out_cd_alpha"], cd_a),
            (stage["out_mux_sum_alpha"], sum_a),
        ):
            if dest == 1:
                r0[3] = val
            elif dest == 2:
                r1[3] = val

    return (_clamp01(r0[0]), _clamp01(r0[1]), _clamp01(r0[2]), _clamp01(r0[3]))


def _chicago_blend_channel(cur, nxt, cur_a, nxt_a, fn):
    if fn == 0:  # current
        return cur
    if fn == 1:  # next map
        return nxt
    if fn == 2:  # multiply
        return cur * nxt
    if fn == 3:  # double multiply
        return _clamp01(2.0 * cur * nxt)
    if fn == 4:  # add
        return _clamp01(cur + nxt)
    if fn in (5, 6):  # add signed
        return _clamp01(cur + nxt - 0.5)
    if fn == 7:  # subtract current
        return _clamp01(cur - nxt)
    if fn == 8:  # subtract next map
        return _clamp01(nxt - cur)
    if fn == 9:  # blend current alpha
        return cur * cur_a + nxt * (1.0 - cur_a)
    if fn == 10:  # blend current alpha inverse
        return cur * (1.0 - cur_a) + nxt * cur_a
    if fn == 11:  # blend next map alpha
        return cur * nxt_a + nxt * (1.0 - nxt_a)
    if fn == 12:  # blend next map alpha inverse
        return cur * (1.0 - nxt_a) + nxt * nxt_a
    raise SourceError("UNSUPPORTED_FORMAT", f"Unsupported Chicago blend function {fn}")


def _evaluate_chicago_shader_pixel(maps, u, v, time_s):
    """Evaluate an authored Halo PC ShaderTransparentChicagoExtended multi-stage chain."""
    samples = []
    for desc in maps:
        su, sv = _animated_uv(desc, u, v, time_s)
        samples.append(_sample_rgba(desc["image"], su, sv, desc["u_clamped"], desc["v_clamped"]))
    cur_c = samples[0][:3]
    cur_a = samples[0][3]
    for idx in range(len(maps) - 1):
        nxt_c = samples[idx + 1][:3]
        nxt_a = samples[idx + 1][3]
        cfn = maps[idx]["color_function"]
        afn = maps[idx]["alpha_function"]
        cur_c = tuple(_chicago_blend_channel(cur_c[c], nxt_c[c], cur_a, nxt_a, cfn) for c in range(3))
        cur_a = _chicago_blend_channel(cur_a, nxt_a, cur_a, nxt_a, afn)
    return (_clamp01(cur_c[0]), _clamp01(cur_c[1]), _clamp01(cur_c[2]), _clamp01(cur_a))


def _quantize_clut4(rgb555_pixels, width, height):
    """Deterministically quantize a width*height RGB555 frame into Saturn 4-bit CLUT (<=14 colors + index 0)."""
    if len(rgb555_pixels) != width * height:
        raise SourceError("INTEGRITY", "Teleporter frame pixel count differs from dimensions")
    counts = Counter(color for color in rgb555_pixels if color != 0)
    if not counts:
        raise SourceError("INTEGRITY", "Teleporter shader produced an empty frame")

    if len(counts) <= MAX_CLUT_COLORS:
        chosen = sorted(counts.keys())
    else:
        # Deterministic weighted median-cut in RGB555 channel space.
        buckets = [sorted(counts.items())]
        while len(buckets) < MAX_CLUT_COLORS:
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

        chosen_set = set()
        for bucket in buckets:
            total_w = sum(cnt for _, cnt in bucket)
            r = round(sum(_rgb555_channels(c)[0] * cnt for c, cnt in bucket) / total_w)
            g = round(sum(_rgb555_channels(c)[1] * cnt for c, cnt in bucket) / total_w)
            b = round(sum(_rgb555_channels(c)[2] * cnt for c, cnt in bucket) / total_w)
            chosen_set.add(0x8000 | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10))
        chosen = sorted(chosen_set)[:MAX_CLUT_COLORS]

    palette = [0] + chosen + [0] * (16 - 1 - len(chosen))
    pal_chans = [_rgb555_channels(c) for c in chosen]
    cache = {}

    def nearest_index(color):
        if color == 0:
            return 0
        hit = cache.get(color)
        if hit is not None:
            return hit
        r, g, b = _rgb555_channels(color)
        best_i = 1
        best_d = 1 << 30
        for i, (pr, pg, pb) in enumerate(pal_chans, start=1):
            dr, dg, db = r - pr, g - pg, b - pb
            # Green-weighted perceptual distance matches human sensitivity and green plasma shading.
            dist = dr * dr * 3 + dg * dg * 6 + db * db * 2
            if dist < best_d:
                best_d = dist
                best_i = i
        cache[color] = best_i
        return best_i

    indices = [nearest_index(c) for c in rgb555_pixels]
    packed = bytearray(width * height // 2)
    for i in range(0, len(indices), 2):
        packed[i // 2] = ((indices[i] & 0xF) << 4) | (indices[i + 1] & 0xF)
    payload = CLUT_STRUCT.pack(*palette) + bytes(packed)
    return palette, payload, sum(1 for idx in indices if idx != 0)


def _decode_bitmap(reader, definitions, tag, resources, palette, check):
    if resources is None:
        records = bitmap_records(reader, definitions, tag, limits=PIXELS)
        if not records or records[0].type != 0:
            raise SourceError("INTEGRITY", "Teleporter bitmap is not a valid 2D image")
        image = decode_image(reader, tag, records[0], limits=PIXELS, palette=palette, cancel=check)
    else:
        records = pc_bitmap_records(reader, definitions, tag, resources, limits=PIXELS)
        if not records or records[0].type != 0:
            raise SourceError("INTEGRITY", "PC teleporter bitmap is not a valid 2D image")
        image = decode_pc_image(reader, tag, records[0], resources, limits=PIXELS, palette=palette, cancel=check)
    return image, records[0]


def _read_map_common(reader, address, layout):
    def f32(name):
        val = struct.unpack_from("<f", reader.read(address + layout[name][0], 4))[0]
        if not math.isfinite(val):
            raise SourceError("INTEGRITY", f"Nonfinite teleporter shader map field {name}")
        return val

    def u16(name):
        return struct.unpack_from("<H", reader.read(address + layout[name][0], 2))[0]

    flags = u16("flags")
    return {
        "flags": flags,
        "u_clamped": bool(flags & 2),
        "v_clamped": bool(flags & 4),
        "u_scale": f32("map u scale"),
        "v_scale": f32("map v scale"),
        "u_offset": f32("map u offset"),
        "v_offset": f32("map v offset"),
        "rotation": f32("map rotation"),
        "u_anim_function": u16("u animation function"),
        "u_anim_period": f32("u animation period"),
        "u_anim_phase": f32("u animation phase"),
        "u_anim_scale": f32("u animation scale"),
        "v_anim_function": u16("v animation function"),
        "v_anim_period": f32("v animation period"),
        "v_anim_phase": f32("v animation phase"),
        "v_anim_scale": f32("v animation scale"),
    }


def _extract_portal_extent(reader, definitions, scen_tag, check):
    model_datum = _dependency(reader, scen_tag.address + fields(definitions, "Scenery")["model"][0])
    model_tag = reader.tag(model_datum)
    if model_tag is None or model_tag.group_name not in ("mode", "mod2"):
        raise SourceError("MISSING_SOURCE", "Original teleporter shield model is missing")
    snapshot = extract_models(reader, definitions, model_datums={model_tag.datum}, cancel=check)
    row, = snapshot["models"]
    values = row["data"]["values"]
    vertices = [
        v["position"]
        for geom in values["geometries"]
        for part in geom["values"]["parts"]
        for v in part["payload"]["vertices"]
    ]
    if not vertices:
        raise SourceError("INTEGRITY", "Original teleporter shield model has no geometry")
    min_y = min(p[1] for p in vertices)
    max_y = max(p[1] for p in vertices)
    min_z = min(p[2] for p in vertices)
    max_z = max(p[2] for p in vertices)
    width_wu = max_y - min_y
    height_wu = max_z - min_z
    if not (0.1 <= width_wu <= 4.0 and 0.1 <= height_wu <= 4.0):
        raise SourceError("INTEGRITY", "Original teleporter shield dimensions exceed valid bounds")
    width_q16 = fixed(width_wu)
    height_q16 = fixed(height_wu)
    anchor_x_q16 = min(width_q16, max(0, fixed(-min_y)))
    anchor_y_q16 = min(height_q16, max(0, fixed(max_z)))
    shader_datums = [entry["values"]["shader"]["datum"] for entry in values["shaders"]]
    if not shader_datums:
        raise SourceError("MISSING_SOURCE", "Original teleporter shield model has no shader binding")
    shader_tag = reader.tag(shader_datums[0])
    if shader_tag is None:
        raise SourceError("MISSING_SOURCE", "Original teleporter shield shader tag is absent")
    return (
        (width_q16, height_q16, anchor_x_q16, anchor_y_q16),
        model_tag,
        shader_tag,
        row["retained_sha256"],
    )


def _cook_edition_frames(reader, definitions, edition, resources, palette, frame_count, width, height, check):
    scen_tags = [t for t in reader.tags if t.group_name == "scen" and t.name == TELEPORTER_SCENERY_PATH]
    if len(scen_tags) != 1:
        raise SourceError("MISSING_SOURCE", f"Original {edition} teleporter shield scenery tag is missing")
    scen_tag = scen_tags[0]
    extent, model_tag, shader_tag, model_sha = _extract_portal_extent(reader, definitions, scen_tag, check)
    if shader_tag.name != TELEPORTER_SHADER_PATH:
        raise SourceError("INTEGRITY", f"Unexpected teleporter shield shader path: {shader_tag.name}")

    shader_struct = definitions.fourcc_struct(shader_tag.group)
    bitmap_evidence = []

    if shader_struct == "ShaderTransparentGeneric":
        emitted = struct.unpack_from(
            "<3f", reader.read(shader_tag.address + fields(definitions, shader_struct)["color of emitted light"][0], 12)
        )
        mcount, mbase, mstride, mkind = _block(reader, definitions, shader_tag.address, shader_struct, "maps")
        if mcount < 1 or mcount > 4:
            raise SourceError("UNSUPPORTED_FORMAT", "Unexpected Xbox teleporter generic shader map count")
        mlayout = fields(definitions, mkind)
        maps = []
        for idx in range(mcount):
            addr = mbase + idx * mstride
            btag = reader.tag(_dependency(reader, addr + mlayout["map"][0]))
            if btag is None or btag.group_name != "bitm":
                raise SourceError("MISSING_SOURCE", "Xbox teleporter shader bitmap dependency is missing")
            image, record = _decode_bitmap(reader, definitions, btag, resources, palette, check)
            desc = _read_map_common(reader, addr, mlayout)
            desc["image"] = image
            maps.append(desc)
            bitmap_evidence.append({
                "slot": idx, "bitmap": btag.name, "datum": btag.datum,
                "width": image.width, "height": image.height, "format": record.format,
                "rgba_sha256": _sha(image.rgba),
            })

        scount, sbase, sstride, skind = _block(reader, definitions, shader_tag.address, shader_struct, "stages")
        if not 1 <= scount <= 8:
            raise SourceError("UNSUPPORTED_FORMAT", "Unexpected Xbox teleporter generic shader stage count")
        slayout = fields(definitions, skind)
        stages = []
        for idx in range(scount):
            addr = sbase + idx * sstride
            u16 = lambda name: struct.unpack_from("<H", reader.read(addr + slayout[name][0], 2))[0]
            c4 = lambda name: struct.unpack_from("<4f", reader.read(addr + slayout[name][0], 16))
            stages.append({
                "flags": u16("flags"),
                "color0_lower": c4("color0 animation lower bound"),
                "color0_upper": c4("color0 animation upper bound"),
                "color1": c4("color1"),
                "in_a": u16("input a"),
                "in_a_map": u16("input a mapping"),
                "in_b": u16("input b"),
                "in_b_map": u16("input b mapping"),
                "in_c": u16("input c"),
                "in_c_map": u16("input c mapping"),
                "in_d": u16("input d"),
                "in_d_map": u16("input d mapping"),
                "out_ab": u16("output ab"),
                "out_ab_fn": u16("output ab function"),
                "out_cd": u16("output bc"),
                "out_cd_fn": u16("output cd function"),
                "out_mux_sum": u16("output ab cd mux sum"),
                "out_map_color": u16("output mapping color"),
                "in_a_alpha": u16("input a alpha"),
                "in_a_map_alpha": u16("input a mapping alpha"),
                "in_b_alpha": u16("input b alpha"),
                "in_b_map_alpha": u16("input b mapping alpha"),
                "in_c_alpha": u16("input c alpha"),
                "in_c_map_alpha": u16("input c mapping alpha"),
                "in_d_alpha": u16("input d alpha"),
                "in_d_map_alpha": u16("input d mapping alpha"),
                "out_ab_alpha": u16("output ab alpha"),
                "out_cd_alpha": u16("output cd alpha"),
                "out_mux_sum_alpha": u16("output ab cd mux sum alpha"),
                "out_map_alpha": u16("output mapping alpha"),
            })

        periods = [
            p for m in maps for fn, p in (
                (m["u_anim_function"], m["u_anim_period"]),
                (m["v_anim_function"], m["v_anim_period"]),
            ) if fn != 0 and p > 0.0
        ]
        if not periods:
            raise SourceError("INTEGRITY", "Xbox teleporter shader has no animated plasma maps")
        cycle_s = min(periods)

        def eval_pixel(u, v, frame_idx):
            time_s = frame_idx * (cycle_s / frame_count)
            # Smoothly pulse between the tag's authored lower and upper color0 bounds.
            anim_val = 0.25 * (1.0 - math.cos(math.tau * frame_idx / frame_count))
            return _evaluate_generic_shader_pixel(maps, stages, u, v, time_s, anim_val)

        shader_meta = {
            "class": shader_tag.group_name,
            "struct": shader_struct,
            "path": shader_tag.name,
            "datum": shader_tag.datum,
            "emitted_light_rgb": [round(c, 4) for c in emitted],
            "stage_count": scount,
            "cycle_seconds": cycle_s,
            "bitmaps": bitmap_evidence,
        }

    elif shader_struct in ("ShaderTransparentChicagoExtended", "ShaderTransparentChicago"):
        block_name = "maps 4 stage" if shader_struct == "ShaderTransparentChicagoExtended" else "maps"
        mcount, mbase, mstride, mkind = _block(reader, definitions, shader_tag.address, shader_struct, block_name)
        if mcount < 2 or mcount > 4:
            raise SourceError("UNSUPPORTED_FORMAT", "Unexpected PC teleporter Chicago shader map count")
        mlayout = fields(definitions, mkind)
        maps = []
        for idx in range(mcount):
            addr = mbase + idx * mstride
            btag = reader.tag(_dependency(reader, addr + mlayout["map"][0]))
            if btag is None or btag.group_name != "bitm":
                raise SourceError("MISSING_SOURCE", "PC teleporter shader bitmap dependency is missing")
            image, record = _decode_bitmap(reader, definitions, btag, resources, palette, check)
            desc = _read_map_common(reader, addr, mlayout)
            desc["color_function"] = struct.unpack_from("<H", reader.read(addr + mlayout["color function"][0], 2))[0]
            desc["alpha_function"] = struct.unpack_from("<H", reader.read(addr + mlayout["alpha function"][0], 2))[0]
            desc["image"] = image
            maps.append(desc)
            bitmap_evidence.append({
                "slot": idx, "bitmap": btag.name, "datum": btag.datum,
                "width": image.width, "height": image.height, "format": record.format,
                "rgba_sha256": _sha(image.rgba),
            })

        periods = [
            p for m in maps for fn, p in (
                (m["u_anim_function"], m["u_anim_period"]),
                (m["v_anim_function"], m["v_anim_period"]),
            ) if fn != 0 and p > 0.0
        ]
        if not periods:
            raise SourceError("INTEGRITY", "PC teleporter shader has no animated plasma maps")
        cycle_s = min(periods)

        def eval_pixel(u, v, frame_idx):
            time_s = frame_idx * (cycle_s / frame_count)
            return _evaluate_chicago_shader_pixel(maps, u, v, time_s)

        shader_meta = {
            "class": shader_tag.group_name,
            "struct": shader_struct,
            "path": shader_tag.name,
            "datum": shader_tag.datum,
            "map_count": mcount,
            "cycle_seconds": cycle_s,
            "bitmaps": bitmap_evidence,
        }
    else:
        raise SourceError("UNSUPPORTED_FORMAT", f"Unsupported teleporter shield shader struct {shader_struct}")

    frames = []
    for frame_idx in range(frame_count):
        check()
        rgb555_pixels = []
        for y in range(height):
            for x in range(width):
                # 2x2 box filter over the authored shader output for clean anti-aliased 32x32 sampling.
                ar = ag = ab = aa = 0.0
                for sy in (0.25, 0.75):
                    for sx in (0.25, 0.75):
                        r, g, b, a = eval_pixel((x + sx) / width, (y + sy) / height, frame_idx)
                        ar += r
                        ag += g
                        ab += b
                        aa += a
                ar *= 0.25
                ag *= 0.25
                ab *= 0.25
                aa *= 0.25
                if aa < 0.06 or (ar < 0.02 and ag < 0.04 and ab < 0.02):
                    rgb555_pixels.append(0)
                else:
                    # Premultiply color gently by alpha so feathered mask edges stay clean on VDP1 HALF blend.
                    scale = min(1.0, aa)
                    col = _rgb555(ar * scale, ag * scale, ab * scale)
                    rgb555_pixels.append(0 if col == 0x8000 else col)

        palette_entries, payload, opaque_count = _quantize_clut4(rgb555_pixels, width, height)
        frames.append({
            "frame": frame_idx,
            "width": width,
            "height": height,
            "format": FORMAT_CLUT4,
            "blend": BLEND_HALF,
            "frame_ticks": DEFAULT_FRAME_TICKS,
            "flags": DEFAULT_FLAGS,
            "extent": extent,
            "payload": payload,
            "palette": palette_entries,
            "opaque_pixels": opaque_count,
            "crc32": zlib.crc32(payload) & 0xFFFFFFFF,
            "payload_sha256": _sha(payload),
        })

    edition_meta = {
        "edition": edition,
        "scenery": scen_tag.name,
        "scenery_datum": scen_tag.datum,
        "model": model_tag.name,
        "model_datum": model_tag.datum,
        "model_retained_sha256": model_sha,
        "extent_q16": list(extent),
        "shader": shader_meta,
    }
    return frames, edition_meta


def verify_teleporter_pack(data):
    """Validate an HCTP v1 binary bank using the exact checks in target/saturn/teleporter_layer.c."""
    if len(data) < SECTOR_BYTES or len(data) % SECTOR_BYTES != 0:
        raise SourceError("INTEGRITY", "TELEPORT.HCT is not sector-aligned")
    magic, version, total_rows, declared_bytes = HEADER.unpack_from(data, 0)
    if magic != b"HCTP" or version != 1 or declared_bytes != len(data):
        raise SourceError("INTEGRITY", "TELEPORT.HCT header differs from HCTP v1 contract")
    if not 1 <= total_rows <= 2 * MAX_FRAMES or HEADER.size + total_rows * ROW.size > SECTOR_BYTES:
        raise SourceError("INTEGRITY", "TELEPORT.HCT row count exceeds sector index")

    expected_offset = SECTOR_BYTES
    counts = {0: 0, 1: 0}
    parsed = []
    for idx in range(total_rows):
        row = ROW.unpack_from(data, HEADER.size + idx * ROW.size)
        (
            edition, frame_idx, width, height, fmt, blend, frame_ticks, flags,
            ext_w, ext_h, anc_x, anc_y, offset, nbytes, crc,
        ) = row
        if edition not in (0, 1) or frame_idx != counts[edition] or frame_idx >= MAX_FRAMES:
            raise SourceError("INTEGRITY", "TELEPORT.HCT edition/frame sequence is invalid")
        if not (8 <= width <= 64 and width % 8 == 0 and 8 <= height <= 64):
            raise SourceError("INTEGRITY", "TELEPORT.HCT frame dimensions are invalid")
        if fmt not in (FORMAT_RGB555, FORMAT_CLUT4) or blend > BLEND_OPAQUE:
            raise SourceError("INTEGRITY", "TELEPORT.HCT format or blend mode is invalid")
        if not 1 <= frame_ticks <= 30:
            raise SourceError("INTEGRITY", "TELEPORT.HCT frame_ticks is out of range")
        if not (0 < ext_w <= 4 * 65536 and 0 < ext_h <= 4 * 65536 and 0 <= anc_x <= ext_w and 0 <= anc_y <= ext_h):
            raise SourceError("INTEGRITY", "TELEPORT.HCT billboard extent is out of range")
        expected_bytes = (32 + width * height // 2) if fmt == FORMAT_CLUT4 else (width * height * 2)
        if nbytes != expected_bytes or offset != expected_offset or offset + nbytes > len(data):
            raise SourceError("INTEGRITY", "TELEPORT.HCT payload offset or size is invalid")
        payload = data[offset:offset + nbytes]
        if (zlib.crc32(payload) & 0xFFFFFFFF) != crc:
            raise SourceError("INTEGRITY", "TELEPORT.HCT frame CRC32 mismatch")
        sectors = (nbytes + SECTOR_BYTES - 1) // SECTOR_BYTES
        expected_offset += sectors * SECTOR_BYTES
        counts[edition] += 1
        parsed.append({
            "edition": edition, "frame": frame_idx, "width": width, "height": height,
            "format": fmt, "blend": blend, "frame_ticks": frame_ticks, "flags": flags,
            "extent": (ext_w, ext_h, anc_x, anc_y), "offset": offset, "bytes": nbytes, "crc32": crc,
        })
    if expected_offset != len(data):
        raise SourceError("INTEGRITY", "TELEPORT.HCT trailing sector bytes mismatch")
    if counts[0] == 0 or counts[1] == 0:
        raise SourceError("MISSING_SOURCE", "TELEPORT.HCT must include both Xbox and PC editions")
    return {"version": version, "total_rows": total_rows, "bytes": len(data), "counts": counts, "rows": parsed}


def encode_teleporter_pack(edition_frames):
    """Pack per-edition frame lists into a sector-aligned big-endian HCTP v1 binary buffer."""
    total_rows = sum(len(frames) for _, frames in edition_frames)
    if not 1 <= total_rows <= 2 * MAX_FRAMES:
        raise SourceError("INTEGRITY", "Invalid teleporter frame count")
    bank = bytearray(SECTOR_BYTES)
    row_index = 0
    for edition_id, frames in edition_frames:
        for frame in frames:
            payload = frame["payload"]
            offset = len(bank)
            ext_w, ext_h, anc_x, anc_y = frame["extent"]
            ROW.pack_into(
                bank,
                HEADER.size + row_index * ROW.size,
                edition_id,
                frame["frame"],
                frame["width"],
                frame["height"],
                frame["format"],
                frame["blend"],
                frame["frame_ticks"],
                frame["flags"],
                ext_w,
                ext_h,
                anc_x,
                anc_y,
                offset,
                len(payload),
                frame["crc32"],
            )
            bank.extend(payload)
            bank.extend(bytes(-len(bank) % SECTOR_BYTES))
            row_index += 1
    HEADER.pack_into(bank, 0, b"HCTP", 1, total_rows, len(bank))
    data = bytes(bank)
    verify_teleporter_pack(data)
    return data


def build_teleporter_fx_pack(*, catalogue, definitions, output, palette,
                             frame_count=DEFAULT_FRAMES, width=DEFAULT_WIDTH, height=DEFAULT_HEIGHT,
                             sources=TELEPORTER_SOURCES, cancel=None, progress=None):
    """Build private owned-source TELEPORT.HCT and MANIFEST.json for Xbox and PC editions."""
    if not 1 <= frame_count <= MAX_FRAMES:
        raise SourceError("INVALID_ARGUMENT", "Teleporter frame count must be between 1 and 16")
    if not (8 <= width <= 64 and width % 8 == 0 and 8 <= height <= 64):
        raise SourceError("INVALID_ARGUMENT", "Teleporter frame dimensions must be 8..64 with width multiple of 8")
    selected = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Teleporter FX output or staging already exists")

    budget = Budget(180, cancel, progress)

    def check():
        budget.check()
        return False

    colors = load_palette(palette)
    edition_frames = []
    edition_reports = []
    for edition_id, (edition, map_name) in enumerate(sources):
        budget.check(stage="cook-teleporter-fx", map=map_name)
        src = selected[f"{edition}:{map_name}"]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(
            src["path"], limits=ReadLimits(), cancel=check
        )
        if reader.sha256 != src["sha256"] or reader.header["name"] != map_name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Original teleporter source cache differs from selected backup")
        pc_res = selected["pc:bitmaps"] if edition == "pc" else None
        ctx = (
            PcBitmapResources(pc_res["path"], expected_sha256=pc_res["sha256"], cancel=check)
            if pc_res else nullcontext(None)
        )
        with ctx as resources:
            frames, ed_meta = _cook_edition_frames(
                reader, definitions, edition, resources, colors, frame_count, width, height, check
            )
            edition_frames.append((edition_id, frames))
            edition_reports.append({
                **ed_meta,
                "map": map_name,
                "source_sha256": reader.sha256,
                "pc_bitmaps_sha256": resources.sha256 if resources else None,
                "frame_count": len(frames),
                "frames": [
                    {
                        "frame": f["frame"],
                        "width": f["width"],
                        "height": f["height"],
                        "format": f["format"],
                        "blend": f["blend"],
                        "frame_ticks": f["frame_ticks"],
                        "flags": f["flags"],
                        "opaque_pixels": f["opaque_pixels"],
                        "palette_used": sum(1 for c in f["palette"] if c != 0),
                        "bytes": len(f["payload"]),
                        "crc32": f["crc32"],
                        "payload_sha256": f["payload_sha256"],
                    }
                    for f in frames
                ],
            })

    pack_bytes = encode_teleporter_pack(edition_frames)
    manifest = {
        "schema": MANIFEST_SCHEMA,
        "file": FILENAME,
        "sha256": _sha(pack_bytes),
        "bytes": len(pack_bytes),
        "format": "CLUT4",
        "blend": "HALF",
        "frame_ticks": DEFAULT_FRAME_TICKS,
        "flags": DEFAULT_FLAGS,
        "width": width,
        "height": height,
        "frames_per_edition": frame_count,
        "total_frames": sum(len(fs) for _, fs in edition_frames),
        "layout_manifest_sha256": definitions.source_manifest_sha256,
        "layout_reader_sha256": definitions.reader_sha256,
        "cooker_sha256": _sha(Path(__file__).read_bytes()),
        "editions": edition_reports,
    }
    manifest_bytes = (json.dumps(manifest, sort_keys=True, indent=2) + "\n").encode("utf-8")

    staging.mkdir(parents=True, exist_ok=False)
    for name, contents in ((FILENAME, pack_bytes), ("MANIFEST.json", manifest_bytes)):
        budget.check()
        path = staging / name
        with path.open("xb") as stream:
            stream.write(contents)
            stream.flush()
            os.fsync(stream.fileno())
        if path.read_bytes() != contents:
            raise SourceError("INTEGRITY", f"Teleporter output {name} failed readback verification")
    budget.check()
    _private_output(target)
    staging.rename(target)
    return manifest

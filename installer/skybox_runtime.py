"""Cook authentic 360-degree Saturn VDP2 skybox panoramas from owned Xbox/PC sky models."""

from contextlib import nullcontext
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import zlib

import numpy as np
from PIL import Image

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import BitmapRecord, PixelLimits, bitmap_records, decode_image, load_palette, mip_size
from .source_catalog import MAPS
from .source_models import extract_models
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_world import _block, fields
from .xiso import _private_output

SECTOR = 2048
SKY_WIDTH = 512
SKY_HEIGHT = 256
SKY_PALETTE_COLORS = 256
SKY_PALETTE_BYTES = SKY_PALETTE_COLORS * 2
SKY_PIXEL_BYTES = SKY_WIDTH * SKY_HEIGHT
SKY_ENTRY_RAW_BYTES = SKY_PALETTE_BYTES + SKY_PIXEL_BYTES
SKY_NONE = 0xFF

# Vertical elevation range mapped onto 256 rows (row 0 = zenith edge, row 255 = nadir edge).
# Horizon (pitch = 0) lies at row HORIZON_ROW.
PITCH_TOP_DEG = 84.0
PITCH_BOTTOM_DEG = -44.0
PITCH_SPAN_DEG = PITCH_TOP_DEG - PITCH_BOTTOM_DEG  # 128.0 deg -> exact 2.0 px/deg!
HORIZON_ROW = round(PITCH_TOP_DEG * SKY_HEIGHT / PITCH_SPAN_DEG)  # row 168

HEADER = struct.Struct(">4sHH19sB")  # magic, version, sky_count, map_to_sky[19], pad
ENTRY = struct.Struct(">III")       # offset, bytes, crc32


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _aligned(value, alignment=SECTOR):
    return (value + alignment - 1) & -alignment


def _rgb555(r, g, b):
    return 0x8000 | (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10)


def _decode_bitmap_rgba(reader, definitions, tag, palette, resources, budget, cache):
    key = tag.datum
    if key in cache:
        return cache[key]
    limits = PixelLimits()
    opts = {"limits": limits, "palette": palette, "cancel": lambda: (budget.check(), False)[1]}
    if resources is None:
        try:
            rec = bitmap_records(reader, definitions, tag, limits=limits)[0]
        except SourceError:
            # Non-square Xbox DXT textures (e.g. 1024x128 clouds dusk) store 4px-clamped
            # tail mips whose size exceeds image_layout's strict <4px skip; decode mip 0 directly.
            off, fld = fields(definitions, "Bitmap")["bitmap data"]
            cnt, addr = reader.block(tag.address + off, definitions.size(fld.struct))
            if cnt < 1:
                raise
            raw = reader.read(addr, 48)
            sig, w, h, depth, kind, fmt, flags, _mips, at, size = struct.unpack_from("<4s6H4xH2xII", raw)
            if sig != b"mtib" or kind != 0 or depth != 1:
                raise
            m0 = mip_size(fmt, w, h)
            if m0 > size:
                raise
            rec = BitmapRecord(0, w, h, 1, 0, fmt, flags, 0, at, m0, addr, hashlib.sha256(raw).hexdigest())
        bmp = decode_image(reader, tag, rec, **opts)
    else:
        rec = pc_bitmap_records(reader, definitions, tag, resources, limits=limits)[0]
        bmp = decode_pc_image(reader, tag, rec, resources, **opts)
    arr = np.frombuffer(bmp.rgba, dtype=np.uint8).reshape((bmp.height, bmp.width, 4))
    cache[key] = arr
    return arr


def _sample_rgba(tex, u, v):
    h, w, _ = tex.shape
    iu = np.floor(u * w).astype(np.int32) % w
    iv = np.floor(v * h).astype(np.int32) % h
    return tex[iv, iu].astype(np.float32) / 255.0


def _evaluate_sky_shader(reader, definitions, shader_tag, palette, resources, budget, bmp_cache, u, v):
    """Evaluate an owned Halo CE sky shader (sotr / schi / scex / swat) at arrays (u, v).

    Returns (rgb [N,3] float 0..1, alpha [N,1] float 0..1, blend_mode str).
    """
    cls = shader_tag.group_name
    kind = definitions.fourcc_struct(shader_tag.group)
    sf = fields(definitions, kind)

    if cls == "swat":
        bdat, = struct.unpack("<I", reader.read(shader_tag.address + sf["base map"][0] + 12, 4))
        bt = reader.tag(bdat)
        if bt is None:
            return None
        tex = _decode_bitmap_rgba(reader, definitions, bt, palette, resources, budget, bmp_cache)
        rgba = _sample_rgba(tex, u, v)
        return rgba[:, :3], np.ones((len(u), 1), dtype=np.float32), "replace"

    blend_code = 0
    if "framebuffer blend function" in sf:
        blend_code, = struct.unpack("<H", reader.read(shader_tag.address + sf["framebuffer blend function"][0], 2))
    # Halo CE framebuffer blend functions:
    # 0=alpha_blend, 1=multiply, 2=double_multiply, 3=add, 4=add_src_color, 5=add_src_alpha, 6=alpha_multiply_add
    if blend_code in (3, 4, 5):
        blend_mode = "add"
    elif blend_code == 6:
        blend_mode = "alpha_add"
    elif blend_code == 1:
        blend_mode = "multiply"
    else:
        blend_mode = "alpha"

    stages = []
    map_field = None
    for cand in ("maps 4 stage", "maps", "maps 2 stage"):
        if cand in sf:
            mc, mp_addr, mstr, mkind = _block(reader, definitions, shader_tag.address, kind, cand)
            if mc > 0:
                map_field = (mc, mp_addr, mstr, mkind)
                break
    if map_field is None:
        return None
    mc, mp_addr, mstr, mkind = map_field
    msf = fields(definitions, mkind)
    for mi in range(mc):
        ma = mp_addr + mi * mstr
        bdat, = struct.unpack("<I", reader.read(ma + msf["map"][0] + 12, 4))
        bt = reader.tag(bdat)
        if bt is None:
            continue
        us, = struct.unpack("<f", reader.read(ma + msf["map u scale"][0], 4)) if "map u scale" in msf else (1.0,)
        vs, = struct.unpack("<f", reader.read(ma + msf["map v scale"][0], 4)) if "map v scale" in msf else (1.0,)
        uo, = struct.unpack("<f", reader.read(ma + msf["map u offset"][0], 4)) if "map u offset" in msf else (0.0,)
        vo, = struct.unpack("<f", reader.read(ma + msf["map v offset"][0], 4)) if "map v offset" in msf else (0.0,)
        cf, = struct.unpack("<H", reader.read(ma + msf["color function"][0], 2)) if "color function" in msf else (0,)
        af, = struct.unpack("<H", reader.read(ma + msf["alpha function"][0], 2)) if "alpha function" in msf else (0,)
        if not math.isfinite(us) or us == 0.0:
            us = 1.0
        if not math.isfinite(vs) or vs == 0.0:
            vs = 1.0
        if not math.isfinite(uo):
            uo = 0.0
        if not math.isfinite(vo):
            vo = 0.0
        tex = _decode_bitmap_rgba(reader, definitions, bt, palette, resources, budget, bmp_cache)
        stages.append((tex, us, vs, uo, vo, cf, af, bt.name.lower()))

    if not stages:
        return None

    # Halo CE Chicago/Extended stage combiner:
    # Stage 0 initializes accumulator, then each stage combines into current using color_function:
    # 0=current (replace/init), 2=multiply, 3=double_multiply, 4=add, 6=blend_current_alpha, 7=blend_current_alpha_inv
    # Special case: Bungie sky shaders often list detail/stars first (cf=2,4) and base sky last with cf=0;
    # in Halo CE, stage[i].color_function specifies how stage[i] combines with stage[i+1]!
    n = len(u)
    if len(stages) == 1:
        tex, us, vs, uo, vo, _, _, _ = stages[0]
        rgba = _sample_rgba(tex, u * us + uo, v * vs + vo)
        return rgba[:, :3], rgba[:, 3:4], blend_mode

    # Evaluate Halo CE shader_transparent_chicago multi-stage pipeline:
    # Stage[k] has color_function/alpha_function describing how the accumulated result from 0..k
    # combines with stage[k+1] (last stage's function is unused/0).
    tex0, us0, vs0, uo0, vo0, cf0, af0, _ = stages[0]
    acc = _sample_rgba(tex0, u * us0 + uo0, v * vs0 + vo0)
    prev_cf, prev_af = cf0, af0
    for tex, us, vs, uo, vo, cf, af, bname in stages[1:]:
        nxt = _sample_rgba(tex, u * us + uo, v * vs + vo)
        c_cur, a_cur = acc[:, :3], acc[:, 3:4]
        c_nxt, a_nxt = nxt[:, :3], nxt[:, 3:4]
        if prev_cf == 2:      # multiply
            c_out = c_cur * c_nxt
        elif prev_cf == 3:    # double multiply
            c_out = np.clip(c_cur * c_nxt * 2.0, 0.0, 1.0)
        elif prev_cf == 4:    # add (mask stars by darkness of daytime sky dome!)
            if "sky" in bname and "night" not in bname and "space" not in bname:
                sky_luma = np.clip((c_nxt[:, 0:1] + c_nxt[:, 1:2] + c_nxt[:, 2:3]) / 3.0, 0.0, 1.0)
                star_vis = np.clip(1.0 - sky_luma * 2.2, 0.0, 0.45)
                c_out = np.clip(c_nxt + c_cur * star_vis, 0.0, 1.0)
            else:
                c_out = np.clip(c_cur + c_nxt, 0.0, 1.0)
        elif prev_cf == 6:    # blend current alpha
            c_out = c_cur * a_cur + c_nxt * (1.0 - a_cur)
        elif prev_cf == 7:    # blend current alpha inverse
            c_out = c_nxt * a_cur + c_cur * (1.0 - a_cur)
        elif prev_cf == 8:    # blend next alpha
            c_out = c_nxt * a_nxt + c_cur * (1.0 - a_nxt)
        else:                 # 0 = current
            c_out = c_cur
        if prev_af == 2:
            a_out = a_cur * a_nxt
        elif prev_af == 4:
            a_out = np.clip(a_cur + a_nxt, 0.0, 1.0)
        else:
            a_out = a_nxt
        acc = np.concatenate((c_out, a_out), axis=1)
        prev_cf, prev_af = cf, af

    # Detect sky dome shader (opaque backdrop even if blend_code == 0):
    bases_joined = " ".join(s[7].rsplit("\\", 1)[-1] for s in stages)
    if ("sky" in bases_joined or "space" in bases_joined) and "cloud" not in bases_joined and "fog" not in bases_joined and "ring" not in bases_joined and "threshold" not in bases_joined and "basis" not in bases_joined and "galaxy" not in bases_joined:
        return acc[:, :3], np.ones((n, 1), dtype=np.float32), "replace"
    return acc[:, :3], acc[:, 3:4], blend_mode


def _layer_priority(shader_name):
    """Draw order from farthest backdrop to foreground sky elements (Halo CE sky convention)."""
    base = shader_name.lower().rsplit("\\", 1)[-1]
    if "space" in base or ("sky" in base and "cloud" not in base):
        return 0
    if "galaxy" in base:
        return 1
    if "threshold" in base or "basis" in base:
        return 2
    if "ring" in base:
        return 3
    if "water" in base or "horizon" in base:
        return 4
    if "cloud" in base:
        return 5
    if "fog" in base:
        return 6
    return 4


def render_skybox_panorama(reader, definitions, sky_tag, palette, resources, budget):
    """Ray-cast an owned Halo CE skybox model into a 512x256 RGB equirectangular panorama.

    Axis convention matches Halo CE world coordinates & Saturn camera:
      - Halo +X = yaw 0, +Y = yaw +90 deg (CCW from above), +Z = up
      - Pixel column x in [0, SKY_WIDTH) maps yaw = (x + 0.5) / SKY_WIDTH * 2*pi
        Wait: Saturn screen X increases to the RIGHT (clockwise = decreasing yaw!),
        so column x maps yaw = -(x + 0.5) / SKY_WIDTH * 2*pi (rightward = clockwise!).
      - Pixel row y in [0, SKY_HEIGHT) maps pitch = PITCH_TOP_DEG - (y + 0.5) / SKY_HEIGHT * PITCH_SPAN_DEG
    """
    sky_f = fields(definitions, "Sky")
    mod_datum, = struct.unpack("<I", reader.read(sky_tag.address + sky_f["model"][0] + 12, 4))
    mod_tag = reader.tag(mod_datum)
    if mod_tag is None:
        raise SourceError("MISSING_SOURCE", "Original sky tag has no model reference")
    snap = extract_models(reader, definitions, model_datums=[mod_datum], cancel=lambda: (budget.check(), False)[1])
    model = snap["models"][0]
    vals = model["data"]["values"]
    uv_scale = (vals["base map u scale"] or 1.0, vals["base map v scale"] or 1.0)

    # Precompute unit ray directions in float64 for exact Moller-Trumbore at large sky radii.
    xs = (np.arange(SKY_WIDTH, dtype=np.float64) + 0.5) / SKY_WIDTH
    ys = (np.arange(SKY_HEIGHT, dtype=np.float64) + 0.5) / SKY_HEIGHT
    yaws = -xs * (2.0 * math.pi)  # increasing x goes clockwise (screen right)
    pitches = np.deg2rad(PITCH_TOP_DEG - ys * PITCH_SPAN_DEG)
    cy, sy = np.cos(yaws)[None, :], np.sin(yaws)[None, :]
    cp, sp = np.cos(pitches)[:, None], np.sin(pitches)[:, None]
    ray_x = cp * cy
    ray_y = cp * sy
    ray_z = np.broadcast_to(sp, (SKY_HEIGHT, SKY_WIDTH))

    # Gather all mesh parts with their shaders, sorted back-to-front.
    parts = []
    for geom in vals["geometries"]:
        for part in geom["values"]["parts"]:
            si = part["values"]["shader index"]
            sdat = vals["shaders"][si]["values"]["shader"]["datum"]
            stag = reader.tag(sdat)
            if stag is None:
                continue
            payload = part["payload"]
            verts = np.array([v["position"] for v in payload["vertices"]], dtype=np.float64)
            # Normalize mesh scale to O(1) so ray-triangle math is unconditionally well-conditioned.
            max_r = float(np.linalg.norm(verts, axis=1).max()) if len(verts) else 1.0
            if max_r > 1e-6:
                verts = verts / max_r
            uvs = np.array([[v["uv"][0] * uv_scale[0], v["uv"][1] * uv_scale[1]]
                            for v in payload["vertices"]], dtype=np.float64)
            strip = payload["indices"]
            tris = []
            for idx, (a, b, c) in enumerate(zip(strip, strip[1:], strip[2:])):
                if a == b or b == c or a == c:
                    continue
                if idx & 1:
                    a, b = b, a
                tris.append((a, b, c))
            if not tris:
                continue
            parts.append((_layer_priority(stag.name), si, stag, verts, uvs, np.array(tris, dtype=np.int32)))

    parts.sort(key=lambda item: (item[0], item[1]))

    canvas = np.zeros((SKY_HEIGHT, SKY_WIDTH, 3), dtype=np.float32)
    covered = np.zeros((SKY_HEIGHT, SKY_WIDTH), dtype=bool)
    bmp_cache = {}
    used_bitmaps = []

    for _, _, stag, verts, uvs, tris in parts:
        budget.check()
        v0 = verts[tris[:, 0]]
        v1 = verts[tris[:, 1]]
        v2 = verts[tris[:, 2]]
        uv0 = uvs[tris[:, 0]]
        uv1 = uvs[tris[:, 1]]
        uv2 = uvs[tris[:, 2]]

        layer_t = np.full((SKY_HEIGHT, SKY_WIDTH), np.inf, dtype=np.float64)
        layer_u = np.zeros((SKY_HEIGHT, SKY_WIDTH), dtype=np.float64)
        layer_v = np.zeros((SKY_HEIGHT, SKY_WIDTH), dtype=np.float64)
        layer_hit = np.zeros((SKY_HEIGHT, SKY_WIDTH), dtype=bool)

        for ti in range(len(tris)):
            p0, p1, p2 = v0[ti], v1[ti], v2[ti]
            # Sample vertices + edge subdivisions to bound curved equirectangular projections safely.
            pts = np.stack((
                p0, p1, p2,
                0.5 * (p0 + p1), 0.5 * (p1 + p2), 0.5 * (p2 + p0),
                (p0 + p1 + p2) / 3.0,
            ))
            norms = np.linalg.norm(pts, axis=1)
            if np.any(norms < 1e-8):
                continue
            unit = pts / norms[:, None]
            pt_pitch = np.rad2deg(np.arcsin(np.clip(unit[:, 2], -1.0, 1.0)))
            p_max = float(pt_pitch.max())
            p_min = float(pt_pitch.min())
            # Wide sky dome / ring triangles passing near the pole can arch above their vertices.
            y_lo = 0 if p_max > 55.0 else max(0, int(math.floor((PITCH_TOP_DEG - p_max) / PITCH_SPAN_DEG * SKY_HEIGHT)) - 4)
            y_hi = SKY_HEIGHT if p_min < -35.0 else min(SKY_HEIGHT, int(math.ceil((PITCH_TOP_DEG - p_min) / PITCH_SPAN_DEG * SKY_HEIGHT)) + 4)
            if y_lo >= y_hi:
                continue

            if p_max > 60.0 or p_min < -60.0:
                x_slices = [(0, SKY_WIDTH)]
            else:
                pt_yaw = (-np.arctan2(unit[:, 1], unit[:, 0])) % (2.0 * math.pi)
                xs_tri = pt_yaw / (2.0 * math.pi) * SKY_WIDTH
                x_min, x_max = float(xs_tri.min()), float(xs_tri.max())
                if x_max - x_min > SKY_WIDTH * 0.45:
                    # Check if truly narrow across seam vs wide (>160 deg) across sky.
                    wrapped = np.where(xs_tri < SKY_WIDTH * 0.5, xs_tri + SKY_WIDTH, xs_tri)
                    if float(wrapped.max()) - float(wrapped.min()) > SKY_WIDTH * 0.45:
                        x_slices = [(0, SKY_WIDTH)]
                    else:
                        w_lo = int(math.floor(float(wrapped.min()))) - 4
                        w_hi = int(math.ceil(float(wrapped.max()))) + 4
                        x_slices = [(max(0, w_lo), SKY_WIDTH), (0, min(SKY_WIDTH, w_hi - SKY_WIDTH))]
                else:
                    x_slices = [(max(0, int(math.floor(x_min)) - 4), min(SKY_WIDTH, int(math.ceil(x_max)) + 4))]

            e1 = p1 - p0
            e2 = p2 - p0
            s = -p0
            q = np.cross(s, e1)
            t_num = float(np.dot(e2, q))

            for x_lo, x_hi in x_slices:
                if x_lo >= x_hi:
                    continue
                dx = ray_x[y_lo:y_hi, x_lo:x_hi]
                dy = ray_y[y_lo:y_hi, x_lo:x_hi]
                dz = ray_z[y_lo:y_hi, x_lo:x_hi]
                hx = dy * e2[2] - dz * e2[1]
                hy = dz * e2[0] - dx * e2[2]
                hz = dx * e2[1] - dy * e2[0]
                det = e1[0] * hx + e1[1] * hy + e1[2] * hz
                valid = np.abs(det) > 1e-10
                if not valid.any():
                    continue
                inv_det = np.where(valid, 1.0 / np.where(valid, det, 1.0), 0.0)
                t_val = t_num * inv_det
                valid &= t_val > 1e-6
                if not valid.any():
                    continue
                b1 = (s[0] * hx + s[1] * hy + s[2] * hz) * inv_det
                valid &= (b1 >= -1e-5) & (b1 <= 1.00001)
                if not valid.any():
                    continue
                b2 = (dx * q[0] + dy * q[1] + dz * q[2]) * inv_det
                valid &= (b2 >= -1e-5) & (b1 + b2 <= 1.00001)
                if not valid.any():
                    continue
                closer = valid & (t_val < layer_t[y_lo:y_hi, x_lo:x_hi])
                if not closer.any():
                    continue
                b0 = 1.0 - b1 - b2
                u_hit = b0 * uv0[ti, 0] + b1 * uv1[ti, 0] + b2 * uv2[ti, 0]
                v_hit = b0 * uv0[ti, 1] + b1 * uv1[ti, 1] + b2 * uv2[ti, 1]
                sub_t = layer_t[y_lo:y_hi, x_lo:x_hi]
                sub_u = layer_u[y_lo:y_hi, x_lo:x_hi]
                sub_v = layer_v[y_lo:y_hi, x_lo:x_hi]
                sub_h = layer_hit[y_lo:y_hi, x_lo:x_hi]
                sub_t[closer] = t_val[closer]
                sub_u[closer] = u_hit[closer]
                sub_v[closer] = v_hit[closer]
                sub_h[closer] = True

        if not layer_hit.any():
            continue
        ys_hit, xs_hit = np.where(layer_hit)
        evaluated = _evaluate_sky_shader(
            reader, definitions, stag, palette, resources, budget, bmp_cache,
            layer_u[ys_hit, xs_hit], layer_v[ys_hit, xs_hit],
        )
        if evaluated is None:
            continue
        rgb, alpha, blend_mode = evaluated
        dst = canvas[ys_hit, xs_hit]
        if blend_mode == "replace":
            canvas[ys_hit, xs_hit] = rgb
        elif blend_mode == "add":
            canvas[ys_hit, xs_hit] = np.clip(dst + rgb, 0.0, 1.0)
        elif blend_mode == "alpha_add":
            canvas[ys_hit, xs_hit] = np.clip(dst + rgb * alpha, 0.0, 1.0)
        elif blend_mode == "multiply":
            canvas[ys_hit, xs_hit] = dst * rgb
        else:  # standard alpha blend
            canvas[ys_hit, xs_hit] = dst * (1.0 - alpha) + rgb * alpha
        covered[ys_hit, xs_hit] = True
        used_bitmaps.append(stag.name)

    # Extend atmospheric horizon haze downward into uncovered nadir rows on upper-hemisphere skies
    # (using the median horizon row color so the Halo ring base doesn't smear vertically downward).
    if covered[:HORIZON_ROW].any() and not covered[-1].all():
        horizon_band = canvas[max(0, HORIZON_ROW - 4) : HORIZON_ROW]
        haze_color = np.median(horizon_band.reshape(-1, 3), axis=0) * 0.65
        nadir_mask = ~covered
        nadir_mask[:HORIZON_ROW] = False
        canvas[nadir_mask] = haze_color

    img = Image.fromarray(np.clip(np.round(canvas * 255.0), 0, 255).astype(np.uint8), mode="RGB")
    return img, {
        "sky_tag": sky_tag.name,
        "sky_datum": sky_tag.datum,
        "model_tag": mod_tag.name,
        "model_datum": mod_tag.datum,
        "model_sha256": model["geometry_payload_sequence_sha256"],
        "shaders": used_bitmaps,
    }


def _encode_sky_entry(img):
    """Quantize a 512x256 RGB panorama to 256 Saturn RGB555 colors + 512x256 8-bit indices."""
    quantized = img.quantize(colors=SKY_PALETTE_COLORS, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG)
    pal_rgb = quantized.getpalette()
    words = [_rgb555(pal_rgb[i], pal_rgb[i + 1], pal_rgb[i + 2]) for i in range(0, SKY_PALETTE_COLORS * 3, 3)]
    pal_bytes = struct.pack(f">{SKY_PALETTE_COLORS}H", *words)
    pix_bytes = quantized.tobytes()
    if len(pix_bytes) != SKY_PIXEL_BYTES:
        raise SourceError("INTEGRITY", "Encoded skybox panorama size differs")
    return pal_bytes + pix_bytes


def build_skybox_bundle(*, catalogue, definitions, output, palette, preview_dir=None, cancel=None, progress=None):
    """Cook all unique owned Xbox/PC multiplayer skyboxes into SKYBOX.HCB + MANIFEST.json."""
    sources = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Skybox bundle output or staging already exists")

    budget = Budget(600, cancel, progress)
    colors = load_palette(palette)
    if preview_dir is not None:
        Path(preview_dir).mkdir(parents=True, exist_ok=True)

    # Deduplicate by (edition, sky_model_name) while preserving exact map->sky_id mapping.
    sky_index_by_key = {}
    entries_raw = []
    entries_meta = []
    map_to_sky = []

    pc_res_entry = sources["pc:bitmaps"]
    with PcBitmapResources(pc_res_entry["path"], expected_sha256=pc_res_entry["sha256"],
                           cancel=lambda: (budget.check(), False)[1]) as pc_resources:
        for map_idx, (map_name, edition) in enumerate(MAPS):
            budget.check(stage="cook-skyboxes", maps_done=map_idx, maps_total=len(MAPS), map=map_name)
            src = sources[f"{edition}:{map_name}"]
            reader = (CacheReader if edition == "xbox" else PcCacheReader)(
                src["path"], limits=ReadLimits(), cancel=lambda: (budget.check(), False)[1]
            )
            if reader.sha256 != src["sha256"] or reader.header["name"] != map_name:
                raise SourceError("INTEGRITY", "Original skybox source cache changed")
            scnr = next(t for t in reader.tags if t.group_name == "scnr")
            off, fld = fields(definitions, "Scenario")["skies"]
            cnt, addr = reader.block(scnr.address + off, definitions.size(fld.struct))
            if cnt == 0:
                map_to_sky.append(SKY_NONE)
                continue
            sky_datum, = struct.unpack("<I", reader.read(addr + 12, 4))
            sky_tag = reader.tag(sky_datum)
            if sky_tag is None:
                map_to_sky.append(SKY_NONE)
                continue
            sky_f = fields(definitions, "Sky")
            mod_datum, = struct.unpack("<I", reader.read(sky_tag.address + sky_f["model"][0] + 12, 4))
            mod_tag = reader.tag(mod_datum)
            if mod_tag is None:
                map_to_sky.append(SKY_NONE)
                continue
            key = (edition, mod_tag.name)
            if key not in sky_index_by_key:
                sky_id = len(entries_raw)
                sky_index_by_key[key] = sky_id
                resources = pc_resources if edition == "pc" else None
                img, prov = render_skybox_panorama(reader, definitions, sky_tag, colors, resources, budget)
                if preview_dir is not None:
                    img.save(Path(preview_dir) / f"sky_{sky_id:02d}_{edition}_{map_name}.png")
                encoded = _encode_sky_entry(img)
                entries_raw.append(encoded)
                entries_meta.append({
                    "sky_id": sky_id,
                    "edition": edition,
                    "representative_map": map_name,
                    "source_cache_sha256": reader.sha256,
                    "bytes": len(encoded),
                    "crc32": zlib.crc32(encoded) & 0xFFFFFFFF,
                    "sha256": _sha(encoded),
                    **prov,
                })
            map_to_sky.append(sky_index_by_key[key])

    header_bytes = HEADER.size + ENTRY.size * len(entries_raw)
    cursor = _aligned(header_bytes, SECTOR)
    table = bytearray()
    payload = bytearray(b"\0" * (cursor - header_bytes))
    for encoded, meta in zip(entries_raw, entries_meta):
        meta["offset"] = cursor
        table.extend(ENTRY.pack(cursor, len(encoded), meta["crc32"]))
        payload.extend(encoded)
        pad = _aligned(len(encoded), SECTOR) - len(encoded)
        if pad:
            payload.extend(b"\0" * pad)
        cursor += len(encoded) + pad

    bank = HEADER.pack(b"HCSK", 1, len(entries_raw), bytes(map_to_sky), 0) + bytes(table) + bytes(payload)
    manifest = {
        "schema": "saturn-skybox-v1",
        "file": "SKYBOX.HCB",
        "sha256": _sha(bank),
        "bytes": len(bank),
        "width": SKY_WIDTH,
        "height": SKY_HEIGHT,
        "palette_colors": SKY_PALETTE_COLORS,
        "pitch_top_deg": PITCH_TOP_DEG,
        "pitch_bottom_deg": PITCH_BOTTOM_DEG,
        "horizon_row": HORIZON_ROW,
        "map_to_sky": map_to_sky,
        "skies": entries_meta,
    }
    manifest_bytes = (json.dumps(manifest, sort_keys=True, indent=2) + "\n").encode("utf-8")

    staging.mkdir(parents=True, exist_ok=False)
    for name, content in (("SKYBOX.HCB", bank), ("MANIFEST.json", manifest_bytes)):
        path = staging / name
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if path.read_bytes() != content:
            raise SourceError("INTEGRITY", f"Skybox output {name} failed readback verification")
    budget.check()
    staging.rename(target)
    return manifest

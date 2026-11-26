"""Bake the original Xbox title scene for playback from Saturn work RAM."""

import math
import struct

import numpy as np
from PIL import Image

from .cache_reader import SourceError
from .menu_runtime import _dependency, _field, _sha, _tag
from .source_bitmaps import PixelLimits, decode_pixels, mip_size
from .source_models import extract_models
from .source_world import _block


WIDTH, HEIGHT = 160, 112
PALETTE_COLORS = 64
QUANT_COLORS = 56
FRAME_FIELDS = 6
TOTAL_FRAMES = 144
RING_LIMIT = 905216  # 884 KiB: fits worst-case Low WRAM (452,608 B) + SCSP spill (454,656 B) = 907,264 B
FRAME_SCRATCH_LIMIT = 32 * 1024
CAMERA_ORDER = ("uicam", *(f"point_{i}" for i in range(2, 12)))
RING = "scenery\\halo\\halo"
SKY = "sky\\sky_ui\\sky_ui"
SKY_TAG = "sky\\sky_ui\\sky_ui"
SUPERSAMPLE = 2


def _float_field(reader, definitions, address, kind, field, count):
    return struct.unpack("<" + "f" * count, _field(reader, definitions, address, kind, field))


def _rx(angle):
    c, s = math.cos(angle), math.sin(angle)
    return np.array(((1.0, 0.0, 0.0), (0.0, c, -s), (0.0, s, c)), dtype=np.float64)


def _ry(angle):
    c, s = math.cos(angle), math.sin(angle)
    return np.array(((c, 0.0, s), (0.0, 1.0, 0.0), (-s, 0.0, c)), dtype=np.float64)


def _rz(angle):
    c, s = math.cos(angle), math.sin(angle)
    return np.array(((c, -s, 0.0), (s, c, 0.0), (0.0, 0.0, 1.0)), dtype=np.float64)


def _rotation(yaw, pitch, roll):
    """Build the local-to-world basis matching the source Euler3D convention."""
    return _rx(roll) @ _ry(-pitch) @ _rz(yaw)


def _mat_to_quat(mat):
    tr = float(mat[0, 0] + mat[1, 1] + mat[2, 2])
    if tr > 0.0:
        s = math.sqrt(tr + 1.0) * 2.0
        q = (0.25 * s, (mat[2, 1] - mat[1, 2]) / s, (mat[0, 2] - mat[2, 0]) / s, (mat[1, 0] - mat[0, 1]) / s)
    elif mat[0, 0] > mat[1, 1] and mat[0, 0] > mat[2, 2]:
        s = math.sqrt(1.0 + mat[0, 0] - mat[1, 1] - mat[2, 2]) * 2.0
        q = ((mat[2, 1] - mat[1, 2]) / s, 0.25 * s, (mat[0, 1] + mat[1, 0]) / s, (mat[0, 2] + mat[2, 0]) / s)
    elif mat[1, 1] > mat[2, 2]:
        s = math.sqrt(1.0 + mat[1, 1] - mat[0, 0] - mat[2, 2]) * 2.0
        q = ((mat[0, 2] - mat[2, 0]) / s, (mat[0, 1] + mat[1, 0]) / s, 0.25 * s, (mat[1, 2] + mat[2, 1]) / s)
    else:
        s = math.sqrt(1.0 + mat[2, 2] - mat[0, 0] - mat[1, 1]) * 2.0
        q = ((mat[1, 0] - mat[0, 1]) / s, (mat[0, 2] + mat[2, 0]) / s, (mat[1, 2] + mat[2, 1]) / s, 0.25 * s)
    arr = np.array(q, dtype=np.float64)
    return arr / np.linalg.norm(arr)


def _quat_to_mat(q):
    w, x, y, z = q / np.linalg.norm(q)
    return np.array((
        (1.0 - 2.0 * (y * y + z * z), 2.0 * (x * y - z * w), 2.0 * (x * z + y * w)),
        (2.0 * (x * y + z * w), 1.0 - 2.0 * (x * x + z * z), 2.0 * (y * z - x * w)),
        (2.0 * (x * z - y * w), 2.0 * (y * z + x * w), 1.0 - 2.0 * (x * x + y * y)),
    ), dtype=np.float64)


def _slerp(q0, q1, t):
    q0 = q0 / np.linalg.norm(q0)
    q1 = q1 / np.linalg.norm(q1)
    dot = float(np.dot(q0, q1))
    if dot < 0.0:
        q1 = -q1
        dot = -dot
    if dot > 0.9995:
        res = q0 + t * (q1 - q0)
        return res / np.linalg.norm(res)
    theta = math.acos(min(1.0, dot))
    sin_t = math.sin(theta)
    return (math.sin((1.0 - t) * theta) * q0 + math.sin(t * theta) * q1) / sin_t


def _quat_angle_deg(q0, q1):
    return math.degrees(2.0 * math.acos(min(1.0, abs(float(np.dot(q0, q1))))))


def _unpack_normal(packed):
    x = packed & 0x7FF
    if x >= 0x400:
        x -= 0x800
    y = (packed >> 11) & 0x7FF
    if y >= 0x400:
        y -= 0x800
    z = (packed >> 22) & 0x3FF
    if z >= 0x200:
        z -= 0x400
    vec = np.array((x / 1023.0, y / 1023.0, z / 511.0), dtype=np.float64)
    length = float(np.linalg.norm(vec))
    return vec / length if length > 1e-6 else np.array((0.0, 0.0, 1.0), dtype=np.float64)


def _placement(reader, definitions, scenario):
    tag = _tag(reader, "scen", RING)
    count, pointer, stride, kind = _block(reader, definitions, scenario.address, "Scenario", "scenery palette")
    indices = [i for i in range(count) if _dependency(reader, definitions, pointer + i * stride, kind,
                                                     "name", "scen").datum == tag.datum]
    count, pointer, stride, kind = _block(reader, definitions, scenario.address, "Scenario", "scenery")
    placements = [pointer + i * stride for i in range(count)
                  if struct.unpack("<H", _field(reader, definitions, pointer + i * stride,
                                                kind, "type"))[0] in indices]
    if len(indices) != 1 or len(placements) != 1:
        raise SourceError("INTEGRITY", "Title scene needs one source ring placement")
    at, = placements
    return (np.array(_float_field(reader, definitions, at, kind, "position", 3), dtype=np.float64),
            _float_field(reader, definitions, at, kind, "rotation", 3))


def _cameras(reader, definitions, scenario):
    count, pointer, stride, kind = _block(reader, definitions, scenario.address, "Scenario", "cutscene camera points")
    if not 0 < count <= 32:
        raise SourceError("INTEGRITY", "Title camera inventory exceeds bounds")
    cameras = {}
    for i in range(count):
        address = pointer + i * stride
        name = _field(reader, definitions, address, kind, "name").split(b"\0", 1)[0].decode("ascii")
        pos = np.array(_float_field(reader, definitions, address, kind, "position", 3), dtype=np.float64)
        ori = _float_field(reader, definitions, address, kind, "orientation", 3)
        fov, = _float_field(reader, definitions, address, kind, "field of view", 1)
        if not (np.isfinite(pos).all() and all(math.isfinite(v) for v in (*ori, fov)) and 0.1 < fov < math.pi):
            raise SourceError("INTEGRITY", "Original title camera is invalid")
        cameras[name] = (pos, _mat_to_quat(_rotation(*ori)), float(fov))
    if not set(CAMERA_ORDER) <= cameras.keys():
        raise SourceError("INTEGRITY", "Original title camera is missing")
    return [cameras[name] for name in CAMERA_ORDER]


def _smooth_orbit(waypoints, total_frames):
    """Build a C2-continuous, constant-speed periodic orbit through the source camera points."""
    count = len(waypoints)
    pos_w = np.array([w[0] for w in waypoints], dtype=np.float64)
    fov_w = np.array([w[2] for w in waypoints], dtype=np.float64)
    q_w = [waypoints[0][1].copy()]
    for i in range(1, count):
        q = waypoints[i][1].copy()
        if float(np.dot(q, q_w[-1])) < 0.0:
            q = -q
        q_w.append(q)

    dense = []
    subdivisions = 64
    for i in range(count):
        idx = [(i - 1 + k) % count for k in range(4)]
        p0, p1, p2, p3 = pos_w[idx]
        f0, f1, f2, f3 = fov_w[idx]
        qs = [q_w[idx[0]].copy()]
        for k in range(1, 4):
            qk = q_w[idx[k]].copy()
            if float(np.dot(qk, qs[-1])) < 0.0:
                qk = -qk
            qs.append(qk)
        q0, q1, q2, q3 = qs
        for step in range(subdivisions):
            t = step / subdivisions
            t2, t3 = t * t, t * t * t
            w0 = ((1.0 - t) ** 3) / 6.0
            w1 = (3.0 * t3 - 6.0 * t2 + 4.0) / 6.0
            w2 = (-3.0 * t3 + 3.0 * t2 + 3.0 * t + 1.0) / 6.0
            w3 = t3 / 6.0
            pos = w0 * p0 + w1 * p1 + w2 * p2 + w3 * p3
            fov = w0 * f0 + w1 * f1 + w2 * f2 + w3 * f3
            quat = w0 * q0 + w1 * q1 + w2 * q2 + w3 * q3
            quat /= np.linalg.norm(quat)
            dense.append((pos, quat, float(fov)))

    # Align frame 0 to the opening uicam framing so the title screen opens identically to reference.
    start_idx = min(
        range(len(dense)),
        key=lambda i: _quat_angle_deg(dense[i][1], waypoints[0][1])
        + 12.0 * float(np.linalg.norm(dense[i][0] - waypoints[0][0])),
    )
    dense = dense[start_idx:] + dense[:start_idx]

    # Reparameterize by combined angular and positional arc length for uniform, majestic motion.
    m = len(dense)
    cumulative = [0.0]
    for i in range(m):
        p0, q0, _ = dense[i]
        p1, q1, _ = dense[(i + 1) % m]
        ds = math.hypot(_quat_angle_deg(q0, q1), 6.0 * float(np.linalg.norm(p1 - p0)))
        cumulative.append(cumulative[-1] + ds)
    total_arc = cumulative[-1]

    frames = []
    cursor = 0
    for fi in range(total_frames):
        target = (fi / total_frames) * total_arc
        while cursor + 1 < m and cumulative[cursor + 1] < target:
            cursor += 1
        span = max(cumulative[cursor + 1] - cumulative[cursor], 1e-9)
        u = (target - cumulative[cursor]) / span
        p0, q0, f0 = dense[cursor]
        p1, q1, f1 = dense[(cursor + 1) % m]
        pos = p0 + (p1 - p0) * u
        quat = _slerp(q0, q1, u)
        fov = f0 + (f1 - f0) * u
        frames.append((pos, _quat_to_mat(quat), fov))
    return frames


def _sky_lighting(reader, definitions):
    sky = _tag(reader, "sky ", SKY_TAG)
    amb_col = np.array(_float_field(reader, definitions, sky.address, "Sky", "outdoor ambient radiosity color", 3),
                       dtype=np.float32)
    amb_pwr, = _float_field(reader, definitions, sky.address, "Sky", "outdoor ambient radiosity power", 1)
    ambient = amb_col * float(amb_pwr)
    count, pointer, stride, kind = _block(reader, definitions, sky.address, "Sky", "lights")
    lights = []
    for i in range(count):
        addr = pointer + i * stride
        color = np.array(_float_field(reader, definitions, addr, kind, "color", 3), dtype=np.float32)
        power, = _float_field(reader, definitions, addr, kind, "power", 1)
        yaw, pitch = _float_field(reader, definitions, addr, kind, "direction", 2)
        direction = np.array(
            (math.cos(yaw) * math.cos(pitch), math.sin(yaw) * math.cos(pitch), math.sin(pitch)),
            dtype=np.float64,
        )
        lights.append((direction, color * float(power)))
    return ambient, lights


def _decode_bitmap_pyramid(reader, definitions, tag, palette, budget):
    count, pointer, stride, _ = _block(reader, definitions, tag.address, "Bitmap", "bitmap data")
    if count < 1:
        raise SourceError("INTEGRITY", f"Bitmap {tag.name} has no image record")
    raw = reader.read(pointer, stride)
    sig, w, h, depth, btype, fmt, flags, _, _, _, px_off, _ = struct.unpack_from("<4sHHHHHHhhHxxII", raw)
    if sig != b"mtib" or depth != 1 or btype != 0:
        raise SourceError("UNSUPPORTED_FORMAT", f"Unsupported 2D title bitmap {tag.name}")
    encoded = mip_size(fmt, w, h)
    rgba = decode_pixels(
        reader.data[px_off:px_off + encoded],
        fmt, w, h,
        limits=PixelLimits(),
        swizzled=bool(flags & 8),
        palette=palette,
        cancel=lambda: (budget.check(), False)[1],
    )
    image = Image.frombytes("RGBA", (w, h), rgba)
    levels = [np.asarray(image, dtype=np.float32) / 255.0]
    while min(image.size) > 1:
        image = image.resize((max(1, image.width // 2), max(1, image.height // 2)), Image.Resampling.BOX)
        levels.append(np.asarray(image, dtype=np.float32) / 255.0)
    return levels


def _decode_cubemap(reader, definitions, tag, palette, budget):
    count, pointer, stride, _ = _block(reader, definitions, tag.address, "Bitmap", "bitmap data")
    if count < 1:
        raise SourceError("INTEGRITY", f"Cubemap {tag.name} has no image record")
    raw = reader.read(pointer, stride)
    sig, w, h, depth, btype, fmt, flags, _, _, _, px_off, size = struct.unpack_from("<4sHHHHHHhhHxxII", raw)
    if sig != b"mtib" or depth != 1 or btype != 2 or w != h:
        raise SourceError("UNSUPPORTED_FORMAT", f"Unsupported cubemap {tag.name}")
    encoded = mip_size(fmt, w, h)
    face_stride = size // 6
    faces = []
    for face in range(6):
        offset = px_off + face * face_stride
        rgba = decode_pixels(
            reader.data[offset:offset + encoded],
            fmt, w, h,
            limits=PixelLimits(),
            swizzled=bool(flags & 8),
            palette=palette,
            cancel=lambda: (budget.check(), False)[1],
        )
        faces.append(np.frombuffer(rgba, dtype=np.uint8).reshape((h, w, 4)).astype(np.float32) / 255.0)
    return faces


def _build_geometry_part(part, position, rot_mat, uv_scales):
    payload = part["payload"]
    xyz = np.array([v["position"] for v in payload["vertices"]], dtype=np.float64) @ rot_mat.T + position
    normals = np.array([_unpack_normal(v["packed_frame"][0]) for v in payload["vertices"]], dtype=np.float64) @ rot_mat.T
    uv = np.array([v["uv"] for v in payload["vertices"]], dtype=np.float64) * uv_scales
    vertices = np.column_stack((xyz, uv, normals))
    strip = payload["indices"]
    triangles = np.array([
        (strip[k], strip[k + 1], strip[k + 2]) if (k % 2 == 0) else (strip[k], strip[k + 2], strip[k + 1])
        for k in range(len(strip) - 2)
        if strip[k] != strip[k + 1] and strip[k + 1] != strip[k + 2] and strip[k] != strip[k + 2]
    ], dtype=np.int32)
    return vertices, triangles


def _load_scene_parts(reader, definitions, palette, sky_model, ring_model, ring_pos, ring_rot, budget):
    bitmap_cache = {}
    used_bitmaps = []

    def get_pyramid(tag):
        if tag.datum not in bitmap_cache:
            bitmap_cache[tag.datum] = _decode_bitmap_pyramid(reader, definitions, tag, palette, budget)
            used_bitmaps.append(tag.name)
        return bitmap_cache[tag.datum]

    cubemap_cache = {}

    def get_cubemap(tag):
        if tag.datum not in cubemap_cache:
            cubemap_cache[tag.datum] = _decode_cubemap(reader, definitions, tag, palette, budget)
            used_bitmaps.append(tag.name)
        return cubemap_cache[tag.datum]

    sky_vals = sky_model["data"]["values"]
    sky_scales = (sky_vals["base map u scale"], sky_vals["base map v scale"])
    sky_parts = []
    for geometry in sky_vals["geometries"]:
        for part in geometry["values"]["parts"]:
            si = part["values"]["shader index"]
            shader = reader.tag(sky_vals["shaders"][si]["values"]["shader"]["datum"])
            kind = definitions.fourcc_struct(shader.group)
            mcount, mptr, mstride, mkind = _block(reader, definitions, shader.address, kind, "maps")
            blend = struct.unpack("<H", _field(reader, definitions, shader.address, kind, "framebuffer blend function"))[0]
            maps = []
            for mi in range(mcount):
                addr = mptr + mi * mstride
                btag = _dependency(reader, definitions, addr, mkind, "map", "bitm")
                us, = _float_field(reader, definitions, addr, mkind, "map u scale", 1)
                vs, = _float_field(reader, definitions, addr, mkind, "map v scale", 1)
                maps.append((get_pyramid(btag), us or 1.0, vs or 1.0))
            vertices, triangles = _build_geometry_part(part, np.zeros(3), np.eye(3), sky_scales)
            # Draw order: space background -> additive galaxy -> alpha-blended planets (Threshold, Basis).
            order = 0 if si == 0 else (1 if blend == 3 else 2 + si)
            sky_parts.append((order, si, blend, maps, vertices, triangles))
    sky_parts.sort(key=lambda item: item[0])

    ring_vals = ring_model["data"]["values"]
    ring_scales = (ring_vals["base map u scale"], ring_vals["base map v scale"])
    ring_parts = []
    for geometry in ring_vals["geometries"]:
        for part in geometry["values"]["parts"]:
            si = part["values"]["shader index"]
            shader = reader.tag(ring_vals["shaders"][si]["values"]["shader"]["datum"])
            kind = definitions.fourcc_struct(shader.group)
            vertices, triangles = _build_geometry_part(part, ring_pos, ring_rot, ring_scales)
            if kind == "ShaderModel":
                base_tag = _dependency(reader, definitions, shader.address, kind, "base map", "bitm")
                multi_tag = _dependency(reader, definitions, shader.address, kind, "multipurpose map", "bitm")
                cube_tag = _dependency(reader, definitions, shader.address, kind, "reflection cube map", "bitm")
                perp_b, = _float_field(reader, definitions, shader.address, kind, "perpendicular brightness", 1)
                perp_c = np.array(_float_field(reader, definitions, shader.address, kind, "perpendicular tint color", 3), dtype=np.float32)
                para_b, = _float_field(reader, definitions, shader.address, kind, "parallel brightness", 1)
                para_c = np.array(_float_field(reader, definitions, shader.address, kind, "parallel tint color", 3), dtype=np.float32)
                mat = {
                    "kind": "solid",
                    "si": si,
                    "base": get_pyramid(base_tag),
                    "multi": get_pyramid(multi_tag),
                    "cube": get_cubemap(cube_tag),
                    "perp": perp_c * float(perp_b),
                    "para": para_c * float(para_b),
                }
                ring_parts.append((si, mat, vertices, triangles))
            else:
                mcount, mptr, mstride, mkind = _block(reader, definitions, shader.address, kind, "maps")
                btag = _dependency(reader, definitions, mptr + (mcount - 1) * mstride, mkind, "map", "bitm")
                mat = {"kind": "shadow", "si": si, "shadow": get_pyramid(btag)}
                ring_parts.append((10 + si, mat, vertices, triangles))
    ring_parts.sort(key=lambda item: item[0])
    return sky_parts, ring_parts, used_bitmaps


def _sample_bilinear(img, u, v):
    h, w, _ = img.shape
    fx = (u * w - 0.5) % w
    fy = (v * h - 0.5) % h
    x0 = np.floor(fx).astype(int) % w
    y0 = np.floor(fy).astype(int) % h
    x1 = (x0 + 1) % w
    y1 = (y0 + 1) % h
    wx = (fx - np.floor(fx))[:, None]
    wy = (fy - np.floor(fy))[:, None]
    return ((img[y0, x0] * (1.0 - wx) + img[y0, x1] * wx) * (1.0 - wy)
            + (img[y1, x0] * (1.0 - wx) + img[y1, x1] * wx) * wy)


def _sample_cubemap(faces, dirs):
    ax, ay, az = np.abs(dirs[:, 0]), np.abs(dirs[:, 1]), np.abs(dirs[:, 2])
    out = np.zeros((len(dirs), 3), dtype=np.float32)
    mx = (ax >= ay) & (ax >= az)
    my = (~mx) & (ay >= az)
    mz = (~mx) & (~my)
    specs = (
        (mx & (dirs[:, 0] >= 0.0), 0, lambda d: (-d[:, 1] / d[:, 0] * 0.5 + 0.5, -d[:, 2] / d[:, 0] * 0.5 + 0.5)),
        (mx & (dirs[:, 0] < 0.0), 1, lambda d: (d[:, 1] / -d[:, 0] * 0.5 + 0.5, -d[:, 2] / -d[:, 0] * 0.5 + 0.5)),
        (my & (dirs[:, 1] >= 0.0), 2, lambda d: (d[:, 0] / d[:, 1] * 0.5 + 0.5, -d[:, 2] / d[:, 1] * 0.5 + 0.5)),
        (my & (dirs[:, 1] < 0.0), 3, lambda d: (-d[:, 0] / -d[:, 1] * 0.5 + 0.5, -d[:, 2] / -d[:, 1] * 0.5 + 0.5)),
        (mz & (dirs[:, 2] >= 0.0), 4, lambda d: (d[:, 0] / d[:, 2] * 0.5 + 0.5, d[:, 1] / d[:, 2] * 0.5 + 0.5)),
        (mz & (dirs[:, 2] < 0.0), 5, lambda d: (d[:, 0] / -d[:, 2] * 0.5 + 0.5, -d[:, 1] / -d[:, 2] * 0.5 + 0.5)),
    )
    for mask, fi, uv_fn in specs:
        if mask.any():
            u, v = uv_fn(dirs[mask])
            out[mask] = _sample_bilinear(faces[fi], np.clip(u, 0.0, 0.999), np.clip(v, 0.0, 0.999))[:, :3]
    return out


def _clip_near(triangle, near=0.05):
    polygon = []
    for a, b in ((triangle[0], triangle[1]), (triangle[1], triangle[2]), (triangle[2], triangle[0])):
        if a[0] >= near:
            polygon.append(a)
        if (a[0] >= near) != (b[0] >= near):
            polygon.append(a + (b - a) * ((near - a[0]) / (b[0] - a[0])))
    for i in range(1, len(polygon) - 1):
        yield np.array((polygon[0], polygon[i], polygon[i + 1]))


def _render_frame(sky_parts, ring_parts, ambient, lights, cam_pos, basis, fov):
    w, h = WIDTH * SUPERSAMPLE, HEIGHT * SUPERSAMPLE
    image = np.zeros((h, w, 3), dtype=np.float32)
    depth = np.zeros((h, w), dtype=np.float64)
    inner_mask = np.zeros((h, w), dtype=bool)
    focal = w / (2.0 * math.tan(fov / 2.0))

    def draw_sky_tri(tri, si, blend, maps):
        inv_z = 1.0 / tri[:, 0]
        sx = w / 2.0 - tri[:, 1] * focal * inv_z
        sy = h / 2.0 - tri[:, 2] * focal * inv_z
        left, right = max(0, math.floor(min(sx))), min(w, math.ceil(max(sx)))
        top, bottom = max(0, math.floor(min(sy))), min(h, math.ceil(max(sy)))
        if left >= right or top >= bottom:
            return
        det = (sy[1] - sy[2]) * (sx[0] - sx[2]) + (sx[2] - sx[1]) * (sy[0] - sy[2])
        if abs(det) < 1e-7:
            return
        y, x = np.ogrid[top:bottom, left:right]
        x, y = x + 0.5 - sx[2], y + 0.5 - sy[2]
        a = ((sy[1] - sy[2]) * x + (sx[2] - sx[1]) * y) / det
        b = ((sy[2] - sy[0]) * x + (sx[0] - sx[2]) * y) / det
        c = 1.0 - a - b
        vis = (a >= -1e-6) & (b >= -1e-6) & (c >= -1e-6)
        if not vis.any():
            return
        z = a * inv_z[0] + b * inv_z[1] + c * inv_z[2]
        weights = np.array([a[vis], b[vis], c[vis]]) * inv_z[:, None]
        uv = (tri[:, 3:5].T @ weights) / z[vis]
        u, v = uv[0], uv[1]
        surf = image[top:bottom, left:right]
        if si == 0 and len(maps) >= 3:
            sm_py, sm_u, sm_v = maps[0]
            st_py, st_u, st_v = maps[1]
            sp_py, sp_u, sp_v = maps[2]
            space = _sample_bilinear(sp_py[0], u * sp_u, v * sp_v)[:, :3]
            stars = _sample_bilinear(st_py[0], u * st_u, v * st_v)[:, :3]
            smask = _sample_bilinear(sm_py[0], u * sm_u, v * sm_v)[:, :3]
            surf[vis] = np.clip(space + stars * smask * 1.35, 0.0, 1.0)
        else:
            py, mu, mv = maps[-1]
            tex = _sample_bilinear(py[0], u * mu, v * mv)
            if blend == 3:
                surf[vis] = np.clip(surf[vis] + tex[:, :3] * 0.85, 0.0, 1.0)
            else:
                alpha = tex[:, 3:4]
                surf[vis] = surf[vis] * (1.0 - alpha) + tex[:, :3] * alpha

    def draw_ring_tri(tri, wpos, mat):
        inv_z = 1.0 / tri[:, 0]
        sx = w / 2.0 - tri[:, 1] * focal * inv_z
        sy = h / 2.0 - tri[:, 2] * focal * inv_z
        left, right = max(0, math.floor(min(sx))), min(w, math.ceil(max(sx)))
        top, bottom = max(0, math.floor(min(sy))), min(h, math.ceil(max(sy)))
        if left >= right or top >= bottom:
            return
        det = (sy[1] - sy[2]) * (sx[0] - sx[2]) + (sx[2] - sx[1]) * (sy[0] - sy[2])
        if abs(det) < 1e-7:
            return
        y, x = np.ogrid[top:bottom, left:right]
        x, y = x + 0.5 - sx[2], y + 0.5 - sy[2]
        a = ((sy[1] - sy[2]) * x + (sx[2] - sx[1]) * y) / det
        b = ((sy[2] - sy[0]) * x + (sx[0] - sx[2]) * y) / det
        c = 1.0 - a - b
        z = a * inv_z[0] + b * inv_z[1] + c * inv_z[2]
        reg = depth[top:bottom, left:right]
        imask = inner_mask[top:bottom, left:right]
        vis = (a >= -1e-6) & (b >= -1e-6) & (c >= -1e-6)
        if mat["kind"] == "solid":
            vis &= (z > reg)
        else:
            vis &= imask & (np.abs(z - reg) < reg * 0.04)
        if not vis.any():
            return
        weights = np.array([a[vis], b[vis], c[vis]]) * inv_z[:, None]
        inv_sum = 1.0 / z[vis]
        uv = (tri[:, 3:5].T @ weights) * inv_sum
        u, v = uv[0], uv[1]
        surf = image[top:bottom, left:right]
        if mat["kind"] == "solid":
            base_py = mat["base"]
            multi_py = mat["multi"]
            bh, bw, _ = base_py[0].shape
            span = max(float(np.ptp(sx)), float(np.ptp(sy)), 1.0)
            tpp = max(float(np.ptp(tri[:, 3])) * bw, float(np.ptp(tri[:, 4])) * bh) / span
            lvl = min(len(base_py) - 1, max(0, int(math.log2(max(1.0, tpp)) + 0.35)))
            base = _sample_bilinear(base_py[lvl], u, v)[:, :3]
            multi = _sample_bilinear(multi_py[min(lvl, len(multi_py) - 1)], u, v)
            spec_m = multi[:, 0:1]
            illum_m = multi[:, 1:2]
            nrm = (tri[:, 5:8].T @ weights).T * inv_sum[:, None]
            nrm /= np.maximum(np.linalg.norm(nrm, axis=1, keepdims=True), 1e-6)
            wp = (wpos.T @ weights).T * inv_sum[:, None]
            vdir = cam_pos[None, :] - wp
            vdir /= np.maximum(np.linalg.norm(vdir, axis=1, keepdims=True), 1e-6)
            lit = np.broadcast_to(ambient * 1.4, (len(nrm), 3)).copy()
            for ldir, lcol in lights:
                ndotl = np.clip(nrm @ ldir, 0.0, 1.0)[:, None]
                lit += ndotl * lcol[None, :]
            lit = np.clip(lit + illum_m * 0.95, 0.0, 1.35)
            ndotv = np.clip(np.sum(nrm * vdir, axis=1, keepdims=True), 0.0, 1.0)
            rvec = 2.0 * ndotv * nrm - vdir
            env = _sample_cubemap(mat["cube"], rvec)
            tint = mat["para"][None, :] * ndotv + mat["perp"][None, :] * (1.0 - ndotv)
            refl_gain = 0.35 if mat["si"] == 0 else 0.65
            surf[vis] = np.clip(base * lit + env * spec_m * tint * refl_gain, 0.0, 1.0)
            reg[vis] = z[vis]
            imask[vis] = (mat["si"] == 0)
        else:
            shadow = _sample_bilinear(mat["shadow"][0], u, v)[:, :3]
            surf[vis] = np.clip(surf[vis] * shadow, 0.0, 1.0)

    sky_near = 100.0
    for _, si, blend, maps, vertices, triangles in sky_parts:
        view = vertices.copy()
        view[:, :3] = vertices[:, :3] @ basis
        for tri in view[triangles]:
            if min(tri[:, 0]) >= sky_near:
                draw_sky_tri(tri, si, blend, maps)
            elif max(tri[:, 0]) >= sky_near:
                for clipped in _clip_near(tri, near=sky_near):
                    draw_sky_tri(clipped, si, blend, maps)

    for _, mat, vertices, triangles in ring_parts:
        view = vertices.copy()
        view[:, :3] = (view[:, :3] - cam_pos) @ basis
        for tri_idx in triangles:
            tri = view[tri_idx]
            wpos = vertices[tri_idx, :3]
            if min(tri[:, 0]) >= 0.05:
                draw_ring_tri(tri, wpos, mat)
            elif max(tri[:, 0]) >= 0.05:
                ext = np.column_stack((tri, wpos))
                for clipped in _clip_near(ext):
                    draw_ring_tri(clipped[:, :8], clipped[:, 8:11], mat)

    out = Image.fromarray(np.clip(image * 255.0, 0.0, 255.0).astype(np.uint8))
    if SUPERSAMPLE > 1:
        out = out.resize((WIDTH, HEIGHT), Image.Resampling.LANCZOS)
    return out


def _runs(pixels):
    result = bytearray()
    at = 0
    total = len(pixels)
    while at < total:
        end = at + 1
        limit = min(total, at + 128)
        p0 = pixels[at]
        while end < limit and pixels[end] == p0:
            end += 1
        if end - at >= 3:
            result.extend((127 + end - at, p0))
        else:
            while end < limit:
                if end + 2 < total and pixels[end] == pixels[end + 1] == pixels[end + 2]:
                    break
                end += 1
            result.append(end - at - 1)
            result.extend(pixels[at:end])
        at = end
    return bytes(result)


def _encode_frame(image, *, quant_colors=QUANT_COLORS, dark_floor=16, rle_merge_dist=0):
    arr = np.asarray(image, dtype=np.uint8)
    arr5 = (arr >> 3) << 3
    if dark_floor > 0:
        dim = (arr[:, :, 0] < dark_floor) & (arr[:, :, 1] < dark_floor) & (arr[:, :, 2] < dark_floor)
        arr5[dim] = 0
    indexed = Image.fromarray(arr5).quantize(colors=quant_colors, method=Image.Quantize.FASTOCTREE,
                                             dither=Image.Dither.NONE)
    raw_pal = indexed.getpalette() or []
    words = []
    for i in range(PALETTE_COLORS):
        off = i * 3
        if off + 2 < len(raw_pal) and i < quant_colors:
            words.append(0x8000 | (raw_pal[off] >> 3) | ((raw_pal[off + 1] >> 3) << 5) | ((raw_pal[off + 2] >> 3) << 10))
        else:
            words.append(0x8000)

    # Collapse duplicate RGB555 palette indices so identical colors form clean RLE runs.
    first = {}
    lut = bytearray(PALETTE_COLORS)
    for idx, word in enumerate(words):
        if word not in first:
            first[word] = idx
        lut[idx] = first[word]

    grid = np.frombuffer(indexed.tobytes(), dtype=np.uint8).reshape((HEIGHT, WIDTH))
    grid = np.asarray(lut, dtype=np.uint8)[grid]

    # Optional gentle single-pixel horizontal bridge only between colors <= rle_merge_dist 5-bit steps apart.
    if rle_merge_dist > 0:
        pal_rgb = np.array([(w & 31, (w >> 5) & 31, (w >> 10) & 31) for w in words], dtype=np.int16)
        left = grid[:, :-2]
        mid = grid[:, 1:-1]
        right = grid[:, 2:]
        flanked = (left == right) & (mid != left)
        if flanked.any():
            diff = np.max(np.abs(pal_rgb[mid] - pal_rgb[left]), axis=2)
            bridge = flanked & (diff <= rle_merge_dist)
            grid = grid.copy()
            grid[:, 1:-1][bridge] = left[bridge]

    payload = struct.pack(f">{PALETTE_COLORS}H", *words) + _runs(grid.tobytes())
    if len(payload) > FRAME_SCRATCH_LIMIT - 8:
        raise SourceError("CAPACITY", f"Title frame exceeds scratch limit ({len(payload)} bytes)")
    return payload


def bake_title_scene(reader, definitions, palette, budget, *, preview=None):
    """Return a sector-loadable RGB555 animation bank and its source bindings."""
    scenario = _tag(reader, "scnr", "levels\\ui\\ui")
    position, rotation = _placement(reader, definitions, scenario)
    tags = [_tag(reader, "mode", name) for name in (SKY, RING)]
    models = extract_models(reader, definitions, model_datums=[t.datum for t in tags])["models"]
    sky_model, ring_model = models
    ambient, lights = _sky_lighting(reader, definitions)
    sky_parts, ring_parts, bitmaps = _load_scene_parts(
        reader, definitions, palette, sky_model, ring_model, position, _rotation(*rotation), budget
    )
    waypoints = _cameras(reader, definitions, scenario)
    orbit = _smooth_orbit(waypoints, TOTAL_FRAMES)

    images = []
    for index, (cam_pos, basis, fov) in enumerate(orbit):
        budget.check(stage="bake-title-scene", frames_done=index, frames_total=TOTAL_FRAMES)
        image = _render_frame(sky_parts, ring_parts, ambient, lights, cam_pos, basis, fov)
        if preview and (index % max(1, TOTAL_FRAMES // len(CAMERA_ORDER)) == 0):
            preview(index, image)
        images.append(image)

    # Encode within the worst-case Low WRAM + SCSP spill budget (<= 884 KiB),
    # escalating only minimal RLE cleanup while preserving full color depth and 144 frames.
    header_bytes = 16 + 4 * (len(images) + 1)
    profiles = (
        (56, 16, 0),
        (52, 16, 1),
        (56, 20, 2),
        (48, 20, 2),
        (40, 20, 2),
    )
    frames = None
    for qcolors, dfloor, rdist in profiles:
        encoded = [_encode_frame(im, quant_colors=qcolors, dark_floor=dfloor, rle_merge_dist=rdist)
                   for im in images]
        total_bytes = header_bytes + sum(len(f) for f in encoded)
        if total_bytes <= RING_LIMIT:
            frames = encoded
            break
    if frames is None:
        raise SourceError("CAPACITY", f"Title animation exceeds {RING_LIMIT} B Saturn RAM budget")

    cursor = header_bytes
    offsets = [cursor]
    for frame in frames:
        cursor += len(frame)
        offsets.append(cursor)
    bank = (struct.pack(">4s6H", b"HCRG", 1, WIDTH, HEIGHT, len(frames), FRAME_FIELDS, PALETTE_COLORS)
            + struct.pack(f">{len(offsets)}I", *offsets) + b"".join(frames))
    return bank, {"sha256": _sha(bank), "bytes": len(bank), "frames": len(frames),
                  "resolution": [WIDTH, HEIGHT], "fields_per_frame": FRAME_FIELDS,
                  "camera_order": list(CAMERA_ORDER), "scenario_datum": scenario.datum,
                  "geometry": {m["name"]: m["geometry_payload_sequence_sha256"] for m in models},
                  "bitmaps": bitmaps,
                  "limits": ["Baked source geometry, shaders, lighting, and smooth periodic orbit.",
                             "64-color RGB555 RLE bank sized for Saturn work and sound RAM residency."]}

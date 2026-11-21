"""Bake the original Xbox title scene for playback from Saturn work RAM."""

import math
import struct

import numpy as np
from PIL import Image

from .cache_reader import SourceError
from .menu_runtime import _dependency, _field, _sha, _tag
from .source_bitmaps import PixelLimits, bitmap_records, decode_image
from .source_models import extract_models
from .source_world import _block


WIDTH, HEIGHT = 160, 112
PALETTE_COLORS = 64
FRAME_FIELDS = 9
FRAMES_PER_LEG = 8
RING_LIMIT = 1 << 20
CAMERA_ORDER = ("uicam", *(f"point_{i}" for i in range(2, 12)))
RING = "scenery\\halo\\halo"
SKY = "sky\\sky_ui\\sky_ui"


def _float_field(reader, definitions, address, kind, field, count):
    return struct.unpack("<" + "f" * count, _field(reader, definitions, address, kind, field))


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
    return (_float_field(reader, definitions, at, kind, "position", 3),
            _float_field(reader, definitions, at, kind, "rotation", 3))


def _cameras(reader, definitions, scenario):
    count, pointer, stride, kind = _block(reader, definitions, scenario.address, "Scenario", "cutscene camera points")
    if not 0 < count <= 32:
        raise SourceError("INTEGRITY", "Title camera inventory exceeds bounds")
    cameras = {}
    for i in range(count):
        address = pointer + i * stride
        name = _field(reader, definitions, address, kind, "name").split(b"\0", 1)[0].decode("ascii")
        cameras[name] = np.array([*_float_field(reader, definitions, address, kind, "position", 3),
                                  *_float_field(reader, definitions, address, kind, "orientation", 3),
                                  *_float_field(reader, definitions, address, kind, "field of view", 1)])
    if not set(CAMERA_ORDER) <= cameras.keys() or not all(np.isfinite(p).all() for p in cameras.values()):
        raise SourceError("INTEGRITY", "Original title camera is missing or invalid")
    return [cameras[name] for name in CAMERA_ORDER]


def _rotation(yaw, pitch, roll):
    cy, sy = math.cos(yaw), math.sin(yaw)
    cp, sp = math.cos(pitch), math.sin(pitch)
    cr, sr = math.cos(roll), math.sin(roll)
    return np.array(((cy * cp, -sy * cr - cy * sp * sr, sy * sr - cy * sp * cr),
                     (sy * cp, cy * cr - sy * sp * sr, -cy * sr - sy * sp * cr),
                     (sp, cp * sr, cp * cr)))


def _bitmap(reader, definitions, tag, palette, budget):
    record = bitmap_records(reader, definitions, tag, limits=PixelLimits())[0]
    bitmap = decode_image(reader, tag, record, limits=PixelLimits(), palette=palette,
                          cancel=lambda: (budget.check(), False)[1])
    image = Image.frombytes("RGBA", (bitmap.width, bitmap.height), bitmap.rgba)
    levels = [np.asarray(image)]
    while min(image.size) > 1:
        image = image.resize((image.width // 2, image.height // 2), Image.Resampling.BOX)
        levels.append(np.asarray(image))
    return levels


def _parts(reader, definitions, palette, model, position, rotation, budget):
    values = model["data"]["values"]
    scales = values["base map u scale"], values["base map v scale"]
    for geometry in values["geometries"]:
        for part in geometry["values"]["parts"]:
            index = part["values"]["shader index"]
            shader = reader.tag(values["shaders"][index]["values"]["shader"]["datum"])
            if model["name"] == RING and index < 2:
                texture = _dependency(reader, definitions, shader.address, "ShaderModel", "base map", "bitm")
                mode = "solid"
            elif model["name"] == SKY:
                kind = definitions.fourcc_struct(shader.group)
                count, pointer, stride, item = _block(reader, definitions, shader.address, kind, "maps")
                texture = _dependency(reader, definitions, pointer + (count - 1) * stride, item, "map", "bitm")
                mode = "sky" if index == 0 else "add"
            else:
                continue
            texels = _bitmap(reader, definitions, texture, palette, budget)
            payload = part["payload"]
            xyz = np.array([v["position"] for v in payload["vertices"]]) @ rotation.T + position
            uv = np.array([v["uv"] for v in payload["vertices"]]) * scales
            vertices = np.column_stack((xyz, uv))
            strip = payload["indices"]
            triangles = np.array([(a, b, c) for a, b, c in zip(strip, strip[1:], strip[2:])
                                  if a != b and b != c and a != c])
            yield vertices, triangles, texels, mode, texture.name


def _clip_near(triangle):
    near = 0.05
    polygon = []
    for a, b in zip(triangle, (triangle[1], triangle[2], triangle[0])):
        if a[0] >= near:
            polygon.append(a)
        if (a[0] >= near) != (b[0] >= near):
            polygon.append(a + (b - a) * ((near - a[0]) / (b[0] - a[0])))
    for i in range(1, len(polygon) - 1):
        yield np.array((polygon[0], polygon[i], polygon[i + 1]))


def _triangle(image, depth, tri, focal, texture, mode):
    inv_z = 1 / tri[:, 0]
    sx = WIDTH / 2 - tri[:, 1] * focal * inv_z
    sy = HEIGHT / 2 - tri[:, 2] * focal * inv_z
    left, right = max(0, math.floor(min(sx))), min(WIDTH, math.ceil(max(sx)))
    top, bottom = max(0, math.floor(min(sy))), min(HEIGHT, math.ceil(max(sy)))
    if left >= right or top >= bottom:
        return
    determinant = (sy[1] - sy[2]) * (sx[0] - sx[2]) + (sx[2] - sx[1]) * (sy[0] - sy[2])
    if abs(determinant) < 1e-7:
        return
    y, x = np.ogrid[top:bottom, left:right]
    x, y = x + .5 - sx[2], y + .5 - sy[2]
    a = ((sy[1] - sy[2]) * x + (sx[2] - sx[1]) * y) / determinant
    b = ((sy[2] - sy[0]) * x + (sx[0] - sx[2]) * y) / determinant
    c = 1 - a - b
    z = a * inv_z[0] + b * inv_z[1] + c * inv_z[2]
    region = depth[top:bottom, left:right]
    visible = (a >= -1e-7) & (b >= -1e-7) & (c >= -1e-7)
    if mode == "solid":
        visible &= z > region
    if not visible.any():
        return
    weights = np.array([a[visible], b[visible], c[visible]]) * inv_z[:, None]
    uv = tri[:, 3:].T @ weights / z[visible]
    if mode == "solid":
        h, w, _ = texture[0].shape
        span = max(np.ptp(sx), np.ptp(sy), 1)
        texels_per_pixel = max(np.ptp(tri[:, 3]) * w, np.ptp(tri[:, 4]) * h) / span
        level = min(len(texture) - 1, max(0, int(math.log2(max(1, texels_per_pixel)))))
    else:
        level = 0
    mip = texture[level]
    h, w, _ = mip.shape
    u, v = np.floor(uv * [[w], [h]]).astype(int)
    texels = mip[v % h, u % w]
    surface = image[top:bottom, left:right]
    if mode == "add":
        surface[visible] = np.minimum(255, surface[visible] + texels[:, :3] * (texels[:, 3:4] / 255))
    else:
        surface[visible] = texels[:, :3]
    if mode == "solid":
        region[visible] = z[visible]


def _render(parts, camera):
    image = np.zeros((HEIGHT, WIDTH, 3), dtype=np.uint8)
    depth = np.zeros((HEIGHT, WIDTH))
    basis = _rotation(*camera[3:6])
    focal = WIDTH / (2 * math.tan(camera[6] / 2))
    for vertices, triangles, texture, mode, _ in parts:
        view = vertices.copy()
        view[:, :3] = (view[:, :3] - camera[:3]) @ basis
        for tri in view[triangles]:
            if min(tri[:, 0]) >= .05:
                _triangle(image, depth, tri, focal, texture, mode)
            elif max(tri[:, 0]) >= .05:
                for clipped in _clip_near(tri):
                    _triangle(image, depth, clipped, focal, texture, mode)
    return Image.fromarray(image)


def _runs(pixels):
    result = bytearray()
    at = 0
    while at < len(pixels):
        end = at + 1
        while end < min(len(pixels), at + 128) and pixels[end] == pixels[at]:
            end += 1
        if end - at >= 3:
            result.extend((127 + end - at, pixels[at]))
        else:
            while end < min(len(pixels), at + 128):
                if pixels[end:end+3] == bytes((pixels[end],)) * 3:
                    break
                end += 1
            result.append(end - at - 1)
            result.extend(pixels[at:end])
        at = end
    return bytes(result)


def _frame(image):
    indexed = image.quantize(colors=PALETTE_COLORS, dither=Image.Dither.NONE)
    colors = indexed.getpalette()
    words = [0x8000 | (colors[i] >> 3) | ((colors[i+1] >> 3) << 5) | ((colors[i+2] >> 3) << 10)
             for i in range(0, PALETTE_COLORS * 3, 3)]
    return struct.pack(f">{PALETTE_COLORS}H", *words) + _runs(indexed.tobytes())


def bake_title_scene(reader, definitions, palette, budget, *, preview=None):
    """Return a sector-loadable RGB555 animation bank and its source bindings."""
    scenario = _tag(reader, "scnr", "levels\\ui\\ui")
    position, rotation = _placement(reader, definitions, scenario)
    tags = [_tag(reader, "mode", name) for name in (SKY, RING)]
    models = extract_models(reader, definitions, model_datums=[t.datum for t in tags])["models"]
    sky, ring = models
    parts = list(_parts(reader, definitions, palette, sky, np.zeros(3), np.eye(3), budget))
    parts.sort(key=lambda part: part[3] != "sky")
    parts.extend(_parts(reader, definitions, palette, ring, position, _rotation(*rotation), budget))
    cameras = _cameras(reader, definitions, scenario)
    frames = []
    for leg, start in enumerate(cameras):
        stop = cameras[(leg + 1) % len(cameras)]
        for frame in range(FRAMES_PER_LEG):
            budget.check(stage="bake-title-scene", frames_done=len(frames),
                         frames_total=len(cameras) * FRAMES_PER_LEG)
            t = frame / FRAMES_PER_LEG
            image = _render(parts, start + (stop - start) * (t * t * (3 - 2 * t)))
            if preview and frame == 0:
                preview(leg, image)
            frames.append(_frame(image))
    cursor = 16 + 4 * (len(frames) + 1)
    offsets = [cursor]
    for frame in frames:
        cursor += len(frame)
        offsets.append(cursor)
    if cursor > RING_LIMIT:
        raise SourceError("CAPACITY", f"Title animation requires {cursor} bytes of work RAM")
    bank = (struct.pack(">4s6H", b"HCRG", 1, WIDTH, HEIGHT, len(frames), FRAME_FIELDS, PALETTE_COLORS)
            + struct.pack(f">{len(offsets)}I", *offsets) + b"".join(frames))
    return bank, {"sha256": _sha(bank), "bytes": len(bank), "frames": len(frames),
                  "resolution": [WIDTH, HEIGHT], "fields_per_frame": FRAME_FIELDS,
                  "camera_order": list(CAMERA_ORDER), "scenario_datum": scenario.datum,
                  "geometry": {m["name"]: m["geometry_payload_sequence_sha256"] for m in models},
                  "bitmaps": [part[-1] for part in parts],
                  "limits": ["Baked source geometry and base textures with an adapted orbit cadence.",
                             "Exact retail camera interpolation, lighting and shader effects are pending."]}

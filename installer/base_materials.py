"""Private lighting cook only. Project fixed additive signs and tint matching base lamps.

The positions, bitmaps, dimensions and blend are from the original scenario and
decal tags. Projection uses the BSP receiver's plane and upright axis snap. Lamp
tint is a Saturn approximation. The tag's radiosity power is not a screen gain.
"""
from collections import Counter
import math
from pathlib import Path
import struct

import numpy as np

from . import render_runtime as rr
from .cache_reader import SourceError
from .source_bitmaps import PixelLimits, bitmap_records, decode_image
from .source_surface_cache import decode_clut4, encode_clut4
from .source_world import fields


_LAMPS = {r"levels\test\bloodgulch\shaders\bloodgulch light " + color
          for color in ("blue", "red", "yellow")}
_SIZE = dict(width=rr.WIDTH, height=rr.HEIGHT)
_LIMITS = PixelLimits(dimension=256, images=1)


def _check(condition, message):
    if not condition:
        raise SourceError("INTEGRITY", message)


def _read(reader, address, layout, name, fmt):
    spec = struct.Struct("<" + fmt)
    return spec.unpack(reader.read(address + layout[name][0], spec.size))


def _rgb(color):
    return tuple(rr._expand5((color >> shift) & 31) for shift in (0, 5, 10))


def _tint(patch, tint):
    """Change only RGB555 lookup colors, retaining both reserved entries and all indices."""
    _check(len(tint) == 3 and all(0 <= x <= 1 for x in tint), "Invalid panel tint")
    if not any(tint):
        return patch
    table = struct.unpack_from(">16H", patch)
    result = [rr._nearest555(tuple(round(v * scale) for v, scale in zip(_rgb(c), tint)))
              if c else 0 for c in table]
    return struct.pack(">16H", *result) + patch[32:]


def _panel_pass(reader, definitions, world, planes, starts, refs, patches, counts):
    lamps = {}
    for bi, bsp in enumerate(world["bsps"]):
        for m in bsp["materials"]:
            shader = reader.tag(m["shader_datum"])
            if not shader or shader.name not in _LAMPS:
                continue
            _check(shader.group_name in ("sotr", "schi"), "Unexpected base lamp class")
            start = starts[bi] + m["first_surface"]
            ids = lamps.setdefault(shader.datum, Counter())
            ids.update(p for p in refs[start:start + m["surface_count"]] if p != rr.NO_PATCH)

    def mean(ids):
        pixels = [p for idx, n in ids.items() for p in decode_clut4(patches[idx], **_SIZE) if p
                  for _ in range(n)]
        return [round(sum((c >> s) & 31 for c in pixels) / len(pixels), 3) for s in (0, 5, 10)]

    report = []
    for datum, ids in lamps.items():
        if not ids:
            continue
        shader = reader.tag(datum)
        layout = fields(definitions, definitions.fourcc_struct(shader.group))
        tint = _read(reader, shader.address, layout, "tint color", "3f")
        blend, = _read(reader, shader.address, layout, "framebuffer blend function", "H")
        for key in ("extra layers", "stages", "maps"):
            if key in layout:
                offset, field = layout[key]
                n, at = reader.block(shader.address + offset, definitions.size(field.struct))
                _check(n == int(key == "maps"), "Unqualified lamp stages")
        bitmap, = _read(reader, at, fields(definitions, field.struct), "map", "12xI")
        _check(blend == 3 and (bitmap, 0) in planes, "Unqualified additive lamp")
        _check(all(counts[p] == n for p, n in ids.items()), "Lamp patch shared with another shader")
        before = mean(ids)
        for pid in ids:
            patches[pid] = _tint(patches[pid], tint)
        report.append(dict(shader=shader.name, datum=datum, bitmap=bitmap, tint=tint,
                           patches=sorted(ids), surfaces=sum(ids.values()),
                           before_rgb5=before, after_rgb5=mean(ids)))
    return report


def _signs(reader, definitions, budget):
    scenario, = (tag for tag in reader.tags if tag.group_name == "scnr")
    layout = fields(definitions, "Scenario")

    def block(name):
        offset, field = layout[name]
        stride = definitions.size(field.struct)
        count, address = reader.block(scenario.address + offset, stride, maximum=128)
        return fields(definitions, field.struct), [address + stride * i for i in range(count)]

    pf, palette = block("decal palette")
    sf, placements = block("decals")
    df = fields(definitions, "Decal")
    images, signs = {}, []
    for address in placements:
        budget.check()
        index, = _read(reader, address, sf, "decal type", "H")
        _check(index < len(palette), "Invalid decal palette index")
        datum, = _read(reader, palette[index], pf, "reference", "12xI")
        tag = reader.tag(datum)
        _check(tag and tag.group_name == "deca", "Invalid scenery decal")

        def value(name, fmt):
            return _read(reader, tag.address, df, name, fmt)

        if value("type", "H") != (3,) or value("framebuffer blend function", "H") != (3,):
            continue
        radius, upper = value("radius", "2f")
        _check(value("flags", "H") == (360,) and value("layer", "H") == (0,) and
               value("next decal in chain", "12xI") == (0xffffffff,) and
               value("intensity", "2f") == (1., 1.) and
               value("color lower bounds", "3f") == value("color upper bounds", "3f") == (1., 1., 1.) and
               0 < radius == upper <= 1, "Unsupported painted sign parameters")
        bitmap, = value("map", "12xI")
        if bitmap not in images:
            source = reader.tag(bitmap)
            _check(source is not None, "Missing painted sign image")
            record, = bitmap_records(reader, definitions, source, limits=_LIMITS)
            _check(record.type == 0, "Expected a single painted sign texture")
            image = decode_image(reader, source, record, limits=_LIMITS, cancel=budget.check)
            images[bitmap] = image
        point = _read(reader, address, sf, "position", "3f")
        _check(all(math.isfinite(x) for x in point), "Invalid sign center")
        yaw, = _read(reader, address, sf, "yaw", "b")
        signs.append(dict(datum=datum, bitmap=bitmap, position=point, radius=radius, yaw=yaw, patches=[]))
    return signs, images


def _project(xyz, sign, image):
    """Return additive RGB at the same VDP1 coordinates as the receiving patch."""
    center = sign["position"]
    delta = xyz - center
    normal = np.cross(xyz[1] - xyz[0], xyz[2] - xyz[0])
    length = np.linalg.norm(normal)
    if length < 1e-8:
        return None
    normal /= length
    # The verified placements sit 0.001 to 0.0012 world units off their
    # receiver. Limit the coplanar group to the front face, across UV seams.
    distance = delta @ normal
    if not np.all((distance > 0) & (distance < 1 / 256)):
        return None
    right = np.cross(normal, [0., 0., 1.])
    if np.linalg.norm(right) < 1e-5:
        angle = round(sign["yaw"] / 63) * math.pi / 2
        right = np.array([math.sin(angle), -math.cos(angle), 0.])
    right /= np.linalg.norm(right)
    down = np.cross(normal, right)
    uv = delta @ np.stack((right, down), axis=1) / (2 * sign["radius"])
    uv[:, 1] *= image.width / image.height
    uv += 0.5
    if np.any(uv.min(axis=0) >= 1) or np.any(uv.max(axis=0) <= 0):
        return None
    # Area sample narrow strokes, with no edge clamping or projection beyond the sign.
    samples = 4
    s = ((np.arange(rr.WIDTH * samples) + .5) / (rr.WIDTH * samples))[None, :, None]
    t = ((np.arange(rr.HEIGHT * samples) + .5) / (rr.HEIGHT * samples))[:, None, None]
    a, b, c = uv[:3]
    d = uv[3] if len(uv) == 4 else c
    st = ((1 - s) * a + s * b) * (1 - t) + ((1 - s) * d + s * c) * t
    keep = np.all((st >= 0) & (st < 1), axis=2)
    xy = (st[keep] * [image.width, image.height]).astype(int)
    data = np.frombuffer(image.rgba, dtype=np.uint8).reshape(image.height, image.width, 4)
    rgb = np.zeros((*keep.shape, 3), dtype=np.uint8)
    rgb[keep] = data[xy[:, 1], xy[:, 0], :3]
    return np.rint(rgb.reshape(rr.HEIGHT, samples, rr.WIDTH, samples, 3)
                   .mean(axis=(1, 3))).astype(int).reshape(-1, 3)


def _add(patch, overlay):
    colors = decode_clut4(patch, **_SIZE)
    result = [rr._nearest555(tuple(min(255, c + int(d)) for c, d in zip(_rgb(color), pixel)))
              if color else 0 for color, pixel in zip(colors, overlay)]
    if tuple(result) == colors:
        return patch
    return encode_clut4(result, **_SIZE)[0]


def apply_base_materials(reader, definitions, world, planes, plans, starts, refs, patches, budget):
    """Run exactly once against verified, pre-relief render patches."""
    counts = Counter(refs)
    lamps = _panel_pass(reader, definitions, world, planes, starts, refs, patches, counts)
    signs, images = _signs(reader, definitions, budget)
    evidence = dict(cooker=rr._sha(Path(__file__).read_bytes()), panel_tint_approximation=lamps,
                    signs=signs, images=[image.provenance for image in images.values()])
    if not signs:
        return evidence
    points = np.array([s["position"] for s in signs])
    reach = max(s["radius"] for s in signs) * math.sqrt(2)
    for bi, bsp in enumerate(world["bsps"]):
        plan = plans[bi]
        for m in bsp["materials"]:
            budget.check()
            shader = reader.tag(m["shader_datum"])
            if not shader or shader.group_name != "senv":
                continue
            vertices = np.array([v["position"] for v in m["vertices"]])
            for surface in range(m["first_surface"], m["first_surface"] + m["surface_count"]):
                pid = refs[starts[bi] + surface]
                if pid == rr.NO_PATCH:
                    continue
                if surface % 128 == 0:
                    budget.check()
                ids = plan.by_surface[surface].vertices if plan else bsp["surfaces"][surface]
                xyz = vertices[list(ids)]
                nearby = np.all((points >= xyz.min(0) - reach) & (points <= xyz.max(0) + reach), axis=1)
                for i in np.flatnonzero(nearby):
                    sign = signs[i]
                    rgb = _project(xyz, sign, images[sign["bitmap"]])
                    if rgb is None:
                        continue
                    patch = _add(patches[pid], rgb)
                    if patch != patches[pid]:
                        _check(counts[pid] == 1, "Painted sign shares an unrelated patch")
                        sign["patches"].append(pid)
                        patches[pid] = patch
    _check(all(s["patches"] for s in signs), "Painted sign missing from receiving patches")
    return evidence

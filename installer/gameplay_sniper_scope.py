"""Bake the original sniper display and housing materials into first-person poses."""

import hashlib
import math
import struct
from array import array

from .cache_reader import SourceError
from .source_world import fields


SNIPER = "sniper rifle"
PREFIX = "weapons\\sniper rifle\\shaders\\sniper rifle "


def _values(data, layout, spec):
    return tuple(struct.unpack_from("<" + fmt, data, layout[name][0])[0] for name, fmt in spec)


def _cube_uv(x, y, z):
    axis = max(range(3), key=(abs(x), abs(y), abs(z)).__getitem__)
    if axis == 0:
        face, u, v, scale = (0, -z, -y, x) if x > 0 else (1, z, -y, -x)
    elif axis == 1:
        face, u, v, scale = (2, x, z, y) if y > 0 else (3, x, -z, -y)
    else:
        face, u, v, scale = (4, x, -y, z) if z > 0 else (5, -x, -y, -z)
    return face, (1 + u / scale) / 2, (1 + v / scale) / 2


class SniperReflection:
    def __init__(self, base, mask, channel, cube, gain, evidence):
        self.base, self.mask, self.channel, self.cube, self.gain = base, mask, channel, cube, gain
        self.uv_scale = base.uv_scale
        self.evidence = {**base.evidence, "reflection": evidence}

    def shade(self, u, v, normal, ray):
        rgba = self.base.sample(u, v)
        if self.base.alpha_test and rgba[3] <= 127:
            return 0
        mask = self.mask.sample(u, v)[self.channel] / 255
        color = rgba[:3]
        if mask:
            squared = sum(n * n for n in normal)
            if squared < 1e-12:
                raise SourceError("INTEGRITY", "Original sniper reflection normal is degenerate")
            twice_dot = 2 * sum(r * n for r, n in zip(ray, normal)) / squared
            forward, left, up = (r - twice_dot * n for r, n in zip(ray, normal))
            face, cu, cv = _cube_uv(-left, up, forward)
            texture = self.cube[face]
            edge = .5 / texture.width
            reflected = texture.sample(max(edge, min(1 - edge, cu)), max(edge, min(1 - edge, cv)))
            color = tuple(min(255, round(b + c * g * mask)) for b, c, g in zip(color, reflected, self.gain))
        return 0x8000 | (color[0] >> 3) | (color[1] >> 3) << 5 | (color[2] >> 3) << 10


def bind_sniper_reflections(materials, texture_type, *, xbox):
    reader, definitions = materials.reader, materials.definitions
    result, textures = {}, {}
    for name in ("metal", "grip"):
        matched = [node for node in materials.nodes.values() if node["name"] == PREFIX + name]
        if len(matched) != 1 or matched[0]["class"] != "soso":
            raise SourceError("MISSING_SOURCE", "Original sniper housing material is absent or ambiguous")
        node = matched[0]
        datum, structure = node["datum"], node["structure"]
        base, unsupported = materials.shader(datum)
        if unsupported:
            raise SourceError("UNSUPPORTED_FORMAT", "Original sniper housing base is unsupported")
        layout = fields(definitions, structure)
        data = reader.read(node["address"], definitions.size(structure))
        if hashlib.sha256(data).hexdigest() != node["root_structure_sha256"]:
            raise SourceError("INTEGRITY", "Original sniper housing shader changed")
        flags, falloff, cutoff, direct, grazing = _values(data, layout, (
            ("shader model flags", "H"), ("reflection falloff distance", "f"), ("reflection cutoff distance", "f"),
            ("perpendicular brightness", "f"), ("parallel brightness", "f")))
        perpendicular, parallel = (struct.unpack_from("<3f", data, layout[field][0]) for field in
                                   ("perpendicular tint color", "parallel tint color"))
        if (flags or falloff or cutoff or direct != grazing or perpendicular != parallel
                or not all(0 <= v <= 1 for v in (direct, *perpendicular))):
            raise SourceError("UNSUPPORTED_FORMAT", "Original sniper reflection needs angle or distance shading")
        mask = materials.edges.get((datum, "/multipurpose map"))
        cube = materials.edges.get((datum, "/reflection cube map"))
        if (mask, cube) not in textures:
            image = materials.bitmap(mask)
            # The retained Xbox storage order swaps faces 1 and 2 relative to D3D.
            order = (0, 2, 1, 3, 4, 5) if xbox else range(6)
            faces = tuple(materials.bitmap_plane(cube, image_type=2, face=index) for index in order)
            if image is None or any(row is None or row[0] != row[1] for row in faces):
                raise SourceError("MISSING_SOURCE", "Original sniper reflection bitmaps are incomplete")
            textures[mask, cube] = (texture_type(*image[:3], False, base.uv_scale, {}),
                                    tuple(texture_type(*row[:3], False, (1, 1), {}) for row in faces),
                                    image[3], [row[3] for row in faces])
        mask_tex, faces, mask_sha, cube_sha = textures[mask, cube]
        channel = 0 if xbox else 2
        result[datum] = SniperReflection(base, mask_tex, channel, faces, tuple(direct * v for v in perpendicular),
            {"mask_datum": mask, "mask_rgba_sha256": mask_sha, "mask_channel": "rgb"[channel],
             "cube_datum": cube, "cube_d3d_face_rgba_sha256": cube_sha,
             "brightness": direct, "tint": perpendicular, "space": "stationary first-person camera"})
    return result


class ScopeMaterial:
    uv_scale = (1, 1)

    def __init__(self, stages, evidence):
        self.stages = stages
        self.evidence = evidence

    def color(self, u, v):
        def sample(stage):
            texture, du, dv = stage
            return texture.sample(u + du, v + dv)

        r, g, b, a = sample(self.stages[-1])
        for stage in reversed(self.stages[:-1]):
            sr, sg, sb, sa = sample(stage)
            r, g, b = min(255, r + sr), min(255, g + sg), min(255, b + sb)
            a = (sa * (255 - a) + a * a + 127) // 255
        if not a or (self.evidence["alpha_test"] and a < 128):
            return 0
        return r | g << 8 | b << 16 | a << 24


def bind_scope_materials(materials, texture_type):
    reader, definitions = materials.reader, materials.definitions
    result = {}
    for name, count in (("subscreen", 4), ("screen", 3)):
        matched = [node for node in materials.nodes.values() if node["name"] == PREFIX + name]
        if len(matched) != 1:
            raise SourceError("MISSING_SOURCE", "Original sniper display material is absent or ambiguous")
        node = matched[0]
        datum, structure = node["datum"], node["structure"]
        if node["class"] not in ("schi", "scex"):
            raise SourceError("UNSUPPORTED_FORMAT", "Original sniper screen pass uses another material type")
        prefix = "shader transparent chicago extended" if node["class"] == "scex" else "shader transparent chicago"
        layout = fields(definitions, structure)
        data = reader.read(node["address"], definitions.size(structure))
        flags, first, blend, fade, source, extra = _values(data, layout, (
            (prefix + " flags", "B"), ("first map type", "H"), ("framebuffer blend function", "H"),
            ("framebuffer fade mode", "H"), ("framebuffer fade source", "H"), ("extra layers", "I")))
        if flags != (3 if name == "subscreen" else 2) or any((first, blend, fade, source, extra)):
            raise SourceError("UNSUPPORTED_FORMAT", "Original sniper screen uses another framebuffer path")
        group = "maps 4 stage" if node["class"] == "scex" else "maps"
        offset, child = layout[group]
        stride = definitions.size(child.struct)
        rows, start = reader.block(node["address"] + offset, stride, maximum=4)
        if rows != count:
            raise SourceError("INTEGRITY", "Original sniper screen map count differs")
        stage_layout = fields(definitions, child.struct)
        stages, trace = [], []
        for index in range(rows):
            original = reader.read(start + stride * index, stride)
            map_flags, color, alpha, su, sv, u, v, rotation = _values(original, stage_layout, (
                ("flags", "H"), ("color function", "H"), ("alpha function", "H"),
                ("map u scale", "f"), ("map v scale", "f"), ("map u offset", "f"),
                ("map v offset", "f"), ("map rotation", "f")))
            if (map_flags, color, alpha, su, sv, rotation) != (0, 4, 11, 1, 1, 0) or not all(map(math.isfinite, (u, v))):
                raise SourceError("UNSUPPORTED_FORMAT", "Original sniper screen map needs another combiner")
            dependency = materials.edges.get((datum, f"/{group}[{index}]/map"))
            image = materials.bitmap(dependency)
            if image is None:
                raise SourceError("MISSING_SOURCE", "Original sniper display bitmap is absent")
            width, height, rgba, digest = image
            stages.append((texture_type(width, height, rgba, False, (su, sv), {}), u, v))
            trace.append({"bitmap":dependency, "rgba_sha256":digest,
                          "stage_shader_bytes":original.hex(), "offset":[u, v]})
        result[datum] = ScopeMaterial(tuple(stages), {
            "shader_datum":datum, "shader_sha256":node["root_structure_sha256"],
            "pass":name, "two_sided":False, "alpha_test":bool(flags & 1), "maps":trace,
        })
    return result


def paint_scope(base, triangles, raster_type):
    scope = raster_type(base.height)
    scope.depth = [z * (1 - 1e-7) for z in base.depth]
    scope.pixels = array("I", [0]) * len(base.pixels)
    for polygon, material in triangles:
        scope.triangle(polygon, material)
    changed = 0
    for index, sample in enumerate(scope.pixels):
        if not sample or not base.pixels[index]:
            continue
        alpha = sample >> 24
        prior = base.pixels[index]
        result = 0x8000
        for channel in range(3):
            q5 = channel * 5
            source = (sample >> (channel * 8)) & 255
            destination = ((prior >> q5) & 31) * 255 // 31
            mixed = (source * alpha + destination * (255 - alpha) + 127) // 255
            result |= (mixed >> 3) << q5
        if result != prior:
            base.pixels[index] = result
            changed += 1
    return changed

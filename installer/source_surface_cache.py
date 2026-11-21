"""Original-channel patch representation experiments with explicit color loss."""
from collections import Counter
from dataclasses import dataclass
from fractions import Fraction
import hashlib
import math
import struct

from .cache_reader import Budget, SourceError
from .source_world import fields


@dataclass(frozen=True)
class PatchLimits:
    surfaces: int = 100000
    bytes: int = 64 << 20
    seconds: float = 120

    def __post_init__(self):
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for v in (self.surfaces, self.bytes)) or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not math.isfinite(self.seconds) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid patch extraction limits")


def rgb555(red, green, blue):
    return 0x8000 | (red >> 3) | ((green >> 3) << 5) | ((blue >> 3) << 10)


def components(color):
    return (color & 31, (color >> 5) & 31, (color >> 10) & 31)


def distance(first, second):
    return sum((a - b) ** 2 for a, b in zip(components(first), components(second)))


def encode_clut4(colors, *, width, height, opaque_colors=14):
    """Big-endian RGB555 CLUT, then high-nibble-left texels; 0/15 reserved."""
    if not isinstance(opaque_colors, int) or isinstance(opaque_colors, bool) or not 1 <= opaque_colors <= 14 or not isinstance(width, int) or not isinstance(height, int) or not 0 < width <= 504 or width % 8 or not 0 < height <= 255 or len(colors) != width * height or any(not isinstance(c, int) or c != 0 and not 0x8000 <= c <= 0xffff for c in colors):
        raise SourceError("INVALID_ARGUMENT", "Invalid CLUT patch dimensions, palette or pixels")
    counts = Counter(c for c in colors if c)
    palette = []
    remaining = dict(counts)
    nearest = {c: 1 << 30 for c in remaining}
    while remaining and len(palette) < opaque_colors:
        selected = min(remaining, key=lambda c: (-remaining[c] * nearest[c], c))
        palette.append(selected)
        del remaining[selected]
        for color in remaining:
            nearest[color] = min(nearest[color], distance(color, selected))
    palette.sort()
    table = [0] + palette + [0] * (15 - len(palette))
    assignments = {color: min(range(1, len(palette) + 1), key=lambda i: (distance(color, table[i]), i)) for color in counts}
    indices = [assignments[c] if c else 0 for c in colors]
    pixels = bytes((indices[i] << 4) | indices[i + 1] for i in range(0, len(indices), 2))
    decoded = tuple(table[i] for i in indices)
    return struct.pack(">16H", *table) + pixels, decoded


def decode_clut4(data, *, width, height):
    if not width or width % 8 or not height or len(data) != 32 + width * height // 2:
        raise SourceError("INTEGRITY", "Invalid CLUT patch storage")
    table = struct.unpack_from(">16H", data)
    indices = tuple(index for value in data[32:] for index in (value >> 4, value & 15))
    if table[0] != 0 or table[15] != 0 or any(index == 15 or index and not table[index] & 0x8000 for index in indices):
        raise SourceError("INTEGRITY", "Reserved CLUT index or invalid RGB555 entry")
    return tuple(table[index] for index in indices)


def patch_admission(surface_patches, patches, surfaces, *, capacity_bytes, metadata_bytes_per_patch=8):
    ids = set()
    unsupported = []
    for surface in surfaces:
        if not 0 <= surface < len(surface_patches):
            raise SourceError("INTEGRITY", "Patch admission surface index is invalid")
        index = surface_patches[surface]
        if index == 65535:
            unsupported.append(surface)
        elif not 0 <= index < len(patches):
            raise SourceError("INTEGRITY", "Patch admission texture index is invalid")
        else:
            ids.add(index)
    payload = sum((len(patches[index]) + 7) // 8 * 8 for index in ids)
    return {"unique_patches": len(ids), "patch_ids": sorted(ids), "payload_bytes": payload,
            "metadata_bytes": len(ids) * metadata_bytes_per_patch, "capacity_bytes": capacity_bytes,
            "fits_payload": payload <= capacity_bytes, "unsupported_source_surfaces": unsupported,
            "qualified_final_visual": False}


def make_patch_cache(reader, definitions, bsp, rgba_lookup, *, limits, size=16, width=None, height=None, cancel=None, progress=None):
    width = size if width is None else width
    height = size if height is None else height
    if width not in (8, 16, 32) or height not in (8, 16, 32) or not 0 < len(bsp["surfaces"]) <= limits.surfaces:
        raise SourceError("CAPACITY", "Patch sample size or source surfaces exceed limits")
    budget = Budget(limits.seconds, cancel, progress)
    surface_patches = [65535] * len(bsp["surfaces"])
    patches, samples, traces = [], bytearray(), []
    patch_ids = {}
    unsupported = []
    error = {"clut4": [0, 0, 0], "rgb555": [0, 0, 0]}
    def sample(image, u, v, wrap):
        width, height, data = image
        if len(data) != width * height * 4:
            raise SourceError("INTEGRITY", "Patch source plane byte count is inconsistent")
        x, y = (u * width).__floor__(), (v * height).__floor__()
        x, y = (x % width, y % height) if wrap else (max(0, min(width - 1, x)), max(0, min(height - 1, y)))
        return data[(y * width + x) * 4:(y * width + x) * 4 + 4]
    offsets = fields(definitions, "ShaderEnvironment")
    for material in bsp["materials"]:
        shader = reader.tag(material["shader_datum"])
        if shader is None or shader.group_name != "senv":
            unsupported.append({"material": material["index"], "surfaces": material["surface_count"], "shader": material["shader_datum"], "reason": "Shader class has no qualified base/lightmap patch recipe"})
            continue
        datum = struct.unpack("<I", reader.read(shader.address + offsets["base map"][0] + 12, 4))[0]
        if datum == 0xffffffff:
            unsupported.append({"material": material["index"], "surfaces": material["surface_count"], "shader": shader.datum, "reason": "Source environment base map is absent"})
            continue
        base = rgba_lookup(datum, 0)
        flags = struct.unpack("<H", reader.read(shader.address + offsets["shader environment flags"][0], 2))[0]
        page = bsp["lightmaps"][material["lightmap"]]["bitmap_index"]
        light = rgba_lookup(bsp["lightmaps_bitmap_datum"], page) if page >= 0 else None
        if light and len(material.get("lightmap_vertices_packed", ())) != len(material["vertices"]):
            raise SourceError("NOT_READY", "Patch extraction requires the complete Xbox source lightmap UV channel")
        for surface in range(material["first_surface"], material["first_surface"] + material["surface_count"]):
            budget.check(stage="surface-patches", surface=surface, surfaces=len(surface_patches))
            indices = bsp["surfaces"][surface]
            uv = [tuple(Fraction(v) for v in material["vertices"][i]["uv"]) for i in indices]
            luv = [tuple(Fraction(v, 32767) for v in material["lightmap_vertices_packed"][i][1:]) for i in indices] if light else None
            rgba, colors = bytearray(), []
            denominator = width * height * 4
            for y in range(height):
                for x in range(width):
                    a, b = 2 * x + 1, 2 * y + 1
                    weights = ((width * 2 - a) * (height * 2 - b), a * (height * 2 - b), b * width * 2)
                    u, v = (sum(weights[i] * uv[i][axis] for i in range(3)) / denominator for axis in range(2))
                    pixel = sample(base, u, v, True)
                    rgb = list(pixel[:3])
                    if light:
                        lu, lv = (sum(weights[i] * luv[i][axis] for i in range(3)) / denominator for axis in range(2))
                        lm = sample(light, lu, lv, False)
                        rgb = [rgb[axis] * lm[axis] // 255 for axis in range(3)]
                    alpha = 0 if flags & 1 and pixel[3] == 0 else 255
                    rgba.extend((*rgb, alpha))
                    colors.append(rgb555(*rgb) if alpha else 0)
            encoded, decoded = encode_clut4(colors, width=width, height=height)
            if decode_clut4(encoded, width=width, height=height) != decoded:
                raise SourceError("INTEGRITY", "CLUT patch round trip failed")
            for kind, values in (("clut4", decoded), ("rgb555", colors)):
                for i, color in enumerate(values):
                    if not rgba[i * 4 + 3]:
                        continue
                    for axis, value in enumerate(components(color)):
                        difference = abs(((value << 3) | (value >> 2)) - rgba[i * 4 + axis])
                        error[kind][0] += difference * difference
                        error[kind][1] += difference
                        error[kind][2] = max(error[kind][2], difference)
            if encoded not in patch_ids:
                if len(patches) >= 65535:
                    raise SourceError("CAPACITY", "Patch IDs exceed the reserved uint16 inventory")
                patch_ids[encoded] = len(patches)
                patches.append(encoded)
            surface_patches[surface] = patch_ids[encoded]
            sample_offset = len(samples)
            samples.extend(rgba)
            if len(samples) + sum(map(len, patches)) > limits.bytes:
                raise SourceError("CAPACITY", "Patch retention exceeds byte limit")
            traces.append({"surface": surface, "shader": shader.datum, "base_bitmap": datum, "lightmap_bitmap": bsp["lightmaps_bitmap_datum"] if light else None,
                           "lightmap_image": page, "sample_offset": sample_offset, "sample_sha256": hashlib.sha256(rgba).hexdigest(),
                           "patch": surface_patches[surface], "patch_sha256": hashlib.sha256(encoded).hexdigest()})
    count = sum(1 for i in range(3, len(samples), 4) if samples[i]) * 3
    dimensions = {"size": size} if width == height == size else {"width": width, "height": height}
    return {"schema": "source-surface-patch-experiment-v1", **dimensions, "opaque_colors": 14, "reserved_indices": [0, 15],
            "source_sha256": reader.sha256, "surface_patches": surface_patches, "traces": traces, "unsupported_materials": unsupported,
            "color_error": {kind: {"squared_error": values[0], "absolute_error": values[1], "maximum_channel_error": values[2], "opaque_rgb_components": count} for kind, values in error.items()},
            "recipe": "Exact source-rational UV interpolation; nearest base repeat/lightmap clamp; RGB8 base*lightmap/255; zero-only source alpha cutout; RGB555; deterministic frequency-weighted farthest source-color palette, nearest assignment; no dither",
            "target_ready": False, "limitations": ["Environment base/lightmap channels only; detail/bump/reflection/fog/water/sky/objects and complete alpha/shader semantics remain unimplemented.",
                "Fixed patch sample resolution and CLUT color reduction are explicitly lossy hardware experiments, not final original-source fidelity acceptance.",
                "Target CLUT rendering, bounded cache streaming, filtering and command expansion are not qualified."]}, tuple(patches), bytes(samples)

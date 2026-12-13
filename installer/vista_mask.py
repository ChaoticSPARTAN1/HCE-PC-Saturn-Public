"""Preserve the PC Timberland alpha-tested tree silhouettes in VDP1 CLUT4 patches."""
from collections import Counter
from fractions import Fraction
import struct

from .cache_reader import SourceError
from .source_world import fields


_SHADERS = {
    "levels\\test\\timberland\\shaders\\" + name: "levels\\test\\timberland\\bitmaps\\" + name
    for name in ("timberland_treesclump_filler", "timberland_trees_filler")
}


def _require(ok, message):
    if not ok:
        raise SourceError("INTEGRITY", message)


def _mask_plane(reader, offsets, shader, planes):
    def read(key, fmt):
        return struct.unpack(fmt, reader.read(shader.address + offsets[key][0], struct.calcsize(fmt)))

    # Alpha tested, normal environment, no specular override. The color plane
    # is opaque DXT1. Its paired A8R8G8B8 bump plane owns the foliage coverage.
    _require(shader.group_name == "senv" and read("shader environment flags", "<H") == (1,)
             and read("shader environment type", "<H") == (0,)
             and read("bump map scale xy", "<2f") == (1.0, 1.0),
             "Unqualified Timberland tree shader")
    for key, suffix in (("base map", ""), ("bump map", "_bump")):
        datum, = read(key, "<12xI")
        tag = reader.tag(datum)
        plane = planes.get((datum, 0))
        _require(tag and tag.group_name == "bitm" and tag.name == _SHADERS[shader.name] + suffix
                 and plane and plane[:2] == (512, 256) and len(plane[2]) == 512 * 256 * 4,
                 "Missing or mismatched Timberland tree plane")
        alpha = bytes(plane[2][3::4])
        if not suffix:
            _require(alpha.count(255) == len(alpha), "Unexpected tree color plane alpha")
        else:
            _require(0 in alpha and 255 in alpha, "Missing tree silhouette alpha")
    return plane


def _cut_patch(patch, keep):
    """Only remove CLUT indices. Preserve the palette and already transparent texels."""
    _require(len(patch) == 96 and len(keep) == 128, "Invalid tree patch dimensions")
    result = bytearray(patch)
    for i, visible in enumerate(keep):
        if not visible:
            result[32 + i // 2] &= 0xf0 if i & 1 else 0x0f
    return bytes(result)


def apply_vista_mask(name, reader, definitions, world, planes, plans, starts, refs, patches, budget):
    """Apply before lighting, also to verified legacy banks. Reapplication is idempotent."""
    if name != "timberland":
        return {}, {}
    from . import render_runtime as rr

    offsets = fields(definitions, "ShaderEnvironment")
    bound, masks = {}, {}
    uses = Counter()
    for bi, bsp in enumerate(world["bsps"]):
        for material in bsp["materials"]:
            shader = reader.tag(material["shader_datum"])
            if not shader or shader.name not in _SHADERS:
                continue
            if shader.datum not in bound:
                bound[shader.datum] = _mask_plane(reader, offsets, shader, planes)
            plane = bound[shader.datum]
            first = material["first_surface"]
            for surface in range(first, first + material["surface_count"]):
                budget.check()
                pid = refs[starts[bi] + surface]
                if pid == rr.NO_PATCH:
                    continue
                plan = plans[bi]
                indices = plan.by_surface[surface].vertices if plan else bsp["surfaces"][surface]
                uv = [tuple(Fraction(x) for x in material["vertices"][i]["uv"]) for i in indices]
                # Same texel centers, UV order and addressing as the base color.
                # Round coverage to the nearest binary VDP1 transparency state.
                sampler = rr._quad_pixels if len(indices) == 4 else rr._pixels
                keep = bytes(pixel[3] >= 128 for pixel in sampler(plane, uv, wrap=True))
                _require(masks.setdefault(pid, keep) == keep, "Shared tree patch has incompatible masks")
                uses[pid] += 1
    _require({reader.tag(d).name for d in bound} == set(_SHADERS) and masks,
             "Missing Timberland vista surfaces")
    counts = Counter(refs)
    _require(all(uses[pid] == counts[pid] for pid in masks), "Tree patch shared with unrelated material")
    for pid, keep in masks.items():
        patches[pid] = _cut_patch(patches[pid], keep)
    packed = {str(pid): bytes(sum(bit << (7 - i) for i, bit in enumerate(keep[j:j + 8]))
                              for j in range(0, len(keep), 8)).hex() for pid, keep in masks.items()}
    stats = dict(vista_surfaces=sum(uses.values()), vista_patches=len(masks),
                 vista_cut_texels=sum(keep.count(0) for keep in masks.values()))
    return stats, packed

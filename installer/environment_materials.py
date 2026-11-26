"""Bind original map shader stages to the selected world and bitmap planes."""

import hashlib
import math
import struct

from .cache_reader import SourceError, check_span
from .source_world import fields


XBOX_ENVIRONMENT_EXECUTABLE = "4094e994243ddeae3f1b478bde6a7ee81498218ccd7c9d7bc2327db547d95aae"
XBOX_ENVIRONMENT_PROGRAMS = {
    "base_framebuffer_modulation": (0x4d5cc, 0x4d5ed),
    "base_combiner": (0x6782d, 0x67857),
    "base_fallback_binding": (0x674a2, 0x674b4),
    "base_fallback_resolver": (0x70360, 0x70423),
    "self_illumination_setup": (0x67d80, 0x67f3a),
    "self_illumination_bsp_pass": (0x44740, 0x4479f),
    "self_illumination_bsp_setup": (0x68660, 0x68755),
    "self_illumination_bsp_binding": (0x65ac0, 0x65b40),
    "self_illumination_lightmap_lookup": (0x440d3, 0x440e4),
    "self_illumination_texture_resource": (0x225c0, 0x2268a),
    "self_illumination_rgb": (0x683bd, 0x684bf),
    "self_illumination_wave": (0x68261, 0x682c6),
    "self_illumination_vertex": (0x1dcb50, 0x1dd044),
    "water_reflection_mask": (0x550c0, 0x552e6),
    "water_base_modulation": (0x552f1, 0x55426),
    "water_ripple_reflection": (0x5542d, 0x55864),
}

STAGE_FIELDS = {
    "sotr": ("maps", "stages", "extra layers"),
    "schi": ("maps", "extra layers"),
    "scex": ("maps 4 stage", "maps 2 stage", "extra layers"),
    "swat": ("ripples",),
}
WATER_SCALARS = (
    "view perpendicular brightness", "view parallel brightness", "ripple animation angle",
    "ripple animation velocity", "ripple scale", "ripple mipmap fade factor", "ripple mipmap detail bias",
)
RASTERIZER_BITMAP_FIELDS = ("distance attenuation", "vector normalization", "default 2d")


def xbox_environment_authority(executable):
    digest = hashlib.sha256(executable).hexdigest()
    if digest != XBOX_ENVIRONMENT_EXECUTABLE or not executable.startswith(b"XBEH"):
        raise SourceError("UNSUPPORTED_VERSION", "Original Xbox environment shader program differs")
    return {"sha256": digest,
            "programs": {name: {"offset": first, "bytes": end-first,
                                "sha256": hashlib.sha256(executable[first:end]).hexdigest()}
                         for name, (first, end) in XBOX_ENVIRONMENT_PROGRAMS.items()}}


def _value(reader, address, layout, name, format_string):
    wire = struct.Struct("<" + format_string)
    value = wire.unpack(reader.read(address + layout[name][0], wire.size))
    if any(isinstance(item, float) and not math.isfinite(item) for item in value):
        raise SourceError("INTEGRITY", "Nonfinite original material parameter")
    return value[0] if len(value) == 1 else list(value)


def rasterizer_bindings(reader, definitions):
    globals_tags = [tag for tag in reader.tags if tag.group_name == "matg"]
    if len(globals_tags) != 1:
        raise SourceError("INTEGRITY", "Original map rasterizer globals are absent or ambiguous")
    offset, field = fields(definitions, "Globals")["rasterizer data"]
    count, address = reader.block(globals_tags[0].address + offset, definitions.size(field.struct))
    if count != 1:
        raise SourceError("INTEGRITY", "Original rasterizer globals require one data record")
    layout = fields(definitions, field.struct)
    bindings = {}
    for name in RASTERIZER_BITMAP_FIELDS:
        datum = _value(reader, address, layout, name, "12xI")
        tag = reader.tag(datum)
        if not tag or tag.group_name != "bitm":
            raise SourceError("INTEGRITY", "Original rasterizer bitmap binding differs")
        bindings[name] = datum
    return bindings


def rasterizer_volume(reader, definitions, datum, *, budget, resource=None):
    tag = reader.tag(datum)
    offset, field = fields(definitions, "Bitmap")["bitmap data"]
    stride = definitions.size(field.struct)
    count, address = reader.block(tag.address + offset, stride)
    if count != 1 or stride != 48:
        raise SourceError("INTEGRITY", "Original distance attenuation requires one volume descriptor")
    raw = reader.read(address, stride)
    signature, width, height, depth, kind, fmt, flags, mips, at, size = struct.unpack_from(
        "<4s6H4xH2xII", raw)
    if (signature, width, height, depth, kind, mips) != (b"mtib", 32, 32, 32, 1, 5):
        raise SourceError("UNSUPPORTED_FORMAT", "Original distance attenuation volume layout differs")
    if resource is None:
        if fmt != 2 or not flags & 8 or flags & (16 | 32 | 256) or size != 37504:
            raise SourceError("UNSUPPORTED_FORMAT", "Original Xbox distance attenuation storage differs")
        check_span(at, size, len(reader.data), "distance attenuation pixels")
        tag_at, tag_size = reader.header["tag_offset"], reader.header["tag_bytes"]
        if at < 2048 or (at < tag_at+tag_size and tag_at < at+size):
            raise SourceError("INTEGRITY", "Original Xbox volume overlaps cache structure")
        pixels = reader.data[at:at+size]
    else:
        if fmt != 11 or not flags & 256 or flags & (8 | 32) or size != 149796:
            raise SourceError("UNSUPPORTED_FORMAT", "Original PC distance attenuation storage differs")
        resource.binding(tag.name + "_0", at, size)
        pixels = resource.read(at, size)
    name = f"volume-{datum:08x}-image-0000-source.bin"
    decoded_name = f"volume-{datum:08x}-image-0000-levels.bin"
    levels, linear = decode_attenuation_volume(pixels, xbox=resource is None, budget=budget)
    return {"datum": datum, "type": kind, "dimensions": [width, height, depth], "format": fmt,
            "flags": flags, "mipmaps": mips, "descriptor_sha256": hashlib.sha256(raw).hexdigest(),
            "encoded_chunk": name, "encoded_sha256": hashlib.sha256(pixels).hexdigest(),
            "scalar_chunk": decoded_name, "scalar_sha256": hashlib.sha256(linear).hexdigest(),
            "levels": levels}, ((name, pixels), (decoded_name, linear))


def decode_attenuation_volume(pixels, *, xbox, budget):
    """Preserve the original attenuation scalar at every mip and voxel."""
    if len(pixels) != (37504 if xbox else 149796):
        raise SourceError("INTEGRITY", "Original attenuation volume extent differs")
    levels, linear = [], bytearray()
    source = 0
    for mip in range(6):
        width = 32 >> mip
        count = width ** 3
        levels.append({"mip": mip, "width": width, "offset": len(linear), "bytes": count})
        if xbox:
            # X/Y/Z occupy successive bits in each three-dimensional Morton group.
            spread = [sum(((value >> bit) & 1) << (3 * bit) for bit in range(5-mip))
                      for value in range(width)]
            for z in spread:
                budget.check()
                for y in spread:
                    offset = source + ((z << 2) | (y << 1))
                    linear.extend(pixels[offset+x] for x in spread)
            source += count
        else:
            level = pixels[source:source+4*count]
            channel = level[0::4]
            if any(level[i::4] != channel for i in (1, 2, 3)):
                raise SourceError("INTEGRITY", "Original PC attenuation volume is no longer scalar")
            linear.extend(channel)
            source += 4 * count
        budget.check()
    if any(pixels[source:]):
        raise SourceError("INTEGRITY", "Original attenuation volume padding differs")
    return levels, bytes(linear)


def _illumination(reader, shader, layout):
    read = lambda name, fmt: _value(reader, shader.address, layout, name, fmt)
    bitmap = read("map", "12xI")
    if bitmap == 0xffffffff:
        return None
    return {
        "bitmap": bitmap,
        "bump_bitmap": read("bump map", "12xI"),
        "environment_flags": read("shader environment flags", "H"),
        "flags": read("self illumination flags", "H"),
        "scale": read("map scale", "f"),
        "bump_scale_xy": read("bump map scale xy", "2f"),
        "material_color": read("material color", "3f"),
        "scroll": {axis: {name: read(f"{axis} animation {name}", fmt)
                          for name, fmt in (("function", "H"), ("period", "f"), ("scale", "f"))}
                   for axis in ("u", "v")},
        "channels": {name: {"on": read(name + " on color", "3f"), "off": read(name + " off color", "3f"),
                            "function": read(name + " animation function", "H"),
                            "period": read(name + " animation period", "f"),
                            "phase": read(name + " animation phase", "f")}
                     for name in ("primary", "secondary", "plasma")},
    }


def _water(reader, shader, layout, xbox_authority):
    read = lambda name, fmt: _value(reader, shader.address, layout, name, fmt)
    water = {name: read(name, "f") for name in WATER_SCALARS} | {
        name: read(name, "3f") for name in ("view perpendicular tint color", "view parallel tint color")
    } | {name: read(name, "12xI") for name in ("base map", "reflection map", "ripple maps")} | {
        "flags": read("water flags", "H"), "ripple mipmap levels": read("ripple mipmap levels", "H")
    }
    if xbox_authority and water["flags"] == 3:
        water["original_passes"] = {
            "reflection_mask": {"blend": "alpha-replace", "address": "clamp", "filter": "linear",
                                "inputs": ["base-alpha", "view-perpendicular-brightness", "view-parallel-brightness"]},
            "base_modulation": {"blend": "destination-times-source-rgb", "address": "clamp", "filter": "linear"},
            "ripple_reflection": {"blend": "source-times-destination-alpha-plus-destination", "normal": "animated-ripple",
                                  "cube_rgb_exponents": [1, 8], "view_tint": ["perpendicular", "parallel"],
                                  "ripple_address": "repeat", "reflection_address": "clamp", "filter": "linear"},
        }
    return water


def material_inventory(reader, definitions, world, metadata, budget, *, xbox_authority=False):
    """Record ranges and original pass inputs. Runtime support is tracked separately."""
    nodes = {row["datum"]: row for row in world["tag_graph"]["nodes"]}
    bound = {row["datum"]: row for row in metadata.get("shaders", ())}
    pc_pack = metadata.get("edition") == "pc"
    edges = {}
    for edge in world["tag_graph"]["edges"]:
        edges.setdefault(edge["from"], []).append(edge)
    bitmaps = {}
    chunks = {row["name"]: row["sha256"] for row in metadata["chunks"]}
    for row in metadata["bitmaps"]:
        images = bitmaps.setdefault(row["tag_datum"], [])
        images.append({"image": row["descriptor"]["index"],
                       "planes": [{"width": plane["width"], "height": plane["height"],
                                   "face": plane["provenance"]["source_face"],
                                   "mip": plane["provenance"]["mip"], "sha256": chunks[plane["chunk"]]}
                                  for plane in row["planes"]]})
    coverage = {}
    for bsp in world["bsps"]:
        for material in bsp["materials"]:
            datum = material["shader_datum"]
            if datum != 0xffffffff:
                coverage.setdefault(datum, []).append({"bsp": bsp["index"], "material": material["index"],
                                                      "first": material["first_surface"],
                                                      "count": material["surface_count"]})
    inventory = []
    for datum, ranges in sorted(coverage.items()):
        budget.check()
        shader, node = reader.tag(datum), nodes.get(datum)
        if not shader or not node or (not pc_pack and datum not in bound) or node["class"] != shader.group_name:
            raise SourceError("INTEGRITY", "Original world material differs from its source graph")
        kind = node["structure"]
        raw = reader.read(shader.address, definitions.size(kind))
        digest = hashlib.sha256(raw).hexdigest()
        if digest != node["root_structure_sha256"] or (not pc_pack and digest != bound[datum]["source_root_sha256"]):
            raise SourceError("INTEGRITY", "Original shader bytes differ from the retained source")
        layout = fields(definitions, kind)
        row = {"datum": datum, "name": shader.name, "class": shader.group_name,
               "source_sha256": digest, "ranges": ranges}
        if shader.group_name == "senv":
            illumination = _illumination(reader, shader, layout)
            if illumination is not None:
                row["self_illumination"] = illumination
        elif shader.group_name == "swat":
            row["water"] = _water(reader, shader, layout, xbox_authority)
        stages = []
        for name in STAGE_FIELDS.get(shader.group_name, ()):
            if name not in layout:
                raise SourceError("INTEGRITY", "Shader stage layout differs")
            offset, field = layout[name]
            stride = definitions.size(field.struct)
            count, address = reader.block(shader.address+offset, stride)
            if count > 64:
                raise SourceError("CAPACITY", "Original material stage count exceeds its bound")
            if count:
                stages.append({"name": name, "count": count, "stride": stride,
                               "sha256": hashlib.sha256(reader.read(address, count*stride)).hexdigest()})
        row["stages"] = stages
        row["bitmaps"] = [{"field": edge["field"], "datum": edge["to"], "images": bitmaps[edge["to"]]}
                          for edge in edges.get(datum, ()) if edge["to"] in bitmaps]
        inventory.append(row)
    rasterizer = {}
    bindings = rasterizer_bindings(reader, definitions)
    if "rasterizer" in metadata and metadata["rasterizer"] != bindings:
        raise SourceError("INTEGRITY", "Retained rasterizer globals differ from the source")
    for name, datum in bindings.items():
        tag = reader.tag(datum)
        rasterizer[name] = {"datum": datum, "name": tag.name, "images": bitmaps.get(datum, [])}
    volume = metadata.get("distance_attenuation_volume")
    if volume:
        if (volume["datum"] != bindings["distance attenuation"] or
                chunks.get(volume["encoded_chunk"]) != volume["encoded_sha256"]):
            raise SourceError("INTEGRITY", "Retained attenuation volume differs from its binding")
        if ("scalar_chunk" in volume or "scalar_sha256" in volume) and (
                "scalar_chunk" not in volume or "scalar_sha256" not in volume or
                chunks.get(volume["scalar_chunk"]) != volume["scalar_sha256"]):
            raise SourceError("INTEGRITY", "Retained attenuation scalar volume differs from its digest")
        rasterizer["distance attenuation"]["volume"] = volume
    return inventory, rasterizer

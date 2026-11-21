"""Native retail-PC source packs with explicit geometry and resource lineage."""
from dataclasses import asdict
from fractions import Fraction
import hashlib
import json
import math
import struct

from .cache_reader import Budget, SourceError
from .environment_materials import rasterizer_bindings, rasterizer_volume
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import PixelLimits
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records, pc_image_layout
from .source_pc_world import extract_pc_world
from .source_pack import PackLimits, SourcePack, fixed
from .source_world import WorldLimits


def _vector(value):
    if not isinstance(value, (int, float)) or not math.isfinite(value):
        raise SourceError("INTEGRITY", "Invalid source normal frame")
    fraction = Fraction(value) * (1 << 30)
    numerator, denominator = fraction.numerator, fraction.denominator
    result = (abs(numerator) * 2 + denominator) // (2 * denominator)
    result = -result if numerator < 0 else result
    if not -(1 << 31) <= result < 1 << 31:
        raise SourceError("CAPACITY", "Source normal frame exceeds Q2.30")
    return result


def encode_pc_mesh(world, *, limits=PackLimits(), cancel=None, progress=None):
    if world.get("schema") != "source-world-pc-v1":
        raise SourceError("UNSUPPORTED_EDITION", "Native PC geometry snapshot required")
    budget = Budget(limits.seconds, cancel, progress)
    vertices, triangles, ranges = bytearray(), bytearray(), []
    vertex_count = triangle_count = 0
    max_position_error = max_uv_error = max_normal_error = 0.0
    for bsp in world["bsps"]:
        bases = []
        if len(bsp["surfaces"]) != len(bsp["surface_material"]):
            raise SourceError("INTEGRITY", "PC surface ownership count differs")
        for material in bsp["materials"]:
            budget.check()
            source, light = material["vertices"], material["lightmap_vertices"]
            raw = bytes.fromhex(material["uncompressed_vertices"])
            if len(light) not in (0, len(source)) or len(raw) != len(source) * 56 + len(light) * 20:
                raise SourceError("INTEGRITY", "PC canonical vertex counts differ from retained bytes")
            if vertex_count + len(source) > limits.vertices or len(vertices) + len(source) * 64 + len(triangles) > limits.bytes:
                raise SourceError("CAPACITY", "PC mesh exceeds source pack admission")
            start = vertex_count
            bases.append(start)
            for index, value in enumerate(source):
                if index % 256 == 0:
                    budget.check(stage="encode-pc-mesh", vertices_done=vertex_count)
                packed = struct.pack("<14f", *value["position"], *value["normal"],
                                     *value["binormal"], *value["tangent"], *value["uv"])
                if packed != raw[index * 56:index * 56 + 56]:
                    raise SourceError("INTEGRITY", "PC source vertices differ from retained payload")
                x,y,z = value["position"]
                position = [fixed(x,16), fixed(-z,16), fixed(y,16)]
                uv = [fixed(item) for item in value["uv"]]
                if light:
                    light_raw = struct.pack("<5f", *light[index]["normal"], *light[index]["uv"])
                    at = len(source) * 56 + index * 20
                    if light_raw != raw[at:at + 20]:
                        raise SourceError("INTEGRITY", "PC lightmap vertices differ from source bytes")
                    light_uv = [fixed(item) for item in light[index]["uv"]]
                else:
                    light_uv = [0,0]
                normal_source = [*value["normal"], *value["binormal"], *value["tangent"]]
                normal = [_vector(item) for item in normal_source]
                vertices.extend(struct.pack(">16i", *position, *uv, *light_uv, *normal))
                max_position_error = max(max_position_error, *(abs(fixed_value / 65536 / 16 - original)
                                          for fixed_value, original in zip(position,(x,-z,y))))
                max_uv_error = max(max_uv_error, *(abs(fixed_value / 65536 - original)
                                    for fixed_value, original in zip(uv,value["uv"])))
                max_normal_error = max(max_normal_error, *(abs(fixed_value / (1 << 30) - original)
                                            for fixed_value, original in zip(normal,normal_source)))
                vertex_count += 1
            ranges.append({"bsp":bsp["index"], "material":material["index"], "first_vertex":start,
                           "vertex_count":len(source), "first_surface":material["first_surface"],
                           "surface_count":material["surface_count"], "shader_datum":material["shader_datum"],
                           "lightmap_group":material["lightmap"], "has_lightmap_vertices":bool(light)})
        for index, surface in enumerate(bsp["surfaces"]):
            budget.check()
            owner = bsp["surface_material"][index]
            if not 0 <= owner < len(bsp["materials"]) or len(surface) != 3 or any(
                    not isinstance(value,int) or value < 0 or value >= len(bsp["materials"][owner]["vertices"]) for value in surface):
                raise SourceError("INTEGRITY", "PC triangle ownership/index is invalid")
            triangles.extend(struct.pack(">6I", *(value + bases[owner] for value in surface), bsp["index"], owner, index))
            triangle_count += 1
            if triangle_count > limits.triangles or len(vertices) + len(triangles) > limits.bytes:
                raise SourceError("CAPACITY", "PC triangle retention exceeds budget")
    payload = struct.pack(">4s5I", b"HCM2", 1, vertex_count, triangle_count, 64, 24) + vertices + triangles
    return bytes(payload), {"format":"HCM2", "vertices":vertex_count, "triangles":triangle_count,
        "vertex_stride":64, "triangle_stride":24, "material_ranges":ranges,
        "position_max_error_source_units":max_position_error,"uv_max_error":max_uv_error,
        "normal_frame_max_error":max_normal_error,
        "conversion":"Big endian; source winding/indices retained; position=(x,-z,y)*16 Q16.16; UV/lightmap UV Q16.16; original-axis normal frames Q2.30; ties away from zero.",
        "qualification":"Complete native PC representation; no CPU/VRAM residency or shader readiness claim."}


def prepare_pc_world_pack(reader, definitions, world, *, resource_path, expected_resource_sha256=None,
                          limits=PackLimits(), pixel_limits=PixelLimits(), palette=None, cancel=None, progress=None):
    if not isinstance(reader,PcCacheReader) or world.get("source_sha256") != reader.sha256:
        raise SourceError("INTEGRITY", "PC source pack does not match its opened cache")
    budget = Budget(limits.seconds,cancel,progress)
    def stopped():
        budget.check()
        return False
    actual = extract_pc_world(reader,definitions,limits=WorldLimits(output_bytes=limits.bytes,seconds=limits.seconds),cancel=stopped)
    serialize = lambda value: json.dumps(value,sort_keys=True,separators=(",",":"),allow_nan=False).encode()
    canonical = serialize(world)
    if serialize(actual) != canonical:
        raise SourceError("INTEGRITY", "PC canonical world differs from fresh source extraction")
    del actual
    chunks=[]
    used=0
    def add(name,payload):
        nonlocal used
        used+=len(payload)+16
        if used>limits.bytes:
            raise SourceError("CAPACITY", "PC source pack exceeds output admission")
        chunks.append((name,payload))
    mesh,mesh_info=encode_pc_mesh(world,limits=limits,cancel=stopped)
    add("mesh.bin",mesh)
    add("source-world.json",canonical)
    start,size=reader.header["tag_offset"],reader.header["tag_bytes"]
    add("source-tag-data.bin",reader.data[start:start+size])
    roots={m["shader_datum"] for bsp in world["bsps"] for m in bsp["materials"]}
    roots.update(bsp["lightmaps_bitmap_datum"] for bsp in world["bsps"])
    adjacency={}
    for edge in world["tag_graph"]["edges"]:
        adjacency.setdefault(edge["from"],set()).add(edge["to"])
    pending=list(roots)
    closure=set()
    while pending:
        budget.check()
        datum=pending.pop()
        if datum==0xffffffff or datum in closure:
            continue
        reader.tag(datum)
        closure.add(datum)
        pending.extend(adjacency.get(datum,()))
    rasterizer=rasterizer_bindings(reader,definitions)
    rasterizer_planes=set(rasterizer.values()) - {rasterizer["distance attenuation"]}
    tags=[reader.tag(datum) for datum in sorted(closure | rasterizer_planes) if reader.tag(datum).group_name=="bitm"]
    if len(tags)>limits.bitmaps:
        raise SourceError("CAPACITY", "PC bitmap closure exceeds budget")
    bitmaps=[]
    palette_retained=False
    planes=rgba_bytes=top_rgba=0
    with PcBitmapResources(resource_path,expected_sha256=expected_resource_sha256,cancel=stopped) as resources:
        volume,volume_payloads=rasterizer_volume(reader,definitions,rasterizer["distance attenuation"],
                                                 budget=budget,resource=resources)
        for payload in volume_payloads:
            add(*payload)
        for tag in tags:
            for record in pc_bitmap_records(reader,definitions,tag,resources,limits=pixel_limits):
                budget.check(stage="pack-pc-bitmaps",tag=tag.name,image=record.index)
                if record.format==17 and not palette_retained:
                    if palette is None:
                        raise SourceError("MISSING_SOURCE", "PC P8 bitmap requires the reviewed format palette")
                    add("palette-argb.bin",palette)
                    palette_retained=True
                stem="bitmap-%08x-image-%04u"%(tag.datum,record.index)
                encoded=resources.read(record.offset,record.size) if record.external else reader.data[record.offset:record.offset+record.size]
                add(stem+"-source.bin",encoded)
                layout=pc_image_layout(record,limits=pixel_limits)
                row={"tag_datum":tag.datum,"tag_path":tag.name,"descriptor":asdict(record),"layout":layout,
                     "encoded_chunk":stem+"-source.bin","encoded_sha256":hashlib.sha256(encoded).hexdigest(),"planes":[]}
                for face in range(layout["faces"]):
                    for level in layout["levels"]:
                        image=decode_pc_image(reader,tag,record,resources,limits=pixel_limits,face=face,mip=level["mip"],palette=palette,cancel=stopped)
                        name=stem+"-face-%u-mip-%u.rgba"%(face,level["mip"])
                        add(name,image.rgba)
                        row["planes"].append({"chunk":name,"width":image.width,"height":image.height,"provenance":image.provenance})
                        planes+=1
                        rgba_bytes+=len(image.rgba)
                        if level["mip"]==0:
                            top_rgba+=len(image.rgba)
                bitmaps.append(row)
    if not resources.verified_complete:
        raise SourceError("INTEGRITY", "PC resource verification did not complete")
    metadata={"schema":"source-pack-v1","edition":"pc","source_sha256":reader.sha256,
        "resource_sha256":resources.sha256,"resource_before_after_verified":True,
        "layout_reader_sha256":definitions.reader_sha256,"layout_manifest_sha256":definitions.source_manifest_sha256,
        "mesh":mesh_info,"bitmaps":bitmaps,"rasterizer":rasterizer,
        "distance_attenuation_volume":volume,
        "counts":{"bitmap_tags":len(tags),"bitmap_images":len(bitmaps),
            "decoded_planes":planes,"rgba_bytes":rgba_bytes,"top_level_rgba_bytes":top_rgba},
        "target_ready":False,"source_channels_decoded":True,
        "qualification":"Native PC complete source BSP and shader/lightmap bitmap closure; no source normalization, shader evaluation or visual/runtime readiness claim.",
        "static_texture_preflight":{"top_level_rgb16_bytes":top_rgba//2,"raw_vdp1_vram_bytes":512<<10,
            "fits_without_commands_or_tables":top_rgba//2<=512<<10}}
    budget.check()
    return SourcePack(metadata,tuple(chunks))

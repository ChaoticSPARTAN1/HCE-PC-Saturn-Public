"""Original actor material closure and untouched source shading-frame retention."""
from contextlib import nullcontext
from dataclasses import asdict
import hashlib
import json
import math
import struct
from types import SimpleNamespace

from .cache_reader import Budget, SourceError
from .pc_cache_reader import PcCacheReader
from .source_models import extract_models, ModelLimits
from .source_pack import SourcePack, PackLimits
from .source_bitmaps import PixelLimits, PALETTE_SHA256, bitmap_records, image_layout, decode_image
from .source_pc_bitmaps import PcBitmapResources, pc_bitmap_records, pc_image_layout, decode_pc_image
from .source_world import WorldLimits, transitive_graph


def unpack_frame_vector(word):
    """Retain original 11/11/10 signed-field values, without normalization."""
    if not isinstance(word,int) or isinstance(word,bool) or not 0<=word<=0xffffffff:
        raise SourceError("INTEGRITY","Packed source frame is not a uint32")
    values=[]
    for offset,bits in ((0,11),(11,11),(22,10)):
        mask=(1 << (bits-1))-1
        raw=word >> offset
        numerator=(raw & mask)-(mask if raw & (1 << (bits-1)) else 0)
        values.append(numerator/mask)
    return tuple(values)


def source_frame(vertex):
    if "packed_frame" in vertex:
        if len(vertex["packed_frame"])!=3: raise SourceError("INTEGRITY","Source model frame has wrong channel count")
        return tuple(unpack_frame_vector(word) for word in vertex["packed_frame"])
    result=tuple(tuple(vertex[name]) for name in ("normal","binormal","tangent"))
    if any(len(v)!=3 or not all(math.isfinite(x) for x in v) for v in result):
        raise SourceError("INTEGRITY","Original PC frame has invalid values")
    return result


def prepare_actor_materials(reader,definitions,snapshot,selected_datums,*,resource_path=None,
                            expected_resource_sha256=None,palette=None,limits=PackLimits(),
                            pixel_limits=PixelLimits(),cancel=None):
    if snapshot.get("source_sha256")!=reader.sha256 or not selected_datums:
        raise SourceError("INTEGRITY","Actor models do not bind the opened original source")
    budget=Budget(limits.seconds,cancel)
    def stopped(): budget.check(); return False
    selected=sorted(set(selected_datums))
    known={m["datum"]:m for m in snapshot["models"]}
    canonical=lambda value:json.dumps(value,sort_keys=True,separators=(",",":"),allow_nan=False).encode()
    if any(d not in known for d in selected): raise SourceError("MISSING_SOURCE","Selected actor model is absent")
    actual=extract_models(reader,definitions,model_datums=selected,limits=ModelLimits(seconds=limits.seconds),cancel=stopped)
    for model in actual["models"]:
        if canonical(model)!=canonical(known[model["datum"]]): raise SourceError("INTEGRITY","Original model reread differs from frozen retention")
    chunks=[];used=0
    def add(name,data):
        nonlocal used
        used+=len(data)+16
        if used>limits.bytes: raise SourceError("CAPACITY","Actor source pack exceeds retained byte bound")
        chunks.append((name,data))
    add("source-models.json",canonical(actual))
    start,size=reader.header["tag_offset"],reader.header["tag_bytes"]
    add("source-tag-data.bin",reader.data[start:start+size])
    roots=set();model_rows=[];frame_vertices=zero_frames=0
    for model in actual["models"]:
        value=model["data"]["values"]
        shader_ids=[s["values"]["shader"]["datum"] for s in value["shaders"]]
        roots.update(shader_ids)
        data=bytearray();parts=[]
        for gi,geometry in enumerate(value["geometries"]):
            for pi,part in enumerate(geometry["values"]["parts"]):
                payload=part["payload"]
                first=len(data)//72
                for vi,vertex in enumerate(payload["vertices"]):
                    if vi%256==0: budget.check()
                    frame=source_frame(vertex)
                    zero_frames+=sum(not any(v) for v in frame)
                    data.extend(struct.pack("<9d",*(x for v in frame for x in v)))
                    if used+len(data)>limits.bytes: raise SourceError("CAPACITY","Actor normal frame retention exceeds bound")
                    frame_vertices+=1
                parts.append({"geometry":gi,"part":pi,"first_frame_vertex":first,"vertices":len(payload["vertices"]),
                              "shader_index":part["values"]["shader index"],"shader_datum":shader_ids[part["values"]["shader index"]]})
        name="model-%08x-source-frames.bin"%model["datum"]
        add(name,bytes(data))
        model_rows.append({"datum":model["datum"],"name":model["name"],"retained_sha256":model["retained_sha256"],
                           "source_frames_chunk":name,"frame_stride":72,"parts":parts})
    nodes={};edges={};unresolved=set()
    graph_view=SimpleNamespace(**reader.__dict__)
    graph_view.tag=reader.tag;graph_view.read=reader.read;graph_view.block=reader.block
    for root in sorted(roots):
        graph_view.scenario=reader.tag(root)
        graph=transitive_graph(graph_view,definitions,[],limits=WorldLimits(output_bytes=limits.bytes,seconds=limits.seconds),cancel=stopped)
        nodes.update({n["datum"]:n for n in graph["nodes"]})
        edges.update({(e["from"],e["field"],e["to"],e["address"]):e for e in graph["edges"]})
        unresolved.update(graph["unresolved"])
    for node in nodes.values():
        if (node["indexed"] or not node["structure"]) and node["class"]!="bitm":
            raise SourceError("UNSUPPORTED_FORMAT","Actor shader closure contains unqualified indexed/non-schema tag")
    graph={"roots":sorted(roots),"nodes":sorted(nodes.values(),key=lambda n:n["datum"]),
           "edges":sorted(edges.values(),key=lambda e:(e["from"],e["field"],e["to"])),"unresolved":sorted(unresolved)}
    add("source-shader-graph.json",canonical(graph))
    pc=isinstance(reader,PcCacheReader)
    tags=[reader.tag(d) for d in sorted(nodes) if reader.tag(d).group_name=="bitm"]
    if len(tags)>limits.bitmaps: raise SourceError("CAPACITY","Actor bitmap closure exceeds tag budget")
    if pc and resource_path is None: raise SourceError("MISSING_SOURCE","PC actor bitmaps require original resource")
    resource_context=PcBitmapResources(resource_path,expected_sha256=expected_resource_sha256,cancel=stopped) if pc else nullcontext(None)
    bitmaps=[];planes=rgba_bytes=encoded_bytes=0;palette_retained=False
    with resource_context as resources:
        for tag in tags:
            records=pc_bitmap_records(reader,definitions,tag,resources,limits=pixel_limits) if pc else bitmap_records(reader,definitions,tag,limits=pixel_limits)
            for record in records:
                budget.check()
                if record.format==17 and not palette_retained:
                    if palette is None or hashlib.sha256(palette).hexdigest()!=PALETTE_SHA256:
                        raise SourceError("MISSING_SOURCE","Actor P8 input requires qualified format palette")
                    add("palette-argb.bin",palette);palette_retained=True
                layout=pc_image_layout(record,limits=pixel_limits) if pc else image_layout(record,limits=pixel_limits)
                stem="bitmap-%08x-image-%04u"%(tag.datum,record.index)
                raw=resources.read(record.offset,record.size) if pc and record.external else reader.data[record.offset:record.offset+record.size]
                add(stem+"-source.bin",raw);encoded_bytes+=len(raw)
                row={"tag_datum":tag.datum,"tag_path":tag.name,"descriptor":asdict(record),"layout":layout,
                     "encoded_chunk":stem+"-source.bin","encoded_sha256":hashlib.sha256(raw).hexdigest(),"planes":[]}
                for face in range(layout["faces"]):
                    for level in layout["levels"]:
                        if pc: decoded=decode_pc_image(reader,tag,record,resources,limits=pixel_limits,face=face,mip=level["mip"],palette=palette,cancel=stopped)
                        else: decoded=decode_image(reader,tag,record,limits=pixel_limits,face=face,mip=level["mip"],palette=palette,cancel=stopped)
                        name=stem+"-face-%u-mip-%u.rgba"%(face,level["mip"])
                        add(name,decoded.rgba);planes+=1;rgba_bytes+=len(decoded.rgba)
                        row["planes"].append({"chunk":name,"width":decoded.width,"height":decoded.height,"provenance":decoded.provenance})
                bitmaps.append(row)
    if pc and not resources.verified_complete: raise SourceError("INTEGRITY","PC actor bitmap resource changed")
    metadata={"schema":"source-pack-v1","asset_scope":"original-actor-models-and-shader-closure-v1",
              "source_sha256":reader.sha256,"source_header":reader.header,"model_content_sha256":snapshot["retained_content_sha256"],
              "layout_manifest_sha256":definitions.source_manifest_sha256,"layout_reader_sha256":definitions.reader_sha256,
              "models":model_rows,"shader_roots":sorted(roots),"shader_classes":sorted({reader.tag(d).group_name for d in roots}),
              "bitmaps":bitmaps,"counts":{"models":len(model_rows),"frame_vertices":frame_vertices,"zero_direction_channels":zero_frames,
              "shader_roots":len(roots),"closure_tags":len(nodes),"bitmap_tags":len(tags),"bitmap_images":len(bitmaps),
              "decoded_planes":planes,"rgba_bytes":rgba_bytes,"encoded_bytes":encoded_bytes},
              "frame_encoding":"Little-endian9float64 normal/binormal/tangent, source axes and magnitudes. Xbox11/11/10 values decoded directly; PC original float32 promoted exactly. Original raw frames remain in model snapshot.",
              "resource_sha256":resources.sha256 if pc else None,"resource_before_after_verified":bool(pc),
              "target_ready":False,"runtime_ready":False,"shader_evaluation_qualified":False,
              "limitations":["Actor shader evaluation, change colors, lighting/reflection/bump/detail passes and original-view visual acceptance are unfinished.",
                             "Direction skin blend/renormalization semantics need original retail runtime shader qualification; no direction normalization or zero-vector fallback applied.",
                             "All source geometries, LODs, strips and shader dependencies retained; no target residency or selected-LOD readiness claim."]}
    return SourcePack(metadata,tuple(chunks))

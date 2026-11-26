"""Bake the rifle display from its original material passes and pose geometry."""

from array import array
from contextlib import nullcontext
import json
import math
import os
import struct
import sys

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_reticles import _Hud
from .gameplay_runtime_sprites import (
    HEIGHTS, SOURCES, WIDTH, _Raster, _Texture, _find_fire_clip, _select_fire_frame,
    _sha, _source_pose, _source_rows,
)
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import PixelLimits, bitmap_records, decode_image, load_palette
from .source_catalog import MAPS
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_pose import frame_transforms
from .xiso import _private_output

HEADER = struct.Struct(">4sHHI")
ROW = struct.Struct(">6B4HIH")
MAX_BYTES = 96 << 10
RIFLE = "weapons\\assault rifle\\assault rifle"
SHADERS = "weapons\\assault rifle\\fp\\shaders\\"
COMPONENTS = (("numbers",0,10),("numbers",1,10),("compass",0,8),
              ("ar data",0,1),("icons",0,1))


class _DisplayTexture(_Texture):
    def color(self, u, v):
        red,green,blue,_ = self.sample(u,v)
        return (255<<24 | blue<<16 | green<<8 | red) if red|green|blue else 0


def _textures(hud, shader_name, count):
    name = SHADERS+shader_name
    tags = [t for t in hud.reader.tags if t.group_name == "schi" and t.name == name]
    if len(tags) != 1:
        raise SourceError("MISSING_SOURCE","Original rifle display shader is missing or ambiguous")
    tag = tags[0]
    kind = "ShaderTransparentChicago"
    rows = hud.rows(tag.address,kind,"maps",4)
    flags = hud.value(tag.address,kind,"shader transparent chicago flags","<B")
    limit = hud.value(tag.address,kind,"numeric counter limit","<B")
    expected = {"numbers":60,"compass":8}.get(shader_name,0)
    if (len(rows) != 1 or flags != (130 if count > 1 else 2) or limit != expected or
        hud.value(tag.address,kind,"framebuffer blend function","<H") != 3 or
        hud.rows(tag.address,kind,"extra layers",4)):
        raise SourceError("UNSUPPORTED_FORMAT","Original rifle display shader requires another pass")
    at,child = rows[0]
    bitmap = hud.dependency(at,child,"map","bitm")
    if bitmap is None:
        raise SourceError("MISSING_SOURCE","Original rifle display bitmap missing")
    scales = tuple(hud.value(at,child,f"map {axis} scale","<f") for axis in ("u","v"))
    if scales != (1.0,1.0) or any(hud.value(at,child,f"map {axis} offset","<f") for axis in ("u","v")):
        raise SourceError("UNSUPPORTED_FORMAT","Unexpected rifle display texture transform")
    options = {"limits":PixelLimits(dimension=512,pixels=512*512,images=64),"palette":hud.palette,"cancel":hud.check}
    if hud.resources is None:
        records = bitmap_records(hud.reader,hud.definitions,bitmap,limits=options["limits"])
        read = lambda row: decode_image(hud.reader,bitmap,row,**options)
    else:
        records = pc_bitmap_records(hud.reader,hud.definitions,bitmap,hud.resources,limits=options["limits"])
        read = lambda row: decode_pc_image(hud.reader,bitmap,row,hud.resources,**options)
    if count > len(records) or (expected and count != len(records)):
        raise SourceError("INTEGRITY","Original rifle display bitmap count differs")
    textures = []
    for row in records[:count]:
        image = read(row)
        textures.append(_DisplayTexture(image.width,image.height,image.rgba,False,scales,
                        {"two_sided":False,"rgba_sha256":_sha(image.rgba)}))
    return tag,bitmap,textures


def _patch(raster):
    points = [divmod(i,WIDTH) for i,pixel in enumerate(raster.pixels) if pixel]
    if not points:
        return None
    x = min(p[1] for p in points)
    y = min(p[0] for p in points)
    right,bottom = max(p[1] for p in points)+1,max(p[0] for p in points)+1
    pixels = array("I")
    for row in range(y,bottom):
        pixels.extend(raster.pixels[row*WIDTH+x:row*WIDTH+right])
    if sys.byteorder != "little":
        pixels.byteswap()
    return x,y,right-x,bottom-y,pixels.tobytes()


def _read_source(sources, edition, name, check):
    src = sources[f"{edition}:{name}"]
    reader = (CacheReader if edition == "xbox" else PcCacheReader)(src["path"],limits=ReadLimits(),cancel=check)
    if reader.sha256 != src["sha256"] or reader.header["name"] != name:
        raise SourceError("INTEGRITY","Original rifle display cache differs")
    return reader


def _bake(hud, name, resources):
    reader,definitions,check = hud.reader,hud.definitions,hud.check
    animation,models,materials,_ = _source_rows(reader,definitions,map_name=name,resource=resources,palette=hud.palette,
                                              actors_root=None,animations_root=None,check=check)
    matches = [(g,b) for g in animation["graphs"] for b in g["bindings"]
               if b["role"] == "first person animations" and b["object_path"] == RIFLE]
    if len(matches) != 1:
        raise SourceError("MISSING_SOURCE","Original rifle first-person animation missing or ambiguous")
    graph,binding = matches[0]
    values = graph["data"]["values"]
    slots = values["first person weapons"][0]["values"]["animations"]
    loaded = {}
    for name,_,count in COMPONENTS:
        if name not in loaded:
            loaded[name] = _textures(hud,name,count)
    evidence = [{"shader":tag.name,"bitmap":bitmap.name,"frames":[texture.evidence["rgba_sha256"] for texture in textures]}
                for tag,bitmap,textures in loaded.values()]
    idle_clip = slots[0]["values"]["animation"]
    idle_transforms = frame_transforms(graph["data"], binding, models, idle_clip, 0)
    for pose in (0, 2):
        clip = _find_fire_clip(values, slots) if pose == 2 else slots[pose]["values"]["animation"]
        if clip == 65535 or not 0 <= clip < len(values["animations"]):
            raise SourceError("MISSING_SOURCE", f"Original rifle display clip missing for pose {pose}")
        source = values["animations"][clip]["values"]
        if source["type"] != 0:
            raise SourceError("UNSUPPORTED_FORMAT","Original rifle display requires an absolute pose")
        frame = 0 if pose == 0 else _select_fire_frame(
            graph, binding, models, clip, source["frame count"], idle_transforms)
        base,_ = _source_pose(graph,binding,models,materials,clip,frame,check)
        depth = []
        for height in HEIGHTS:
            raster = _Raster(height)
            for polygon,texture in base:
                raster.triangle(polygon,texture)
            depth.append([z*(1-1e-7) for z in raster.depth])
        for component,(name,permutation,_) in enumerate(COMPONENTS):
            tag,_,textures = loaded[name]
            def select(datum,perm):
                return (textures[0],None) if (datum,perm)==(tag.datum,permutation) else (None,"other pass")
            geometry,_ = _source_pose(graph,binding,models,materials,clip,frame,check,select_shader=select)
            if not geometry:
                raise SourceError("MISSING_SOURCE","Original rifle display surface is missing")
            for layout,height in enumerate(HEIGHTS):
                for index,texture in enumerate(textures):
                    raster = _Raster(height)
                    raster.depth = depth[layout].copy()
                    raster.pixels = array("I",[0])*(WIDTH*height)
                    for polygon,_ in geometry:
                        raster.triangle(polygon,texture)
                    patch = _patch(raster)
                    if patch:
                        yield (layout,pose,component,index),patch,evidence


def build_rifle_display_bundle(*, catalogue, definitions, output, palette, cancel=None, progress=None):
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR","Rifle display output or staging already exists")
    budget = Budget(180,cancel,progress)
    def check():
        budget.check()
        return False
    palette = load_palette(palette)
    entries, evidence, north = {}, [], []
    for name,edition in MAPS:
        reader = _read_source(sources,edition,name,check)
        hud = _Hud(reader,definitions,None,palette,check)
        angle = hud.value(reader.scenario.address,"Scenario","local north","<f")
        if not math.isfinite(angle):
            raise SourceError("INTEGRITY","Original local north is nonfinite")
        north.append(round(angle*65536/math.tau)&65535)
    for edition_id,(name,edition,_) in enumerate(SOURCES):
        budget.check(stage="gameplay-rifle-display",map=name)
        reader = _read_source(sources,edition,name,check)
        resource = sources["pc:bitmaps"] if edition_id else None
        context = PcBitmapResources(resource["path"],expected_sha256=resource["sha256"],cancel=check) if resource else nullcontext()
        with context as resources:
            hud = _Hud(reader,definitions,resources,palette,check)
            trace = []
            for key,patch,trace in _bake(hud,name,resource):
                entries[(edition_id,*key)] = patch
            evidence.append({"edition":edition,"map":name,"cache_sha256":reader.sha256,"layers":trace})
    if not entries:
        raise SourceError("MISSING_SOURCE","No original rifle display pixels reached the viewport")
    north_bytes = struct.pack(">19Hxx",*north)
    start = HEADER.size+len(north_bytes)+len(entries)*ROW.size
    index,pixels,offsets = bytearray(),bytearray(),{}
    for key,(x,y,w,h,rgba) in sorted(entries.items()):
        if rgba not in offsets:
            offsets[rgba] = start+len(pixels)
            pixels.extend(rgba)
        index.extend(ROW.pack(*key,0,x,y,w,h,offsets[rgba],0))
    data = HEADER.pack(b"HCRD",1,len(entries),start+len(pixels))+north_bytes+index+pixels
    if len(data) > MAX_BYTES:
        raise SourceError("CAPACITY","Rifle display exceeds resident HUD budget")
    receipt = {"schema":"saturn-rifle-display-v1","file":"RIFLE.HUD","sha256":_sha(data),
               "bytes":len(data),"entries":len(entries),"north":north,"sources":evidence}
    stage.mkdir(parents=True)
    for name,content in (("RIFLE.HUD",data),("MANIFEST.json",(json.dumps(receipt,indent=2,sort_keys=True)+"\n").encode())):
        path = stage/name
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY","Rifle display readback differs")
    budget.check()
    stage.rename(target)
    return receipt

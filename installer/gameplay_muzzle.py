"""Bake first-person firing sprite contributions using original effect and model data."""
from array import array
import json
import math
import os
import random
import struct

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .gameplay_effects import MAX_WEAPON_EFFECT_PACK
from .gameplay_runtime import WEAPON_NAMES
from .gameplay_runtime_sprites import HEIGHTS, WIDTH, SOURCES, _Raster, _Texture, _sha, _source_rows, _source_pose
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import load_palette
from .source_pack import SourcePack, encode_pack, inspect_pack
from .source_pose import compose, frame_transforms, matrix, model_bind, point, vector
from .source_world import fields
from .xiso import _private_output

MUZZLE_PACK = "MUZZLE.hsp"
VARIANTS = 2
MAX_PACK = 2 << 20


def _view(v):
    return (-v[1], v[2], v[0])


def _source(v):
    return (v[2], -v[0], v[1])


def _cross(a,b):
    return tuple(a[j]*b[k]-a[k]*b[j] for j,k in ((1,2),(2,0),(0,1)))


def _unit(v):
    length = math.hypot(*v)
    return tuple(x/length for x in v) if length > 1e-9 else None


def _axes(orientation, origin, direction):
    if orientation == 0:
        return (0,-1,0), (0,0,1)
    if orientation == 1:
        vertical = _unit(_cross(_view(origin),_view(direction)))
        return (direction,_source(vertical)) if vertical else None
    if orientation == 2:
        direction = _view(direction)
        reference = (0,0,1) if direction[1]**2 > .99 else (0,1,0)
        side = _unit(_cross(direction,reference))
        return (_source(side),_source(_cross(side,direction))) if side else None
    raise SourceError("UNSUPPORTED_FORMAT","Unknown first-person flash orientation")


def _members(raw, layout, *specs):
    data = bytes.fromhex(raw)
    rows = (struct.unpack_from(fmt,data,layout[key][0]) for key,fmt in specs)
    return [row[0] if len(row)==1 else row for row in rows]


class _FlashTexture(_Texture):
    def color(self,u,v):
        r,g,b,a = self.sample(u,v)
        return (r*a//255) | (g*a//255)<<8 | (b*a//255)<<16


def _marker(graph,binding,models,model,marker):
    values = graph["data"]["values"]
    slots = values["first person weapons"][0]["values"]["animations"]
    clip = slots[2]["values"]["animation"]
    pose = 2 if clip != 65535 and values["animations"][clip]["values"]["type"] == 0 else 0
    clip = slots[pose]["values"]["animation"]
    frame = values["animations"][clip]["values"]["key frame index"] if pose else 0
    return clip, frame, pose, _marker_transform(graph, binding, models, model, marker, clip, frame)


def _marker_transform(graph, binding, models, model, marker, clip, frame):
    marker, = (r["values"] for r in model["data"]["values"]["markers"] if r["values"]["name"] == marker)
    instance, = (r["values"] for r in marker["instances"])
    bone = instance["node index"]
    bind,_ = model_bind(model)
    skinned = frame_transforms(graph["data"],binding,models,clip,frame)[model["datum"]][bone]
    return compose(compose(skinned,bind[bone]),(matrix(instance["rotation"]),instance["translation"]))


def _emitters(effect,definitions):
    layout = fields(definitions,"EffectParticle")
    parts = fields(definitions,"Particle")
    for event in effect["events"]:
        for part in event["particles"]:
            mode,env,location,count,flags,offset,spread,velocity,direction,radius,spin,t0,t1 = _members(
                part["emitter"]["raw"],layout,("create","<H"),("create in","<H"),("location","<H"),
                ("count","<2h"),("flags","<I"),("relative offset","<3f"),("distribution radius","<2f"),
                ("velocity","<2f"),("relative direction vector","<3f"),("radius","<2f"),
                ("angular velocity","<2f"),("tint lower bound","<4f"),("tint upper bound","<4f"))
            if mode != 1 or env == 2 or part["blend"] != 3:
                continue
            orientation,size,fade_in,fade_out,scale = _members(
                part["raw"],parts,("orientation","<H"),("sprite size","<f"),
                ("fade in time","<f"),("fade out time","<f"),("radius animation","<2f"))
            event_delay,event_duration = _members(event["raw"],fields(definitions,"EffectEvent"),
                                                 ("delay bounds","<2f"),("duration bounds","<2f"))
            if (count != (1,1) or flags not in (9,11) or spread != (0,0) or env not in (0,1) or
                    effect["locations"][location] != "primary trigger" or t0 != (1,1,1,1) or t0 != t1 or
                    not size > 0 or fade_in or fade_out or scale != (1,1) or event_delay != (0,0) or
                    event_duration != (0,0) or part["animation_rate"] != [30,30] or
                    part["sequence_counts"] != [len(part["sequences"]),0,0] or part["secondary_bitmap"] is not None):
                raise SourceError("UNSUPPORTED_FORMAT","First-person flash emitter needs another playback path")
            yield (part,orientation,size,flags,offset,velocity,direction,radius,spin)


def _sprite_quad(position,axes,rotation,scale,uv,anchor):
    sn,cs = math.sin(rotation),math.cos(rotation)
    a,b = axes
    result = []
    for u,v in ((0,0),(1,0),(1,1),(0,1)):
        x,y = (u-anchor[0])*(uv[2]-uv[0]),(anchor[1]-v)*(uv[3]-uv[1])
        dx,dy = scale*(x*cs-y*sn),scale*(y*cs+x*sn)
        result.append((*[p+dx*i+dy*j for p,i,j in zip(position,a,b)],u,v))
    return result


def _paint_sequence(shape,selected,marker,chunk,base,height,age):
    part,orientation,size,flags,offset,velocity,direction,radius,spin = shape
    sequence,scale,speed,initial,angular,lifetime = selected
    seconds = age/30
    if seconds >= lifetime:
        return None
    frame, = sequence["frames"]
    left,top,right,bottom = frame["rect"]
    rgba = chunk(frame["chunk"])
    u0,v0,u1,v1 = frame["uv"]
    width,height_tex = right-left,bottom-top
    original_width = width/(u1-u0)
    if len(rgba) != width*height_tex*4 or frame["registration"] is None:
        raise SourceError("INTEGRITY","First-person flash texture does not match its atlas rectangle")
    anchor = (frame["registration"][0]/(u1-u0),frame["registration"][1]/(v1-v0))
    direction = _unit(vector(marker[0],direction))
    start = point(marker,offset)
    position = tuple(p+d*speed*seconds for p,d in zip(start,direction))
    axes = _axes(orientation,position,direction)
    if axes is None:
        return None
    quad = _sprite_quad(position,axes,initial+angular*seconds,scale*size*2*original_width,frame["uv"],anchor)
    texture = _FlashTexture(width,height_tex,rgba,False,(1,1),{"two_sided":True})
    raster = _Raster(height)
    raster.pixels = array("I",[0])*(WIDTH*height)
    raster.depth = list(base)
    for i in (1,2):
        raster.triangle((quad[0],quad[i],quad[i+1]),texture)
    return raster.pixels


def _pack_pixels(images,height):
    pixels = bytearray()
    count = 0
    for y in range(height):
        row = []
        for x in range(WIDTH):
            i = y*WIDTH+x
            colors = [min(255,sum((im[i]>>shift)&255 for im in images)) for shift in (0,8,16)]
            r,g,b = (c>>3 for c in colors)
            row.append(r | g<<5 | b<<10)
        x = 0
        while x < WIDTH:
            if not row[x]:
                x += 1
                continue
            start = x
            while x < WIDTH and row[x]:
                x += 1
            pixels += struct.pack(">3H",y,start,x-start) + struct.pack(f">{x-start}H",*row[start:x])
            count += x-start
    return bytes(pixels),count


def build_muzzle_pack(*,catalogue,definitions,effect_pack,expected_effect_sha,output,palette,cancel=None,progress=None):
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR","Muzzle output or staging already exists")
    source = checked_path(effect_pack)
    if source.stat().st_size > MAX_WEAPON_EFFECT_PACK:
        raise SourceError("CAPACITY","Weapon effects pack exceeds its source budget")
    raw = source.read_bytes()
    if _sha(raw) != expected_effect_sha:
        raise SourceError("INTEGRITY","Weapon effects pack does not match the verified cook")
    meta = inspect_pack(raw,limit=MAX_WEAPON_EFFECT_PACK)
    if (meta["content"] != "weapon-firing-sprites-v1" or
            meta["layout_sha256"] != definitions.source_manifest_sha256 or
            meta["layout_reader_sha256"] != definitions.reader_sha256):
        raise SourceError("INTEGRITY","Muzzle source uses different cache layouts")
    chunks = {r["name"]:r for r in meta["chunks"]}
    start = (16 + struct.unpack_from(">I",raw,8)[0] + 15) & ~15

    def chunk(name):
        r = chunks[name]
        offset = start + r["payload_offset"]
        return raw[offset:offset+r["bytes"]]

    sources = _catalogue(catalogue)
    palette = load_palette(palette)
    budget = Budget(300,cancel,progress)
    rows, payloads = [], {}

    def check():
        budget.check()
        return False

    for edition_id,(name,edition,_) in enumerate(SOURCES):
        page, = (r for r in meta["maps"] if (r["map"],r["edition"]) == (name,edition))
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(sources[f"{edition}:{name}"]["path"],limits=ReadLimits(),cancel=check)
        if reader.sha256 != page["source_sha256"] or reader.sha256 != sources[f"{edition}:{name}"]["sha256"]:
            raise SourceError("INTEGRITY","First-person source map differs from the effect bank")
        data = json.loads(chunk(page["chunk"]))
        animation,models,materials,_ = _source_rows(reader,definitions,map_name=name,
            resource=sources["pc:bitmaps"] if edition_id else None,palette=palette,actors_root=None,
            animations_root=None,check=check)
        for weapon in data["weapons"][:2]:
            wid = weapon["weapon"]
            budget.check(stage="gameplay-muzzle",weapon=wid,map=name)
            path = "weapons\\"+WEAPON_NAMES[wid]+"\\"+WEAPON_NAMES[wid]
            graph,binding = next((g,b) for g in animation["graphs"] for b in g["bindings"]
                if b["role"] == "first person animations" and b["object_path"] == path)
            model = models[weapon["viewmodel"]["datum"]]
            clip,frame,pose,marker = _marker(graph,binding,models,model,"primary trigger")
            triangles,_ = _source_pose(graph,binding,models,materials,clip,frame,check)
            effect, = weapon["triggers"][0]["firing"]
            emitters = tuple(_emitters(effect,definitions))
            if not emitters:
                raise SourceError("MISSING_SOURCE","Original first-person flash has no supported emitters")
            for variant in range(VARIANTS):
                rng = random.Random((wid<<8)|variant)
                selected = []
                for part,_,_,flags,_,velocity,_,radius,spin in emitters:
                    sequence = data["sequences"][rng.choice(part["sequences"])]
                    selected.append((sequence,rng.uniform(*radius),rng.uniform(*velocity),
                                     rng.random()*math.tau if flags&2 else 0,
                                     rng.uniform(*spin),rng.uniform(*part["lifespan"])))
                ticks = math.ceil(round(max(v[-1] for v in selected)*30,5))
                for layout,height in enumerate(HEIGHTS):
                    base = _Raster(height)
                    for polygon,texture in triangles:
                        base.triangle(polygon,texture)
                    for age in range(ticks):
                        check()
                        images = [_paint_sequence(shape,choice,marker,chunk,base.depth,height,age)
                                  for shape,choice in zip(emitters,selected)]
                        pixels,count = _pack_pixels([image for image in images if image is not None],height)
                        key = "patches/"+_sha(pixels)+".rgb"
                        payloads[key] = pixels
                        rows.append({"edition":edition_id,"weapon":wid,"layout":layout,"variant":variant,
                                     "pose":pose,"age":age,"chunk":key,"pixels":count})
    result = encode_pack(SourcePack({"schema":"source-pack-v1","content":"muzzle-viewport-spans-v1",
                                     "effect_sha256":expected_effect_sha,"rows":rows},
                                    tuple(sorted(payloads.items()))),limit=MAX_PACK)
    inspect_pack(result,limit=MAX_PACK)
    staging.mkdir(parents=True,exist_ok=False)
    receipt = {"schema":"saturn-muzzle-viewport-spans-v1", "sha256":_sha(result),
               "entries":len(rows), "source_sha256":expected_effect_sha}
    manifest = (json.dumps(receipt,sort_keys=True)+"\n").encode("ascii")
    for name,data in ((MUZZLE_PACK,result),("MANIFEST.json",manifest)):
        check()
        path = staging/name
        with path.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(data):
            raise SourceError("INTEGRITY","Muzzle output failed readback")
    check()
    staging.rename(target)
    return receipt

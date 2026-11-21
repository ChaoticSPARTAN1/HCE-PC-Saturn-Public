"""Cook the original weapons' neutral aim reticles at Saturn viewport scale."""

from contextlib import nullcontext
import hashlib
import json
import math
import os
import struct

from PIL import Image

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_runtime import WEAPON_NAMES
from .gameplay_runtime_sprites import SOURCES
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import PixelLimits, bitmap_records, decode_image, load_palette
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_world import fields, _dependency
from .xiso import _private_output


LIMITS = PixelLimits(dimension=512, pixels=512*512, images=128)
HEADER = struct.Struct(">4sHHI")
ROW = struct.Struct(">4B2h2HI")
MAX_BYTES = 64 << 10


def _sha(data):
    return hashlib.sha256(data).hexdigest()


class _Hud:
    def __init__(self, reader, definitions, resources, palette, check):
        self.reader, self.definitions, self.resources = reader, definitions, resources
        self.palette, self.check, self.images = palette, check, {}

    def value(self, at, kind, name, fmt):
        offset, field = fields(self.definitions,kind)[name]
        if field.size*field.count != struct.calcsize(fmt):
            raise SourceError("UNSUPPORTED_FORMAT","HUD field extent differs")
        values = struct.unpack(fmt,self.reader.read(at+offset,struct.calcsize(fmt)))
        return values[0] if len(values) == 1 else values

    def rows(self, at, kind, name, limit):
        offset, field = fields(self.definitions,kind)[name]
        stride = self.definitions.size(field.struct)
        count, base = self.reader.block(at+offset,stride,maximum=limit)
        return [(base+i*stride,field.struct) for i in range(count)]

    def dependency(self, at, kind, name, group):
        offset = fields(self.definitions,kind)[name][0]
        tag = self.reader.tag(_dependency(self.reader,at+offset))
        if tag is not None and tag.group_name != group:
            raise SourceError("INTEGRITY","Unexpected source HUD dependency class")
        return tag

    def weapon_huds(self, weapon):
        path = f"weapons\\{weapon}\\{weapon}"
        matches = [t for t in self.reader.tags if t.name == path and t.group_name == "weap"]
        if len(matches) != 1:
            raise SourceError("MISSING_SOURCE","Original HUD weapon missing or ambiguous")
        hud = self.dependency(matches[0].address,"Weapon","hud interface","wphi")
        seen = set()
        while hud is not None:
            if hud.datum in seen or len(seen) >= 4:
                raise SourceError("INTEGRITY","Invalid original weapon HUD inheritance")
            seen.add(hud.datum)
            yield hud
            hud = self.dependency(hud.address,"WeaponHUDInterface","child hud","wphi")

    def aim(self, weapon):
        neutral = []
        for hud in self.weapon_huds(weapon):
            for at, kind in self.rows(hud.address,"WeaponHUDInterface","crosshairs",19):
                if self.value(at,kind,"crosshair type","<H") != 0:
                    continue
                view = self.value(at,kind,"allowed view type","<H")
                bitmap = self.dependency(at,kind,"crosshair bitmap","bitm")
                for item, child in self.rows(at,kind,"crosshair overlays",16):
                    flags = self.value(item,child,"flags","<I")
                    if flags & 4:
                        continue  # Scope overlays are separate from neutral aim.
                    if view != 0 or bitmap is None or flags & ~65:
                        raise SourceError("UNSUPPORTED_FORMAT","Neutral reticle requires additional HUD rules")
                    neutral.append((hud,bitmap,item,child))
        if len(neutral) != 1:
            raise SourceError("MISSING_SOURCE","Expected one original neutral aim reticle")
        return neutral[0]

    def crop(self, tag, sequence, frame=0):
        rows = self.rows(tag.address,"Bitmap","bitmap group sequence",256)
        if not 0 <= sequence < len(rows) or self.value(tag.address,"Bitmap","type","<H") != 3:
            raise SourceError("UNSUPPORTED_FORMAT","Reticle does not reference a sprite atlas sequence")
        sprites = self.rows(*rows[sequence],"sprites",256)
        if not 0 <= frame < len(sprites):
            raise SourceError("MISSING_SOURCE","HUD sequence does not contain the requested sprite")
        address, kind = sprites[frame]
        index = self.value(address,kind,"bitmap index","<h")
        key = tag.datum,index
        if key not in self.images:
            options = {"limits":LIMITS,"palette":self.palette,"cancel":self.check}
            if self.resources is None:
                records = bitmap_records(self.reader,self.definitions,tag,limits=LIMITS)
                decode = lambda record: decode_image(self.reader,tag,record,**options)
            else:
                records = pc_bitmap_records(self.reader,self.definitions,tag,self.resources,limits=LIMITS)
                decode = lambda record: decode_pc_image(self.reader,tag,record,self.resources,**options)
            if not 0 <= index < len(records) or records[index].type != 0:
                raise SourceError("INTEGRITY","Reticle image is outside its 2D atlas")
            self.images[key] = decode(records[index])
        source = self.images[key]
        edges = [self.value(address,kind,field,"<f") for field in ("left","top","right","bottom")]
        pixels = [uv*n for uv,n in zip(edges,(source.width,source.height)*2)]
        if any(not math.isfinite(v) or abs(v-round(v)) > 1e-5 for v in pixels):
            raise SourceError("UNSUPPORTED_FORMAT","Reticle atlas edges are not texel aligned")
        x0,y0,x1,y1 = (round(v) for v in pixels)
        if not (0 <= x0 < x1 <= source.width and 0 <= y0 < y1 <= source.height):
            raise SourceError("INTEGRITY","Reticle lies outside its source atlas")
        return Image.frombytes("RGBA",(source.width,source.height),source.rgba).crop((x0,y0,x1,y1)), {
            "bitmap":tag.name,"bitmap_datum":tag.datum,"sequence":sequence,"image":index,
            "rect":[x0,y0,x1,y1],"atlas_sha256":_sha(source.rgba)}


def _reticle(hud, weapon):
    definition,bitmap,at,kind = hud.aim(weapon)
    sequence = hud.value(at,kind,"sequence index","<h")
    image, evidence = hud.crop(bitmap,sequence)
    ox,oy = hud.value(at,kind,"anchor offset","<2h")
    sx = hud.value(at,kind,"width scale","<f")
    sy = hud.value(at,kind,"height scale","<f")
    flags = hud.value(at,kind,"scaling flags","<H")
    tint = hud.value(at,kind,"default color","<I")
    if flags & ~3 or not (0 < sx <= 4 and 0 < sy <= 4):
        raise SourceError("UNSUPPORTED_FORMAT","Unsupported neutral reticle scale")
    return image,(ox,oy,sx,sy,flags,tint),{**evidence,"hud":definition.name,"default_argb":tint}


def _project(image, placement, split):
    ox,oy,sx,sy,flags,tint = placement
    size_scale = .25 if split and not flags&2 else .5
    offset_scale = .25 if split and not flags&1 else .5
    width,height = max(1,round(image.width*sx*size_scale)),max(1,round(image.height*sy*size_scale))
    if width > 96 or height > 96:
        raise SourceError("CAPACITY","Reticle exceeds the Saturn overlay limit")
    rgb = image.convert("RGB").resize((width,height),Image.Resampling.BILINEAR)
    rgb = rgb.point([((v*((tint>>shift)&255)+127)//255) for shift in (16,8,0) for v in range(256)])
    bounds = rgb.getbbox()
    if bounds is None:
        raise SourceError("INTEGRITY","Original reticle resolves to no visible pixels")
    x,y = round(ox*offset_scale)-width//2+bounds[0],round(oy*offset_scale)-height//2+bounds[1]
    packed = rgb.crop(bounds).convert("RGBA")
    return x,y,packed.width,packed.height,packed.tobytes()


def build_reticle_bundle(*, catalogue, definitions, output, palette, cancel=None, progress=None):
    sources = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR","Reticle output or staging already exists")
    budget = Budget(180,cancel,progress)
    def check():
        budget.check()
        return False
    palette = load_palette(palette)
    rows, evidence = [], []
    for edition_id,(name,edition,count) in enumerate(SOURCES):
        budget.check(stage="gameplay-reticles",map=name)
        source = sources[f"{edition}:{name}"]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(source["path"],limits=ReadLimits(),cancel=check)
        if reader.sha256 != source["sha256"] or reader.header["name"] != name:
            raise SourceError("INTEGRITY","Original HUD cache changed")
        if edition == "pc":
            resource = sources["pc:bitmaps"]
            context = PcBitmapResources(resource["path"],expected_sha256=resource["sha256"],cancel=check)
        else:
            context = nullcontext()
        with context as resources:
            hud = _Hud(reader,definitions,resources,palette,check)
            for weapon_id,weapon in enumerate(WEAPON_NAMES[:count]):
                image,placement,trace = _reticle(hud,weapon)
                evidence.append({"edition":edition,"map":name,"cache_sha256":reader.sha256,"weapon":weapon,**trace})
                for split in (0,1):
                    rows.append(((edition_id,split,weapon_id),_project(image,placement,split)))
    index,pixels,offsets = bytearray(),bytearray(),{}
    start = HEADER.size+len(rows)*ROW.size
    for key,(x,y,width,height,rgba) in sorted(rows):
        if rgba not in offsets:
            offsets[rgba] = start+len(pixels)
            pixels.extend(rgba)
        index.extend(ROW.pack(*key,0,x,y,width,height,offsets[rgba]))
    data = HEADER.pack(b"HCHR",1,len(rows),start+len(pixels))+index+pixels
    if len(data) > MAX_BYTES:
        raise SourceError("CAPACITY","Cooked reticle bank exceeds the live overlay budget")
    receipt = {"schema":"saturn-reticles-v1","file":"RETICLE.HUD","sha256":_sha(data),
               "entries":len(rows),"bytes":len(data),"sources":evidence,
               "limits":["Neutral aim only. Uses RGB tint and additive Saturn composition.",
                         "Scope overlays, target flash, other HUD states and exact original blend remain open."]}
    staging.mkdir(parents=True)
    for name,payload in (("RETICLE.HUD",data),("MANIFEST.json",(json.dumps(receipt,indent=2,sort_keys=True)+"\n").encode())):
        path = staging/name
        with path.open("xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(payload):
            raise SourceError("INTEGRITY","Reticle readback differs")
    budget.check()
    staging.rename(target)
    return receipt

"""Cook original loaded and reserve ammunition counters."""

from contextlib import nullcontext
import json
import os
import struct

from PIL import Image

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_reticles import _Hud, _sha
from .gameplay_runtime import WEAPON_NAMES
from .gameplay_runtime_sprites import SOURCES
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import load_palette
from .source_pc_bitmaps import PcBitmapResources
from .xiso import _private_output

HEADER = struct.Struct(">4sHHI")
ROW = struct.Struct(">6B2hHI")
GLYPH = struct.Struct(">HHI")
MAX_BYTES = 32 << 10


def _digit_source(hud):
    tags = [t for t in hud.reader.tags if t.group_name == "matg" and t.name == "globals\\globals"]
    if len(tags) != 1:
        raise SourceError("MISSING_SOURCE","Original globals are missing or ambiguous")
    rows = hud.rows(tags[0].address,"Globals","interface bitmaps",8)
    if len(rows) != 1:
        raise SourceError("UNSUPPORTED_FORMAT","Unexpected original interface resource count")
    digits = hud.dependency(*rows[0],"hud digits definition","hud#")
    if digits is None:
        raise SourceError("MISSING_SOURCE","Original HUD digit definition missing")
    bitmap = hud.dependency(digits.address,"HUDNumber","digits bitmap","bitm")
    step = hud.value(digits.address,"HUDNumber","screen digit width","<b")
    if bitmap is None or not 0 < step <= 32:
        raise SourceError("INTEGRITY","Invalid original HUD digit placement")
    return digits,bitmap,step


def _ammo_elements(hud, weapon):
    for tag in hud.weapon_huds(weapon):
        for at,kind in hud.rows(tag.address,"WeaponHUDInterface","number elements",16):
            state = hud.value(at,kind,"state attached to","<H")
            if state not in (0,1):
                continue
            view = hud.value(at,kind,"allowed view type","<H")
            anchor = hud.value(tag.address,"WeaponHUDInterface","anchor","<H")
            ox,oy = hud.value(at,kind,"anchor offset","<2h")
            count = hud.value(at,kind,"maximum number of digits","<b")
            flags = hud.value(at,kind,"flags","<B")
            divide = hud.value(at,kind,"weapon specific flags","<H")
            fractions = hud.value(at,kind,"number of fractional digits","<b")
            tint = hud.value(at,kind,"default color","<I")
            if (view > 2 or anchor or not 0 < count <= 4 or flags & ~1 or divide & ~1 or
                fractions or (divide and state != 0) or not 0 <= ox <= 128 or not 0 <= oy <= 64):
                raise SourceError("UNSUPPORTED_FORMAT","Original ammo counter requires additional layout rules")
            for layout in range(2):
                if view in (0,layout+1):
                    yield layout,state,count,flags|(divide<<1),ox,oy,tint,tag.name


def _glyphs(hud, bitmap, tint):
    result = []
    for digit in range(10):
        image,_ = hud.crop(bitmap,0,digit)
        width,height = max(1,round(image.width/2)),max(1,round(image.height/2))
        if not 0 < width <= 32 or not 0 < height <= 32:
            raise SourceError("CAPACITY","Original ammo glyph exceeds HUD texture bound")
        rgb = image.convert("RGB").resize((width,height),Image.Resampling.BILINEAR)
        rgb = rgb.point([((v*((tint>>shift)&255)+127)//255) for shift in (16,8,0) for v in range(256)])
        if rgb.getbbox() is None:
            raise SourceError("INTEGRITY","Original ammo glyph has no visible texels")
        result.append((width,height,rgb.convert("RGBA").tobytes()))
    return tuple(result)


def build_ammo_hud_bundle(*, catalogue, definitions, output, palette, cancel=None, progress=None):
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR","Ammo HUD output or staging already exists")
    budget = Budget(180,cancel,progress)
    def check():
        budget.check()
        return False
    palette = load_palette(palette)
    rows, glyphs, evidence = {}, {}, []
    for edition_id,(name,edition,count) in enumerate(SOURCES):
        budget.check(stage="gameplay-ammo-hud",map=name)
        record = sources[f"{edition}:{name}"]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(record["path"],limits=ReadLimits(),cancel=check)
        if reader.sha256 != record["sha256"] or reader.header["name"] != name:
            raise SourceError("INTEGRITY","Original ammo HUD cache changed")
        resource = sources["pc:bitmaps"]
        context = PcBitmapResources(resource["path"],expected_sha256=resource["sha256"],cancel=check) if edition == "pc" else nullcontext()
        with context as resources:
            hud = _Hud(reader,definitions,resources,palette,check)
            digits,bitmap,step = _digit_source(hud)
            for weapon_id,weapon in enumerate(WEAPON_NAMES[:count]):
                for layout,state,digit_count,flags,x,y,tint,path in _ammo_elements(hud,weapon):
                    key = (edition_id,layout,weapon_id,state)
                    if key in rows:
                        raise SourceError("UNSUPPORTED_FORMAT","Overlapping original ammo counters")
                    group = edition_id,tint
                    if group not in glyphs:
                        glyphs[group] = _glyphs(hud,bitmap,tint)
                    rows[key] = (digit_count,flags,x,y,step,group)
                    evidence.append({"edition":edition,"map":name,"cache_sha256":reader.sha256,
                        "weapon":weapon,"layout":layout,"state":state,"hud":path,"digits":digits.name,
                        "bitmap":bitmap.name,"tint":tint,"divide_by_clip":bool(flags&2)})
    if not rows:
        raise SourceError("MISSING_SOURCE","No original ammo counters were bound")
    index,payload,offsets = bytearray(),bytearray(),{}
    start = HEADER.size+len(rows)*ROW.size
    for group,images in glyphs.items():
        if images in offsets:
            continue
        offsets[images] = start+len(payload)
        glyph_at = offsets[images]+10*GLYPH.size
        table, pixels = bytearray(),bytearray()
        for w,h,rgba in images:
            table.extend(GLYPH.pack(w,h,glyph_at+len(pixels)))
            pixels.extend(rgba)
        payload.extend(table+pixels)
    for key,(*fields,group) in sorted(rows.items()):
        index.extend(ROW.pack(*key,*fields,offsets[glyphs[group]]))
    data = HEADER.pack(b"HCHA",1,len(rows),start+len(payload))+index+payload
    if len(data) > MAX_BYTES:
        raise SourceError("CAPACITY","Cooked ammo HUD bank exceeds overlay budget")
    receipt = {"schema":"saturn-ammo-hud-v1","file":"AMMO.HUD","sha256":_sha(data),"bytes":len(data),
               "entries":len(rows),"sources":evidence,
               "limits":["Neutral loaded and reserve counters only. No battery, meter or warning state."]}
    stage.mkdir(parents=True)
    for name,content in (("AMMO.HUD",data),("MANIFEST.json",(json.dumps(receipt,indent=2,sort_keys=True)+"\n").encode())):
        path = stage/name
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY","Ammo HUD readback differs")
    budget.check()
    stage.rename(target)
    return receipt

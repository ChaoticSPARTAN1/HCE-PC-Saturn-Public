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
SCOPE_HEAD = struct.Struct(">4sHH")
SCOPE_FOOT = struct.Struct(">4sI")
MAX_BYTES = 64 << 10
SCOPE_VIEWPORTS = ((304, 184, -152, -91, 480.0), (304, 80, -152, -39, 240.0))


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

    def weapon_tag(self, weapon):
        path = f"weapons\\{weapon}\\{weapon}"
        matches = [t for t in self.reader.tags if t.name == path and t.group_name == "weap"]
        if len(matches) != 1:
            raise SourceError("MISSING_SOURCE","Original HUD weapon missing or ambiguous")
        return matches[0]

    def weapon_huds(self, weapon):
        hud = self.dependency(self.weapon_tag(weapon).address,"Weapon","hud interface","wphi")
        seen = set()
        while hud is not None:
            if hud.datum in seen or len(seen) >= 4:
                raise SourceError("INTEGRITY","Invalid original weapon HUD inheritance")
            seen.add(hud.datum)
            yield hud
            hud = self.dependency(hud.address,"WeaponHUDInterface","child hud","wphi")

    def decode_bitmap_index(self, tag, index):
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
        return self.images[key]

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
        source = self.decode_bitmap_index(tag,index)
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

    def scope(self, weapon, split):
        zoom_levels = self.value(self.weapon_tag(weapon).address,"Weapon","zoom levels","<h")
        if zoom_levels <= 0:
            return None
        target_view = 2 if split else 1
        mask_field = "mask splitscreen" if split else "mask fullscreen"
        mask_image = None
        mask_trace = None
        cross_pieces = []
        badges = []
        for hud in self.weapon_huds(weapon):
            for at, kind in self.rows(hud.address,"WeaponHUDInterface","screen effect",16):
                mask_tag = self.dependency(at,kind,mask_field,"bitm")
                if mask_tag is None:
                    continue
                decoded = self.decode_bitmap_index(mask_tag,0)
                mask_image = Image.frombytes("RGBA",(decoded.width,decoded.height),decoded.rgba)
                mask_trace = {"hud":hud.name,"bitmap":mask_tag.name,"bitmap_datum":mask_tag.datum,
                              "size":[decoded.width,decoded.height],"rgba_sha256":_sha(decoded.rgba)}
            for at, kind in self.rows(hud.address,"WeaponHUDInterface","crosshairs",19):
                ctype = self.value(at,kind,"crosshair type","<H")
                view = self.value(at,kind,"allowed view type","<H")
                if view != target_view:
                    continue
                bitmap = self.dependency(at,kind,"crosshair bitmap","bitm")
                if bitmap is None:
                    continue
                for item, child in self.rows(at,kind,"crosshair overlays",16):
                    flags = self.value(item,child,"flags","<I")
                    if not (flags & 4):
                        continue
                    ox,oy = self.value(item,child,"anchor offset","<2h")
                    sx = self.value(item,child,"width scale","<f")
                    sy = self.value(item,child,"height scale","<f")
                    seq = self.value(item,child,"sequence index","<h")
                    if not (0 < sx <= 4 and 0 < sy <= 4):
                        raise SourceError("UNSUPPORTED_FORMAT","Unsupported scope overlay scale")
                    if ctype == 0 and (flags & 2):
                        decoded = self.decode_bitmap_index(bitmap,seq)
                        img = Image.frombytes("RGBA",(decoded.width,decoded.height),decoded.rgba)
                        cross_pieces.append((img,(ox,oy,sx,sy,seq),{
                            "bitmap":bitmap.name,"bitmap_datum":bitmap.datum,"image":seq,
                            "offset":[ox,oy],"rgba_sha256":_sha(decoded.rgba)}))
                    elif ctype == 1 and not (flags & 2):
                        for frame in range(min(zoom_levels,2)):
                            img, ev = self.crop(bitmap,seq,frame)
                            badges.append((frame+1,img,(ox,oy,sx,sy),{**ev,"frame":frame,"offset":[ox,oy]}))
        if mask_image is None:
            raise SourceError("MISSING_SOURCE","Zoomed weapon is missing its original scope mask")
        return mask_image,mask_trace,cross_pieces,badges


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


# Order agrees with HcSeatReticle. The first four slots exist on both editions.
_VEHICLE_SLOTS = {"HC_WARTHOG_XBOX":1, "HC_WARTHOG_PC":1, "HC_GHOST_XBOX":2,
                   "HC_GHOST_PC":2, "HC_SCORPION_XBOX":3, "HC_SCORPION_PC":3,
                   "HC_ROCKET_WARTHOG":4, "HC_BANSHEE":5, "HC_GUN_TURRET":6}


def _vehicle_reticles(hud, edition):
    from .gameplay_vehicle_sources import MULTIPLAYER_VEHICLE_SPECS
    slots = {}
    driver_flag = 1 << hud.definitions.bitfields["UnitSeatFlags"]["fields"].index("driver")
    def one(items):
        if len(items) != 1:
            raise SourceError("MISSING_SOURCE","Missing or ambiguous vehicle HUD binding")
        return items[0]

    def add(slot, owner, definition, bitmap, row, prefix=""):
        if bitmap is None:
            raise SourceError("MISSING_SOURCE","Missing vehicle HUD sprite atlas")
        def read(name, fmt):
            return hud.value(*row, prefix + name, "<" + fmt)
        seq = read("sequence index","h")
        ox,oy = read("anchor offset","2h")
        sx,sy = read("width scale","f"),read("height scale","f")
        flags,tint = read("scaling flags","H"),read("default color","I")
        if flags & ~3 or not (0 < sx <= 4 and 0 < sy <= 4):
            raise SourceError("UNSUPPORTED_FORMAT","Unsupported vehicle reticle scale")
        image,trace = hud.crop(bitmap,seq)
        group = hud.rows(bitmap.address,"Bitmap","bitmap group sequence",256)[seq]
        sprite = one(hud.rows(*group,"sprites",256))
        rx,ry = hud.value(*sprite,"registration point","<2f")
        atlas = hud.decode_bitmap_index(bitmap,trace["image"])
        pivot = rx*atlas.width,ry*atlas.height
        if not (0 <= pivot[0] <= image.width and 0 <= pivot[1] <= image.height):
            raise SourceError("INTEGRITY","Invalid vehicle HUD registration")
        placement = (ox,oy,sx,sy,flags,tint)
        frames = [_project(image,placement,split,pivot) for split in (0,1)]
        evidence = dict(trace,slot=slot,hud=definition.name,hud_datum=definition.datum,
                        placement=placement,registration=pivot,owners=[owner])
        if slot in slots:
            previous,details = slots[slot]
            if slot != 0 or previous != frames or details["hud_datum"] != definition.datum:
                raise SourceError("INTEGRITY","Conflicting vehicle reticle sources")
            details["owners"].append(owner)
        else:
            slots[slot] = frames,evidence

    for tag in hud.reader.tags:
        if tag.group_name != "vehi":
            continue
        spec = MULTIPLAYER_VEHICLE_SPECS.get((edition,tag.name))
        if spec is None:
            continue
        slot = _VEHICLE_SLOTS[spec[0]]
        if slot in (1,4):
            seat = one([row for row in hud.rows(tag.address,"Vehicle","seats",16)
                        if hud.value(*row,"flags","<I") & driver_flag])
            ref = one(hud.rows(*seat,"unit hud interface",4))
            unit = hud.dependency(*ref,"hud","unhi")
            if not unit or hud.value(unit.address,"UnitHUDInterface","anchor","<H") != 4:
                raise SourceError("UNSUPPORTED_FORMAT","Expected center-anchored driver HUD")
            row = unit.address,"UnitHUDInterface"
            bitmap = hud.dependency(*row,"hud background interface bitmap","bitm")
            add(0, tag.name, unit, bitmap, row, "hud background ")
        mount = one(hud.rows(tag.address,"Vehicle","weapons",8))
        gun = hud.dependency(*mount,"weapon","weap")
        definition = gun and hud.dependency(gun.address,"Weapon","hud interface","wphi")
        if definition is None:
            raise SourceError("MISSING_SOURCE","Missing mounted HUD")
        cross = one([row for row in hud.rows(definition.address,"WeaponHUDInterface","crosshairs",19)
                     if hud.value(*row,"crosshair type","<H") == 0])
        overlay = one(hud.rows(*cross,"crosshair overlays",16))
        if hud.value(*cross,"allowed view type","<H") or hud.value(*overlay,"flags","<I") != 1:
            raise SourceError("UNSUPPORTED_FORMAT","Unsupported mounted overlay")
        add(slot,tag.name,definition,hud.dependency(*cross,"crosshair bitmap","bitm"),overlay)
        slots[slot][1]["weapon"] = gun.name
    if sorted(slots) != list(range(4 if edition == "xbox" else 7)):
        raise SourceError("MISSING_SOURCE","Incomplete vehicle HUD inventory")
    return slots


def _project(image, placement, split, registration=None):
    ox,oy,sx,sy,flags,tint = placement
    size_scale = .25 if split and not flags&2 else .5
    offset_scale = .25 if split and not flags&1 else .5
    src_rgb = image.convert("RGB")
    src_bounds = src_rgb.getbbox()
    if src_bounds is None:
        raise SourceError("INTEGRITY","Original reticle resolves to no visible pixels")
    src_peak = max(v[1] for v in src_rgb.getextrema())
    bw,bh = src_bounds[2]-src_bounds[0],src_bounds[3]-src_bounds[1]
    if bw <= 10 and bh <= 10 and sx == 1.0 and sy == 1.0:
        # Preserve native 1px-stroke micro-reticles (e.g., sniper central ring+dot) without bilinear erasure.
        rgb = src_rgb.crop(src_bounds)
        rgb = rgb.point([((v*((tint>>shift)&255)+127)//255) for shift in (16,8,0) for v in range(256)])
        x,y = round(ox*offset_scale)-bw//2,round(oy*offset_scale)-bh//2
        packed = rgb.convert("RGBA")
        return x,y,packed.width,packed.height,packed.tobytes()
    width,height = max(1,round(image.width*sx*size_scale)),max(1,round(image.height*sy*size_scale))
    if width > 96 or height > 96:
        raise SourceError("CAPACITY","Reticle exceeds the Saturn overlay limit")
    rgb = src_rgb.resize((width,height),Image.Resampling.BILINEAR)
    dst_peak = max(v[1] for v in rgb.getextrema())
    if 0 < dst_peak < src_peak:
        rgb = rgb.point([min(255,(v*src_peak+dst_peak//2)//dst_peak) for _ in range(3) for v in range(256)])
    rgb = rgb.point([((v*((tint>>shift)&255)+127)//255) for shift in (16,8,0) for v in range(256)])
    bounds = rgb.getbbox()
    if bounds is None:
        raise SourceError("INTEGRITY","Original reticle resolves to no visible pixels")
    x,y = round(ox*offset_scale)-width//2+bounds[0],round(oy*offset_scale)-height//2+bounds[1]
    if registration is not None:
        x += width//2 - round(registration[0]*width/image.width)
        y += height//2 - round(registration[1]*height/image.height)
    packed = rgb.crop(bounds).convert("RGBA")
    return x,y,packed.width,packed.height,packed.tobytes()


def encode_scope_rle2(grid, width, height):
    """Encode a 2-bit-per-pixel (codes 0..3) scope grid into compact 1-byte RLE tokens."""
    if width <= 0 or height <= 0 or len(grid) != height:
        raise SourceError("INVALID_ARGUMENT","Invalid scope RLE dimensions")
    out = bytearray()
    for row in grid:
        if len(row) != width:
            raise SourceError("INVALID_ARGUMENT","Scope RLE row width mismatch")
        x = 0
        while x < width:
            code = row[x]
            if not 0 <= code <= 3:
                raise SourceError("INVALID_ARGUMENT","Scope RLE code out of range")
            run = 1
            while x+run < width and row[x+run] == code and run < 64:
                run += 1
            out.append(((run-1) << 2) | code)
            x += run
    if len(out) > 65535:
        raise SourceError("CAPACITY","Encoded scope overlay exceeds 64 KiB RLE limit")
    return bytes(out)


def decode_scope_rle2(payload, width, height):
    """Decode a 1-byte RLE2 scope payload back to a height x width grid of codes 0..3."""
    grid = [[0]*width for _ in range(height)]
    x = y = 0
    for token in payload:
        run = (token >> 2) + 1
        code = token & 3
        while run > 0 and y < height:
            step = min(run, width - x)
            for i in range(step):
                grid[y][x+i] = code
            x += step
            run -= step
            if x >= width:
                x = 0
                y += 1
    if x != 0 or y != height:
        raise SourceError("INTEGRITY","Scope RLE stream pixel count mismatch")
    return grid


def _cook_scope_overlay(mask_image, cross_pieces, split):
    vw,vh,vx,vy,ref_h = SCOPE_VIEWPORTS[split]
    sx_view,sy_view = vw/640.0,vh/ref_h
    mask_l = mask_image.split()[0]
    mw,mh = mask_l.size
    mp = mask_l.load()
    grid = [[0]*vw for _ in range(vh)]
    for y in range(vh):
        sy0 = int(y*mh/vh)
        sy1 = max(sy0+1,min(mh,int((y+1)*mh/vh)))
        row = grid[y]
        for x in range(vw):
            sx0 = int(x*mw/vw)
            sx1 = max(sx0+1,min(mw,int((x+1)*mw/vw)))
            peak = total = count = 0
            for yy in range(sy0,sy1):
                for xx in range(sx0,sx1):
                    v = mp[xx,yy]
                    if v > peak:
                        peak = v
                    total += v
                    count += 1
            if peak >= 192:
                row[x] = 2
            elif total >= 48*count:
                row[x] = 1
    cx0,cy0 = -vx,-vy
    for idx,(img,(ox,oy,sx,sy,_),_) in enumerate(cross_pieces):
        ch = img.split()[0]
        sw,sh = ch.size
        sp = ch.load()
        tw = max(1,round(sw*sx*sx_view))
        th = max(1,round(sh*sy*sy_view))
        x_start = cx0+round(ox*sx_view)-tw//2
        y_start = cy0+round(oy*sy_view)-th//2
        # Horizontal/vertical center stadia bars (indices >= 2) turn red on enemy lock (code 3);
        # outer elevation tick bars (indices 0..1) use static cyan rim/ticks (code 2) and dark body (code 1).
        hi_code = 3 if idx >= 2 else 2
        for ty in range(th):
            dy = y_start+ty
            if not 0 <= dy < vh:
                continue
            sy0 = int(ty*sh/th)
            sy1 = max(sy0+1,min(sh,int((ty+1)*sh/th)))
            row = grid[dy]
            for tx in range(tw):
                dx = x_start+tx
                if not 0 <= dx < vw:
                    continue
                sx0 = int(tx*sw/tw)
                sx1 = max(sx0+1,min(sw,int((tx+1)*sw/tw)))
                peak = 0
                for yy in range(sy0,sy1):
                    for xx in range(sx0,sx1):
                        v = sp[xx,yy]
                        if v > peak:
                            peak = v
                if peak >= 175:
                    row[dx] = hi_code
                elif peak >= 60 and row[dx] == 0:
                    row[dx] = 1
    rle = encode_scope_rle2(grid,vw,vh)
    return vx,vy,vw,vh,rle


def _cook_scope_badge(badge_image, placement, split):
    vw,vh,_,_,ref_h = SCOPE_VIEWPORTS[split]
    ox,oy,sx,sy = placement
    scale = 0.40 if split else 0.50
    ch = badge_image.split()[0]
    sw,sh = ch.size
    sp = ch.load()
    tw = max(1,round(sw*sx*scale))
    th = max(1,round(sh*sy*scale))
    grid = [[0]*tw for _ in range(th)]
    x0,y0,x1,y1 = tw,th,0,0
    for ty in range(th):
        sy0 = int(ty*sh/th)
        sy1 = max(sy0+1,min(sh,int((ty+1)*sh/th)))
        for tx in range(tw):
            sx0 = int(tx*sw/tw)
            sx1 = max(sx0+1,min(sw,int((tx+1)*sw/tw)))
            peak = 0
            for yy in range(sy0,sy1):
                for xx in range(sx0,sx1):
                    v = sp[xx,yy]
                    if v > peak:
                        peak = v
            if peak >= 120:
                grid[ty][tx] = 2
                if tx < x0: x0 = tx
                if ty < y0: y0 = ty
                if tx+1 > x1: x1 = tx+1
                if ty+1 > y1: y1 = ty+1
    if x0 >= x1 or y0 >= y1:
        raise SourceError("INTEGRITY","Zoom badge resolved to no visible pixels")
    cropped = [row[x0:x1] for row in grid[y0:y1]]
    cw,ch_out = x1-x0,y1-y0
    px = round(ox*(vw/640.0))-tw//2+x0
    py = round(oy*(vh/ref_h))-th//2+y0
    rle = encode_scope_rle2(cropped,cw,ch_out)
    return px,py,cw,ch_out,rle


def _exact_palette(rows):
    """Use a shared table only if every original RGBA value fits."""
    colors = {}
    for _,(_,_,_,_,rgba) in rows:
        for i in range(0,len(rgba),4):
            colors.setdefault(rgba[i:i+4],len(colors))
            if len(colors) > 256:
                return None
    return colors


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
    rows, scope_rows, evidence, scope_evidence = [], [], [], []
    vehicles = []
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
            for slot,(frames,trace) in _vehicle_reticles(hud,edition).items():
                vehicles.append(dict(trace,edition=edition,map=name,cache_sha256=reader.sha256))
                for split,frame in enumerate(frames):
                    rows.append(((edition_id,split,len(WEAPON_NAMES)+slot),frame))
            for weapon_id,weapon in enumerate(WEAPON_NAMES[:count]):
                image,placement,trace = _reticle(hud,weapon)
                evidence.append({"edition":edition,"map":name,"cache_sha256":reader.sha256,"weapon":weapon,**trace})
                for split in (0,1):
                    rows.append(((edition_id,split,weapon_id),_project(image,placement,split)))
                    scoped = hud.scope(weapon,split)
                    if scoped is None:
                        continue
                    mask_image,mask_trace,cross_pieces,badges = scoped
                    ov = _cook_scope_overlay(mask_image,cross_pieces,split)
                    scope_rows.append(((edition_id,split,weapon_id,0),ov))
                    badge_traces = []
                    for kind,badge_img,badge_place,badge_ev in badges:
                        cooked = _cook_scope_badge(badge_img,badge_place,split)
                        scope_rows.append(((edition_id,split,weapon_id,kind),cooked))
                        badge_traces.append({**badge_ev,"kind":kind,"rle_bytes":len(cooked[4])})
                    scope_evidence.append({
                        "edition":edition,"map":name,"cache_sha256":reader.sha256,
                        "weapon":weapon,"split":split,"mask":mask_trace,
                        "crosshairs":[c[2] for c in cross_pieces],
                        "badges":badge_traces,"rle_bytes":len(ov[4])})
    index,pixels,offsets = bytearray(),bytearray(),{}
    colors = _exact_palette(rows)
    version = 3 if colors else 2
    if colors:
        pixels.extend(b"".join(colors).ljust(1024,b"\x00"))
    start = HEADER.size+len(rows)*ROW.size
    for key,(x,y,width,height,rgba) in sorted(rows):
        if rgba not in offsets:
            offsets[rgba] = start+len(pixels)
            if colors:
                pixels.extend(colors[rgba[i:i+4]] for i in range(0,len(rgba),4))
            else:
                pixels.extend(rgba)
        index.extend(ROW.pack(*key,0,x,y,width,height,offsets[rgba]))
    ext_start = start+len(pixels)
    scope_index,scope_blobs,scope_offsets = bytearray(),bytearray(),{}
    blob_base = ext_start+SCOPE_HEAD.size+len(scope_rows)*ROW.size
    for key,(x,y,width,height,rle) in sorted(scope_rows):
        if rle not in scope_offsets:
            scope_offsets[rle] = blob_base+len(scope_blobs)
            scope_blobs.extend(struct.pack(">H",len(rle))+rle)
        scope_index.extend(ROW.pack(*key,x,y,width,height,scope_offsets[rle]))
    scope_ext = (SCOPE_HEAD.pack(b"HCSC",len(scope_rows),0)
                 + scope_index + scope_blobs
                 + SCOPE_FOOT.pack(b"HCSZ",ext_start))
    total_bytes = ext_start+len(scope_ext)
    data = HEADER.pack(b"HCHR",version,len(rows),total_bytes)+index+pixels+scope_ext
    if len(data) > MAX_BYTES:
        raise SourceError("CAPACITY","Cooked reticle bank exceeds the live overlay budget")
    receipt = {"schema":"saturn-reticles-v1","file":"RETICLE.HUD","sha256":_sha(data),
               "entries":len(rows),"scope_entries":len(scope_rows),"bytes":len(data),
               "sources":evidence,"scopes":scope_evidence,"vehicle_reticles":vehicles,"bank_version":version,
               "limits":["Additive Saturn reticle composition with 2-bit RLE owned scope masks, crosshairs, and 2x/10x badges.",
                         "Exact original HUD alpha blend, warning flashes, and night-vision desaturation remain open."]}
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

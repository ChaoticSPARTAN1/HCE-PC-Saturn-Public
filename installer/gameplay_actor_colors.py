"""Cook profile-color variants of the original multiplayer biped sprite."""

from array import array
import json
import os
import struct
import sys

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_runtime import verify_retail_physics
from .gameplay_runtime_sprites import _Raster, _Texture, _read, _sha, _source_pose, _source_rows
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import load_palette
from .source_world import fields
from .xiso import _private_output


COLORS = 18
TEAM_COLORS = ((255, 0, 0), (0, 0, 255))
PROFILE_COLOR_OFFSET = 2034304
PROFILE_COLOR_SHA = "1a359e1b4ea25af0b08dfe89b383fdc3ee2b2dca14d60d5aa8860059cee9e89f"
SOURCES = (("beavercreek", "xbox"), ("timberland", "pc"))
ACTOR_PATH = "characters\\cyborg_mp\\cyborg_mp"


def _profile_palette(authority):
    verify_retail_physics(authority)
    data = _read(authority, 2535424)
    table = data[PROFILE_COLOR_OFFSET:PROFILE_COLOR_OFFSET+COLORS*4]
    if _sha(table) != PROFILE_COLOR_SHA:
        raise SourceError("INTEGRITY", "Original multiplayer profile palette differs")
    return [((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255)
            for rgb, in struct.iter_unpack("<I", table)]


class _MaskedTexture:
    def __init__(self, base, mask, channel, evidence):
        self.base, self.mask, self.channel, self.evidence = base, mask, channel, evidence
        self.uv_scale = base.uv_scale

    def color(self, u, v):
        red, green, blue, alpha = self.base.sample(u,v)
        if self.base.alpha_test and alpha <= 127:
            return 0
        weight = self.mask.sample(u,v)[self.channel] if self.mask else 0
        return 1 << 32 | weight << 24 | blue << 16 | green << 8 | red


class _ActorMaterials:
    def __init__(self, materials, edition):
        self.materials, self.edition, self.cached = materials, edition, {}

    def shader(self, datum):
        if datum not in self.cached:
            self.cached[datum] = self._shader(datum)
        return self.cached[datum]

    def _shader(self, datum):
        source = self.materials
        base, unsupported = source.shader(datum)
        if unsupported:
            return base, unsupported
        node = source.nodes[datum]
        layout = fields(source.definitions,node["structure"])
        raw = source.reader.read(node["address"],source.definitions.size(node["structure"]))
        channel = 2 if self.edition == "xbox" or struct.unpack_from("<H",raw,layout["shader model flags"][0])[0] & 64 else 3
        selection = struct.unpack_from("<H",raw,layout["change color source"][0])[0]
        if selection == 0:
            return _MaskedTexture(base,None,channel,base.evidence), None
        if selection > 4:
            raise SourceError("INTEGRITY", "Original actor change color source is invalid")
        mask_datum = source.edges.get((datum,"/multipurpose map"))
        if mask_datum not in source.images:
            raise SourceError("MISSING_SOURCE", "Actor change-color mask is absent")
        image = source.images[mask_datum]
        plane = next(row for row in image["planes"] if row["provenance"]["mip"] == row["provenance"]["source_face"] == 0)
        rgba = source.chunk(plane["chunk"])
        if len(rgba) != plane["width"]*plane["height"]*4 or _sha(rgba) != plane["provenance"]["rgba_sha256"]:
            raise SourceError("INTEGRITY", "Original actor color mask changed")
        trace = {**base.evidence,"mask_datum":mask_datum,"mask_channel":channel,"change_source":selection,
                 "mask_sha256":_sha(rgba)}
        mask = _Texture(plane["width"],plane["height"],rgba,False,base.uv_scale,trace)
        return _MaskedTexture(base,mask,channel,trace), None


def _bake(reader, definitions, name, edition, resources, palette, check):
    animation, models, materials, trace = _source_rows(
        reader,definitions,map_name=name,resource=resources,palette=palette,
        actors_root=None,animations_root=None,check=check,actor_only=True)
    (graph, binding), = [(g,b) for g in animation["graphs"] for b in g["bindings"]
                        if b["object_path"] == ACTOR_PATH and b["role"] == "animation graph"]
    clip, = [i for i,row in enumerate(graph["data"]["values"]["animations"])
             if row["values"]["name"] == "stand rifle idle"]
    polygons, source = _source_pose(graph,binding,models,_ActorMaterials(materials,edition),clip,0,check)
    vertices = [v for triangle,_ in polygons for v in triangle]
    height = max(v[2] for v in vertices) - min(v[2] for v in vertices)
    center = min(v[2] for v in vertices) + height/2
    raster = _Raster(160)
    raster.pixels = array("Q",[0]) * len(raster.pixels)
    distance = max(v[0] for v in vertices) + max(height, 1.0)
    for triangle, texture in polygons:
        raster.triangle([(distance-x,-y,z-center,u,v) for x,y,z,u,v in triangle],texture)
    covered = [(i % 320,i // 320) for i,pixel in enumerate(raster.pixels) if pixel]
    if not covered:
        raise SourceError("INTEGRITY", "Original cyborg pose has no visible pixels")
    left, right = min(x for x,_ in covered) & ~7, (max(x for x,_ in covered)+8) & ~7
    top, bottom = min(y for _,y in covered), max(y for _,y in covered)+1
    pixels = [raster.pixels[y*320+x] for y in range(top,bottom) for x in range(left,right)]
    masked = sum(bool((p >> 24) & 255) for p in pixels)
    if not 0 < masked < len(covered):
        raise SourceError("INTEGRITY", "Actor sprite lacks both masked and unmasked texels")
    return (right-left,bottom-top),pixels,{"edition":edition,"map":name,"clip":clip,"frame":0,
                                          "masked_pixels":masked,"opaque_pixels":len(covered),**trace,**source}


def _colorize(pixels, color):
    result = array("H")
    for p in pixels:
        if not p:
            result.append(0)
            continue
        mask = (p >> 24) & 255
        rgb = []
        for c,tint in enumerate(color):
            base = (p >> (c*8)) & 255
            multiplier = 255 - mask + (mask*tint+127)//255
            rgb.append(((base*multiplier+127)//255) >> 3)
        result.append(0x8000 | rgb[0] | rgb[1] << 5 | rgb[2] << 10)
    if sys.byteorder == "little":
        result.byteswap()
    return result.tobytes()


def build_actor_color_bundle(*, catalogue, definitions, xbe_path, output, palette, cancel=None, progress=None):
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR", "Actor sprite output or staging already exists")
    budget = Budget(240,cancel,progress)
    def check():
        budget.check()
        return False
    rgb = _profile_palette(xbe_path)
    palette = load_palette(palette)
    bank = bytearray(struct.pack(">4s2H",b"HCCS",2,COLORS))
    variants, team_frames = [], []
    for name,edition in SOURCES:
        budget.check(stage="actor-color-sprites",map=name)
        source = sources[edition+":"+name]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(source["path"],limits=ReadLimits(),cancel=check)
        if reader.sha256 != source["sha256"] or reader.header["name"] != name:
            raise SourceError("INTEGRITY", "Original actor cache changed")
        dimensions,pixels,evidence = _bake(reader,definitions,name,edition,
            sources["pc:bitmaps"] if edition == "pc" else None,palette,check)
        width,height = dimensions
        bank.extend(struct.pack(">2H",width,height))
        start = len(bank)
        for color in rgb:
            bank.extend(_colorize(pixels,color))
        team_frames.append(tuple(_colorize(pixels,color) for color in TEAM_COLORS))
        variants.append({"width":width,"height":height,"offset":start,"frame_bytes":width*height*2,**evidence})
    for edition,frames in zip(variants,team_frames):
        edition["team_offset"] = len(bank)
        for frame in frames:
            bank.extend(frame)
    receipt = {"schema":"saturn-actor-color-sprites-v1","file":"ACTORCOL.HCC","sha256":_sha(bank),
               "colors":rgb,"palette_sha256":PROFILE_COLOR_SHA,"poses":variants,"version":2,
               "team_colors":TEAM_COLORS,
               "team_color_authority":"Original team change-color path uses global red and blue RGB endpoints.",
               "limits":["One front-facing original idle pose per edition. Base and change-color passes only.",
                         "Full actor lighting, reflection, detail, animation and directions remain open."]}
    stage.mkdir(parents=True)
    for filename,data in (("ACTORCOL.HCC",bank),("MANIFEST.json",(json.dumps(receipt,sort_keys=True,indent=2)+"\n").encode())):
        path = stage/filename
        with path.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(data):
            raise SourceError("INTEGRITY", "Actor color sprite output failed readback")
    budget.check()
    stage.rename(target)
    return receipt

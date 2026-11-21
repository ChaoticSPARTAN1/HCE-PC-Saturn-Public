"""Cook a stationary cloth and pole presentation from the original CTF tags."""

from contextlib import nullcontext
import hashlib
import json
import os
from pathlib import Path
import struct
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_runtime_sprites import _Materials, _Raster, MAX_PACK
from .pc_cache_reader import PcCacheReader
from .source_actor_materials import prepare_actor_materials
from .source_bitmaps import PixelLimits, bitmap_records, decode_image, load_palette
from .source_models import extract_models
from .source_pack import PackLimits, encode_pack, fixed, inspect_pack
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_pose import model_bind, point
from .source_world import _block, _dependency, fields
from .xiso import _private_output


FILENAME = "CTFFLAG.HCF"
HEADER = struct.Struct(">4sIII")
ROW = struct.Struct(">4H4i3I")
FLAG_SOURCES = (("xbox", "beavercreek"), ("pc", "timberland"))


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _tag(reader, definitions, address, structure, member):
    tag = reader.tag(_dependency(reader, address + fields(definitions, structure)[member][0]))
    if tag is None:
        raise SourceError("MISSING_SOURCE", "Original flag dependency is absent")
    return tag


def _cloth(reader, definitions, widget, field, resources, palette, check):
    shader = _tag(reader, definitions, widget.address, "Flag", field)
    kind = definitions.fourcc_struct(shader.group)
    if kind not in ("ShaderTransparentGeneric", "ShaderTransparentChicago"):
        raise SourceError("UNSUPPORTED_FORMAT", "Unqualified flag cloth shader")
    count, address, stride, map_kind = _block(reader, definitions, shader.address, kind, "maps")
    if count != 1:
        raise SourceError("UNSUPPORTED_FORMAT", "Original flag cloth requires a multistage map")
    raw = reader.read(address, stride)
    layout = fields(definitions, map_kind)
    transform = tuple(struct.unpack_from("<f", raw, layout["map " + name][0])[0]
                      for name in ("u scale", "v scale", "u offset", "v offset", "rotation"))
    if transform != (1.0, 1.0, 0.0, 0.0, 0.0):
        raise SourceError("UNSUPPORTED_FORMAT", "Original flag cloth requires a transformed map")
    texture = _tag(reader, definitions, address, map_kind, "map")
    limits = PixelLimits()
    if resources is None:
        record, = bitmap_records(reader, definitions, texture, limits=limits)
        image = decode_image(reader, texture, record, limits=limits, palette=palette, cancel=check)
    else:
        record, = pc_bitmap_records(reader, definitions, texture, resources, limits=limits)
        image = decode_pc_image(reader, texture, record, resources, limits=limits, palette=palette, cancel=check)
    return image, {"shader": shader.name, "shader_datum": shader.datum,
                   "bitmap": texture.name, "bitmap_datum": texture.datum, "rgba_sha256": _sha(image.rgba)}


class _ClothTexture:
    evidence = {"two_sided": True}

    def __init__(self, image):
        self.image = image

    def color(self, u, v):
        image = self.image
        x = min(image.width-1,max(0,int(u*image.width)))
        y = min(image.height-1,max(0,int(v*image.height)))
        start = (y*image.width+x)*4
        r, g, b, a = image.rgba[start:start+4]
        return 0 if a < 128 else 0x8000 | (r >> 3) | (g >> 3) << 5 | (b >> 3) << 10


def _pole(reader, definitions, model, resources, palette, check):
    snapshot = extract_models(reader,definitions,model_datums={model.datum},cancel=check)
    material_pack = prepare_actor_materials(reader,definitions,snapshot,{model.datum},
        resource_path=resources.path if resources else None,
        expected_resource_sha256=resources.sha256 if resources else None,
        palette=palette,limits=PackLimits(bytes=MAX_PACK),cancel=check)
    raw = encode_pack(material_pack,limit=MAX_PACK)
    materials = _Materials(reader,definitions,raw,inspect_pack(raw,limit=MAX_PACK))
    row, = snapshot["models"]
    values = row["data"]["values"]
    transforms, _ = model_bind(row)
    markers = {}
    for marker in values["markers"]:
        name = marker["values"]["name"]
        if name not in ("flag top","flag bottom"):
            continue
        instance, = marker["values"]["instances"]
        source = instance["values"]
        markers[name] = point(transforms[source["node index"]],source["translation"])
    if markers.keys() != {"flag top","flag bottom"}:
        raise SourceError("MISSING_SOURCE", "Original flag cloth attachment markers are absent")
    triangles = []
    selected = {region["values"]["permutations"][0]["values"]["super high"] for region in values["regions"]}
    for index in sorted(selected):
        for part in values["geometries"][index]["values"]["parts"]:
            check()
            source = part["payload"]
            shader = values["shaders"][part["values"]["shader index"]]["values"]["shader"]["datum"]
            texture, missing = materials.shader(shader)
            if missing:
                raise SourceError("UNSUPPORTED_FORMAT", "An original flag pole shader has no qualified base pass")
            uv = (values["base map u scale"]*texture.uv_scale[0],values["base map v scale"]*texture.uv_scale[1])
            vertices = [(*v["position"],v["uv"][0]*uv[0],v["uv"][1]*uv[1]) for v in source["vertices"]]
            strip = source["indices"]
            for i, (a,b,c) in enumerate(zip(strip,strip[1:],strip[2:])):
                if len({a,b,c}) == 3:
                    triangles.append(((vertices[b],vertices[a],vertices[c]) if i & 1 else
                                      (vertices[a],vertices[b],vertices[c]),texture))
    return markers, triangles, {"model":model.name,"model_datum":model.datum,
                                "model_sha256":row["retained_sha256"],"material_pack_sha256":_sha(raw)}


def _raster(pole, image, top, bottom, width):
    x,y,z = top
    cloth = ((x,y,z,0,0),(x,y+width,z,1,0),
             (bottom[0],bottom[1]+width,bottom[2],1,1),(*bottom,0,1))
    texture = _ClothTexture(image)
    triangles = pole + [(cloth[:3],texture),((cloth[0],cloth[2],cloth[3]),texture)]
    raster = _Raster(112)
    for vertices, material in triangles:
        raster.triangle([(1.4-x,-y,z-0.42,u,v) for x,y,z,u,v in vertices],material)
    bounds,pixels,coverage = raster.crop()
    left, offset_y, w,h = bounds
    if not coverage or w > 128 or h > 128:
        raise SourceError("CAPACITY", "Original flag sprite extent exceeds the Saturn budget")
    world_per_pixel = 1.4/raster.focal
    world = (fixed(w*world_per_pixel),fixed(h*world_per_pixel),
             fixed((160-left)*world_per_pixel),fixed((56+0.42/world_per_pixel-offset_y)*world_per_pixel))
    return (w,h),pixels,world


def build_ctf_flag_bundle(*, catalogue, definitions, output, palette, cancel=None, progress=None):
    """Build private retail-derived flag presentation data for both editions."""
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR", "Flag sprite output or staging already exists")
    budget = Budget(240,cancel,progress)

    def check():
        budget.check()
        return False

    palette = load_palette(palette)
    bank = bytearray(2048)
    evidence = []
    for eid,(edition,name) in enumerate(FLAG_SOURCES):
        budget.check(stage="cook-ctf-flags",map=name)
        source = sources[edition+":"+name]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(source["path"],limits=ReadLimits(),cancel=check)
        if reader.sha256 != source["sha256"] or reader.header["name"] != name:
            raise SourceError("INTEGRITY", "Original flag source differs from the checked cache")
        globals_, = [t for t in reader.tags if t.group_name == "matg" and t.name == "globals\\globals"]
        count,address,_,kind = _block(reader,definitions,globals_.address,"Globals","multiplayer information")
        if count != 1:
            raise SourceError("INTEGRITY", "Original multiplayer flag binding is ambiguous")
        weapon = _tag(reader,definitions,address,kind,"flag")
        model = _tag(reader,definitions,weapon.address,"Weapon","model")
        count,address,_,kind = _block(reader,definitions,weapon.address,"Weapon","widgets")
        if count != 1:
            raise SourceError("INTEGRITY", "Original flag weapon requires one cloth widget")
        widget = _tag(reader,definitions,address,kind,"reference")
        shape = fields(definitions,"Flag")
        width,height = (struct.unpack("<h",reader.read(widget.address+shape[k][0],2))[0] for k in ("width","height"))
        cell = struct.unpack("<f",reader.read(widget.address+shape["cell width"][0],4))[0]
        if not 1 < width <= 64 or not 1 < height <= 64 or not 0 < cell <= 1:
            raise SourceError("INTEGRITY", "Original flag cloth cell dimensions differ")
        pc = sources["pc:bitmaps"] if edition == "pc" else None
        context = (PcBitmapResources(pc["path"],expected_sha256=pc["sha256"],cancel=check) if pc else nullcontext(None))
        with context as resources:
            markers,pole,source_model = _pole(reader,definitions,model,resources,palette,check)
            for team,field in enumerate(("red flag shader","blue flag shader")):
                image,material = _cloth(reader,definitions,widget,field,resources,palette,check)
                (w,h),pixels,(w_q16,h_q16,x_q16,y_q16) = _raster(
                    pole,image,markers["flag top"],markers["flag bottom"],(width-1)*cell)
                ROW.pack_into(bank,HEADER.size+len(evidence)*ROW.size,
                                 eid,team,w,h,w_q16,h_q16,x_q16,y_q16,len(bank),len(pixels),zlib.crc32(pixels))
                bank.extend(pixels)
                bank.extend(bytes(-len(bank)%2048))
                evidence.append({"edition":edition,"team":team,"cache_sha256":reader.sha256,
                                 "flag_weapon_datum":weapon.datum,"flag_widget_datum":widget.datum,
                                 "cloth_cells":[width,height],"cloth_width":(width-1)*cell,
                                 "markers":markers,"width":w,"height":h,"pixel_sha256":_sha(pixels),
                                 **material,**source_model})
    HEADER.pack_into(bank,0,b"HCFL",1,len(evidence),len(bank))
    report = {"schema":"saturn-ctf-flag-sprites-v1","file":FILENAME,"sha256":_sha(bank),"bytes":len(bank),
              "rows":evidence,"cooker_sha256":_sha(Path(__file__).read_bytes()),
              "limitations":["Static cloth approximation at source attachments with RGB555 alpha test.",
                             "Cloth physics, carried first-person flag and full flag shader effects remain open."]}
    stage.mkdir(parents=True)
    for filename,data in ((FILENAME,bank),("MANIFEST.json",(json.dumps(report,sort_keys=True,indent=2)+"\n").encode())):
        path = stage/filename
        with path.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if path.read_bytes() != data:
            raise SourceError("INTEGRITY", "Flag bundle differs after write")
    budget.check()
    _private_output(target)
    stage.rename(target)
    return report

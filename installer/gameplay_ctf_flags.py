"""Cook stationary flags and the Oddball skull from multiplayer globals."""

from contextlib import nullcontext
import hashlib
import math
import json
import os
from pathlib import Path
import struct
import zlib

from .objective_first_person import export_melee
from .objective_third_person import bake_objective_third_person
from .objective_motion import motion_block
from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_actor_colors import ACTOR_PATH, objective_grips
from .gameplay_runtime_sprites import (_Materials, _Raster, _arm_model_datum, _model_polygons,
                                      _source_pose, _source_rows, MAX_PACK)
from .pc_cache_reader import PcCacheReader
from .source_actor_materials import prepare_actor_materials
from .source_bitmaps import PixelLimits, bitmap_records, decode_image, load_palette
from .source_models import extract_models
from .source_pack import PackLimits, encode_pack, fixed, inspect_pack
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_pose import compose, model_bind, point
from .source_world import _block, _dependency, fields
from .xiso import _private_output


FILENAME = "CTFFLAG.HCF"
HEADER = struct.Struct(">4sIII")
ROW = struct.Struct(">4H4i3I")
FLAG_SOURCES = (("xbox", "beavercreek"), ("pc", "timberland"))
BALL_SLOT = 2


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _tag(reader, definitions, address, structure, member):
    tag = reader.tag(_dependency(reader, address + fields(definitions, structure)[member][0]))
    if tag is None:
        raise SourceError("MISSING_SOURCE", "Original objective dependency is absent")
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


def _objective_model(reader, definitions, model, resources, palette, check, marker_names):
    snapshot = extract_models(reader,definitions,model_datums={model.datum},cancel=check)
    material_pack = prepare_actor_materials(reader,definitions,snapshot,{model.datum},
        resource_path=resources.path if resources else None,
        expected_resource_sha256=resources.sha256 if resources else None,
        palette=palette,limits=PackLimits(bytes=MAX_PACK),cancel=check)
    raw = encode_pack(material_pack,limit=MAX_PACK)
    materials = _Materials(reader,definitions,raw,inspect_pack(raw,limit=MAX_PACK))
    row, = snapshot["models"]
    values = row["data"]["values"]
    transforms, inverse = model_bind(row)
    markers = {}
    for marker in values["markers"]:
        name = marker["values"]["name"]
        if name not in marker_names:
            continue
        if name in markers or len(marker["values"]["instances"]) != 1:
            raise SourceError("INTEGRITY", "Ambiguous objective attachment marker")
        instance, = marker["values"]["instances"]
        source = instance["values"]
        markers[name] = point(transforms[source["node index"]],source["translation"])
    if markers.keys() != marker_names:
        raise SourceError("MISSING_SOURCE", "Original objective attachment markers are absent")
    bind = [compose(node, inv) for node, inv in zip(transforms, inverse)]
    triangles, evidence = _model_polygons({model.datum: row}, {model.datum: bind}, materials, check)
    if not triangles or evidence["omitted_triangles"]:
        raise SourceError("UNSUPPORTED_FORMAT", "An objective shader has no qualified base pass")
    for shader in evidence["source_shaders"]:
        shader["shader"] = reader.tag(shader["shader_datum"]).name
        shader["bitmap"] = reader.tag(shader["bitmap_datum"]).name
    return markers, triangles, {"model":model.name,"model_datum":model.datum,
                                "model_sha256":row["retained_sha256"],"material_pack_sha256":_sha(raw),
                                **evidence}


def _ball_raster(triangles, ground):
    """Face the camera along -X, with the original ground point as sprite origin."""
    raster = _Raster(112)
    cx, cy = raster.width // 2, raster.height * 3 // 4
    scale = 640  # Orthographic samples per source world unit.

    def project(vertex):
        x, y, z, u, v = vertex
        px, py = cx + (y - ground[1]) * scale, cy + (ground[2] - z) * scale
        depth = 1 + ground[0] - x
        if not (0 <= px < raster.width and 0 <= py < raster.height and depth > 0):
            raise SourceError("CAPACITY", "Ball model leaves the original sprite projection")
        return px, py, depth, u, v

    for vertices, texture in triangles:
        raster._projected(*(project(v) for v in vertices), texture, perspective=False)
    (left, top, w, h), pixels, _ = raster.crop()
    if w > 48 or h > 48 or not (0 <= cx-left <= w and 0 <= cy-top <= h):
        raise SourceError("CAPACITY", "Ball sprite exceeds its texture or anchor bounds")
    return (w, h), pixels, tuple(fixed(v / scale) for v in (w, h, cx-left, cy-top))



def _pack_first_person(raster):
    """Preserve native camera framing, box-filtering only where the texture needs it."""
    (left, top, w, h), pixels, _ = raster.crop()
    if w <= 128 and h <= 128 and len(pixels) <= 17408:
        return (w, h), pixels, (w, h, left, top)
    # Preserve every visible texel and the viewport-relative anchor before halving.
    w = (w + 15) & ~15
    h = (h + 1) & ~1
    left = min(left, raster.width - w)
    top = min(top, raster.height - h)
    width, height = w // 2, h // 2
    output = bytearray(width * height * 2)
    for row in range(height):
        for col in range(width):
            i = (top + 2*row) * raster.width + left + 2*col
            samples = [raster.pixels[i+j] for j in (0, 1, raster.width, raster.width+1) if raster.pixels[i+j]]
            if len(samples) < 2:
                continue
            color = 0x8000
            for shift in (0, 5, 10):
                channel = sum((sample >> shift) & 31 for sample in samples)
                color |= ((channel + len(samples)//2) // len(samples)) << shift
            struct.pack_into(">H", output, 2 * (row*width + col), color)
    return (width, height), bytes(output), (w, h, left, top)


def _grip_binding(reader, definitions, actor, weapon):
    # The original graph assigns weapon labels to animation families and hand markers.
    offset = fields(definitions, "Weapon")["label"][0]
    label = reader.read(weapon.address + offset, 32).split(b"\0", 1)[0].decode("ascii")
    families = set()
    for stance in ("stand", "crouch"):
        matches = [group["values"] for unit in actor["data"]["values"]["units"]
                   if unit["values"]["label"] == stance for group in unit["values"]["weapons"]
                   if any(t["values"]["label"] == label for t in group["values"]["weapon types"])]
        if len(matches) != 1 or matches[0]["hand marker"] != "right hand" or matches[0]["grip marker"]:
            raise SourceError("UNSUPPORTED_FORMAT", "Original objective requires a different hand attachment")
        families.add(matches[0]["name"])
    if len(families) != 1:
        raise SourceError("INTEGRITY", "Objective weapon family changes between stances")
    return {"label": label, "weapon_family": families.pop(), "hand_marker": "right hand",
            "weapon_grip": "model origin", "actor_graph": actor["name"]}


def _first_person(reader, definitions, name, pc, palette, check, weapons):
    animation, models, materials, trace = _source_rows(
        reader, definitions, map_name=name, resource=pc, palette=palette,
        actors_root=None, animations_root=None, check=check)
    bindings = [(graph, b) for graph in animation["graphs"] for b in graph["bindings"]]
    actors = [graph for graph, b in bindings if b["role"] == "animation graph" and b["object_path"] == ACTOR_PATH]
    if len(actors) != 1:
        raise SourceError("MISSING_SOURCE", "Original multiplayer actor animation graph is ambiguous")
    motion = {}
    views = {}
    grips = {}
    for weapon in weapons:
        grips[weapon.datum] = _grip_binding(reader, definitions, actors[0], weapon)
        matches = [(graph, b) for graph, b in bindings if b["role"] == "first person animations"
                   and b["object_datum"] == weapon.datum]
        if len(matches) != 1 or not matches[0][1]["qualification"]["qualified"]:
            raise SourceError("MISSING_SOURCE", "Original objective first-person graph is not bound")
        graph, binding = matches[0]
        arm = _arm_model_datum(reader, binding)
        model = binding["qualification"]["components"][0]["model_datum"]
        values = graph["data"]["values"]
        weapons_fp = values["first person weapons"]
        if len(weapons_fp) != 1 or not weapons_fp[0]["values"]["animations"]:
            raise SourceError("MISSING_SOURCE", "Original first-person objective idle slot is absent")
        motion[weapon.datum] = export_melee(graph, binding, models, materials, arm, reader, check)
        clip = weapons_fp[0]["values"]["animations"][0]["values"]["animation"]
        if not 0 <= clip < len(values["animations"]) or values["animations"][clip]["values"]["name"] != "first-person idle":
            raise SourceError("INTEGRITY", "Original objective idle clip differs")
        triangles, evidence = _source_pose(graph, binding, models, materials, clip, 0, check, arm_datum=arm)
        if not triangles or evidence["omitted_triangles"]:
            raise SourceError("UNSUPPORTED_FORMAT", "Objective first-person shader requires another material pass")
        for shader in evidence["source_shaders"]:
            shader["shader"] = reader.tag(shader["shader_datum"]).name
            shader["bitmap"] = reader.tag(shader["bitmap_datum"]).name
        for height in (224, 112):
            check()
            raster = _Raster(height, track_arms=True)
            for vertices, texture, is_arm in triangles:
                raster.triangle(vertices, texture, is_arm=is_arm)
            if not any(raster.is_arm) or not any(raster.is_weapon):
                raise SourceError("INTEGRITY", "Original first-person objective or hands are invisible")
            sprite = _pack_first_person(raster)
            views[weapon.datum, height] = sprite, {
                "weapon": weapon.name, "weapon_datum": weapon.datum,
                "model": models[model]["name"], "model_sha256": models[model]["retained_sha256"],
                "hands": models[arm]["name"], "hands_sha256": models[arm]["retained_sha256"],
                "graph": graph["name"], "graph_datum": graph["datum"],
                "clip": clip, "clip_name": "first-person idle", "frame": 0,
                "hand_pixels": sum(raster.is_arm), "weapon_pixels": sum(raster.is_weapon),
                **trace, **evidence}
    return views, grips, motion


def _append_sprite(bank, evidence, eid, slot, sprite, source):
    (w, h), pixels, extent = sprite
    width, height, x, y = extent
    if (eid, slot) != divmod(len(evidence), 12) or eid >= len(FLAG_SOURCES):
        raise SourceError("INTEGRITY", "Unexpected objective sprite order")
    pose = ("ground", "held", "first-person", "first-person")[slot // 3]
    if slot >= 6:
        viewport = 112 if slot >= 9 else 224
        valid = 0 < width <= 320 and 0 < height <= viewport and 0 <= x <= 320-width and 0 <= y <= viewport-height
        bounds = {"viewport_height": viewport, "display_rect": [x, y, width, height]}
        max_width, limit = (160, 35840) if slot in (6, 7) else (128, 17408)
    else:
        valid = 0 < width <= 2*65536 and 0 < height <= 2*65536 and 0 <= x <= width and 0 <= y <= height
        bounds = {"extent_q16": extent}
        max_width, limit = 128, 9216
    if not (valid and 0 < w <= max_width and not w % 8 and 0 < h <= 128 and len(pixels) == 2*w*h <= limit):
        raise SourceError("CAPACITY", "Objective sprite has invalid texture or anchor bounds")
    ROW.pack_into(bank, HEADER.size + len(evidence)*ROW.size,
                  eid, slot, w, h, *extent, len(bank), len(pixels), zlib.crc32(pixels))
    bank.extend(pixels)
    bank.extend(bytes(-len(bank) % 2048))
    evidence.append({"edition": FLAG_SOURCES[eid][0], "map": FLAG_SOURCES[eid][1], "pose": pose,
                     "kind": "ball" if slot % 3 == BALL_SLOT else "flag", "width": w, "height": h,
                     **bounds, "pixel_sha256": _sha(pixels), **source})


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


def _hill_frames(reader, definitions, shader, resources, palette, check):
    from .gameplay_teleporter_fx import _shader_sampler, _quantize_clut4, _rgb555
    kind = definitions.fourcc_struct(shader.group)
    blend, = struct.unpack("<H", reader.read(shader.address + fields(definitions, kind)["framebuffer blend function"][0], 2))
    if (shader.name != r"scenery\hilltop\shaders\hilltop" or shader.group_name not in ("sotr", "schi")
            or definitions.enums["FramebufferBlendFunction"]["options"][blend:blend+1] != ["add"]):
        raise SourceError("UNSUPPORTED_FORMAT", "Unrecognized multiplayer hill shader or blend mode")
    sample, meta = _shader_sampler(reader, definitions, shader, resources, palette, 24, check, hill=True)
    frames = bytearray()
    # The additive pass uses RGB independently of alpha. VDP1 averages with
    # the destination, so compensate for its half-source term and leave
    # black texels transparent. Keep color ratios when a channel saturates.
    for frame in range(24):
        check()
        pixels = []
        for y in range(24):
            for x in range(32):
                samples = [sample(1-(x+u)/32, (y+v)/24, frame)
                           for u in (.25, .75) for v in (.25, .75)]
                r, g, b = (sum(p[channel] for p in samples)*.25 for channel in range(3))
                peak = max(r, g, b)
                # The destination is averaged with the source. Convert
                # linear light to display space before compensating for that
                # half-source factor. Scale RGB together to retain hue and
                # preserve zero coverage outside the authored readout.
                gain = min(1.0, 2.0 * math.sqrt(peak)) / peak if peak > 0.0 else 0.0
                pixels.append(_rgb555(r*gain, g*gain, b*gain) if peak >= 1/31 else 0)
        lut, data, count = _quantize_clut4(pixels, 32, 24)
        if not count or len(data) != 416 or len(lut) != 16:
            raise SourceError("INTEGRITY", "Invalid hill shader frame")
        if data[:32] != struct.pack(">16H", *lut):
            raise SourceError("INTEGRITY", "Hill palette mismatch")
        frames.extend(data)
    if len(frames) != 9984 or frames[:416] == frames[416:832]:
        raise SourceError("INTEGRITY", "Hill animation is missing")
    meta.update(cache_sha256=reader.sha256, blend="add", frames=24, frame_bytes=416, sha256=_sha(frames))
    return bytes(frames), meta


def _hill_pack(rows):
    if len(rows) != 2 or any(len(x) != 9984 for x in rows):
        raise SourceError("INTEGRITY", "Missing hill animation edition")
    return (struct.pack(">4sIII", b"HHL1", 9984, *(zlib.crc32(x) for x in rows)).ljust(2048, b"\0") +
            b"".join(x.ljust(10240, b"\0") for x in rows))




def build_ctf_flag_bundle(*, catalogue, definitions, output, palette, cancel=None, progress=None):
    """Build private retail-derived objective sprites for both editions."""
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR", "Flag sprite output or staging already exists")
    budget = Budget(480,cancel,progress)

    def check():
        budget.check()
        return False

    palette = load_palette(palette)
    bank = bytearray(2048)
    evidence = []
    grip_receipts = []
    swings = []
    motion_receipts = []
    hill_frames, hill_sources = [], []
    for eid,(edition,name) in enumerate(FLAG_SOURCES):
        budget.check(stage="cook-ctf-flags",map=name)
        source = sources[edition+":"+name]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(source["path"],limits=ReadLimits(),cancel=check)
        if reader.sha256 != source["sha256"] or reader.header["name"] != name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Original objective source differs from the checked cache")
        globals_, = [t for t in reader.tags if t.group_name == "matg" and t.name == "globals\\globals"]
        count,address,_,kind = _block(reader,definitions,globals_.address,"Globals","multiplayer information")
        if count != 1:
            raise SourceError("INTEGRITY", "Original multiplayer flag binding is ambiguous")
        hill = _tag(reader,definitions,address,kind,"hill shader")
        weapon = _tag(reader,definitions,address,kind,"flag")
        ball = _tag(reader,definitions,address,kind,"ball")
        if ball.group_name != "weap" or ball.name != r"weapons\ball\ball":
            raise SourceError("INTEGRITY", "Original multiplayer ball weapon differs")
        skull = _tag(reader,definitions,ball.address,"Weapon","model")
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
        ground = []
        with context as resources:
            animation, shader = _hill_frames(reader, definitions, hill, resources, palette, check)
            hill_frames.append(animation)
            hill_sources.append(shader)
            markers,pole,source_model = _objective_model(
                reader,definitions,model,resources,palette,check,{"flag top","flag bottom"})
            for team,field in enumerate(("red flag shader","blue flag shader")):
                image,material = _cloth(reader,definitions,widget,field,resources,palette,check)
                sprite = _raster(
                    pole,image,markers["flag top"],markers["flag bottom"],(width-1)*cell)
                ground.append(sprite)
                _append_sprite(bank,evidence,eid,team,sprite,{"team":team,"cache_sha256":reader.sha256,
                                 "flag_weapon_datum":weapon.datum,"flag_widget_datum":widget.datum,
                                 "cloth_cells":[width,height],"cloth_width":(width-1)*cell,
                                 "markers":markers,**material,**source_model})
            markers,triangles,source_model = _objective_model(
                reader,definitions,skull,resources,palette,check,{"ground point"})
            sprite = _ball_raster(triangles,markers["ground point"])
            ground.append(sprite)
            _append_sprite(bank,evidence,eid,BALL_SLOT,sprite,{"cache_sha256":reader.sha256,
                           "ball_weapon_datum":ball.datum,"ball_weapon":ball.name,
                           "markers":markers,**source_model})

        budget.check(stage="cook-ctf-flags", map=name)
        views, grips, motion = _first_person(reader, definitions, name, pc, palette, check, (weapon, ball))
        poses = bake_objective_third_person(reader, definitions, name, edition, pc, palette, check)
        for kind, tag in (("flag", weapon), ("ball", ball)):
            for height in (224, 112):
                check()
                block, receipt = motion_block(len(swings), height, motion[tag.datum], poses[kind])
                swings.append(block)
                motion_receipts.append({"edition": edition, "map": name, "weapon": tag.name, **receipt})
        for slot, tag in enumerate((weapon, weapon, ball)):
            size, pixels, extent = ground[slot]
            if slot == BALL_SLOT:
                # The ground sprite's origin is the projected marker. The empty
                # weapon grip marker binds the model origin to the right hand.
                _, gy, gz = markers["ground point"]
                w, h, x, y = extent
                extent = (w, h, x - fixed(gy), y + fixed(gz))
            source = evidence[12*eid + slot]
            _append_sprite(bank, evidence, eid, slot + 3, (size, pixels, extent),
                           {"cache_sha256": reader.sha256, "model": source["model"],
                            "model_sha256": source["model_sha256"], "ground_row": 12*eid + slot,
                            "grip": grips[tag.datum], **({"team": slot} if slot != BALL_SLOT else {})})
        for base, viewport in ((6, 224), (9, 112)):
            for slot, tag in enumerate((weapon, weapon, ball)):
                sprite, source = views[tag.datum, viewport]
                _append_sprite(bank, evidence, eid, base + slot, sprite,
                               {**source, **({"team": slot} if slot != BALL_SLOT else {})})
        grip_table, receipt = objective_grips(reader, definitions, name, edition, pc, palette, check)
        if len(grip_table) != 400 or _sha(grip_table) != receipt["sha256"]:
            raise SourceError("INTEGRITY", "Original actor hand table has an invalid layout or digest")
        start = 1024 + eid * 400
        bank[start:start+400] = grip_table
        struct.pack_into(">I", bank, 1824 + eid*4, zlib.crc32(grip_table))
        grip_receipts.append({"edition": edition, "map": name, **receipt})
    for group, block in enumerate(swings):
        struct.pack_into(">4I", bank, 1832 + group*16, len(bank), len(block),
                         zlib.crc32(block[:2048]), zlib.crc32(block[2048:]))
        bank.extend(block)
    if len(swings) != 8 or len(evidence) != 24 or len(bank) > 768*1024:
        raise SourceError("CAPACITY", "Objective bank exceeds the disc layout")
    HEADER.pack_into(bank,0,b"HCFL",4,len(evidence),len(bank))
    report = {"schema":"saturn-ctf-flag-sprites-v4","file":FILENAME,"sha256":_sha(bank),"bytes":len(bank),
              "bitmap_resource_sha256":sources["pc:bitmaps"]["sha256"],"grips":grip_receipts,
              "rows":evidence,"melee":motion_receipts,"cooker_sha256":_sha(Path(__file__).read_bytes()),
              "limitations":["Static cloth at original attachments with RGB555 alpha test.",
                             "Idle objectives face the camera. Melee uses sampled source poses and grip rotations.",
                             "First-person idle frame zero with source hands. Flag cloth is above the view.",
                             "Moving viewmodel clips, cloth physics and full shader effects remain open."]}
    hill_bank = _hill_pack(hill_frames)
    report["hill"] = {"file":"HILL.HFX", "bytes":len(hill_bank), "sha256":_sha(hill_bank),
                      "sources":hill_sources}
    stage.mkdir(parents=True)
    for filename,data in ((FILENAME,bank),("HILL.HFX",hill_bank),("MANIFEST.json",(json.dumps(report,sort_keys=True,indent=2)+"\n").encode())):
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

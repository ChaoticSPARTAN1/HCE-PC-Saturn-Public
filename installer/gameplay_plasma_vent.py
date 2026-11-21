"""Cook first-person plasma vent bursts against the sampled source weapon pose."""

import json
import math
import os
import random
import struct

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .gameplay_effects import MAX_WEAPON_EFFECT_PACK
from .gameplay_muzzle import _cross, _marker_transform, _sprite_quad, _unit
from .gameplay_runtime_sprites import HEIGHTS, SOURCES, WIDTH, _Raster, _Texture, _sha, _source_pose, _source_rows
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import load_palette
from .source_pack import SourcePack, encode_pack, inspect_pack
from .source_pose import point, vector
from .xiso import _private_output

VENT_PACK = "PLASMAVENT.hsp"
MAX_PACK = 2 << 20
VARIANTS = 2
LOOP_POSE = 9


def _direction(rng):
    z = rng.uniform(-1, 1)
    angle = rng.uniform(0, math.tau)
    r = math.sqrt(1 - z*z)
    return r*math.cos(angle), r*math.sin(angle), z


def _cone(rng, axis, angle):
    u = _unit(_cross(axis, (0, 0, 1)))
    v = _cross(axis, u)
    z = rng.uniform(math.cos(angle), 1)
    phi = rng.uniform(0, math.tau)
    r = math.sqrt(1-z*z)
    return tuple(z*a + r*(math.cos(phi)*b + math.sin(phi)*c) for a, b, c in zip(axis, u, v))


def _births(emitters, seed):
    rng = random.Random(seed)
    for emitter, marker in emitters:
        for _ in range(int(rng.uniform(*emitter["count"]))):
            spread = rng.uniform(*emitter["distribution radius"])
            origin = point(marker, emitter["relative offset"])
            origin = tuple(a+spread*b for a, b in zip(origin, _direction(rng)))
            direction = _cone(rng, _unit(emitter["relative direction vector"]), emitter["velocity cone angle"])
            direction = vector(marker[0], direction)
            speed = rng.uniform(*emitter["velocity"])
            velocity = tuple(v*speed for v in direction)
            radius = rng.uniform(*emitter["radius"])
            yield (origin, velocity, radius, rng.uniform(0, math.tau), rng.getrandbits(1), rng.getrandbits(1))


def _xbox_tint(texture, tint):
    # Two combiner squares followed by a blend between the fourth power
    # and the original sample. The vertex tint supplies the blend weight.
    squared = texture*texture
    return (1-tint)*squared*squared + tint*texture


class _VentTexture(_Texture):
    def color(self, u, v):
        (u0, v0, u1, v1), tint, xbox = self.evidence["sampling"]
        r, g, b, a = self.sample(u0+(u1-u0)*u, v0+(v1-v0)*v)
        alpha, *rgb = tint
        if xbox:
            # The source uses ONE + ONE framebuffer blending. Its RGB fade
            # stage applies vertex alpha, independent of the texture alpha.
            channels = (round(255*alpha*_xbox_tint(value/255, tint))
                        for value,tint in zip((r,g,b),rgb))
        else:
            channels = (round(value*tint*a*alpha/255) for value,tint in zip((r,g,b),rgb))
        return sum(value<<(8*i) for i,value in enumerate(channels))


class _Occluder:
    def __init__(self, depth):
        self.depth = depth

    def __getitem__(self, index):
        return self.depth[index]

    def __setitem__(self, index, value):
        # Additive particles all test against the opaque model.
        pass


def _spans(pixels):
    words, row = [], []
    last = -2
    count = 0
    for at, channels in sorted(pixels.items()):
        r, g, b = (min(255, value) >> 3 for value in channels)
        pixel = r | g<<5 | b<<10
        if not pixel:
            continue
        y, x = divmod(at, WIDTH)
        if at != last+1 or x == 0:
            if row:
                words += [start_y, start_x, len(row), *row]
            start_y, start_x, row = y, x, []
        row.append(pixel)
        last = at
        count += 1
    if row:
        words += [start_y, start_x, len(row), *row]
    return struct.pack(f">{len(words)}H", *words), count


def _burst_frame(raster, births, image, seconds, size, fade, tint, xbox):
    rgba, width, height, uv, anchor = image
    gain = min(1, (fade[0]-seconds)/fade[1])
    tint = (tint[0]*gain, *tint[1:])
    total = {}
    for origin, velocity, radius, rotation, mx, my in births:
        pos = tuple(a+seconds*b for a, b in zip(origin, velocity))
        diameter = 2*radius
        axes = (0,1 if mx else -1,0), (0,0,-1 if my else 1)
        quad = _sprite_quad(pos, axes, rotation, diameter*size*width, uv, anchor)
        texture = _VentTexture(width, height, rgba, False, (1, 1),
                               {"two_sided": True, "sampling": (uv, tint, xbox)})
        raster.pixels = {}
        for i in (1, 2):
            raster.triangle((quad[0], quad[i], quad[i+1]), texture)
        for at, pixel in raster.pixels.items():
            rgb = total.setdefault(at, [0,0,0])
            for channel in range(3):
                rgb[channel] += (pixel>>(8*channel))&255
    return _spans(total)


def _image(frame, sequence, chunks):
    left, top, right, bottom = frame["rect"]
    width, height = right-left, bottom-top
    uv = frame["uv"]
    rgba = chunks[frame["chunk"]]
    if len(rgba) != width*height*4 or uv is None or frame["registration"] is None:
        raise SourceError("INTEGRITY", "Plasma vent sprite does not bind its original atlas")
    u0,v0,u1,v1 = uv
    anchor = (frame["registration"][0]/(u1-u0), frame["registration"][1]/(v1-v0))
    full = sequence["frames"][0]
    atlas_width, atlas_height = full["rect"][2:]
    if full["rect"][:2] != [0,0] or full["image"] != frame["image"]:
        raise SourceError("INTEGRITY", "Plasma vent sequence does not share its retained atlas")
    retained = width == atlas_width and height == atlas_height
    if not retained and (left, top, right, bottom) != tuple(
            round(x*extent) for x, extent in zip(uv,(atlas_width,atlas_height,atlas_width,atlas_height))):
        raise SourceError("INTEGRITY", "Plasma vent crop differs from source coordinates")
    atlas = chunks[full["chunk"]]
    if len(atlas) != atlas_width*atlas_height*4:
        raise SourceError("INTEGRITY", "Plasma vent source atlas size differs")
    return atlas, atlas_width, atlas_height, uv, anchor


def _select(page):
    weapon, = (row for row in page["weapons"] if row["weapon"] == 7)
    effect = page["surface_effects"][weapon["overheated"]]
    program = effect["overheat_playback"]
    event, = program["events"]
    emitters = [e for e in event["emitters"] if e["create"] == 1]
    part, = program["particles"].values()
    physics = part["physics"]
    original = effect["events"][0]["particles"][0]
    if (len(emitters) != 6 or part["flags"] != 3584 or part["orientation"] != 0 or
            part["fade in time"] or part["fade out time"] <= 0 or part["radius animation"] != [1,1] or
            part["shader flags"] != 3 or part["bitmap flags"] or part["framebuffer fade mode"] or
            physics["flags"] != 32 or physics["air friction"] or
            original["blend"] != 3 or original["animation_rate"] != [30,30] or
            original["sequence_counts"] != [1,0,0] or original["secondary_bitmap"] is not None or
            any(e["flags"] != 2 or e["create in"] != 0 or e["angular velocity"] != [0,0] or
                e["tint lower bound"] != e["tint upper bound"] or
                e["tint lower bound"] != emitters[0]["tint lower bound"] for e in emitters)):
        raise SourceError("UNSUPPORTED_FORMAT", "Plasma vent requires another presentation path")
    key, = original["sequences"]
    return weapon, emitters, part, original["lifespan"][1], page["sequences"][key]


def _xbox_shader_sha(xbe_path):
    path = checked_path(xbe_path)
    if path.stat().st_size > 4 << 20:
        raise SourceError("CAPACITY", "Xbox vent shader authority exceeds its bound")
    xbe = path.read_bytes()
    words = {0x56e60:0x18201415, 0x56e95:0x08080000, 0x56e9f:0x0c0c0000,
             0x56eaf:0x250c0508, 0x57055:0x0c140000}
    if (not xbe.startswith(b"XBEH") or len(xbe) < max(words)+4 or
            any(struct.unpack_from("<I",xbe,offset)[0] != word for offset,word in words.items())):
        raise SourceError("INTEGRITY", "Xbox particle combiner differs from the qualified executable")
    return _sha(xbe)


def build_plasma_vent_pack(*, catalogue, definitions, effect_pack, expected_effect_sha, xbe_path, output, palette,
                           cancel=None, progress=None):
    xbox_shader_sha = _xbox_shader_sha(xbe_path)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name+".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Plasma vent output or staging already exists")
    path = checked_path(effect_pack)
    if path.stat().st_size > MAX_WEAPON_EFFECT_PACK:
        raise SourceError("CAPACITY", "Vent effect source exceeds its bound")
    raw = path.read_bytes()
    meta = inspect_pack(raw, limit=MAX_WEAPON_EFFECT_PACK)
    if (_sha(raw) != expected_effect_sha or meta["content"] != "weapon-firing-sprites-v1" or
            meta["layout_sha256"] != definitions.source_manifest_sha256 or
            meta["layout_reader_sha256"] != definitions.reader_sha256):
        raise SourceError("INTEGRITY", "Plasma vent source differs from the verified effect cook")
    start = (16+struct.unpack_from(">I",raw,8)[0]+15)&~15
    chunks = {r["name"]:raw[start+r["payload_offset"]:start+r["payload_offset"]+r["bytes"]]
              for r in meta["chunks"]}
    sources = _catalogue(catalogue)
    budget = Budget(300, cancel, progress)
    palette = load_palette(palette)
    rows, payloads = [], {}

    def check():
        budget.check()
        return False

    for edition_id, (name, edition, _) in enumerate(SOURCES):
        budget.check(stage="gameplay-plasma-vent", map=name)
        page, = (m for m in meta["maps"] if (m["map"],m["edition"]) == (name,edition))
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        source = sources[f"{edition}:{name}"]
        reader = reader_type(source["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != page["source_sha256"] or reader.sha256 != source["sha256"]:
            raise SourceError("INTEGRITY", "Plasma vent source map differs")
        weapon, emitters, part, lifetime, sequence = _select(json.loads(chunks[page["chunk"]]))
        animation, models, materials, _ = _source_rows(reader, definitions, map_name=name,
            resource=sources["pc:bitmaps"] if edition_id else None, palette=palette, actors_root=None,
            animations_root=None, check=check)
        graph, binding = next((g,b) for g in animation["graphs"] for b in g["bindings"]
            if b["role"] == "first person animations" and b["object_path"] == "weapons\\plasma pistol\\plasma pistol")
        values = graph["data"]["values"]
        clip = values["first person weapons"][0]["values"]["animations"][LOOP_POSE]["values"]["animation"]
        frame = values["animations"][clip]["values"]["frame count"]//2
        model = models[weapon["viewmodel"]["datum"]]
        triangles, _ = _source_pose(graph,binding,models,materials,clip,frame,check)
        markers = {e["marker"]:_marker_transform(graph,binding,models,model,e["marker"],clip,frame)
                   for e in emitters}
        emitters = [(e, markers[e["marker"]]) for e in emitters]
        frames = [_image(f, sequence, chunks) for f in sequence["frames"]]
        ages = min(len(frames)*2, math.ceil(lifetime*60))
        for layout, height in enumerate(HEIGHTS):
            raster = _Raster(height)
            for polygon, texture in triangles:
                raster.triangle(polygon, texture)
            raster.depth = _Occluder(raster.depth)
            for variant in range(VARIANTS):
                births = list(_births(emitters, variant))
                for age in range(ages):
                    check()
                    payload, count = _burst_frame(raster,births,frames[age//2],age/60,part["sprite size"],
                                                  (lifetime,part["fade out time"]),emitters[0][0]["tint lower bound"], edition == "xbox")
                    key = "patches/"+_sha(payload)+".rgb"
                    payloads[key] = payload
                    rows.append({"edition":edition_id,"layout":layout,"variant":variant,"age":age,
                                 "chunk":key,"pixels":count})
    pack = encode_pack(SourcePack({"schema":"source-pack-v1","content":"plasma-vent-viewport-spans-v2",
                                   "xbox_executable_sha256":xbox_shader_sha,
                                   "effect_sha256":expected_effect_sha,"rows":rows},
                                  tuple(sorted(payloads.items()))),limit=MAX_PACK)
    inspect_pack(pack, limit=MAX_PACK)
    report = {"sha256":_sha(pack), "entries":len(rows), "source_sha256":expected_effect_sha,
              "xbox_executable_sha256":xbox_shader_sha}
    staging.mkdir(parents=True)
    for name,data in ((VENT_PACK,pack),("MANIFEST.json",(json.dumps(report,sort_keys=True)+"\n").encode())):
        check()
        path = staging/name
        with path.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(data):
            raise SourceError("INTEGRITY", "Plasma vent output failed readback")
    check()
    staging.rename(target)
    return report

"""Cook stationary, additive surface impact sprites and surface decals from verified effect pages."""
from dataclasses import dataclass
import hashlib
import json
import math
import struct

from .cache_reader import SourceError
from .gameplay_effects import MAX_WEAPON_EFFECT_PACK
from .source_pack import inspect_pack
from .source_world import fields, matches_layout_receipt


@dataclass(frozen=True)
class Frame:
    rgba: bytes
    width: int
    height: int
    extent: tuple
    fade: tuple


@dataclass(frozen=True)
class DecalFrame:
    rgba: bytes
    width: int
    height: int
    blend: str


def _field(layout, raw, name, fmt):
    offset, definition = layout[name]
    if definition.size * definition.count != struct.calcsize("<" + fmt):
        raise SourceError("UNSUPPORTED_FORMAT", "Impact layout field size differs")
    values = struct.unpack_from("<" + fmt, raw, offset)
    if any(not math.isfinite(value) for value in values):
        raise SourceError("INTEGRITY", "Impact layout contains a non-finite value")
    return values[0] if len(values) == 1 else values


def _sprite(frame, read_chunk, size, opacity, fade_sizes):
    x0, y0, x1, y1 = frame["rect"]
    width, height = x1 - x0, y1 - y0
    if not frame["registration"] or not frame["uv"]:
        return None
    rgba = read_chunk(frame["chunk"])
    u0, v0, u1, v1 = frame["uv"]
    if not (0 < width <= 256 and 0 < height <= 256 and len(rgba) == width * height * 4 and
            0 <= u0 < u1 <= 1 and 0 <= v0 < v1 <= 1):
        raise SourceError("INTEGRITY", "Impact frame dimensions disagree with its atlas")
    x, y = frame["registration"]
    # Registration is expressed in atlas units, measured from the frame corner.
    extent = tuple(round(size * value * 65536) for value in (u1-u0, v1-v0, x, y))
    if not (0 <= extent[2] <= extent[0] and 0 <= extent[3] <= extent[1]):
        return None
    pixels = bytearray(rgba)
    for at in range(0, len(pixels), 4):
        alpha = pixels[at + 3] * opacity
        for channel in range(3):
            pixels[at + channel] = round(pixels[at + channel] * alpha / 255)
    return Frame(bytes(pixels), width, height, extent, fade_sizes)


def _emitter(particle, layout):
    emit = bytes.fromhex(particle["emitter"]["raw"])
    data = bytes.fromhex(particle["raw"])
    e = lambda name, fmt: _field(layout["EffectParticle"], emit, name, fmt)
    p = lambda name, fmt: _field(layout["Particle"], data, name, fmt)
    if (particle.get("blend") != 3 or particle.get("secondary_bitmap") is not None or
            particle.get("animation_rate") != [30, 30] or len(particle["sequences"]) != 1 or
            particle["sequence_counts"] != [1, 0, 0] or e("create", "H") or e("create in", "H") or
            e("violence mode", "H") or e("count", "2h") != (1, 1) or e("flags", "I") != 10 or
            e("a scales values", "I") or e("b scales values", "I") or e("distribution function", "H") or
            any(e("distribution radius", "2f")) or any(e("velocity", "2f")) or
            any(e("angular velocity", "2f")) or any(e("relative offset", "3f")) or
            e("tint lower bound", "4f") != (1, 1, 1, 1) or e("tint upper bound", "4f") != (1, 1, 1, 1) or
            p("orientation", "H") or p("shader flags", "H") or p("framebuffer fade mode", "H") or
            p("bitmap flags", "H") or p("fade in time", "f") or p("radius animation", "2f") != (1, 1)):
        return None
    size = p("sprite size", "f")
    radius = e("radius", "2f")
    life_min, life_max = particle["lifespan"]
    fade = p("fade out time", "f")
    if not (size > 0 and 0 < radius[0] <= radius[1] <= 1 and 0 < life_min == life_max <= 1 and 0 < fade <= life_min):
        return None
    sizes = p("fade end size", "f"), p("fade start size", "f")
    if not 0 <= sizes[0] <= sizes[1] <= 255:
        return None
    return size, radius, round(life_min*30), round(fade*30), tuple(round(value * 65536) for value in sizes)


def _impact_frames(effect, sequences, layout, read_chunk):
    age = 0
    for event in effect["events"]:
        event_data = bytes.fromhex(event["raw"])
        definition = layout["EffectEvent"]
        delay = _field(definition, event_data, "delay bounds", "2f")
        duration = _field(definition, event_data, "duration bounds", "2f")
        if delay[0] != delay[1] or duration[0] != duration[1] or _field(definition, event_data, "skip fraction", "f"):
            break
        age += delay[0]
        for particle in event["particles"]:
            supported = _emitter(particle, layout)
            if not supported or age:
                continue
            size, radius, lifetime, fade, fade_sizes = supported
            sequence = sequences[particle["sequences"][0]]["frames"]
            if len(sequence) != lifetime or not 0 < fade <= lifetime or lifetime > 30:
                continue
            sprites = tuple(_sprite(row, read_chunk, size * 2 * (row["rect"][2] - row["rect"][0]) /
                                    (row["uv"][2] - row["uv"][0]), min(1, (lifetime-index)/fade), fade_sizes)
                            for index, row in enumerate(sequence) if row["uv"])
            if len(sprites) == lifetime and all(sprites):
                yield sprites, tuple(round(value*65536) for value in radius)
        age += duration[0]


def _box_downsample_rgba(rgba, src_w, src_h, dst_w, dst_h):
    out = bytearray(dst_w * dst_h * 4)
    for dy in range(dst_h):
        y0 = dy * src_h // dst_h
        y1 = max(y0 + 1, (dy + 1) * src_h // dst_h)
        for dx in range(dst_w):
            x0 = dx * src_w // dst_w
            x1 = max(x0 + 1, (dx + 1) * src_w // dst_w)
            sr = sg = sb = sa = n = 0
            for sy in range(y0, y1):
                row_off = sy * src_w * 4
                for sx in range(x0, x1):
                    at = row_off + sx * 4
                    sr += rgba[at]
                    sg += rgba[at + 1]
                    sb += rgba[at + 2]
                    sa += rgba[at + 3]
                    n += 1
            at = (dy * dst_w + dx) * 4
            out[at] = sr // n
            out[at + 1] = sg // n
            out[at + 2] = sb // n
            out[at + 3] = sa // n
    return out


def _decode_decal_frame(decal_entry, sequences, decal_layout, read_chunk, size=10):
    raw_tag = bytes.fromhex(decal_entry["raw"])
    rad_lo, rad_hi = _field(decal_layout, raw_tag, "radius", "2f")
    blend_fn = _field(decal_layout, raw_tag, "framebuffer blend function", "H")
    c_lo = _field(decal_layout, raw_tag, "color lower bounds", "3f")
    c_hi = _field(decal_layout, raw_tag, "color upper bounds", "3f")
    tint = tuple(max(0.0, min(1.0, (a + b) * 0.5)) for a, b in zip(c_lo, c_hi))
    if max(tint) <= 0.01:
        tint = (1.0, 1.0, 1.0)

    if decal_entry["sequences"]:
        seq = sequences[decal_entry["sequences"][0]]
        if not seq["frames"]:
            return None
        fr = seq["frames"][0]
    elif decal_entry["frames"]:
        fr = decal_entry["frames"][0]
    else:
        return None

    x0, y0, x1, y1 = fr["rect"]
    w, h = x1 - x0, y1 - y0
    if w <= 0 or h <= 0:
        return None
    src = read_chunk(fr["chunk"])
    if len(src) != w * h * 4:
        return None

    # Detect additive vs double-multiply/alpha decals directly from tag blend & corner texel.
    corner_lum = (src[0] + src[1] + src[2]) // 3
    is_add = (blend_fn in (3, 5)) or corner_lum <= 12
    down = _box_downsample_rgba(src, w, h, size, size)
    pixels = bytearray(size * size * 4)

    if is_add:
        for i in range(0, len(down), 4):
            # Preserve authored plasma glow shape while applying tag color tint.
            a = down[i + 3] / 255.0
            r = round(down[i] * tint[0] * a)
            g = round(down[i + 1] * tint[1] * a)
            b = round(down[i + 2] * tint[2] * a)
            # Clear near-black fringe pixels cleanly so additive decals have no box edge.
            if r < 6 and g < 6 and b < 6:
                r = g = b = 0
                alpha = 0
            else:
                alpha = 255
            pixels[i] = min(255, r)
            pixels[i + 1] = min(255, g)
            pixels[i + 2] = min(255, b)
            pixels[i + 3] = alpha
        blend_name = "HC_EFFECT_ADD"
    else:
        # Convert authored double-multiply bullet holes (neutral 128) cleanly to alpha blend.
        neutral = max(100, min(140, corner_lum)) if corner_lum >= 96 else 128
        for i in range(0, len(down), 4):
            r, g, b = down[i], down[i + 1], down[i + 2]
            lum = (r + g + b) // 3
            diff = lum - neutral
            if diff <= -8:
                alpha = min(235, (-diff) * 2)
                pixels[i] = min(255, r // 2)
                pixels[i + 1] = min(255, g // 2)
                pixels[i + 2] = min(255, b // 2)
                pixels[i + 3] = alpha
            elif diff >= 10:
                alpha = min(210, diff * 2)
                pixels[i] = min(255, 192 + r // 4)
                pixels[i + 1] = min(255, 192 + g // 4)
                pixels[i + 2] = min(255, 192 + b // 4)
                pixels[i + 3] = alpha
            else:
                pixels[i] = pixels[i + 1] = pixels[i + 2] = pixels[i + 3] = 0
        blend_name = "HC_EFFECT_ALPHA"

    # Radius in world units (clamped to crisp readable bullet-hole / scorch range).
    r_avg = max(0.055, min(0.20, (rad_lo + rad_hi) * 0.5))
    return DecalFrame(bytes(pixels), size, size, blend_name), round(r_avg * 65536)


def _effect_decal_pair(effect, decals, sequences, decal_layout, read_chunk):
    """Select the primary surface decal (and optional chained additive plasma glow) for an impact effect."""
    for event in effect["events"]:
        for item in event.get("decals", ()):
            key = item["decal"]
            entry = decals.get(key)
            if not entry:
                continue
            path = entry["source"]["path"].lower()
            if "blood" in path:
                continue
            base = _decode_decal_frame(entry, sequences, decal_layout, read_chunk)
            if not base:
                continue
            glow = None
            nxt_key = entry.get("next")
            if nxt_key and nxt_key in decals:
                nxt = decals[nxt_key]
                cand = _decode_decal_frame(nxt, sequences, decal_layout, read_chunk)
                if cand and cand[0].blend == "HC_EFFECT_ADD":
                    glow = cand
            return base, glow
    return None


def _combine_frames(effect, sequences, chunk, layout):
    """Reduce the linked particulate cloud and bolt emitter to two additive tracks."""
    if len(effect["events"]) != 1:
        raise SourceError("UNSUPPORTED_EDITION", "Needler detonation events differ")
    event = effect["events"][0]
    if len(event["systems"]) != 1 or len(event["particles"]) != 1:
        raise SourceError("UNSUPPORTED_EDITION", "Needler detonation emitters differ")
    system = event["systems"][0]
    if len(system["types"]) != 1:
        raise SourceError("UNSUPPORTED_EDITION", "Needler detonation cloud differs")
    states = system["types"][0]["particle_states"]
    if (len(states) != 3 or any(state["blend"] != 3 or state["secondary_bitmap"] is not None
            or state["sequences"] != states[0]["sequences"] for state in states)):
        raise SourceError("UNSUPPORTED_EDITION", "Needler cloud state binding differs")
    def average(bounds):
        return sum(bounds) / len(bounds)
    def tint(a, b):
        return tuple((x+y)*0.5 for x, y in zip(a,b))
    def frame(row, size, color, width, height):
        x0,y0,x1,y1 = row["rect"]
        u0,v0,u1,v1 = row["uv"]
        if not (0 < size <= 1 and u1 > u0 and len(color) == 4
                and all(0 <= c <= 1 for c in color)):
            raise SourceError("INTEGRITY", "Invalid Needler sprite scale or tint")
        sample = _sprite(row, chunk, size*2*(x1-x0)/(u1-u0), color[0], (0,0))
        if not sample or not (width <= sample.width and height <= sample.height):
            raise SourceError("INTEGRITY", "Invalid Needler sprite registration")
        pixels = bytearray(_box_downsample_rgba(sample.rgba, sample.width, sample.height, width, height))
        for j in range(0,len(pixels),4):
            for c in range(3):
                pixels[j+c] = round(pixels[j+c]*color[c+1])
        return Frame(bytes(pixels),width,height,sample.extent,(0,0))
    seq = sequences[states[0]["sequences"][0]]["frames"]
    durations = [average(state["transition"]) for state in states[:2]]
    life = sum(durations)
    if len(seq) != 60 or not all(v > 0 for v in durations) or not 0 < life <= 3:
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected Needler cloud animation")
    # Three simulation ticks per image. Keep the authored time and size progression.
    count = round(30 * life / 3)
    if not 2 <= count <= 30:
        raise SourceError("CAPACITY", "Needler impact exceeds animation bounds")
    cloud = []
    for i in range(count):
        f = i / (count-1)
        time = f*life
        state = int(time > durations[0])
        u = (time - (durations[0] if state else 0)) / durations[state]
        a,b = [row["shading"] for row in states[state:state+2]]
        size = average(a["scale"])*(1-u) + average(b["scale"])*u
        color = tuple(x*(1-u)+y*u for x,y in zip(tint(a["color 1"],a["color 2"]),
                                                 tint(b["color 1"],b["color 2"])))
        cloud.append(frame(seq[round(f*(len(seq)-1))],size,color,16,16))
    electric = event["particles"][0]
    if electric["blend"] != 3 or len(electric["sequences"]) != 1:
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected electric bolt blend")
    emitter = bytes.fromhex(electric["emitter"]["raw"])
    particle = bytes.fromhex(electric["raw"])
    size = _field(layout["Particle"],particle,"sprite size","f")
    radius = average(_field(layout["EffectParticle"],emitter,"radius","2f"))
    tint_bounds = [_field(layout["EffectParticle"],emitter,k,"4f")
                   for k in ("tint lower bound","tint upper bound")]
    bolt = sequences[electric["sequences"][0]]["frames"]
    length = round(average(electric["lifespan"])*30/3)
    if len(bolt) != 1 or not 1 <= length <= 30:
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected electric bolt sequence")
    return cloud, [frame(bolt[0],size*radius,tint(*tint_bounds),24,8)]*length





def _flame_frames(effect, sequences, layout, chunk):
    """One bounded additive sprite represents each simultaneous contact burst."""
    if len(effect["events"]) != 1 or len(effect["events"][0]["particles"]) != 1:
        raise SourceError("UNSUPPORTED_EDITION", "Flame contact emitters differ")
    particle = effect["events"][0]["particles"][0]
    if (particle["blend"] != 3 or particle["secondary_bitmap"] is not None or
            particle["animation_rate"] != [15, 15] or particle["lifespan"] != [1, 1] or
            len(particle["sequences"]) != 1):
        raise SourceError("UNSUPPORTED_EDITION", "Flame contact playback differs")
    seq = sequences[particle["sequences"][0]]
    if (seq["tag"] != r"effects\particles\flash\bitmaps\burning flame" or
            seq["datum"] != particle["bitmap_datum"] or len(seq["frames"]) != 9):
        raise SourceError("INTEGRITY", "Flame contact bitmap binding differs")
    emit = bytes.fromhex(particle["emitter"]["raw"])
    raw = bytes.fromhex(particle["raw"])
    size = _field(layout["Particle"], raw, "sprite size", "f")
    count = _field(layout["EffectParticle"], emit, "count", "2h")
    if not (1 <= count[0] <= count[1] <= 64):
        raise SourceError("INTEGRITY", "Invalid flame contact count")
    fade = tuple(round(_field(layout["Particle"], raw, name, "f")*65536)
                 for name in ("fade end size", "fade start size"))
    radius = _field(layout["EffectParticle"], emit, "radius", "2f")
    colors = [_field(layout["EffectParticle"], emit, key, "4f")
              for key in ("tint lower bound", "tint upper bound")]
    tint = tuple((a+b)/2 for a, b in zip(*colors))
    if (not (0 < size <= 1 and 0 < radius[0] <= radius[1] <= 1 and
             0 <= fade[0] < fade[1] and all(0 <= v <= 1 for v in tint)) or
            _field(layout["Particle"], raw, "fade out time", "f") != 1):
        raise SourceError("INTEGRITY", "Invalid flame contact scale, fade or tint")
    frames = []
    for row in seq["frames"]:
        u0, _, u1, _ = row["uv"]
        width = row["rect"][2]-row["rect"][0]
        if not 0 <= u0 < u1 <= 1:
            raise SourceError("INTEGRITY", "Invalid flame contact atlas")
        sample = _sprite(row, chunk, size*2*width/(u1-u0), tint[0], fade)
        if not sample or sample.width < 8 or sample.height < 6:
            raise SourceError("INTEGRITY", "Invalid flame contact frame")
        # Collapse the minimum emitter count into one additive image before
        # filtering, so repeated shots cost at most one blit per actor.
        pixels = bytearray(sample.rgba)
        for j in range(0, len(pixels), 4):
            for c in range(3):
                pixels[j+c] = min(255, round(pixels[j+c]*tint[c+1]*count[0]))
        rgba = _box_downsample_rgba(pixels, sample.width, sample.height, 8, 6)
        frames.append(Frame(bytes(rgba), 8, 6, sample.extent, fade))
    # Two simulation ticks per source frame, one second of authored life.
    return (frames + frames[:6]), tuple(round(value*65536) for value in radius)


def _flame_routes(source, pages, chunk, layout, programs, sprites, routes):
    imports = [ref for ref in source["imported_weapons"] if ref["weapon"] == 9]
    if imports:
        origin = [page for page in pages if page["edition"] == "pc" and
                  page["map"] == imports[0]["map"] and page["source_sha256"] == imports[0]["source_sha256"]]
        if len(imports) != 1 or len(origin) != 1:
            raise SourceError("INTEGRITY", "Flame contact import differs")
        source = json.loads(chunk(origin[0]["chunk"]))
    rows = [row for row in source["weapons"] if row["weapon"] == 9]
    if len(rows) != 1:
        raise SourceError("MISSING_SOURCE", "Flamethrower surface responses missing")
    program_id = 0
    for route in rows[0]["triggers"][0]["impacts"]:
        key = route["effects"]["default effect"]
        if not key:
            continue
        effect = source["surface_effects"][key]
        if effect["source"]["path"] != r"weapons\flamethrower\effects\flame char":
            continue
        if not program_id:
            frames, radius = _flame_frames(effect, source["sequences"], layout, chunk)
            ids = []
            for frame in frames:
                if frame not in sprites:
                    sprites.append(frame)
                ids.append(sprites.index(frame))
            program = tuple(ids), radius
            if program not in programs:
                programs.append(program)
            program_id = 1 + programs.index(program)
        routes[9, route["material"]] = program_id
    if not program_id:
        raise SourceError("MISSING_SOURCE", "Flame contact effect missing")


def impact_header(path, expected_sha, selected_maps, definitions):
    if path.stat().st_size > MAX_WEAPON_EFFECT_PACK:
        raise SourceError("CAPACITY", "Weapon impact source pack exceeds its bound")
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != expected_sha:
        raise SourceError("INTEGRITY", "Weapon impact source pack differs from its receipt")
    doc = inspect_pack(raw, limit=MAX_WEAPON_EFFECT_PACK)
    if (doc.get("content") != "weapon-firing-sprites-v1" or
            not matches_layout_receipt(definitions, doc["layout_sha256"], doc["layout_reader_sha256"])):
        raise SourceError("INTEGRITY", "Impact source layout differs")
    payload = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) & ~15
    chunks = {row["name"]: row for row in doc["chunks"]}

    def chunk(name):
        row = chunks[name]
        offset = payload + row["payload_offset"]
        return raw[offset:offset + row["bytes"]]

    layout = {name: fields(definitions, name) for name in ("EffectEvent", "EffectParticle", "Particle", "Decal")}
    bindings, programs, sprites = {}, [], []
    combine = {}
    decal_bindings, decal_specs, decal_sprites = {0: {}, 1: {}}, [], []
    map_editions = {}

    for selected in selected_maps:
        page, = (page for page in doc["maps"] if page["map"] == selected["map"] and page["edition"] == selected["edition"])
        if (page["source_sha256"] != selected["source_sha256"] or page["rules_sha256"] != selected["rules_record_sha256"]):
            raise SourceError("INTEGRITY", "Impact page differs from the selected source map")
        ed_idx = 1 if selected["edition"] == "pc" else 0
        map_editions[selected["index"]] = ed_idx
        source = json.loads(chunk(page["chunk"]))
        routes = {}
        droutes = decal_bindings[ed_idx]
        for weapon in source["weapons"]:
            wid = weapon["weapon"]
            if wid == 4:
                effect = weapon["triggers"][0].get("supercombine")
                if effect:
                    tracks = _combine_frames(effect,source["sequences"],chunk,layout)
                    routes_for_map = []
                    for track in tracks:
                        ids = []
                        for frame in track:
                            if frame not in sprites:
                                sprites.append(frame)
                            ids.append(sprites.index(frame))
                        program = tuple(ids), (65536,65536)
                        if program not in programs:
                            programs.append(program)
                        routes_for_map.append(1 + programs.index(program))
                    combine[selected["index"]] = routes_for_map
            if wid not in (0, 1, 5, 6, 7):
                continue
            trigger = weapon["triggers"][0]
            for route in trigger.get("impacts", ()):
                response = route.get("response")
                if response is None:
                    raise SourceError("MISSING_SOURCE", "Recook the original projectile material responses")
                default = route["effects"]["default effect"]
                if not default:
                    continue
                effect = source["surface_effects"][default]
                # 1. Transient impact spark flash (preserve strict contract for kinetic weapons).
                if (not response["default response"] and not response["flags"] and
                        not response["scale effects by"]):
                    candidates = list(_impact_frames(effect, source["sequences"], layout, chunk))
                    if len(candidates) == 1:
                        frames, radius = candidates[0]
                        ids = []
                        for frame in frames:
                            if frame not in sprites:
                                sprites.append(frame)
                            ids.append(sprites.index(frame))
                        program = tuple(ids), radius
                        if program not in programs:
                            programs.append(program)
                        routes[wid, route["material"]] = 1 + programs.index(program)
                # 2. Persistent surface impact decal (edition-deduplicated bullet hole / plasma scorch).
                if (wid, route["material"]) not in droutes:
                    pair = _effect_decal_pair(effect, source.get("decals", {}), source["sequences"], layout["Decal"], chunk)
                    if pair is not None:
                        (base_fr, base_rad), glow = pair
                        if base_fr not in decal_sprites:
                            decal_sprites.append(base_fr)
                        base_idx = decal_sprites.index(base_fr)
                        glow_idx = 0
                        glow_rad = 0
                        if glow is not None:
                            glow_fr, g_rad = glow
                            if glow_fr not in decal_sprites:
                                decal_sprites.append(glow_fr)
                            glow_idx = 1 + decal_sprites.index(glow_fr)
                            glow_rad = g_rad
                        spec = (base_idx, base_rad, glow_idx, glow_rad)
                        if spec not in decal_specs:
                            decal_specs.append(spec)
                        droutes[wid, route["material"]] = 1 + decal_specs.index(spec)
        _flame_routes(source, doc["maps"], chunk, layout, programs, sprites, routes)
        bindings[selected["index"]] = routes

    if not programs or len(sprites) > 128 or len(programs) > 254 or sum(len(frame.rgba) for frame in sprites) > 64 << 10:
        raise SourceError("CAPACITY", "Native impact flash inventory exceeds its bound")
    if len(decal_sprites) > 64 or len(decal_specs) > 254 or sum(len(frame.rgba) for frame in decal_sprites) > 16 << 10:
        raise SourceError("CAPACITY", "Native impact decal inventory exceeds its bound")

    if combine and len(combine) != len(selected_maps):
        raise SourceError("MISSING_SOURCE", "Reprepare the incomplete Needler detonation pack")
    lines = ["static const uint8_t combine_routes[HC_MAPS][2] = {"]
    for index, pair in sorted(combine.items()):
        lines.append(f"    [{index}] = {{{pair[0]},{pair[1]}}},")
    if not combine:
        lines.append("    {0,0},")
    lines.append("};")
    for index, frame in enumerate(sprites):
        lines.append(f"static const uint8_t impact_pixels_{index}[] = {{")
        lines.extend("    " + ",".join(str(byte) for byte in frame.rgba[i:i+32]) + "," for i in range(0, len(frame.rgba), 32))
        lines.append("};")
    lines += ["static const ImpactFrame impact_frames[] = {"]
    for i, frame in enumerate(sprites):
        extent = ",".join(map(str, frame.extent))
        lines.append(f"    {{{{impact_pixels_{i},sizeof(impact_pixels_{i}),{frame.width},{frame.height},HC_EFFECT_ADD}},"
                     f"{{{extent}}},{{{frame.fade[0]},{frame.fade[1]}}}}},")
    lines += ["};", "static const ImpactProgram impact_programs[] = {"]
    for frames, radius in programs:
        indices = ",".join(map(str, frames))
        lines.append(f"    {{{len(frames)},{{{radius[0]},{radius[1]}}},{{{indices}}}}},")
    lines += ["};", "static const uint8_t impact_routes[HC_MAPS][HC_WEAPONS][HC_MATCH_MATERIAL_TYPES] = {"]
    for index, routes in sorted(bindings.items()):
        lines.append(f"    [{index}] = {{")
        for weapon in sorted({key[0] for key in routes}):
            rows = ",".join(f"[{material}] = {program}" for (wid, material), program in sorted(routes.items()) if wid == weapon)
            lines.append(f"        [{weapon}] = {{{rows}}},")
        lines.append("    },")
    lines += ["};"]

    # Emit persistent bullet-hole & plasma-scorch decal tables.
    for index, dframe in enumerate(decal_sprites):
        lines.append(f"static const uint8_t decal_pixels_{index}[] = {{")
        lines.extend("    " + ",".join(str(byte) for byte in dframe.rgba[i:i+32]) + "," for i in range(0, len(dframe.rgba), 32))
        lines.append("};")
    lines += ["static const HcEffectFrame decal_frames[] = {"]
    for i, dframe in enumerate(decal_sprites):
        lines.append(f"    {{decal_pixels_{i},sizeof(decal_pixels_{i}),{dframe.width},{dframe.height},{dframe.blend}}},")
    lines += ["};", "static const ImpactDecalSpec decal_specs[] = {"]
    for base_idx, base_rad, glow_idx, glow_rad in decal_specs:
        lines.append(f"    {{{base_idx},{glow_idx},{base_rad},{glow_rad}}},")
    lines += ["};", "static const uint8_t decal_map_edition[HC_MAPS] = {"]
    lines.append("    " + ",".join(f"[{index}] = {ed}" for index, ed in sorted(map_editions.items())))
    lines += ["};", "static const uint8_t decal_routes[2][HC_WEAPONS][HC_MATCH_MATERIAL_TYPES] = {"]
    for ed_idx, routes in sorted(decal_bindings.items()):
        lines.append(f"    [{ed_idx}] = {{")
        for weapon in sorted({key[0] for key in routes}):
            rows = ",".join(f"[{material}] = {spec_id}" for (wid, material), spec_id in sorted(routes.items()) if wid == weapon)
            lines.append(f"        [{weapon}] = {{{rows}}},")
        lines.append("    },")
    return ("\n".join(lines + ["};", ""])).encode("ascii")

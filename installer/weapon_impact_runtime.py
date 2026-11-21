"""Cook stationary, additive surface impact sprites from verified effect pages."""
from dataclasses import dataclass
import hashlib
import json
import math
import struct

from .cache_reader import SourceError
from .gameplay_effects import MAX_WEAPON_EFFECT_PACK
from .source_pack import inspect_pack
from .source_world import fields


@dataclass(frozen=True)
class Frame:
    rgba: bytes
    width: int
    height: int
    extent: tuple
    fade: tuple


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


def impact_header(path, expected_sha, selected_maps, definitions):
    if path.stat().st_size > MAX_WEAPON_EFFECT_PACK:
        raise SourceError("CAPACITY", "Weapon impact source pack exceeds its bound")
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != expected_sha:
        raise SourceError("INTEGRITY", "Weapon impact source pack differs from its receipt")
    doc = inspect_pack(raw, limit=MAX_WEAPON_EFFECT_PACK)
    if (doc.get("content") != "weapon-firing-sprites-v1" or doc["layout_sha256"] != definitions.source_manifest_sha256 or
            doc["layout_reader_sha256"] != definitions.reader_sha256):
        raise SourceError("INTEGRITY", "Weapon impact source layout differs")
    payload = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) & ~15
    chunks = {row["name"]: row for row in doc["chunks"]}

    def chunk(name):
        row = chunks[name]
        offset = payload + row["payload_offset"]
        return raw[offset:offset + row["bytes"]]

    layout = {name: fields(definitions, name) for name in ("EffectEvent", "EffectParticle", "Particle")}
    bindings, programs, sprites = {}, [], []
    for selected in selected_maps:
        page, = (page for page in doc["maps"] if page["map"] == selected["map"] and page["edition"] == selected["edition"])
        if (page["source_sha256"] != selected["source_sha256"] or page["rules_sha256"] != selected["rules_record_sha256"]):
            raise SourceError("INTEGRITY", "Impact page differs from the selected source map")
        source = json.loads(chunk(page["chunk"]))
        routes = {}
        for weapon in source["weapons"]:
            if weapon["weapon"] not in (0, 1, 6):
                continue
            trigger, = weapon["triggers"]
            for route in trigger["impacts"]:
                response = route.get("response")
                if response is None:
                    raise SourceError("MISSING_SOURCE", "Recook the original projectile material responses")
                default = route["effects"]["default effect"]
                if (not default or response["default response"] or response["flags"] or response["scale effects by"] or
                        route["effects"]["potential effect"] or route["effects"]["detonation effect"]):
                    continue
                effect = source["surface_effects"][default]
                candidates = list(_impact_frames(effect, source["sequences"], layout, chunk))
                if len(candidates) != 1:
                    continue
                frames, radius = candidates[0]
                ids = []
                for frame in frames:
                    if frame not in sprites:
                        sprites.append(frame)
                    ids.append(sprites.index(frame))
                program = tuple(ids), radius
                if program not in programs:
                    programs.append(program)
                routes[weapon["weapon"], route["material"]] = 1 + programs.index(program)
        bindings[selected["index"]] = routes
    if not programs or len(sprites) > 128 or len(programs) > 254 or sum(len(frame.rgba) for frame in sprites) > 64 << 10:
        raise SourceError("CAPACITY", "Native impact flash inventory exceeds its bound")
    lines = []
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
    return ("\n".join(lines + ["};", ""])).encode("ascii")

"""Retain original effect sprite sequences and emitter data."""

import hashlib
import json
import math
import os
from pathlib import Path
import struct

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .gameplay_runtime import WEAPON_NAMES, _block_rows, _datum, _effect_visual, _numbers, _scalar, _source_ref
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import PixelLimits, bitmap_records, decode_image, load_palette
from .source_catalog import MAPS
from .source_pack import SourcePack, encode_pack, inspect_pack
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_world import _dependency, fields
from .xiso import _private_output


PACK = "GRENADE-FX.hsp"
WEAPON_PACK = "WEAPON-FX.hsp"
MAX_GRENADE_EFFECT_PACK = 32 << 20
MAX_WEAPON_EFFECT_PACK = 64 << 20
PIXELS = PixelLimits(dimension=1024, images=32)
VENT_AND_IMPACT_WEAPONS = {"plasma rifle", "plasma pistol", "flamethrower"}


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _read_json(path, limit, expected=None):
    path = checked_path(path)
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise SourceError("CAPACITY", "Grenade source receipt exceeds its size bound")
    if expected is not None and _sha(data) != expected:
        raise SourceError("INTEGRITY", "Grenade source receipt differs from gameplay manifest")
    return json.loads(data)


class _Effects:
    def __init__(self, reader, definitions, resources, palette, store_frame, budget):
        self.reader = reader
        self.definitions = definitions
        self.resources = resources
        self.palette = palette
        self.store_frame = store_frame
        self.budget = budget
        self.bitmaps = {}
        self.images = {}
        self.sequences = {}
        self.surface_effects = {}
        self.decals = {}

    def _value(self, address, kind, name, fmt):
        offset, field = fields(self.definitions, kind)[name]
        size = field.size * field.count
        if size != struct.calcsize(fmt):
            raise SourceError("UNSUPPORTED_FORMAT", "Effect field size differs")
        values = struct.unpack(fmt, self.reader.read(address + offset, size))
        if any(isinstance(value, float) and not math.isfinite(value) for value in values):
            raise SourceError("INTEGRITY", "Effect contains a nonfinite field")
        return values[0] if len(values) == 1 else values

    def _rows(self, address, kind, name, limit=64):
        offset, field = fields(self.definitions, kind)[name]
        stride = self.definitions.size(field.struct)
        count, base = self.reader.block(address + offset, stride, maximum=limit)
        return [(base + i * stride, field.struct) for i in range(count)]

    def _tag(self, reference, group):
        tag = self.reader.tag(reference["datum"])
        if tag is None or tag.group_name != group or tag.name != reference["path"]:
            raise SourceError("INTEGRITY", "Effect tag differs from source binding")
        return tag

    def _bitmap(self, address, kind, name):
        offset = fields(self.definitions, kind)[name][0]
        datum = _dependency(self.reader, address + offset)
        tag = self.reader.tag(datum)
        if tag is not None and tag.group_name != "bitm":
            raise SourceError("INTEGRITY", "Particle bitmap has an unexpected tag class")
        return tag

    def _image(self, tag, index):
        if tag.datum not in self.bitmaps:
            if self.resources is None:
                self.bitmaps[tag.datum] = bitmap_records(self.reader, self.definitions, tag, limits=PIXELS)
            else:
                self.bitmaps[tag.datum] = pc_bitmap_records(
                    self.reader, self.definitions, tag, self.resources, limits=PIXELS)
        records = self.bitmaps[tag.datum]
        if not 0 <= index < len(records) or records[index].type != 0:
            raise SourceError("INTEGRITY", "Effect sprite references an invalid 2D bitmap")
        key = tag.datum, index
        if key not in self.images:
            options = {"limits": PIXELS, "palette": self.palette, "cancel": self._cancel}
            if self.resources is None:
                self.images[key] = decode_image(self.reader, tag, records[index], **options)
            else:
                self.images[key] = decode_pc_image(self.reader, tag, records[index], self.resources, **options)
        return self.images[key]

    def _cancel(self):
        self.budget.check()
        return False

    def _frame(self, tag, index, uv=None, registration=None):
        image = self._image(tag, index)
        w, h = image.width, image.height
        if uv is None:
            x0, y0, x1, y1 = 0, 0, w, h
        else:
            edges = tuple(value * span for value, span in zip(uv, (w, h, w, h)))
            x0, y0, x1, y1 = (round(value) for value in edges)
            if not (0 <= uv[0] < uv[2] <= 1 and 0 <= uv[1] < uv[3] <= 1):
                raise SourceError("INTEGRITY", "Effect sprite UV is outside its authored atlas")
            if any(abs(value - rounded) > 1e-5 for value, rounded in zip(edges, (x0, y0, x1, y1))):
                # Preserve the original atlas for fractional coordinates.
                x0, y0, x1, y1 = 0, 0, w, h
        if not (0 <= x0 < x1 <= w and 0 <= y0 < y1 <= h):
            raise SourceError("INTEGRITY", "Effect sprite is outside its authored atlas")
        rgba = b"".join(image.rgba[(y*w+x0)*4:(y*w+x1)*4] for y in range(y0, y1))
        return {"chunk": self.store_frame(rgba), "image": index, "rect": [x0, y0, x1, y1],
                "uv": uv, "registration": registration}

    def _sequence(self, tag, index):
        key = f"{tag.datum:08x}-{index}"
        if key in self.sequences:
            return key
        rows = self._rows(tag.address, "Bitmap", "bitmap group sequence", limit=256)
        if not 0 <= index < len(rows):
            raise SourceError("INTEGRITY", "Particle sequence index is out of range")
        address, kind = rows[index]
        frames = []
        for at, sprite in self._rows(address, kind, "sprites", limit=256):
            uv = [self._value(at, sprite, field, "<f") for field in ("left", "top", "right", "bottom")]
            registration = self._value(at, sprite, "registration point", "<2f")
            bitmap = self._value(at, sprite, "bitmap index", "<h")
            frames.append(self._frame(tag, bitmap, uv, registration))
        if not frames:
            first = self._value(address, kind, "first bitmap index", "<h")
            count = self._value(address, kind, "bitmap count", "<H")
            if not 0 < count <= PIXELS.images or first < 0:
                raise SourceError("INTEGRITY", "Effect sequence has no bounded image range")
            frames = [self._frame(tag, bitmap) for bitmap in range(first, first + count)]
        images = sorted({frame["image"] for frame in frames})
        self.sequences[key] = {"tag": tag.name, "datum": tag.datum, "sequence": index, "frames": frames,
                               "images": [self._image(tag, i).provenance for i in images]}
        return key

    def _raw(self, address, kind):
        return self.reader.read(address, self.definitions.size(kind)).hex()

    def _physics(self, address, kind):
        return [self._value(at, child, "k", "<f")
                for at, child in self._rows(address, kind, "physics constants")]

    def _point_physics(self, address, kind):
        at = address + fields(self.definitions, kind)["physics"][0]
        ref = _source_ref(self.reader, _dependency(self.reader, at), "pphy")
        if ref is None:
            return None
        tag = self._tag(ref, "pphy")
        return {"source": ref, **{name: self._value(tag.address, "PointPhysics", name, fmt)
                for name, fmt in (("flags", "<I"), ("mass scale", "<f"), ("air gravity scale", "<f"),
                                  ("water gravity scale", "<f"), ("air friction", "<f"), ("water friction", "<f"),
                                  ("surface friction", "<f"), ("elasticity", "<f"), ("density", "<f"))}}

    def _bitmap_state(self, address, kind, bitmap_field, sequences):
        bitmap = self._bitmap(address, kind, bitmap_field)
        secondary = self._bitmap(address, kind, "secondary bitmap")
        return {"raw": self._raw(address, kind),
                "blend": self._value(address, kind, "framebuffer blend function", "<H"),
                "sequences": [self._sequence(bitmap, i) for i in sequences] if bitmap else [],
                "bitmap_datum": bitmap.datum if bitmap else None,
                "secondary_bitmap": secondary.datum if secondary else None}

    def _system(self, part, retain_shading=False):
        tag = self._tag(part, "pctl")
        root = "ParticleSystem"
        types = []
        for address, kind in self._rows(tag.address, root, "particle types"):
            states = []
            for at, state in self._rows(address, kind, "particle states"):
                sequence = self._value(at, state, "sequence index", "<h")
                row = {**self._bitmap_state(at, state, "bitmaps", [sequence]),
                       "duration": self._value(at, state, "duration bounds", "<2f"),
                       "transition": self._value(at, state, "transition time bounds", "<2f"),
                       "animation_rate": self._value(at, state, "animation rate", "<2f"),
                       "physics_constants": self._physics(at, state)}
                if retain_shading:
                    row["shading"] = {name: self._value(at, state, name, fmt) for name, fmt in (
                        ("color 1", "<4f"), ("color 2", "<4f"), ("scale", "<2f"),
                        ("shader flags", "<H"), ("framebuffer fade mode", "<H"), ("bitmap flags", "<H"))}
                states.append(row)
            types.append({"raw": self._raw(address, kind),
                          "initial_count": self._value(address, kind, "initial particle count", "<H"),
                          "physics_constants": self._physics(address, kind),
                          "states": [{"raw": self._raw(at, state), "physics_constants": self._physics(at, state),
                                      "duration": self._value(at, state, "duration bounds", "<2f"),
                                      "transition": self._value(at, state, "transition time bounds", "<2f")}
                                     for at, state in self._rows(address, kind, "states")],
                          "particle_states": states})
        return {"part": part, "raw": self._raw(tag.address, root), "types": types,
                "physics_constants": self._physics(tag.address, root)}

    def _flame_attachments(self, data):
        attachments = []
        for row in _block_rows(data, "attachments"):
            ref = _source_ref(self.reader, _datum(row, "type"))
            if ref is None or ref["class"] not in ("pctl", "effe"):
                continue
            attachment = {"tag": ref, "source_fields": row}
            if ref["class"] == "pctl":
                attachment["system"] = self._system(ref, retain_shading=True)
            else:
                visual = _effect_visual(self.reader, self.definitions, ref["datum"])
                attachment["effect"] = self.effect(visual, retain_unresolved=True)
            attachments.append(attachment)
        if not any("system" in row for row in attachments):
            raise SourceError("MISSING_SOURCE", "Original flamethrower has no attached particle system")
        return attachments

    def _particle(self, emitter, retain_unresolved=False):
        tag = self._tag(emitter["particle"], "part")
        address, kind = tag.address, "Particle"
        first = self._value(address, kind, "first sequence index", "<h")
        counts = [self._value(address, kind, field + " sequence count", "<h")
                  for field in ("initial", "looping", "final")]
        if any(n < 0 for n in counts) or sum(counts) > 64:
            raise SourceError("INTEGRITY", "Particle has an invalid source sequence range")
        sequences = range(first, first + sum(counts))
        if retain_unresolved:
            bitmap = self._bitmap(address, kind, "bitmap")
            if bitmap is not None:
                available = len(self._rows(bitmap.address,"Bitmap","bitmap group sequence",limit=256))
                if any(not 0 <= i < available for i in sequences):
                    return {"emitter": emitter, "raw": self._raw(address,kind), "sequence_counts": counts,
                            "sequences": [], "unresolved_sequence_indices": list(sequences),
                            "available_sequences": [self._sequence(bitmap,i) for i in range(available)]}
        return {"emitter": emitter, "sequence_counts": counts,
                "lifespan": self._value(address, kind, "lifespan", "<2f"),
                "animation_rate": self._value(address, kind, "animation rate", "<2f"),
                **self._bitmap_state(address, kind, "bitmap", sequences)}

    def _events(self, visual, retain_unresolved=False):
        return [{"event": event["event"], "raw": event["raw"], "parts": event["parts"],
                 "systems": [self._system(part) for part in event["parts"] if part["class"] == "pctl"],
                 "particles": [self._particle(row, retain_unresolved) for row in event["particles"]]}
                for event in visual["events"]]

    def detonation(self, visual):
        self._tag(visual["source"], "effe")
        events = self._events(visual)
        if not any(event["systems"] for event in events):
            raise SourceError("MISSING_SOURCE", "Primary grenade detonation has no particle system")
        return {"source": visual["source"], "events": events}

    def effect(self, visual, retain_unresolved=False):
        if visual is None:
            return None
        tag = self._tag(visual["source"], "effe")
        root = "Effect"
        return {"source": visual["source"], "raw": self._raw(tag.address, root),
                "locations": [self._value(at, kind, "marker name", "<32s").split(b"\x00", 1)[0].decode("ascii")
                              for at, kind in self._rows(tag.address, root, "locations")],
                "events": self._events(visual, retain_unresolved)}

    def contrail(self, ref):
        tag = self._tag(ref, "cont")
        address, kind = tag.address, "Contrail"
        first = self._value(address, kind, "first sequence index", "<h")
        count = self._value(address, kind, "sequence count", "<h")
        if first < 0 or not 0 <= count <= 64:
            raise SourceError("INTEGRITY", "Contrail has an invalid source sequence range")
        states = [{"raw": self._raw(at, state),
                   "duration": self._value(at, state, "duration", "<2f"),
                   "transition": self._value(at, state, "transition duration", "<2f"),
                   "width": self._value(at, state, "width", "<f"),
                   "color_lower": self._value(at, state, "color lower bound", "<4f"),
                   "color_upper": self._value(at, state, "color upper bound", "<4f"),
                   "scale_flags": self._value(at, state, "scale flags", "<I"),
                   "point_physics": self._point_physics(at, state)}
                  for at, state in self._rows(address, kind, "point states", limit=16)]
        # Equal sequence-selection bounds select the first authored sequence.
        return {"source": ref, "states": states,
                "flags": self._value(address, kind, "flags", "<H"),
                "point_generation_rate": self._value(address, kind, "point generation rate", "<f"),
                "render_type": self._value(address, kind, "render type", "<H"),
                "texture_repeats": [self._value(address, kind, "texture repeats " + axis, "<f")
                                    for axis in ("u", "v")],
                "texture_animation": [self._value(address, kind, "texture animation " + axis, "<f")
                                      for axis in ("u", "v")],
                "point_velocity": self._value(address, kind, "point velocity", "<2f"),
                "point_velocity_cone_angle": self._value(address, kind, "point velocity cone angle", "<f"),
                "inherited_velocity": self._value(address, kind, "inherited velocity fraction", "<f"),
                "scale_flags": self._value(address, kind, "scale flags", "<H"),
                "shader_flags": self._value(address, kind, "shader flags", "<H"),
                "fade_mode": self._value(address, kind, "framebuffer fade mode", "<H"),
                "bitmap_flags": self._value(address, kind, "bitmap flags", "<H"),
                "animation_rate": self._value(address, kind, "animation rate", "<f"),
                **self._bitmap_state(address, kind, "bitmap", range(first, first + max(1, count)))}

    def decal(self, ref):
        key = f"{ref['datum']:08x}"
        if key in self.decals:
            if self.decals[key] is None:
                raise SourceError("INTEGRITY", "Original decal chain contains a cycle")
            return key
        if len(self.decals) >= 64:
            raise SourceError("CAPACITY", "Original impact decal inventory exceeds its bound")
        tag = self._tag(ref,"deca")
        kind = "Decal"
        self.decals[key] = None
        bitmap = self._bitmap(tag.address,kind,"map")
        if bitmap is None:
            raise SourceError("MISSING_SOURCE", "Original impact decal bitmap is missing")
        groups = self._rows(bitmap.address,"Bitmap","bitmap group sequence",limit=32)
        sequences = [self._sequence(bitmap,i) for i in range(len(groups))]
        frames = [] if sequences else [self._frame(bitmap,0)]
        next_datum = _dependency(self.reader,tag.address + fields(self.definitions,kind)["next decal in chain"][0])
        following = _source_ref(self.reader,next_datum,"deca")
        self.decals[key] = {"source": ref, "raw": self._raw(tag.address,kind),
                            "bitmap": bitmap.name, "sequences": sequences, "frames": frames,
                            "next": self.decal(following) if following else None}
        return key

    def surface_effect(self, visual):
        if visual is None:
            return None
        key = f"{visual['source']['datum']:08x}"
        if key not in self.surface_effects:
            effect = self.effect(visual, retain_unresolved=True)
            for event in effect["events"]:
                event["decals"] = [{"part": part["part"], "decal": self.decal(part)}
                                   for part in event["parts"] if part["class"] == "deca"]
            self.surface_effects[key] = effect
        return key

    def _overheat_playback(self, effect):
        root = "Effect"
        event_kind = "EffectEvent"
        emitter_kind = "EffectParticle"
        particle_kind = "Particle"
        raw = bytes.fromhex(effect["raw"])
        loop_start, loop_stop = struct.unpack_from("<hh", raw, fields(self.definitions, root)["loop start event"][0])
        if not 0 <= loop_start <= loop_stop < len(effect["events"]):
            raise SourceError("INTEGRITY", "Weapon overheat effect has an invalid loop range")

        def read(raw, kind, specs):
            values = {}
            for name, fmt in specs:
                offset, field = fields(self.definitions, kind)[name]
                if field.size * field.count != struct.calcsize(fmt):
                    raise SourceError("UNSUPPORTED_FORMAT", "Weapon overheat playback field size differs")
                value = struct.unpack_from(fmt, raw, offset)
                if any(isinstance(x, float) and not math.isfinite(x) for x in value):
                    raise SourceError("INTEGRITY", "Weapon overheat playback contains a nonfinite field")
                values[name] = value[0] if len(value) == 1 else value
            return values

        event_specs = (("skip fraction", "<f"), ("delay bounds", "<2f"), ("duration bounds", "<2f"))
        emitter_specs = (
            ("create", "<H"), ("create in", "<H"), ("violence mode", "<H"), ("location", "<h"),
            ("flags", "<I"), ("distribution function", "<H"), ("count", "<2h"),
            ("relative offset", "<3f"), ("relative direction vector", "<3f"),
            ("distribution radius", "<2f"), ("velocity", "<2f"), ("velocity cone angle", "<f"),
            ("angular velocity", "<2f"), ("radius", "<2f"),
            ("tint lower bound", "<4f"), ("tint upper bound", "<4f"),
            ("a scales values", "<I"), ("b scales values", "<I"),
        )
        particle_specs = (
            ("flags", "<I"), ("orientation", "<H"), ("sprite size", "<f"), ("minimum size", "<f"),
            ("fade in time", "<f"), ("fade out time", "<f"), ("radius animation", "<2f"),
            ("fade start size", "<f"), ("fade end size", "<f"),
            ("shader flags", "<H"), ("framebuffer fade mode", "<H"), ("bitmap flags", "<H"),
        )
        events, particles = [], {}
        for event in effect["events"]:
            emitters = []
            for row in event["particles"]:
                emitter = read(bytes.fromhex(row["emitter"]["raw"]), emitter_kind, emitter_specs)
                location = emitter["location"]
                if (not 0 <= location < len(effect["locations"]) or emitter["create"] > 3 or
                        emitter["create in"] > 3 or emitter["distribution function"] > 5 or
                        not 0 <= emitter["count"][0] <= emitter["count"][1] <= 255):
                    raise SourceError("INTEGRITY", "Weapon overheat emitter exceeds authored bounds")
                reference = row["emitter"]["particle"]
                key = f"{reference['datum']:08x}"
                if key not in particles:
                    tag = self._tag(reference, "part")
                    raw = self.reader.read(tag.address, self.definitions.size(particle_kind))
                    particles[key] = {"source": reference, "physics": self._point_physics(tag.address, particle_kind),
                                      **read(raw, particle_kind, particle_specs)}
                emitters.append({"particle": key, "marker": effect["locations"][location], **emitter})
            events.append({**read(bytes.fromhex(event["raw"]), event_kind, event_specs), "emitters": emitters})
        return {"loop_start": loop_start, "loop_stop": loop_stop, "events": events, "particles": particles}

    def weapon(self, weapon):
        source = weapon["source"]
        name = WEAPON_NAMES[weapon["id"]]
        overheat = name in VENT_AND_IMPACT_WEAPONS
        surface = overheat or name in ("pistol", "assault rifle", "shotgun")
        triggers = []
        for trigger in source["triggers"]:
            projectile = trigger["projectile_visuals"]
            attachments = []
            for attachment in projectile["attachments"]:
                ref = attachment["tag"]
                item = dict(attachment)
                if ref and ref["class"] == "cont":
                    item["contrail"] = self.contrail(ref)
                if ref and ref["class"] == "effe":
                    item["effect"] = self.effect(_effect_visual(self.reader, self.definitions, ref["datum"]))
                if ref and ref["class"] == "pctl":
                    item["system"] = self._system(ref)
                attachments.append(item)
            row = {"firing": [self.effect(item["firing"]) for item in trigger["firing_visuals"]],
                   "projectile": trigger["projectile"]["name"],
                   "projectiles_between_contrails": _scalar(trigger["tag_fields"], "projectiles between contrails"),
                   "creation": self.effect(projectile["creation"]), "attachments": attachments}
            if name == "needler":
                # Follow this edition's actual multiplayer projectile.
                from .source_world import _dependency
                proj = self.reader.tag(trigger["projectile"]["datum"])
                if not proj or proj.name != row["projectile"] or proj.group_name != "proj":
                    raise SourceError("INTEGRITY", "Needler projectile reference differs")
                field = fields(self.definitions, "Projectile")["super detonation"][0]
                datum = _dependency(self.reader, proj.address + field)
                visual = _effect_visual(self.reader, self.definitions, datum)
                if not visual:
                    raise SourceError("MISSING_SOURCE", "Needler super detonation effect missing")
                row["supercombine"] = self.effect(visual)
                for event in row["supercombine"]["events"]:
                    event["systems"] = [self._system(part, retain_shading=True)
                                        for part in event["parts"] if part["class"] == "pctl"]
            if surface:
                row["impacts"] = [{"material": item["material"],
                                   "response": self._material_response(item["source_fields"]),
                                   "effects": {name: self.surface_effect(effect)
                                               for name, effect in item["effects"].items()}}
                                  for item in projectile["material_responses"]]
                row["detonation"] = self.surface_effect(projectile["detonation"])
            triggers.append(row)
        output = {"weapon": weapon["id"], "viewmodel": source["viewmodel"],
                  "world_model": source["world_model"], "triggers": triggers}
        if name == "flamethrower":
            output["attachments"] = self._flame_attachments(source["tag"]["data"])
        if overheat:
            datum = _datum(source["tag"]["data"],"overheated")
            output["overheated"] = self.surface_effect(_effect_visual(self.reader,self.definitions,datum))
            if output["overheated"] is not None:
                effect = self.surface_effects[output["overheated"]]
                if "overheat_playback" not in effect:
                    effect["overheat_playback"] = self._overheat_playback(effect)
        return output

    @staticmethod
    def _material_response(source):
        names = ("flags", "default response", "potential response", "potential flags", "potential skip fraction",
                 "scale effects by", "angular noise", "velocity noise")
        return ({name: _scalar(source, name) for name in names} |
                {name: _numbers(source, name, 2) for name in ("potential between", "potential and")})


def _grenade_rows(cook, source):
    visuals = source["grenade_visuals"]
    if len(visuals) != 2:
        raise SourceError("INTEGRITY", "Grenade effects require both original grenade types")
    return {"detonations": [cook.detonation(grenade["projectile_visuals"]["detonation"]) for grenade in visuals]}


def _weapon_rows(cook, source):
    weapons = source["weapons"]
    if [row["id"] for row in weapons] != list(range(len(WEAPON_NAMES))):
        raise SourceError("INTEGRITY", "Weapon effects require all original weapon bindings")
    local, imports = [], []
    for row in weapons:
        origin = row["source"]
        source_map, digest = origin["source_map"], origin["source_cache_sha256"]
        if (source_map, digest) == (cook.reader.header["name"], cook.reader.sha256):
            local.append(cook.weapon(row))
        else:
            imports.append({"weapon": row["id"], "map": source_map, "source_sha256": digest})
    return {"weapons": local, "imported_weapons": imports, "surface_effects": cook.surface_effects,
            "decals": cook.decals}


def _overheat_clock_header(maps):
    # Only the single looping, start-distributed event has a native clock.
    local = {}
    for page in maps:
        for weapon in page["weapons"]:
            if not weapon.get("overheated"):
                continue
            effect = page["surface_effects"][weapon["overheated"]]
            program = effect["overheat_playback"]
            if (program["loop_start"], program["loop_stop"], len(program["events"])) != (0, 0, 1):
                raise SourceError("UNSUPPORTED_FORMAT", "Weapon overheat needs a multi-event clock")
            event, = program["events"]
            period = round(event["duration bounds"][0] * 60)
            if (not 2 <= period <= 255 or event["delay bounds"] != (0, 0) or event["skip fraction"] or
                    any(abs(seconds * 60 - period) > 1e-5 for seconds in event["duration bounds"]) or
                    any(emitter["distribution function"] or emitter["a scales values"] or emitter["b scales values"]
                        for emitter in event["emitters"])):
                raise SourceError("UNSUPPORTED_FORMAT", "Weapon overheat needs another event clock")
            local[page["map"], weapon["weapon"]] = period
    lines = ["/* Source effect periods in 1/60-second units. */",
             "static const uint8_t hc_vent_periods[HC_MAPS][HC_WEAPONS] = {"]
    for page in maps:
        clocks = {wid: period for (name, wid), period in local.items() if name == page["map"]}
        for row in page["imported_weapons"]:
            period = local.get((row["map"], row["weapon"]))
            if period is not None:
                clocks[row["weapon"]] = period
        lines.append("    {" + ", ".join(f"[{wid}] = {clocks[wid]}" for wid in sorted(clocks)) + "},")
    return ("\n".join(lines + ["};", ""])).encode("ascii")


def _verify_weapon_imports(maps):
    local = {(row["map"], row["source_sha256"], weapon["weapon"])
             for row in maps for weapon in row["weapons"]}
    if any((weapon["map"], weapon["source_sha256"], weapon["weapon"]) not in local
           for row in maps for weapon in row["imported_weapons"]):
        raise SourceError("INTEGRITY", "Imported weapon effect source is missing")


def build_grenade_effects(**options):
    """Build private sprite source inputs for both grenade detonations."""
    return _build_effects(**options, filename=PACK, content="grenade-detonation-sprites-v1",
                          schema="saturn-grenade-effect-source-v1", stage="gameplay-effects", read_rows=_grenade_rows)


def build_weapon_effects(**options):
    """Build private muzzle, smoke and projectile trail inputs from the original caches."""
    return _build_effects(**options, filename=WEAPON_PACK, content="weapon-firing-sprites-v1",
                          schema="saturn-weapon-effect-source-v1", stage="gameplay-weapon-effects", read_rows=_weapon_rows)


def _build_effects(*, catalogue, definitions, gameplay_root, output, palette, filename, content, schema,
                   stage, read_rows, cancel=None, progress=None):
    selected = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Effect sprite output or staging already exists")
    gameplay_root = Path(gameplay_root)
    rules = _read_json(gameplay_root / "MANIFEST.json", 1 << 20)
    if (rules.get("schema") != "saturn-gameplay-bundle-v1" or
            [(row["map"], row["edition"]) for row in rules["maps"]] != list(MAPS)):
        raise SourceError("INTEGRITY", "Effects require all original map bindings")
    budget = Budget(300, cancel, progress)
    pack_limit = MAX_WEAPON_EFFECT_PACK if filename == WEAPON_PACK else MAX_GRENADE_EFFECT_PACK
    palette = load_palette(palette)
    pc = selected["pc:bitmaps"]
    chunks, maps = {}, []
    sprite_bytes = 0

    def store_frame(rgba):
        nonlocal sprite_bytes
        chunk = "frames/" + _sha(rgba) + ".rgba"
        if chunk not in chunks:
            if len(chunks) >= 2048 or len(rgba) > pack_limit - sprite_bytes:
                raise SourceError("CAPACITY", "Effect sprite inventory exceeds its chunk budget")
            chunks[chunk] = rgba
            sprite_bytes += len(rgba)
        return chunk

    with PcBitmapResources(pc["path"], expected_sha256=pc["sha256"], cancel=cancel) as resources:
        for index, (name, edition) in enumerate(MAPS):
            budget.check(stage=stage, map=name, maps_done=index, maps_total=len(MAPS))
            source = selected[f"{edition}:{name}"]
            rule = rules["maps"][index]
            data = _read_json(gameplay_root / (name + ".json"), 64 << 20, rule["sha256"])
            reader_type = CacheReader if edition == "xbox" else PcCacheReader
            reader = reader_type(source["path"], limits=ReadLimits(), cancel=cancel)
            if (reader.sha256 != source["sha256"] or reader.sha256 != rule["source_sha256"] or
                    reader.sha256 != data["source_sha256"] or reader.header["name"] != name or
                    reader.header["kind"] != 1):
                raise SourceError("INTEGRITY", "Effects bind different original map bytes")
            cook = _Effects(reader, definitions, resources if edition == "pc" else None, palette, store_frame, budget)
            maps.append({"map": name, "edition": edition, "source_sha256": reader.sha256,
                         "rules_sha256": rule["sha256"], **read_rows(cook, data["source"]),
                         "sequences": cook.sequences})
    sprite_count = len(chunks)
    clock = None
    impact_materials = False
    if filename == WEAPON_PACK:
        impact_materials = all("impacts" in trigger and all("response" in route for route in trigger["impacts"])
            for page in maps for weapon in page["weapons"] if weapon["weapon"] in (0,1,6)
            for trigger in weapon["triggers"])
        _verify_weapon_imports(maps)
        clock = _overheat_clock_header(maps)
        pages = []
        for row in maps:
            chunk = "maps/" + row["map"] + ".json"
            chunks[chunk] = json.dumps(row, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()
            pages.append({key: row[key] for key in ("map", "edition", "source_sha256", "rules_sha256")} |
                         {"chunk": chunk})
        maps = pages
    metadata = {"schema": "source-pack-v1", "content": content,
                "layout_sha256": definitions.source_manifest_sha256, "layout_reader_sha256": definitions.reader_sha256,
                "pc_bitmaps_sha256": resources.sha256, "maps": maps}
    data = encode_pack(SourcePack(metadata, tuple(sorted(chunks.items()))), limit=pack_limit)
    inspect_pack(data, limit=pack_limit)
    manifest = {"schema": schema, "file": filename, "sha256": _sha(data),
                "bytes": len(data), "map_count": len(maps), "unique_sprite_payloads": sprite_count}
    files = [(filename, data)]
    if clock is not None:
        manifest["impact_materials"] = impact_materials
        manifest["overheat_clock_sha256"] = _sha(clock)
        files.append(("overheat_clock.h", clock))
    files.append(("MANIFEST.json", (json.dumps(manifest, sort_keys=True, indent=2) + "\n").encode()))
    staging.mkdir(parents=True, exist_ok=False)
    for name, contents in files:
        budget.check()
        with (staging / name).open("xb") as stream:
            stream.write(contents)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha((staging / name).read_bytes()) != _sha(contents):
            raise SourceError("INTEGRITY", "Effect sprite output failed readback")
    budget.check()
    staging.rename(target)
    return manifest

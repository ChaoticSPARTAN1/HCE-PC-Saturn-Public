"""Cook source-bound multiplayer rules for the portable fixed-step match."""
from dataclasses import dataclass
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import struct

from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .pc_cache_reader import PcCacheReader
from .source_catalog import MAPS
from .source_rules import extract_rules
from .source_world import _block, _dependency, fields
from .xiso import _private_output


WEAPON_NAMES = ("pistol", "assault rifle", "sniper rifle", "rocket launcher",
                "needler", "plasma rifle", "shotgun", "plasma pistol",
                "plasma_cannon", "flamethrower")
Q16 = 1 << 16
NTSC_TICKS = 30
WEAPON_BATTERY_FLAG = 1 << 11
RETAIL_NEEDLER_SUPERCOMBINE_COUNT = 7
XBE_SHA256 = "4094e994243ddeae3f1b478bde6a7ee81498218ccd7c9d7bc2327db547d95aae"
GRAVITY_OFFSET = 0x1F53E8
RESPAWN_OFFSET = 0xF6BEB
RESPAWN_BYTES = bytes.fromhex("8b462c83f85a7f05b85a00000089462c")


@dataclass(frozen=True)
class RetailPhysics:
    xbe_sha256: str
    gravity: float
    respawn_floor: int


def verify_retail_physics(xbe_path):
    """Read the exact original executable admitted by the Xbox source receipt."""
    path = checked_path(xbe_path)
    if path.stat().st_size != 2535424:
        raise SourceError("UNSUPPORTED_EDITION", "Retail physics executable size differs")
    binary = path.read_bytes()
    digest = hashlib.sha256(binary).hexdigest()
    if digest != XBE_SHA256 or binary[:4] != b"XBEH":
        raise SourceError("UNSUPPORTED_EDITION", "Retail physics executable identity differs")
    if binary[RESPAWN_OFFSET:RESPAWN_OFFSET + len(RESPAWN_BYTES)] != RESPAWN_BYTES:
        raise SourceError("INTEGRITY", "Retail respawn clamp no longer matches")
    gravity = struct.unpack_from("<f", binary, GRAVITY_OFFSET)[0]
    if not 0.0 < gravity < 1.0:
        raise SourceError("INTEGRITY", "Retail gravity is outside the validated domain")
    return RetailPhysics(digest, gravity, binary[RESPAWN_OFFSET + 5])


def _values(node, name):
    matches = [field for field in node["fields"] if field["name"] == name]
    if len(matches) != 1:
        raise SourceError("INTEGRITY", "Missing or duplicate gameplay field: " + name)
    return matches[0]["values"]


def _block_rows(node, name):
    values = _values(node, name)
    if len(values) != 1 or values[0].get("count") != len(values[0].get("items", ())):
        raise SourceError("INTEGRITY", "Gameplay block count differs: " + name)
    return values[0]["items"]


def _one_row(node, name):
    items = _block_rows(node, name)
    if len(items) != 1:
        raise SourceError("UNSUPPORTED_EDITION", "Expected one gameplay block row: " + name)
    return items[0]


def _numbers(node, name, count=1):
    values = _values(node, name)
    if len(values) != count:
        raise SourceError("INTEGRITY", "Unexpected gameplay field count: " + name)
    numbers = [row.get("value") for row in values]
    if any(type(value) not in (int, float) or not math.isfinite(value) for value in numbers):
        raise SourceError("INTEGRITY", "Gameplay field is not finite numeric data: " + name)
    return numbers


def _scalar(node, name):
    return _numbers(node, name)[0]


def _datum(node, name):
    values = _values(node, name)
    if len(values) != 1 or type(values[0].get("datum")) is not int:
        raise SourceError("INTEGRITY", "Invalid gameplay dependency: " + name)
    return values[0]["datum"]


def _round_fixed(value, scale=Q16):
    result = round(Fraction(value) * scale)
    if not -(1 << 31) <= result < (1 << 31):
        raise SourceError("CAPACITY", "Gameplay value exceeds fixed-point range")
    return result


def _per_tick(value):
    return _round_fixed(Fraction(value) / NTSC_TICKS)


def _radians(value):
    return round(value * Q16 / math.tau)


def _duration(value):
    # The original x86 routines multiply in float32 before truncating.
    seconds_times_ticks = struct.unpack("<f", struct.pack("<f", value * NTSC_TICKS))[0]
    result = int(seconds_times_ticks)
    if not 0 <= result <= 65535:
        raise SourceError("CAPACITY", "Gameplay duration exceeds tick field")
    return result


def _checked_rules(reader, definitions, retained, cancel):
    if retained is None:
        return extract_rules(reader, definitions, cancel=cancel)
    if retained.get("schema") != "compiled-gameplay-source-v1" or retained.get("source_sha256") != reader.sha256:
        raise SourceError("INTEGRITY", "Retained gameplay rules do not bind the selected cache")
    if (retained.get("layout_reader_sha256") != definitions.reader_sha256 or
        retained.get("layout_manifest_sha256") != definitions.source_manifest_sha256):
        raise SourceError("INTEGRITY", "Retained gameplay rules use a different layout")
    expected = retained.get("retained_content_sha256")
    core = {key: value for key, value in retained.items() if key != "retained_content_sha256"}
    encoded = json.dumps(core, allow_nan=False, sort_keys=True, separators=(",", ":")).encode()
    if hashlib.sha256(encoded).hexdigest() != expected:
        raise SourceError("INTEGRITY", "Retained gameplay rules digest differs")
    return retained


def _source_ref(reader, datum, wanted=None):
    if datum == 0xFFFFFFFF:
        return None
    tag = reader.tag(datum)
    if tag is None or (wanted is not None and tag.group_name != wanted):
        raise SourceError("INTEGRITY", "Gameplay tag dependency escapes its typed source")
    return {"class": tag.group_name, "datum": datum, "path": tag.name}


def _scalar_at(reader, address, layout, name):
    offset, field = layout[name]
    if field.type in ("float", "Fraction") and field.size == 4:
        value = struct.unpack("<f", reader.read(address + offset, 4))[0]
        if math.isfinite(value):
            return value
    elif field.type == "MaterialType" and field.size == 2:
        return struct.unpack("<H", reader.read(address + offset, 2))[0]
    raise SourceError("INTEGRITY", "Gameplay source scalar has unexpected storage")


def _source_health(reader, definitions, biped):
    datum = _datum(biped["data"], "collision model")
    ref = _source_ref(reader, datum, "coll")
    tag = reader.tag(datum)
    kind = definitions.fourcc_struct(tag.group)
    layout = fields(definitions, kind)
    health = {name: _scalar_at(reader, tag.address, layout, name) for name in (
        "maximum body vitality", "maximum shield vitality", "shield material type",
        "stun time", "recharge time", "shield recharge rate", "minimum stun damage")}
    shield_effects = {}
    for role in ("damaged", "depleted", "recharging"):
        effect_datum = _dependency(reader, tag.address + layout[f"shield {role} effect"][0])
        shield_effects[role] = _effect_visual(reader, definitions, effect_datum)
    shield_damage_threshold = _scalar_at(reader, tag.address, layout, "shield damaged threshold")
    count, pointer, stride, material_kind = _block(reader, definitions, tag.address, kind, "materials")
    if not 1 <= count <= 32:
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected biped collision material count")
    ml = fields(definitions, material_kind)
    body = []
    for i in range(count):
        start = pointer + i * stride
        offset, size = ml["name"][0], ml["name"][1].size
        if reader.read(start + offset, size).split(b"\0", 1)[0] != b"body":
            continue
        body.append({name: _scalar_at(reader, start, ml, name) for name in (
            "material type", "shield leak percentage", "shield damage multiplier", "body damage multiplier")})
    if len(body) != 1:
        raise SourceError("UNSUPPORTED_EDITION", "Biped collision body material is ambiguous")
    options = definitions.enums["MaterialType"]["options"]
    material = body[0].pop("material type")
    if material >= len(options) or health["shield material type"] >= len(options):
        raise SourceError("INTEGRITY", "Biped material index is outside source material enum")
    return {
        "source": ref, "raw_health": health, "raw_body_material": body[0],
        "body_material": options[material], "shield_material": options[health["shield material type"]],
        "shield_effects": shield_effects, "shield_damage_threshold": shield_damage_threshold,
        "acceleration_scale": _scalar(biped["data"], "acceleration scale"),
    }


def _source_powerups(reader, retained):
    paths = {
        "powerups\\over shield": "overshield",
        "powerups\\active camouflage": "active_camouflage",
        "powerups\\health pack": "health_pack",
    }
    powerups = {}
    for tag in retained["tags"]:
        role = paths.get(tag["name"])
        if tag["class"] != "eqip" or role is None:
            continue
        if role in powerups:
            raise SourceError("INTEGRITY", "Duplicate original powerup")
        data = tag["data"]
        powerups[role] = {
            "source": _source_ref(reader, tag["datum"], "eqip"),
            "model": _source_ref(reader, _datum(data, "model")),
            "pickup_sound": _source_ref(reader, _datum(data, "pickup sound"), "snd!"),
            "pickup_text_index": _scalar(data, "pickup text index"),
            "powerup_type": _scalar(data, "powerup type"),
            "powerup_time": _scalar(data, "powerup time"),
        }
    return powerups


def _source_pickups(reader, definitions, sources, powerups, grenade_rules, weapon_datums):
    weapon_by_datum = {
        datum: (index, WEAPON_NAMES[index])
        for index, datum in weapon_datums.items()
        if datum
    }
    powerup_by_datum = {
        row["source"]["datum"]: role
        for role, row in powerups.items()
    }
    grenade_by_datum = {
        row["equipment_datum"]: index
        for index, row in enumerate(grenade_rules)
    }
    collection_layout = fields(definitions, "ItemCollection")
    spawn_offset = collection_layout["default spawn time"][0]
    collections = []
    for tag in sorted((t for t in reader.tags if t.group_name == "itmc"), key=lambda t: t.datum):
        default_spawn_time = struct.unpack("<h", reader.read(tag.address + spawn_offset, 2))[0]
        count, pointer, stride, kind = _block(reader, definitions, tag.address, "ItemCollection", "permutations")
        if count > 64:
            raise SourceError("CAPACITY", "Item collection permutation count exceeds limits")
        item_layout = fields(definitions, kind)
        item_offset = item_layout["item"][0]
        weight_offset = item_layout["weight"][0]
        raw_items = reader.read(pointer, count * stride) if count else b""
        permutations = []
        for idx in range(count):
            offset = idx * stride
            item_datum = _dependency(reader, pointer + offset + item_offset)
            weight = struct.unpack_from("<f", raw_items, offset + weight_offset)[0]
            if not math.isfinite(weight) or weight < 0:
                raise SourceError("INTEGRITY", "Item collection permutation has invalid weight")
            ref = _source_ref(reader, item_datum)
            if ref is None:
                role = {"kind": "empty"}
            elif ref["class"] == "weap" and item_datum in weapon_by_datum:
                wid, wname = weapon_by_datum[item_datum]
                role = {"kind": "weapon", "weapon": wid, "weapon_name": wname}
            elif ref["class"] == "eqip" and item_datum in powerup_by_datum:
                role = {"kind": "powerup", "role": powerup_by_datum[item_datum]}
            elif ref["class"] == "eqip" and item_datum in grenade_by_datum:
                role = {"kind": "grenade", "grenade": grenade_by_datum[item_datum]}
            else:
                role = {"kind": "other"}
            permutations.append({"index": idx, "weight": weight, "item": ref, "role": role})
        collections.append({
            "datum": tag.datum,
            "path": tag.name,
            "default_spawn_time": default_spawn_time,
            "permutations": permutations,
        })
    return collections


def _effect_durations(reader, definitions, datum):
    if datum == 0xFFFFFFFF:
        return []
    tag = reader.tag(datum)
    if tag is None or tag.group_name != "effe":
        raise SourceError("INTEGRITY", "Gameplay effect dependency is invalid")
    count, pointer, stride, kind = _block(reader, definitions, tag.address, "Effect", "events")
    if count > 64:
        raise SourceError("CAPACITY", "Gameplay effect event count exceeds limits")
    event_layout = fields(definitions, kind)
    offset = event_layout["duration bounds"][0]
    durations = []
    for event in range(count):
        low, high = struct.unpack("<2f", reader.read(pointer + event * stride + offset, 8))
        if not (math.isfinite(low) and math.isfinite(high)):
            raise SourceError("INTEGRITY", "Gameplay effect duration is not finite")
        durations.append([low, high])
    return durations


def _effect_parts(reader, definitions, datum):
    if datum == 0xFFFFFFFF:
        return []
    tag = reader.tag(datum)
    if tag is not None and tag.group_name == "snd!":
        return [{"event": None, "part": None, **_source_ref(reader, datum, "snd!")}]
    if tag is None or tag.group_name != "effe":
        raise SourceError("INTEGRITY", "Gameplay effect dependency is invalid")
    count, pointer, stride, kind = _block(reader, definitions, tag.address, "Effect", "events")
    if count > 64:
        raise SourceError("CAPACITY", "Gameplay effect event count exceeds limits")
    result = []
    event_layout = fields(definitions, kind)
    for event in range(count):
        at = pointer + event * stride
        delay = struct.unpack("<2f", reader.read(at + event_layout["delay bounds"][0], 8))
        n, p, s, part_kind = _block(reader, definitions, at, kind, "parts")
        if n > 64:
            raise SourceError("CAPACITY", "Gameplay effect parts exceed limits")
        part_layout = fields(definitions, part_kind)
        for i in range(n):
            at = p + i * s
            child = _dependency(reader, at + part_layout["type"][0])
            item = _source_ref(reader, child)
            if item is not None:
                def value(name):
                    return struct.unpack("<H", reader.read(at + part_layout[name][0], 2))[0]
                result.append({"event": event, "part": i, "delay": delay, "environment": value("create in"),
                               "violence": value("violence mode"), "location": value("location"), **item})
    return result


def _effect_visual(reader, definitions, datum):
    ref = _source_ref(reader, datum)
    if ref is None or ref["class"] == "snd!":
        return None
    parts = [part for part in _effect_parts(reader, definitions, datum)
             if part["class"] not in ("snd!", "jpt!")]
    tag = reader.tag(datum)
    count, pointer, stride, kind = _block(reader, definitions, tag.address, "Effect", "events")
    events = []
    for event in range(count):
        at = pointer + event * stride
        n, p, step, emitter = _block(reader, definitions, at, kind, "particles")
        if n > 64:
            raise SourceError("CAPACITY", "Gameplay effect emitters exceed limits")
        layout = fields(definitions, emitter)
        particles = []
        for i in range(n):
            start = p + i * step
            child = _dependency(reader, start + layout["particle type"][0])
            particle = _source_ref(reader, child, "part")
            if particle is None:
                continue
            particle_tag = reader.tag(child)
            bitmap_offset = fields(definitions, "Particle")["bitmap"][0]
            bitmap = _source_ref(reader, _dependency(reader, particle_tag.address + bitmap_offset), "bitm")
            particles.append({"emitter": i, "particle": particle, "bitmap": bitmap,
                              "raw": reader.read(start, step).hex()})
        events.append({"event": event, "raw": reader.read(at, stride).hex(),
                       "parts": [part for part in parts if part["event"] == event], "particles": particles})
    return {"source": ref, "events": events}


def _grenade_sounds(reader, definitions, throwing_datum, visuals):
    def add(role, material, variant, datum):
        for part in _effect_parts(reader, definitions, datum):
            if part["class"] != "snd!":
                continue
            if part["event"] != 0 or part["delay"] != (0.0, 0.0) or part["environment"] > 1 or part["violence"]:
                continue
            yield dict(part, role=role, material=material, variant=variant)

    yield from add("grenade_throw", 0, 0, throwing_datum)
    detonation = visuals["detonation"]
    if detonation:
        yield from add("grenade_detonate", 0, 0, detonation["source"]["datum"])
    for row in visuals["material_responses"]:
        for variant, key in enumerate(("default effect", "potential effect", "detonation effect")):
            effect = row["effects"][key]
            if effect:
                role = "grenade_surface_detonate" if variant == 2 else "grenade_contact"
                yield from add(role, row["material"], 0 if variant == 2 else variant, effect["source"]["datum"])


def _projectile_visual(reader, definitions, data):
    return {
        "model": _source_ref(reader, _datum(data, "model")),
        "creation": _effect_visual(reader, definitions, _datum(data, "creation effect")),
        "detonation": _effect_visual(reader, definitions, _datum(data, "effect")),
        "attachments": [{"tag": _source_ref(reader, _datum(row, "type")), "source_fields": row}
                        for row in _block_rows(data, "attachments")],
        "material_responses": [
            {"material": index, "source_fields": row,
             "effects": {name: _effect_visual(reader, definitions, _datum(row, name))
                         for name in ("default effect", "potential effect", "detonation effect")}}
            for index, row in enumerate(_block_rows(data, "projectile material response"))
        ],
    }


def _effect_sounds(reader, definitions, datum):
    return [{"event": row["event"], "part": row["part"], "class": row["class"],
             "datum": row["datum"], "path": row["path"]}
            for row in _effect_parts(reader, definitions, datum) if row["class"] == "snd!"]


def _animation_rows(reader, definitions, datum, weapon=None):
    if datum == 0xffffffff:
        return [], []
    graph = reader.tag(datum)
    if graph is None or graph.group_name != "antr":
        raise SourceError("INTEGRITY", "Original first person animation dependency is invalid")
    count, at, _, kind = _block(reader, definitions, graph.address, "ModelAnimations", "first person weapons")
    if count != 1:
        raise SourceError("UNSUPPORTED_EDITION", "Original first person animation table is ambiguous")
    slots, slot_at, slot_bytes, slot_kind = _block(reader, definitions, at, kind, "animations")
    animation_count, animation_at, animation_bytes, animation_kind = _block(
        reader, definitions, graph.address, "ModelAnimations", "animations")
    sound_count, sound_at, sound_bytes, sound_kind = _block(
        reader, definitions, graph.address, "ModelAnimations", "sound references")
    index_offset = fields(definitions, slot_kind)["animation"][0]
    sound_layout = fields(definitions, sound_kind)
    animation_layout = fields(definitions, animation_kind)
    roles = ((2, "animation_fire"), (7, "reload_empty"), (8, "reload_full"),
             (10, "ready"), (13, "melee"))
    if weapon == "plasma pistol":
        roles += ((26, "overheat_exit"), (27, "overheat_recoil"))
    if weapon == "shotgun":
        roles += ((23, "reload_enter"), (24, "reload_exit_empty"), (25, "reload_exit_full"))
    timing, sounds = [], []
    for slot, role in roles:
        if slot >= slots:
            continue
        index = struct.unpack("<H", reader.read(slot_at + slot * slot_bytes + index_offset, 2))[0]
        if index == 65535:
            continue
        if index >= animation_count:
            raise SourceError("INTEGRITY", "First person animation index escapes its source table")
        start = animation_at + index * animation_bytes
        sound_index, frame, frames, key_frame = (
            struct.unpack("<H", reader.read(start + animation_layout[name][0], 2))[0]
            for name in ("sound", "sound frame index", "frame count", "key frame index"))
        timing.append({"role": role, "animation_slot": slot, "animation": index,
                       "frame_count": frames, "key_frame": key_frame})
        if sound_index == 65535:
            continue
        if sound_index >= sound_count or frame >= frames:
            raise SourceError("INTEGRITY", "First person audio keyframe is invalid")
        ref = _source_ref(reader, _dependency(reader,
            sound_at + sound_index * sound_bytes + sound_layout["sound"][0]), "snd!")
        if ref is None:
            raise SourceError("MISSING_SOURCE", "First person sound reference is empty")
        sounds.append({"role": role, "animation_slot": slot, "animation": index,
                       "frame": frame, "animation_frames": frames, **ref})
    return timing, sounds


def _plasma_charge_audio(reader, definitions, weapon):
    attachments = [row for row in _block_rows(weapon, "attachments")
                   if (_source_ref(reader, _datum(row, "type")) or {}).get("class") == "lsnd"]
    if len(attachments) != 1:
        raise SourceError("MISSING_SOURCE", "Original plasma charge sound attachment is ambiguous")
    attachment = attachments[0]
    functions = _block_rows(weapon, "functions")
    if (_scalar(attachment, "primary scale") != 4 or _scalar(attachment, "secondary scale") or
        _scalar(weapon, "weapon b in") != 10 or len(functions) != 4 or
        _scalar(functions[3], "scale function by") != 2 or _scalar(functions[3], "flags") or
        _scalar(functions[3], "function") or _scalar(functions[3], "scale result by") or
        _scalar(functions[3], "map to") or _scalar(functions[3], "bounds mode") or
        _scalar(functions[3], "add") or _scalar(functions[3], "wobble magnitude") or
        _scalar(functions[3], "turn off with") != -1 or
        _numbers(functions[3], "bounds", 2) != [0.0, 1.0]):
        raise SourceError("UNSUPPORTED_EDITION", "Plasma charge sound has an unsupported volume function")
    reference = _source_ref(reader, _datum(attachment, "type"), "lsnd")
    tag = reader.tag(reference["datum"])
    kind = "SoundLooping"
    layout = fields(definitions, kind)
    count, at, _, track_kind = _block(reader, definitions, tag.address, kind, "tracks")
    if count != 1 or _block(reader, definitions, tag.address, kind, "detail sounds")[0]:
        raise SourceError("UNSUPPORTED_EDITION", "Plasma charge sound requires one continuous track")
    track = fields(definitions, track_kind)
    def number(name, fmt):
        value = struct.unpack(fmt, reader.read(at+track[name][0], struct.calcsize(fmt)))[0]
        if isinstance(value,float) and not math.isfinite(value):
            raise SourceError("INTEGRITY", "Plasma charge sound contains a nonfinite value")
        return value
    if (struct.unpack("<I",reader.read(tag.address+layout["flags"][0],4))[0] or
        number("flags", "<I") != 2 or number("gain", "<f") != 1.0 or number("fade in duration", "<f")):
        raise SourceError("UNSUPPORTED_EDITION", "Plasma charge sound has unsupported loop or gain flags")
    sounds = {role: _source_ref(reader,_dependency(reader,at+track[role][0]),"snd!")
              for role in ("start", "loop", "end", "alternate loop", "alternate end")}
    if not sounds["start"] or not sounds["loop"] or any(sounds[k] for k in ("end", "alternate loop", "alternate end")):
        raise SourceError("UNSUPPORTED_EDITION", "Plasma charge sound has unsupported track segments")
    return {"source": reference, "attachment": attachment,
            "raw_track": reader.read(at,definitions.size(track_kind)).hex(),
            "fade_ticks": _duration(number("fade out duration", "<f")), "sounds": sounds}


def _weapon_sources(reader, definitions, retained, ids):
    tags = {tag["datum"]: tag for tag in retained["tags"]}
    by_name = {tag["name"]: tag for tag in retained["tags"] if tag["class"] == "weap"}
    output = {}
    for index in ids:
        name = WEAPON_NAMES[index]
        tag = by_name.get("weapons\\needler\\mp_needler") if name == "needler" else None
        if tag is None:
            tag = by_name.get("weapons\\" + name + "\\" + name)
        if tag is None:
            raise SourceError("MISSING_SOURCE", "Owned weapon tag is missing: " + name)
        data = tag["data"]
        triggers = []
        for trigger in _block_rows(data, "triggers"):
            projectile = tags.get(_datum(trigger, "projectile"))
            if projectile is None or projectile["class"] != "proj":
                raise SourceError("MISSING_SOURCE", "Weapon projectile is unavailable: " + name)
            impact = tags.get(_datum(projectile["data"], "impact damage"))
            if impact is not None and impact["class"] != "jpt!":
                raise SourceError("INTEGRITY", "Projectile damage tag is mistyped")
            attached_damage = tags.get(_datum(projectile["data"], "attached detonation damage"))
            if attached_damage is not None and attached_damage["class"] != "jpt!":
                raise SourceError("INTEGRITY", "Projectile attached damage tag is mistyped")
            effects = []
            firing_visuals = []
            for effect in _block_rows(trigger, "firing effects"):
                effects.append({role: _effect_sounds(reader, definitions, _datum(effect, role + " effect"))
                                for role in ("firing", "misfire", "empty")})
                firing_visuals.append({role: _effect_visual(reader, definitions, _datum(effect, role + " effect"))
                                       for role in ("firing", "misfire", "empty")})
            terminal_parts = _effect_parts(reader, definitions, _datum(projectile["data"], "effect"))
            terminal_damage = [{"part": part, "damage": tags[part["datum"]]}
                               for part in terminal_parts if part["class"] == "jpt!" and part["datum"] in tags]
            super_parts = _effect_parts(reader, definitions, _datum(projectile["data"], "super detonation"))
            super_detonation_damage = [{"part": part, "damage": tags[part["datum"]]}
                                       for part in super_parts if part["class"] == "jpt!" and part["datum"] in tags]
            burn_effect = None
            if name == "flamethrower":
                burn_datums = set()
                for mr in _block_rows(projectile["data"], "projectile material response"):
                    for role in ("default effect", "potential effect", "detonation effect"):
                        eff_ref = _source_ref(reader, _datum(mr, role))
                        if eff_ref and eff_ref["class"] == "effe" and eff_ref["path"] == "weapons\\flamethrower\\effects\\burning":
                            burn_datums.add(eff_ref["datum"])
                if len(burn_datums) == 1:
                    eff_datum = next(iter(burn_datums))
                    burn_effect = {
                        "source": _source_ref(reader, eff_datum, "effe"),
                        "durations": _effect_durations(reader, definitions, eff_datum),
                    }
            triggers.append({"tag_fields": trigger, "projectile": projectile, "impact_damage": impact,
                             "attached_damage": attached_damage,
                             "terminal_damage": terminal_damage,
                             "super_detonation_damage": super_detonation_damage,
                             "burn_effect": burn_effect,
                             "terminal_sounds": [part for part in terminal_parts if part["class"] == "snd!"],
                             "sounds": effects, "firing_visuals": firing_visuals,
                             "projectile_visuals": _projectile_visual(reader, definitions, projectile["data"])})
        magazines = []
        for magazine in _block_rows(data, "magazines"):
            magazines.append({"tag_fields": magazine,
                "reload_sounds": _effect_sounds(reader, definitions, _datum(magazine, "reloading effect")),
                "chamber_sounds": _effect_sounds(reader, definitions, _datum(magazine, "chambering effect"))})
        timing, sounds = _animation_rows(reader, definitions, _datum(data, "first person animations"), name)
        if name == "plasma pistol" and [(sound["role"], sound["frame"]) for sound in sounds
                                       if sound["role"].startswith("overheat_")] != [
                                           ("overheat_exit", 0), ("overheat_recoil", 0)]:
            raise SourceError("UNSUPPORTED_EDITION", "Plasma pistol overheat sounds require frame-zero bindings")
        output[index] = {"source_cache_sha256": reader.sha256, "source_map": reader.header["name"],
            "tag": tag, "triggers": triggers, "magazines": magazines,
            "melee": tags.get(_datum(data, "player melee damage")),
            "world_model": _source_ref(reader, _datum(data, "model")),
            "world_animations": _source_ref(reader, _datum(data, "animation graph")),
            "viewmodel": _source_ref(reader, _datum(data, "first person model")),
            "first_person_animations": _source_ref(reader, _datum(data, "first person animations")),
            "animation_timing": timing, "animation_sounds": sounds}
        if name == "plasma pistol":
            output[index]["charge_audio"] = _plasma_charge_audio(reader,definitions,data)
    return output


def cook_pc_weapon_sources(reader, definitions, *, retained_rules=None, cancel=None):
    """Read the approved PC-exclusive weapons from the original PC reference cache."""
    if reader.header["name"] != "dangercanyon" or reader.header["version"] != 7:
        raise SourceError("UNSUPPORTED_EDITION", "PC weapon reference requires the native Danger Canyon cache")
    retained = _checked_rules(reader, definitions, retained_rules, cancel)
    return _weapon_sources(reader, definitions, retained, (8, 9))


def _biped_native(data, movement, controls, health, physics):
    speeds = {}
    for name, field in (("forward_speed", "forward"), ("backward_speed", "backward"),
                        ("strafe_speed", "sideways"), ("acceleration", "acceleration")):
        speeds[name] = [_per_tick(_scalar(movement, stance + " " + field))
                        for stance in ("run", "sneak")]
    raw_health = health["raw_health"]
    return {
        **speeds, "air_acceleration": _per_tick(_scalar(movement, "airborne acceleration")),
        "gravity": _round_fixed(physics.gravity), "jump_velocity": _round_fixed(_scalar(data, "jump velocity")),
        "radius": _round_fixed(_scalar(data, "collision radius")),
        "height": [_round_fixed(_scalar(data, stance + " collision height"))
                   for stance in ("standing", "crouching")],
        "eye_height": [_round_fixed(_scalar(data, stance + " camera height"))
                       for stance in ("standing", "crouching")],
        "slope_normal": _round_fixed(math.cos(_scalar(data, "maximum slope angle")), 1 << 30),
        "vitality": _round_fixed(raw_health["maximum body vitality"]),
        "shields": _round_fixed(raw_health["maximum shield vitality"]),
        "shield_recharge": _round_fixed(raw_health["shield recharge rate"] * raw_health["maximum shield vitality"]),
        "shield_delay": _duration(raw_health["stun time"]),
        "turn_yaw": round(_scalar(controls, "look default yaw rate") * Q16 / (360 * NTSC_TICKS)),
        "turn_pitch": round(_scalar(controls, "look default pitch rate") * Q16 / (360 * NTSC_TICKS)),
        "crouch_ticks": _duration(_scalar(data, "crouch transition time")),
        "swap_ticks": _scalar(controls, "minimum weapon swap ticks"),
    }


def _weapon_thermal(source):
    weapon = source["tag"]["data"]
    fields = {"overheat": "overheated threshold", "recovery": "heat recovery threshold",
              "cooling": "heat loss rate", "age_cooling_penalty": "age heat recovery penalty"}
    values = {name: _scalar(weapon, field) for name, field in fields.items()}
    triggers = []
    for row in source["triggers"]:
        trigger = row["tag_fields"]
        shot_heat = _scalar(trigger, "heat generated per round")
        shot_age = _scalar(trigger, "age generated per round")
        action = _scalar(trigger, "overcharged action")
        if not 0 <= shot_heat <= 1 or not 0 <= shot_age <= 1 or action not in (0, 1, 2):
            raise SourceError("INTEGRITY", "Invalid original trigger thermal data")
        triggers.append({
            "shot_heat": _round_fixed(shot_heat, 1 << 24),
            "shot_age": _round_fixed(shot_age, 1 << 24),
            "charge_ticks": _duration(_scalar(trigger, "charging time")),
            "charged_ticks": _duration(_scalar(trigger, "charged time")),
            "overcharged_action": action,
        })
    if (not 0 <= values["recovery"] <= values["overheat"] <= 1 or
        not 0 <= values["cooling"] <= NTSC_TICKS or not 0 <= values["age_cooling_penalty"] <= 1 or
        (any(row["shot_heat"] for row in triggers) and not (values["recovery"] and values["cooling"]))):
        raise SourceError("INTEGRITY", "Invalid original weapon heat thresholds")
    values["cooling"] = Fraction(values["cooling"]) / NTSC_TICKS
    native = {name: _round_fixed(value, 1 << 24) for name, value in values.items()}
    if triggers:
        native.update({name: triggers[0][name] for name in ("shot_heat", "shot_age")})
    return native if any(native.values()) else {}, triggers


def _plasma_bolts(source, health, physics):
    triggers = source["triggers"]
    if [row["projectile"]["name"] for row in triggers] != [
            "weapons\\plasma pistol\\bolt", "weapons\\plasma rifle\\charged bolt"]:
        raise SourceError("MISSING_SOURCE", "Plasma pistol requires both original projectile bindings")
    profiles = [{}]
    material = health["raw_body_material"]
    for charged, row in enumerate(triggers):
        projectile = row["projectile"]["data"]
        if row["impact_damage"] is None:
            raise SourceError("MISSING_SOURCE", "Plasma bolt has no original impact damage")
        damage = row["impact_damage"]["data"]
        begin, end = _numbers(projectile, "air damage range", 2)
        initial = _scalar(projectile, "initial velocity")
        final = _scalar(projectile, "final velocity")
        maximum = _scalar(projectile, "maximum range")
        gravity = _scalar(projectile, "air gravity scale")
        radius = _scalar(projectile, "collision radius")
        guidance = _scalar(projectile, "guided angular velocity")
        side_effect = _scalar(damage, "damage side effect")
        if (not 0 <= begin < end <= maximum or not 0 < final < initial or
            not 0 <= gravity <= 1 or not 0 <= radius <= 16 or not 0 <= guidance < math.tau or
            bool(guidance) != bool(charged) or side_effect != (3 if charged else 0) or
            _numbers(projectile, "timer", 2) != [0, 0] or _scalar(projectile, "arming time") != 0 or
            _numbers(damage, "radius", 2) != [0, 0]):
            raise SourceError("UNSUPPORTED_EDITION", "Unexpected plasma projectile flight or impact profile")
        low, high = _numbers(damage, "damage upper bound", 2)
        profiles.append({
            "speed": _round_fixed(initial),
            "final_speed": _round_fixed(final),
            "range": _round_fixed(maximum),
            "drag_start": _round_fixed(begin),
            "deceleration_q24": _round_fixed(
                (Fraction(initial)**2 - Fraction(final)**2) / (2 * (Fraction(end) - Fraction(begin))), 1 << 24),
            "gravity": _round_fixed(gravity * physics.gravity),
            "radius": _round_fixed(radius),
            "guidance_turn": _radians(guidance / NTSC_TICKS),
            "emp": charged,
            "impact": {"base": _round_fixed(_scalar(damage, "damage lower bound")),
                       "minimum": _round_fixed(low), "maximum": _round_fixed(high),
                       "flesh_modifier": _round_fixed(_scalar(damage, health["body_material"]) *
                                                      material["body damage multiplier"]),
                       "shield_modifier": _round_fixed(_scalar(damage, health["shield_material"]) *
                                                       material["shield damage multiplier"])},
        })
    return profiles


def _plasma_trigger(source, thermal, edition):
    weapon = source["tag"]["data"]
    if len(thermal) != 2:
        raise SourceError("MISSING_SOURCE", "Plasma pistol requires two trigger rows")
    tap, charged = thermal
    start = _scalar(weapon, "age misfire start")
    chance = _scalar(weapon, "age misfire chance")
    if (_scalar(weapon, "weapon flags") != 1 << 11 or
        _scalar(weapon, "secondary trigger mode") != 0 or
        not 0 < start < 1 or not 0 <= chance <= 1 or
        not 0 < tap["charge_ticks"] + tap["charged_ticks"] < 65535 or
        not tap["charge_ticks"] or not tap["charged_ticks"] or tap["overcharged_action"] != 0):
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected plasma pistol charge or battery behavior")
    # PC marks these projectiles as client-side. This preview has only a local simulation.
    client_side = 1 << 13 if edition == "pc" else 0
    for index, row in enumerate(source["triggers"]):
        tag = row["tag_fields"]
        if (_scalar(tag, "flags") != client_side + index * 4 or _scalar(tag, "projectiles per shot") != 1 or
            _scalar(tag, "rounds per shot") != 0 or _scalar(tag, "spew time") != 0 or
            _scalar(tag, "overload time") != 0 or _scalar(tag, "minimum error") != 0 or
            _numbers(tag, "maximum rate of fire", 2) != [0, 0] or
            _numbers(tag, "error angle", 2) != [0, 0] or
            tuple(_values(tag, "first person offset")[0]["value"]) != (0, 0, 0)):
            raise SourceError("UNSUPPORTED_EDITION", "Unexpected plasma pistol trigger or aim behavior")
    return {"charge_ticks": tap["charge_ticks"], "charged_ticks": tap["charged_ticks"],
            "charge_fade_ticks": source["charge_audio"]["fade_ticks"],
            "charged_heat": charged["shot_heat"], "charged_age": charged["shot_age"],
            "misfire_start": _round_fixed(start, 1 << 24), "misfire_chance": _round_fixed(chance, 1 << 24)}


def _damage_native(damage_data, health):
    material = health["raw_body_material"]
    base = _scalar(damage_data, "damage lower bound")
    low, high = _numbers(damage_data, "damage upper bound", 2)
    flesh = _scalar(damage_data, health["body_material"]) * material["body damage multiplier"]
    shield = _scalar(damage_data, health["shield_material"]) * material["shield damage multiplier"]
    if not (0 <= base <= high and 0 <= low <= high and 0 <= flesh <= 16 and 0 <= shield <= 16):
        raise SourceError("INTEGRITY", "Original damage profile is outside validated bounds")
    return {
        "base": _round_fixed(base),
        "minimum": _round_fixed(low),
        "maximum": _round_fixed(high),
        "flesh_modifier": _round_fixed(flesh),
        "shield_modifier": _round_fixed(shield),
    }


def _weapon_aim(source, biped, globals_data, *, label="weapon"):
    weapon = source["tag"]["data"]
    autoaim = _scalar(weapon, "autoaim angle")
    magnetism = _scalar(weapon, "magnetism angle")
    deviation = _scalar(weapon, "deviation angle")
    autoaim_range = _scalar(weapon, "autoaim range")
    magnetism_range = _scalar(weapon, "magnetism range")
    width = _scalar(biped, "autoaim width")
    difficulty = _one_row(globals_data, "difficulty")
    guidance = _scalar(difficulty, "normal guidance vs player")
    if (not 0 < autoaim <= magnetism <= math.pi / 2 or not 0 <= deviation <= math.pi / 2 or
        not 0 < autoaim_range <= 4096 or not 0 < magnetism_range <= 4096 or
        not 0 <= width <= 1 or not 0 <= guidance <= 1 or _scalar(weapon, "zoom levels")):
        raise SourceError("UNSUPPORTED_EDITION", f"Unexpected {label} aim profile")
    return {"autoaim_turn": _radians(autoaim), "magnetism_turn": _radians(magnetism),
            "deviation_turn": _radians(max(autoaim, deviation)),
            "autoaim_range": _round_fixed(autoaim_range), "magnetism_range": _round_fixed(magnetism_range),
            "target_width": _round_fixed(width), "player_guidance": _round_fixed(guidance)}


def _plasma_aim(source, biped, globals_data):
    return _weapon_aim(source, biped, globals_data, label="plasma pistol")


def _needler_rules(source, health, physics):
    if physics.xbe_sha256 != XBE_SHA256:
        raise SourceError("MISSING_SOURCE", "Needler supercombine requires verified retail physics")
    if source["tag"]["name"] not in ("weapons\\needler\\needler", "weapons\\needler\\mp_needler") or len(source["triggers"]) != 1:
        raise SourceError("MISSING_SOURCE", "Needler requires a single original trigger binding")
    trigger_row = source["triggers"][0]
    projectile = trigger_row["projectile"]["data"]
    timer = _numbers(projectile, "timer", 2)
    det_mode = _scalar(projectile, "detonation timer starts")
    guidance = _scalar(projectile, "guided angular velocity")
    attached = trigger_row.get("attached_damage")
    super_entries = [
        entry for entry in trigger_row.get("super_detonation_damage", ())
        if _scalar(entry["damage"]["data"], "damage lower bound") > 0
        or any(_numbers(entry["damage"]["data"], "damage upper bound", 2))
    ]
    if (timer[0] != timer[1] or not _duration(timer[0]) or det_mode != 2 or
        not 0 < guidance < math.tau or attached is None or attached.get("class") != "jpt!" or
        len(super_entries) != 1):
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected needler fuse, homing or supercombine profile")
    part = super_entries[0]["part"]
    blast_data = super_entries[0]["damage"]["data"]
    inner, outer = _numbers(blast_data, "radius", 2)
    acceleration = _values(blast_data, "damage instantaneous acceleration")[0]["value"]
    if (part["event"] != 0 or tuple(part["delay"]) != (0.0, 0.0) or part["environment"] > 1 or
        part["violence"] or not 0 <= inner < outer or len(acceleration) != 3 or any(acceleration[1:])):
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected needler supercombine blast profile")
    attached_damage = _damage_native(attached["data"], health)
    if not attached_damage["maximum"]:
        raise SourceError("MISSING_SOURCE", "Needler attached detonation damage is zero")
    return {
        "fuse_ticks": _duration(timer[0]),
        "supercombine_count": RETAIL_NEEDLER_SUPERCOMBINE_COUNT,
        "guidance_turn": _radians(guidance / NTSC_TICKS),
        "attached_damage": attached_damage,
        "supercombine_blast": {
            "damage": _damage_native(blast_data, health),
            "inner": _round_fixed(inner),
            "outer": _round_fixed(outer),
            "core": _round_fixed(_scalar(blast_data, "damage aoe core radius")),
            "impulse": _per_tick(acceleration[0] * health["acceleration_scale"]),
        },
    }


def _plasma_stun_rules(source, movement):
    if source["tag"]["name"] != "weapons\\plasma rifle\\plasma rifle" or len(source["triggers"]) != 1:
        raise SourceError("MISSING_SOURCE", "Plasma rifle stun requires its single original trigger")
    impact = source["triggers"][0]["impact_damage"]
    if impact is None or impact.get("class") != "jpt!":
        raise SourceError("MISSING_SOURCE", "Plasma rifle impact damage is missing")
    damage = impact["data"]
    stun = _scalar(damage, "damage stun")
    max_stun = _scalar(damage, "damage maximum stun")
    stun_time = _scalar(damage, "damage stun time")
    turn_penalty = _scalar(movement, "stun turning penalty")
    move_penalty = _scalar(movement, "stun movement penalty")
    stun_ticks = _duration(stun_time) if stun_time >= 0 else 0
    if (not 0 < stun <= max_stun <= 1.0 or not stun_ticks or
        not 0 <= turn_penalty <= 1.0 or not 0 <= move_penalty <= 1.0):
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected plasma rifle stun profile")
    return {
        "stun_ticks": stun_ticks,
        "turn_scale_q16": _round_fixed(1.0 - turn_penalty * max_stun),
        "move_scale_q16": _round_fixed(1.0 - move_penalty * max_stun),
    }


def _flamethrower_burn_rules(source, health):
    if source["tag"]["name"] != "weapons\\flamethrower\\flamethrower" or len(source["triggers"]) != 1:
        raise SourceError("MISSING_SOURCE", "Flamethrower burn requires its single original trigger")
    trigger_row = source["triggers"][0]
    projectile = trigger_row["projectile"]["data"]
    timer = _numbers(projectile, "timer", 2)
    det_mode = _scalar(projectile, "detonation timer starts")
    terminal = [
        entry for entry in trigger_row["terminal_damage"]
        if _scalar(entry["damage"]["data"], "damage lower bound") > 0
        or any(_numbers(entry["damage"]["data"], "damage upper bound", 2))
    ]
    burn_effect = trigger_row.get("burn_effect")
    durations = burn_effect.get("durations", ()) if isinstance(burn_effect, dict) else ()
    if (not 0 < timer[0] <= timer[1] or det_mode != 0 or len(terminal) != 1 or not durations):
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected flamethrower burn lifetime or effect profile")
    duration_ticks = _duration(timer[0])
    tick_interval = _duration(durations[0][0])
    blast_data = terminal[0]["damage"]["data"]
    inner, outer = _numbers(blast_data, "radius", 2)
    if (not duration_ticks or not tick_interval or not 0 <= inner <= outer or outer > 16.0 or
        any(low <= 0 or high < low for low, high in durations)):
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected flamethrower burn interval or radius")
    tick_damage = _damage_native(blast_data, health)
    if not tick_damage["maximum"]:
        raise SourceError("MISSING_SOURCE", "Flamethrower burn tick damage is zero")
    return {
        "duration_ticks": duration_ticks,
        "tick_interval": tick_interval,
        "tick_damage": tick_damage,
        "radius": _round_fixed(outer),
    }


def _powerups_native(powerups, health):
    for role in ("overshield", "active_camouflage", "health_pack"):
        if role not in powerups:
            raise SourceError("MISSING_SOURCE", "Missing original powerup equipment tag: " + role)
    overshield = powerups["overshield"]
    camo = powerups["active_camouflage"]
    health_pack = powerups["health_pack"]
    if (overshield["powerup_type"] != 2 or overshield["powerup_time"] <= 0 or
        camo["powerup_type"] != 3 or camo["powerup_time"] <= 0 or
        health_pack["powerup_type"] != 5):
        raise SourceError("UNSUPPORTED_EDITION", "Unexpected powerup equipment type or duration")
    raw_health = health["raw_health"]
    overshield_ticks = _duration(overshield["powerup_time"])
    camo_ticks = _duration(camo["powerup_time"])
    if not overshield_ticks or not camo_ticks:
        raise SourceError("UNSUPPORTED_EDITION", "Powerup duration resolved to zero ticks")
    return {
        "overshield_ticks": overshield_ticks,
        "camo_ticks": camo_ticks,
        "overshield_amount": _round_fixed(2 * raw_health["maximum shield vitality"]),
        "health_pack_amount": _round_fixed(raw_health["maximum body vitality"]),
        "health_datum": health_pack["source"]["datum"],
        "overshield_datum": overshield["source"]["datum"],
        "camo_datum": camo["source"]["datum"],
    }


def _weapon_zoom(weapon_data):
    levels = _scalar(weapon_data, "zoom levels")
    mag_low, mag_high = _numbers(weapon_data, "zoom magnification range", 2)
    if not isinstance(levels, int) or not 0 <= levels <= 4:
        raise SourceError("UNSUPPORTED_EDITION", "Weapon zoom level count is outside native range")
    if levels:
        if not 1.0 <= mag_low <= mag_high <= 255.0:
            raise SourceError("UNSUPPORTED_EDITION", "Weapon zoom magnification bounds are invalid")
        return {
            "zoom_levels": levels,
            "zoom_min_q8": round(Fraction(mag_low) * 256),
            "zoom_max_q8": round(Fraction(mag_high) * 256),
        }
    return {"zoom_levels": 0, "zoom_min_q8": 0, "zoom_max_q8": 0}


def _weapon_melee(source, health):
    timing = {row["role"]: row for row in source["animation_timing"]}
    melee_clip = timing.get("melee")
    melee = source["melee"]
    if melee is None or melee_clip is None:
        return None
    if melee["class"] != "jpt!" or melee_clip["key_frame"] >= melee_clip["frame_count"]:
        raise SourceError("INTEGRITY", "Original first-person melee timing or damage is invalid")
    melee_frames = melee_clip["frame_count"]
    return {
        "melee_ticks": melee_frames - (melee_frames >> 2),
        "melee_key": melee_clip["key_frame"],
        "melee_damage": _damage_native(melee["data"], health),
    }


def _objective_melee(reader, definitions, retained, multiplayer, health):
    tags = {row["datum"]: row for row in retained["tags"]}
    rules, evidence = [], []
    for role in ("flag", "ball"):
        weapon = tags.get(_datum(multiplayer, role))
        if not weapon or weapon["class"] != "weap" or weapon["name"] != f"weapons\\{role}\\{role}":
            raise SourceError("INTEGRITY", "Multiplayer objective weapon binding differs")
        data = weapon["data"]
        damage = tags.get(_datum(data, "player melee damage"))
        graph = _datum(data, "first person animations")
        timing, _ = _animation_rows(reader, definitions, graph)
        row = _weapon_melee({"melee": damage, "animation_timing": timing}, health)
        if not row or not 0 <= row["melee_key"] < row["melee_ticks"] <= 65535:
            raise SourceError("MISSING_SOURCE", "Missing objective melee damage or animation")
        rules.append(row)
        evidence.append({"role": role, "weapon": _source_ref(reader, weapon["datum"], "weap"),
                         "damage": _source_ref(reader, damage["datum"], "jpt!"),
                         "animation_graph": _source_ref(reader, graph, "antr"),
                         "clip": next(item for item in timing if item["role"] == "melee")})
    return rules, evidence


def _weapon_native(source, health, physics, *, map_sha256=None, map_weapon_datum=None):
    issues = []
    weapon_data = source["tag"]["data"]
    weapon_name = source["tag"]["name"]
    ammo_kind = 1 if (_scalar(weapon_data, "weapon flags") & WEAPON_BATTERY_FLAG) else 0
    zoom = _weapon_zoom(weapon_data)
    if map_weapon_datum is not None:
        weapon_datum = map_weapon_datum
    else:
        weapon_datum = (
            source["tag"]["datum"]
            if map_sha256 is None or source.get("source_cache_sha256") == map_sha256
            else 0
        )
    trigger_rows = source["triggers"]
    if not trigger_rows:
        return {}, ["No primary trigger"]
    plasma_pistol = weapon_name == "weapons\\plasma pistol\\plasma pistol"
    if plasma_pistol:
        melee = _weapon_melee(source, health)
        if melee is None:
            return {}, ["Plasma pistol melee source missing"]
        return {"ammo_kind": ammo_kind, **zoom, **melee, "weapon_datum": weapon_datum}, []
    if len(trigger_rows) > 1:
        issues.append("Additional trigger and charge state")
    trigger = trigger_rows[0]["tag_fields"]
    projectile = trigger_rows[0]["projectile"]["data"]
    damage = trigger_rows[0]["impact_damage"]
    terminal = [entry for entry in trigger_rows[0]["terminal_damage"]
                if _scalar(entry["damage"]["data"], "damage lower bound") > 0 or
                any(_numbers(entry["damage"]["data"], "damage upper bound", 2))]
    rocket = weapon_name == "weapons\\rocket launcher\\rocket launcher"
    shotgun = weapon_name == "weapons\\shotgun\\shotgun"
    needler = weapon_name in ("weapons\\needler\\needler", "weapons\\needler\\mp_needler")
    plasma_rifle = weapon_name == "weapons\\plasma rifle\\plasma rifle"
    fuel_rod = weapon_name == "weapons\\plasma_cannon\\plasma_cannon"
    flamethrower = weapon_name == "weapons\\flamethrower\\flamethrower"
    blast = {}
    if rocket or fuel_rod:
        if (rocket and damage is not None) or len(terminal) != 1:
            issues.append("Explosive terminal damage source is ambiguous")
        else:
            part = terminal[0]["part"]
            if part["event"] != 0 or tuple(part["delay"]) != (0.0, 0.0) or part["environment"] > 1 or part["violence"]:
                issues.append("Explosive terminal damage needs event scheduling")
            else:
                damage = terminal[0]["damage"]
                data = damage["data"]
                inner, outer = _numbers(data, "radius", 2)
                initial = _scalar(projectile, "initial velocity")
                final = _scalar(projectile, "final velocity")
                begin, end = _numbers(projectile, "air damage range", 2)
                acceleration = _values(data, "damage instantaneous acceleration")[0]["value"]
                if (not 0 <= inner < outer or not 0 < final < initial or begin != 0 or end <= 0 or
                    _scalar(data, "flags") or len(acceleration) != 3 or any(acceleration[1:])):
                    issues.append("Explosive terminal radius or air speed profile is unsupported")
                else:
                    blast = {
                        "terminal_ready": int(rocket),
                        "fuel_rod_ready": int(fuel_rod),
                        "terminal_speed": _round_fixed(final),
                        "deceleration_q24": _round_fixed(
                            (Fraction(initial) ** 2 - Fraction(final) ** 2) / (2 * Fraction(end)), 1 << 24),
                        "blast_inner": _round_fixed(inner), "blast_outer": _round_fixed(outer),
                        "blast_core": _round_fixed(_scalar(data, "damage aoe core radius")),
                        "blast_impulse": _per_tick(acceleration[0] * health["acceleration_scale"]),
                    }
    if ammo_kind == 1:
        magazine = None
    else:
        magazine_index = _scalar(trigger, "magazine")
        if not 0 <= magazine_index < len(source["magazines"]):
            issues.append("Battery or missing magazine")
            magazine = None
        else:
            magazine = source["magazines"][magazine_index]["tag_fields"]
            if _scalar(magazine, "flags") != (2 if shotgun else 0):
                issues.append("Special magazine semantics")
    rates = _numbers(trigger, "maximum rate of fire", 2)
    ramping = needler or plasma_rifle
    if rates[0] <= 0 or rates[1] < rates[0] or (not ramping and rates[0] != rates[1]):
        issues.append("Trigger rate ramp or charge")
    if _scalar(trigger, "charging time") != 0 or _scalar(trigger, "spew time") != 0:
        issues.append("Charge or spew state")
    if _scalar(trigger, "distribution function") != 0 or _scalar(trigger, "distribution angle") != 0:
        issues.append("Non-point projectile distribution")
    drag = {}
    max_range = _scalar(projectile, "maximum range")
    effective_range = max_range
    if shotgun or plasma_rifle:
        begin, end = _numbers(projectile, "air damage range", 2)
        initial = _scalar(projectile, "initial velocity")
        final = _scalar(projectile, "final velocity")
        if effective_range <= 0 and plasma_rifle:
            effective_range = end
        if (not 0 <= begin < end <= effective_range or not 0 < final < initial or
                _scalar(projectile, "flags") or _scalar(projectile, "minimum velocity")):
            issues.append("Projectile drag flight profile is unsupported")
        else:
            drag = {"terminal_speed": _round_fixed(final), "drag_start": _round_fixed(begin),
                    "deceleration_q24": _round_fixed(
                        (Fraction(initial) ** 2 - Fraction(final) ** 2) / (2 * (Fraction(end) - Fraction(begin))), 1 << 24)}
    elif fuel_rod:
        begin, end = _numbers(projectile, "air damage range", 2)
        if effective_range <= 0:
            effective_range = end
    elif flamethrower:
        if _scalar(projectile, "initial velocity") <= 0 or _scalar(projectile, "final velocity") != 0.0:
            issues.append("Flamethrower speed profile is unsupported")
    elif not blast and _scalar(projectile, "initial velocity") != _scalar(projectile, "final velocity"):
        issues.append("Projectile speed transition")
    guidance = _scalar(projectile, "guided angular velocity")
    if needler:
        if not 0 < guidance < math.tau:
            issues.append("Needler guidance rate is invalid")
    elif guidance != 0:
        issues.append("Guided projectile")
    timer = _numbers(projectile, "timer", 2)
    det_mode = _scalar(projectile, "detonation timer starts")
    projectile_lifetime_ticks = 0
    if needler:
        if timer[0] != timer[1] or not _duration(timer[0]) or det_mode != 2 or _scalar(projectile, "arming time") != 0:
            issues.append("Needler fuse timer is invalid")
        else:
            attached = trigger_rows[0].get("attached_damage")
            super_entries = [
                entry for entry in trigger_rows[0].get("super_detonation_damage", ())
                if _scalar(entry["damage"]["data"], "damage lower bound") > 0
                or any(_numbers(entry["damage"]["data"], "damage upper bound", 2))
            ]
            if attached is None or attached.get("class") != "jpt!" or len(super_entries) != 1:
                issues.append("Needler attached or supercombine damage missing")
    elif flamethrower:
        burn_effect = trigger_rows[0].get("burn_effect")
        burn_durations = burn_effect.get("durations", ()) if isinstance(burn_effect, dict) else ()
        if (not 0 < timer[0] <= timer[1] or det_mode != 0 or _scalar(projectile, "arming time") != 0 or
            not _duration(timer[0]) or len(terminal) != 1 or not burn_durations or not _duration(burn_durations[0][0])):
            issues.append("Flamethrower lifetime or burn source incomplete")
        else:
            projectile_lifetime_ticks = _duration(timer[0])
    elif timer != [0.0, 0.0] or _scalar(projectile, "arming time") != 0:
        issues.append("Timed projectile")
    if effective_range <= 0:
        issues.append("Non-positive hard projectile range")
    if damage is None:
        issues.append("No direct projectile damage")
    else:
        damage_data = damage["data"]
        damage_rad = _numbers(damage_data, "radius", 2)
        if (not blast and not flamethrower and damage_rad != [0.0, 0.0]) or _scalar(damage_data, "damage side effect") != 0:
            issues.append("Area damage or damage side effect")
        if plasma_rifle and (_scalar(damage_data, "damage stun") <= 0 or _duration(_scalar(damage_data, "damage stun time")) <= 0):
            issues.append("Plasma rifle stun source missing")
    # All original fields above remain in the cooked evidence even when the
    # native path cannot bind that weapon.
    if issues:
        return {}, issues
    flags = _scalar(trigger, "flags")
    spread = _numbers(trigger, "error angle", 2)
    timing = {row["role"]: row for row in source["animation_timing"]}
    reload_clip = timing.get("reload_empty")
    melee = _weapon_melee(source, health)
    if melee is None or (ammo_kind == 0 and (reload_clip is None or not reload_clip["frame_count"])):
        return {}, ["First-person reload or melee source missing"]
    reload = {}
    if shotgun:
        phases = ("reload_enter", "reload_exit_empty", "reload_exit_full")
        clips = [timing.get(phase) for phase in phases]
        if (any(clip is None or not clip["frame_count"] for clip in clips) or
                timing.get("reload_full", {}).get("animation") != reload_clip["animation"] or
                _duration(_scalar(magazine, "reload time")) != reload_clip["frame_count"] or
                _scalar(magazine, "rounds reloaded") != 1):
            return {}, ["Original shotgun reload sequence is incomplete"]
        reload = {phase + "_ticks": clip["frame_count"] for phase, clip in zip(phases, clips)}
    trail = any(row["tag"] and row["tag"]["class"] == "cont"
                for row in trigger_rows[0]["projectile_visuals"]["attachments"])
    spacing = _scalar(trigger, "projectiles between contrails")
    rise = _scalar(trigger, "firing acceleration rate")
    fall = _scalar(trigger, "firing deceleration rate")
    if (trail or rates[0] < rates[1]) and (not 0 <= rise <= 1 or not 0 <= fall <= 1):
        raise SourceError("INTEGRITY", "Original fire rate ramp is invalid")
    if trail and (not isinstance(spacing, int) or not 0 <= spacing <= 32767):
        raise SourceError("INTEGRITY", "Original tracer cadence is invalid")
    damage_native = _damage_native(damage_data, health)
    interval_min_q16 = _round_fixed(Fraction(NTSC_TICKS) / Fraction(rates[1]))
    interval_max_q16 = _round_fixed(Fraction(NTSC_TICKS) / Fraction(rates[0]))
    special_mode = bool(blast or needler or plasma_rifle or flamethrower)
    native = {
        "magazine": _scalar(magazine, "rounds loaded maximum") if magazine is not None else 0,
        "initial_ammo": _scalar(magazine, "rounds total initial") if magazine is not None else 0,
        "reserve_maximum": _scalar(magazine, "rounds reserved maximum") if magazine is not None else 0,
        "rounds_per_shot": _scalar(trigger, "rounds per shot"),
        "rounds_reloaded": _scalar(magazine, "rounds reloaded") if magazine is not None else 0,
        "reload_ticks": reload_clip["frame_count"] if ammo_kind == 0 else 0,
        "chamber_ticks": _duration(_scalar(magazine, "chamber time")) if magazine is not None else 0,
        "pellets": _scalar(trigger, "projectiles per shot"),
        "spread_min": _radians(spread[0]), "spread_max": _radians(spread[1]),
        "interval_q16": interval_max_q16,
        "interval_min_q16": interval_min_q16,
        "interval_max_q16": interval_max_q16,
        "velocity": _round_fixed(_scalar(projectile, "initial velocity")),
        "range": _round_fixed(effective_range),
        "gravity": _round_fixed(_scalar(projectile, "air gravity scale") * physics.gravity),
        "radius": _round_fixed(_scalar(projectile, "collision radius")),
        "damage_min": damage_native["minimum"], "damage_max": damage_native["maximum"],
        "damage_base": damage_native["base"],
        "flesh_modifier": damage_native["flesh_modifier"],
        "shield_modifier": damage_native["shield_modifier"],
        "direct_ready": int(not special_mode), "semi_automatic": int(bool(flags & 8)),
        "headshot": int(bool(_scalar(damage_data, "damage flags") & 2)),
        "ammo_kind": ammo_kind,
        **zoom,
        "projectile_lifetime_ticks": projectile_lifetime_ticks,
        "burn_ready": int(flamethrower),
        "needle_ready": int(needler),
        "plasma_rifle_ready": int(plasma_rifle),
        "fuel_rod_ready": int(fuel_rod),
        "weapon_datum": weapon_datum,
        **melee,
        **blast,
        **drag,
        **reload,
    }
    if trail:
        native.update(has_contrail=1, rounds_between_tracers=spacing,
                      fire_rate_rise_q24=_round_fixed(rise, 1 << 24),
                      fire_rate_fall_q24=_round_fixed(fall, 1 << 24))
    elif rates[0] < rates[1]:
        native.update(fire_rate_rise_q24=_round_fixed(rise, 1 << 24),
                      fire_rate_fall_q24=_round_fixed(fall, 1 << 24))
    return native, []


def _grenade_physics(reader, definitions, grenades, biped, movement, health, physics, tags):
    def damage(row):
        material = health["raw_body_material"]
        low, high = _numbers(row, "damage upper bound", 2)
        return {
            "minimum": _round_fixed(low), "maximum": _round_fixed(high),
            "base": _round_fixed(_scalar(row, "damage lower bound")),
            "flesh_modifier": _round_fixed(_scalar(row, health["body_material"]) * material["body damage multiplier"]),
            "shield_modifier": _round_fixed(_scalar(row, health["shield_material"]) * material["shield damage multiplier"]),
        }

    graph = reader.tag(_datum(biped, "animation graph"))
    if graph is None or graph.group_name != "antr":
        raise SourceError("MISSING_SOURCE", "Grenade throw animation graph is missing")
    count, at, stride, kind = _block(reader, definitions, graph.address, "ModelAnimations", "animations")
    layout = fields(definitions, kind)
    clips = []
    for index in range(count):
        raw = reader.read(at+index*stride, stride)
        if raw[layout["name"][0]:][:32].split(b"\0", 1)[0] == b"stand rifle throw-grenade":
            clips.append(tuple(struct.unpack_from("<H", raw, layout[key][0])[0]
                               for key in ("key frame index", "frame count")))
    if len(clips) != 1 or not 0 < clips[0][0] < clips[0][1]:
        raise SourceError("INTEGRITY", "Grenade throw keyframe is missing or ambiguous")
    projectiles = []
    material_types = definitions.enums["MaterialType"]["options"]
    for grenade in grenades:
        source = tags[_datum(grenade, "projectile")]["data"]
        timer = _numbers(source, "timer", 2)
        mode = _scalar(source, "detonation timer starts")
        if timer[0] != timer[1] or not _duration(timer[0]) or mode not in (0, 1, 2) or _scalar(source, "collision radius"):
            raise SourceError("UNSUPPORTED_EDITION", "Grenade timer or collision envelope differs")
        terminal = []
        for part in _effect_parts(reader, definitions, _datum(source, "effect")):
            if part["class"] != "jpt!":
                continue
            row = tags[part["datum"]]["data"]
            if any(_numbers(row, "damage upper bound", 2)):
                if part["event"] or part["delay"] != (0.0, 0.0):
                    raise SourceError("UNSUPPORTED_EDITION", "Grenade blast requires effect scheduling")
                terminal.append(row)
        if len(terminal) != 1:
            raise SourceError("MISSING_SOURCE", "Original grenade blast damage is ambiguous")
        row = terminal[0]
        inner, outer = _numbers(row, "radius", 2)
        acceleration = _values(row, "damage instantaneous acceleration")[0]["value"]
        attached = tags.get(_datum(source, "attached detonation damage"))
        responses = []
        for response in _block_rows(source, "projectile material response"):
            angle_min, angle_max = _numbers(response, "potential between", 2)
            speed_min, speed_max = _numbers(response, "potential and", 2)
            flags = _scalar(response, "potential flags")
            if flags & ~1 or angle_max > math.pi/2 or _scalar(response, "angular noise") or _scalar(response, "velocity noise"):
                raise SourceError("UNSUPPORTED_EDITION", "Grenade contact uses unsupported noise or conditions")
            responses.append({
                "normal_keep": _round_fixed(1 - _scalar(response, "parallel friction")),
                "tangent_keep": _round_fixed(1 - _scalar(response, "perpendicular friction")),
                "angle_min": _round_fixed(math.sin(angle_min)), "angle_max": _round_fixed(math.sin(angle_max)),
                "speed_min": _round_fixed(speed_min), "speed_max": _round_fixed(speed_max),
                "skip": _round_fixed(_scalar(response, "potential skip fraction")),
                "response": _scalar(response, "default response"),
                "alternative": _scalar(response, "potential response"), "units_only": flags,
            })
        if len(responses) != len(material_types) or not 0 <= inner < outer or any(acceleration[1:]):
            raise SourceError("INTEGRITY", "Grenade material or radial damage layout differs")
        projectiles.append({
            "blast": {"damage": damage(row), "inner": _round_fixed(inner), "outer": _round_fixed(outer),
                      "core": _round_fixed(_scalar(row, "damage aoe core radius")),
                      "impulse": _per_tick(acceleration[0] * health["acceleration_scale"])},
            "attached_damage": damage(attached["data"]) if attached else {},
            "materials": responses,
            "gravity": _round_fixed(_scalar(source, "air gravity scale") * physics.gravity),
            "arm_ticks": _duration(_scalar(source, "arming time")), "fuse_ticks": _duration(timer[0]),
            "timer_mode": mode,
        })
    return {
        "projectiles": projectiles,
        "velocity": _per_tick(_scalar(biped, "grenade velocity")),
        "origin": [_round_fixed(v) for v in _values(movement, "grenade origin")[0]["value"]],
        "release_frame": clips[0][0], "duration": clips[0][1],
        "body_material": material_types.index(health["body_material"]),
        "shield_material": material_types.index(health["shield_material"]),
    }


def cook_gameplay_rules(reader, definitions, *, physics, pc_weapon_sources=None,
                       retained_rules=None, cancel=None):
    """Return target fields and original dependency evidence for one owned map."""
    if not isinstance(physics, RetailPhysics) or physics.xbe_sha256 != XBE_SHA256:
        raise SourceError("MISSING_SOURCE", "Original executable physics evidence is required")
    retained = _checked_rules(reader, definitions, retained_rules, cancel)
    source_map = reader.header["name"]
    catalog = dict(MAPS)
    if source_map not in catalog:
        raise SourceError("UNSUPPORTED_EDITION", "Gameplay cook requires a catalogued multiplayer map")
    edition = catalog[source_map]
    globals_rows = [tag for tag in retained["tags"] if tag["class"] == "matg" and tag["name"] == "globals\\globals"]
    if len(globals_rows) != 1:
        raise SourceError("MISSING_SOURCE", "Owned multiplayer globals are missing or ambiguous")
    globals_tag = globals_rows[0]
    mp = _one_row(globals_tag["data"], "multiplayer information")
    sounds = _block_rows(mp, "sounds")
    # The retail multiplayer teleporter activation selects sound slot 0x1b.
    if len(sounds) <= 0x1b:
        raise SourceError("MISSING_SOURCE", "Original multiplayer teleporter sound slot is absent")
    teleport_sound = _source_ref(reader, _datum(sounds[0x1b], "sound"), "snd!")
    if teleport_sound is None or teleport_sound["path"] != "sound\\sfx\\ui\\teleporter_activate":
        raise SourceError("INTEGRITY", "Original multiplayer teleporter sound binding differs")
    biped_id = _datum(mp, "unit")
    bipeds = [tag for tag in retained["tags"] if tag["datum"] == biped_id and tag["class"] == "bipd"]
    if len(bipeds) != 1:
        raise SourceError("MISSING_SOURCE", "Owned multiplayer biped is missing or ambiguous")
    biped = bipeds[0]
    grenades = _block_rows(globals_tag["data"], "grenades")
    if len(grenades) != 2:
        raise SourceError("UNSUPPORTED_EDITION", "Expected both original grenade types")
    grenade_rules = []
    grenade_visuals = []
    if _values(biped["data"], "bounding offset")[0]["value"] != [0.0, 0.0, 0.0]:
        raise SourceError("UNSUPPORTED_EDITION", "Original biped pickup sphere requires a center offset")
    for grenade_id, grenade in enumerate(grenades):
        datum = _datum(grenade, "equipment")
        equipment = [tag["data"] for tag in retained["tags"] if tag["datum"] == datum and tag["class"] == "eqip"]
        if len(equipment) != 1:
            raise SourceError("MISSING_SOURCE", "Original grenade equipment is missing")
        data = equipment[0]
        if (_values(data, "bounding offset")[0]["value"] != [0.0, 0.0, 0.0] or
                _scalar(data, "powerup type") != 6 or _scalar(data, "grenade type") != grenade_id):
            raise SourceError("UNSUPPORTED_EDITION", "Original grenade pickup shape or type differs")
        projectile_datum = _datum(grenade, "projectile")
        projectile = [tag["data"] for tag in retained["tags"] if tag["datum"] == projectile_datum
                      and tag["class"] == "proj"]
        if len(projectile) != 1:
            raise SourceError("MISSING_SOURCE", "Original grenade projectile is missing")
        throwing = _datum(grenade, "throwing effect")
        visuals = _projectile_visual(reader, definitions, projectile[0])
        grenade_visuals.append({
            "projectile": _source_ref(reader, projectile_datum, "proj"),
            "throw": _effect_visual(reader, definitions, throwing),
            "projectile_visuals": visuals,
            "sound_events": list(_grenade_sounds(reader, definitions, throwing, visuals)),
        })
        maximum = _scalar(grenade, "maximum count")
        if not 0 < maximum < 256:
            raise SourceError("CAPACITY", "Original grenade count exceeds native range")
        grenade_rules.append({"equipment_datum": datum, "radius": _round_fixed(_scalar(data, "bounding radius")),
                              "maximum": maximum, "initial": 0})
    count, at, stride, kind = _block(reader, definitions, reader.scenario.address, "Scenario", "starting equipment")
    layout = fields(definitions, kind)
    options = definitions.enums["ScenarioSpawnType"]["options"]
    slayer = {options.index(name) for name in ("slayer", "all games", "all except ctf", "all except race and ctf")}
    starting_flags = 0
    for index in range(count):
        raw = reader.read(at + index * stride, stride)
        if any(struct.unpack_from("<h", raw, layout[f"type {i}"][0])[0] in slayer for i in range(4)):
            starting_flags = struct.unpack_from("<I", raw, layout["flags"][0])[0]
            break
    if starting_flags & ~3:
        raise SourceError("UNSUPPORTED_EDITION", "Original Slayer starting grenade flags differ")
    if not starting_flags & 1:
        starting_type = int(bool(starting_flags & 2))
        grenade_rules[starting_type]["initial"] = min(grenade_rules[0]["maximum"], grenade_rules[starting_type]["maximum"])
    controls = _one_row(globals_tag["data"], "player control")
    movement = _one_row(globals_tag["data"], "player information")
    health = _source_health(reader, definitions, biped)
    objective_melee, objective_sources = _objective_melee(reader, definitions, retained, mp, health)
    grenade_physics = _grenade_physics(reader, definitions, grenades, biped["data"], movement, health, physics,
                                      {tag["datum"]: tag for tag in retained["tags"]})
    sources = _weapon_sources(reader, definitions, retained, range(8 if edition == "xbox" else 10))
    if edition == "xbox":
        if pc_weapon_sources is None or set(pc_weapon_sources) != {8, 9}:
            raise SourceError("MISSING_SOURCE", "Native PC fuel rod and flamethrower sources are required")
        sources.update(pc_weapon_sources)
    native_weap_datums = {tag.name: tag.datum for tag in reader.tags if tag.group_name == "weap"}
    weapon_datums = {}
    weapon_values = []
    support = []
    thermal_values = []
    for i in range(len(WEAPON_NAMES)):
        if sources[i].get("source_cache_sha256") == reader.sha256:
            datum = sources[i]["tag"]["datum"]
        else:
            datum = native_weap_datums.get("weapons\\" + WEAPON_NAMES[i] + "\\" + WEAPON_NAMES[i], 0)
        weapon_datums[i] = datum
        native, issues = _weapon_native(sources[i], health, physics, map_sha256=reader.sha256, map_weapon_datum=datum)
        thermal, trigger_thermal = _weapon_thermal(sources[i])
        weapon_values.append(native)
        thermal_values.append(thermal)
        support.append({"id": i, "source": sources[i], "trigger_thermal": trigger_thermal,
                        "missing_native_semantics": issues})
    plasma = WEAPON_NAMES.index("plasma pistol")
    needler_idx = WEAPON_NAMES.index("needler")
    plasma_rifle_idx = WEAPON_NAMES.index("plasma rifle")
    flamethrower_idx = WEAPON_NAMES.index("flamethrower")
    powerups_source = _source_powerups(reader, retained)
    pickup_collections = _source_pickups(reader, definitions, sources, powerups_source, grenade_rules, weapon_datums)
    return {
        "schema": "saturn-gameplay-rules-v1", "map": source_map, "edition": edition,
        "source_sha256": reader.sha256, "original_engine_sha256": physics.xbe_sha256,
        "retained_rules_sha256": retained["retained_content_sha256"],
        "runtime": {"biped": _biped_native(biped["data"], movement, controls, health, physics),
                    "weapons": weapon_values, "tick_hz": NTSC_TICKS,
                    "objective_melee": objective_melee,
                    "respawn_ticks": physics.respawn_floor, "suicide_penalty_ticks": 0,
                    "pickup_radius": _round_fixed(_scalar(biped["data"], "bounding radius")),
                    "grenades": grenade_rules, "grenade_physics": grenade_physics,
                    "weapon_thermal": thermal_values,
                    "plasma_bolts": _plasma_bolts(sources[plasma], health, physics),
                    "plasma_trigger": _plasma_trigger(sources[plasma], support[plasma]["trigger_thermal"], edition),
                    "plasma_aim": _plasma_aim(sources[plasma], biped["data"], globals_tag["data"]),
                    "needler_aim": _weapon_aim(sources[needler_idx], biped["data"], globals_tag["data"], label="needler"),
                    "needler": _needler_rules(sources[needler_idx], health, physics),
                    "plasma_stun": _plasma_stun_rules(sources[plasma_rifle_idx], movement),
                    "flamethrower_burn": _flamethrower_burn_rules(sources[flamethrower_idx], health),
                    "powerups": _powerups_native(powerups_source, health)},
        "source": {"globals_datum": globals_tag["datum"], "biped_datum": biped_id,
                   "objective_melee": objective_sources,
                   "biped_presentation": {
                       "model": _source_ref(reader, _datum(biped["data"], "model")),
                       "animation_graph": _source_ref(reader, _datum(biped["data"], "animation graph")),
                   },
                   "grenade_visuals": grenade_visuals,
                   "health": health, "powerups": powerups_source,
                   "pickup_collections": pickup_collections,
                   "movement": movement, "controls": controls,
                   "weapons": support, "grenades": grenades, "slayer_starting_grenade_flags": starting_flags,
                   "world_sounds": [{"role": "teleport", "slot": 0x1b, **teleport_sound}]},
        "limitations": [
            "The common direct projectile path uses authored ranges, base aim rates and body-material damage; exact spread progression, head regions and surface responses are open.",
            "The observed Xbox physics gravity and 30 Hz compile cadence are selected for the Saturn port; native PC executable parity has not been measured.",
            "Stock respawn floor is bound to the original executable; suicide penalties and variant-specific respawn rules are open.",
            "Weapon rows with unresolved native mechanics are unavailable and remain present with their source dependencies.",
            "Grenade, weapon and powerup pickups use authored sites. Item settling, additional vehicles and source animation playback are separate runtime work.",
        ],
    }


def render_gameplay_header(rows):
    """Emit the fixed native interface for all 19 maps in registry order."""
    if [(row.get("map"), row.get("edition")) for row in rows] != list(MAPS):
        raise SourceError("INTEGRITY", "Gameplay header must follow the complete map registry")

    def c_value(value):
        if type(value) is int and -(1 << 31) <= value < (1 << 32):
            return str(value)
        if isinstance(value, list):
            return "{" + ", ".join(c_value(item) for item in value) + "}"
        if isinstance(value, dict):
            if any(not key.isascii() or not key.isidentifier() for key in value):
                raise SourceError("INTEGRITY", "Gameplay header key is not a C identifier")
            if not value:
                return "{0}"
            return "{" + ", ".join("." + key + " = " + c_value(item) for key, item in value.items()) + "}"
        raise SourceError("INTEGRITY", "Gameplay header value exceeds native data contract")

    definitions = []
    by_value = {}
    runtime_rows = []

    def intern(c_type, prefix, value, array_suffix=""):
        key = (c_type, array_suffix, value)
        name = by_value.get(key)
        if name is None:
            name = f"{prefix}_{len(definitions)}"
            by_value[key] = name
            definitions.append(f"static const {c_type} {name}{array_suffix} = {value};\n")
        return name

    for row in rows:
        runtime = dict(row["runtime"])
        physics = runtime.pop("grenade_physics", None)
        thermal = runtime.pop("weapon_thermal", None)
        bolts = runtime.pop("plasma_bolts", None)
        plasma_trigger = runtime.pop("plasma_trigger", None)
        plasma_aim = runtime.pop("plasma_aim", None)
        needler_aim = runtime.pop("needler_aim", None)
        needler = runtime.pop("needler", None)
        plasma_stun = runtime.pop("plasma_stun", None)
        flamethrower_burn = runtime.pop("flamethrower_burn", None)
        powerups = runtime.pop("powerups", None)
        objectives = runtime.pop("objective_melee", None)
        encoded = c_value(runtime)
        if objectives is not None:
            if len(objectives) != 2:
                raise SourceError("INTEGRITY", "Incomplete objective melee rules")
            name = intern("HcMatchObjectiveMelee", "hc_objective_melee", c_value(objectives), "[2]")
            encoded = encoded[:-1] + ", .objective_melee = " + name + "}"
        if physics is not None:
            name = intern("HcGrenadePhysics", "hc_grenade_physics", c_value(physics))
            encoded = encoded[:-1] + ", .grenade_physics = &" + name + "}"
        if thermal is not None:
            if len(thermal) != len(WEAPON_NAMES):
                raise SourceError("INTEGRITY", "Incomplete thermal rules")
            name = intern("HcMatchWeaponThermal", "hc_weapon_thermal", c_value(thermal), "[HC_WEAPONS]")
            encoded = encoded[:-1] + ", .weapon_thermal = " + name + "}"
        if bolts is not None:
            if len(bolts) != 3 or bolts[0] != {}:
                raise SourceError("INTEGRITY", "Incomplete plasma projectile rules")
            value = ("{[HC_BOLT_PLASMA_TAP] = " + c_value(bolts[1]) +
                     ", [HC_BOLT_PLASMA_CHARGED] = " + c_value(bolts[2]) + "}")
            name = intern("HcMatchBoltRules", "hc_plasma_bolts", value, "[HC_BOLT_COUNT]")
            encoded = encoded[:-1] + ", .plasma_bolts = " + name + "}"
        if plasma_trigger is not None:
            name = intern("HcMatchPlasmaTrigger", "hc_plasma_trigger", c_value(plasma_trigger))
            encoded = encoded[:-1] + ", .plasma_trigger = &" + name + "}"
        if plasma_aim is not None:
            name = intern("HcMatchPlasmaAim", "hc_plasma_aim", c_value(plasma_aim))
            encoded = encoded[:-1] + ", .plasma_aim = &" + name + "}"
        if needler_aim is not None:
            name = intern("HcMatchWeaponAim", "hc_needler_aim", c_value(needler_aim))
            encoded = encoded[:-1] + ", .needler_aim = &" + name + "}"
        if needler is not None:
            name = intern("HcMatchNeedleRules", "hc_needler", c_value(needler))
            encoded = encoded[:-1] + ", .needler = &" + name + "}"
        if plasma_stun is not None:
            name = intern("HcMatchStunRules", "hc_plasma_stun", c_value(plasma_stun))
            encoded = encoded[:-1] + ", .plasma_stun = &" + name + "}"
        if flamethrower_burn is not None:
            name = intern("HcMatchBurnRules", "hc_flamethrower_burn", c_value(flamethrower_burn))
            encoded = encoded[:-1] + ", .flamethrower_burn = &" + name + "}"
        if powerups is not None:
            name = intern("HcMatchPowerupRules", "hc_powerups", c_value(powerups))
            encoded = encoded[:-1] + ", .powerups = &" + name + "}"
        runtime_rows.append("    " + encoded)

    return ("#ifndef HC_GENERATED_GAMEPLAY_H\n#define HC_GENERATED_GAMEPLAY_H\n"
            '#include "hc/sim.h"\n' + "".join(definitions) +
            'static const HcMatchRules hc_gameplay_rules[HC_MAPS] = {\n' + ",\n".join(runtime_rows) + "\n};\n#endif\n").encode("ascii")


def build_gameplay_bundle(*, catalogue, definitions, xbe_path, output, retained_root=None,
                          cancel=None, progress=None):
    """Cook all map rules as an atomic private installer stage."""
    if catalogue.get("schema") != "source-catalogue-v1" or catalogue.get("identification_complete") is not True:
        raise SourceError("MISSING_SOURCE", "Complete selected-source catalogue is required")
    records = catalogue.get("sources")
    if not isinstance(records, list) or len(records) > 128:
        raise SourceError("INTEGRITY", "Invalid gameplay source catalogue")
    selected = {}
    keys = {edition + ":" + name for name, edition in MAPS}
    for record in records:
        key = record.get("key")
        if key not in keys:
            continue
        if key in selected or record.get("status") != "IDENTIFIED":
            raise SourceError("INTEGRITY", "Gameplay source catalogue contains a duplicate or invalid map")
        selected[key] = record
    if set(selected) != keys:
        raise SourceError("MISSING_SOURCE", "Gameplay catalogue is missing a map")
    physics = verify_retail_physics(xbe_path)
    budget = Budget(1800.0, cancel, progress)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Gameplay output or staging already exists")

    def check():
        budget.check()
        return False

    def open_reader(name, edition):
        record = selected[edition + ":" + name]
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(record["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != record.get("sha256") or reader.header["name"] != name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Selected gameplay map identity changed")
        return reader

    def read_retained(name):
        if retained_root is None:
            return None
        path = checked_path(Path(retained_root) / (name + ".json"))
        if path.stat().st_size > 64 << 20:
            raise SourceError("CAPACITY", "Retained gameplay data exceeds input limits")
        return json.loads(path.read_bytes())

    used = 0

    def write(path, content):
        nonlocal used
        budget.check()
        if len(content) > (128 << 20) - used:
            raise SourceError("CAPACITY", "Cooked gameplay bundle exceeds total byte limit")
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        used += len(content)
        return hashlib.sha256(content).hexdigest()

    def encode(row):
        return (json.dumps(row, sort_keys=True, separators=(",", ":"), allow_nan=False) + "\n").encode()

    pc = open_reader("dangercanyon", "pc")
    pc_weapons = cook_pc_weapon_sources(pc, definitions, retained_rules=read_retained("dangercanyon"), cancel=check)
    staging.mkdir(parents=True, exist_ok=False)
    rows, artifacts = [], []
    for index, (name, edition) in enumerate(MAPS):
        budget.check(stage="gameplay-rules", map=name, maps_done=index, maps_total=len(MAPS))
        reader = pc if name == "dangercanyon" else open_reader(name, edition)
        row = cook_gameplay_rules(reader, definitions, physics=physics, pc_weapon_sources=pc_weapons,
                                  retained_rules=read_retained(name), cancel=check)
        rows.append({"map": name, "edition": edition, "runtime": row["runtime"]})
        filename = name + ".json"
        digest = write(staging / filename, encode(row))
        artifacts.append({
            "map": name, "edition": edition, "file": filename, "sha256": digest,
            "source_sha256": reader.sha256,
            "direct_weapons": [i for i, weapon in enumerate(row["runtime"]["weapons"])
                               if weapon.get("direct_ready")],
            "terminal_weapons": [i for i, weapon in enumerate(row["runtime"]["weapons"])
                                 if weapon.get("terminal_ready")],
            "plasma_rifle_weapons": [i for i, weapon in enumerate(row["runtime"]["weapons"])
                                     if weapon.get("plasma_rifle_ready")],
            "needle_weapons": [i for i, weapon in enumerate(row["runtime"]["weapons"])
                               if weapon.get("needle_ready")],
            "fuel_rod_weapons": [i for i, weapon in enumerate(row["runtime"]["weapons"])
                                 if weapon.get("fuel_rod_ready")],
            "burn_weapons": [i for i, weapon in enumerate(row["runtime"]["weapons"])
                             if weapon.get("burn_ready")],
            "pickup_datums": {
                "weapons": {WEAPON_NAMES[i]: weapon["weapon_datum"]
                            for i, weapon in enumerate(row["runtime"]["weapons"])
                            if weapon.get("weapon_datum")},
                "powerups": {
                    "health": row["runtime"]["powerups"]["health_datum"],
                    "overshield": row["runtime"]["powerups"]["overshield_datum"],
                    "camo": row["runtime"]["powerups"]["camo_datum"],
                },
                "grenades": [g["equipment_datum"] for g in row["runtime"]["grenades"]],
                "collections": len(row["source"]["pickup_collections"]),
            },
        })
    header_name = "gameplay_rules.h"
    header_digest = write(staging / header_name, render_gameplay_header(rows))
    manifest = {"schema": "saturn-gameplay-bundle-v1", "maps": artifacts,
                "header": header_name, "header_sha256": header_digest,
                "engine_sha256": physics.xbe_sha256, "full_sandbox_ready": False}
    write(staging / "MANIFEST.json", encode(manifest))
    staging.rename(target)
    return manifest

"""Normalize retail scenario placements while retaining source IDs and rules."""

from collections import Counter
import hashlib
import math
import struct

from .cache_reader import SourceError
from .source_pack import fixed
from .source_world import _block, _dependency, fields


NONE = 0xFFFFFFFF
PICKUP = struct.Struct(">3i5IH7h2H")
ITEM = struct.Struct(">5I")
FLAG = struct.Struct(">3i2IH2hH")
OBJECT = struct.Struct(">3i7I3H4hH")
OBJECTS = ("scenery", "bipeds", "vehicles", "equipment", "weapons", "machines",
           "controls", "light fixtures", "sound scenery")
PALETTES = ("scenery palette", "biped palette", "vehicle palette", "equipment palette",
            "weapon palette", "machine palette", "control palette", "light fixture palette",
            "sound scenery palette")


def _scenario_block(reader, definitions, name):
    count, pointer, stride, kind = _block(reader, definitions, reader.scenario.address, "Scenario", name)
    return count, pointer, stride, fields(definitions, kind)


def _angle(value):
    if not math.isfinite(value):
        raise SourceError("INTEGRITY", "Scenario placement has a nonfinite source angle")
    return round(value * 65536 / math.tau) & 65535


def _position(raw, at):
    return tuple(fixed(value) for value in struct.unpack_from("<3f", raw, at))


def _pickups(reader, definitions, record_limit, budget):
    count, pointer, stride, layout = _scenario_block(reader, definitions, "netgame equipment")
    if count > record_limit:
        raise SourceError("CAPACITY", "Source equipment placement count exceeds map limit")
    spawn_types = definitions.enums["ScenarioSpawnType"]["options"]
    slayer_types = {spawn_types.index(name) for name in
                    ("slayer", "all games", "all except ctf", "all except race and ctf")}
    pickups, items = bytearray(), bytearray()
    collection_offsets = {}
    missing = slayer_count = 0
    traces = []
    for index in range(count):
        budget.check()
        at = pointer + index * stride
        raw = reader.read(at, stride)
        collection_datum = _dependency(reader, at + layout["item collection"][0])
        first, item_count, respawn = 0, 0, 0
        if collection_datum != NONE:
            if collection_datum not in collection_offsets:
                collection = reader.tag(collection_datum)
                if collection is None or collection.group_name != "itmc":
                    raise SourceError("INTEGRITY", "Scenario item collection dependency is not an item collection")
                collection_layout = fields(definitions, "ItemCollection")
                time_bytes = reader.read(collection.address + collection_layout["default spawn time"][0], 2)
                respawn = struct.unpack("<h", time_bytes)[0]
                item_count, item_pointer, item_stride, kind = _block(
                    reader, definitions, collection.address, "ItemCollection", "permutations")
                first = len(items) // ITEM.size
                if first + item_count > record_limit:
                    raise SourceError("CAPACITY", "Map item permutations exceed record limit")
                item_layout = fields(definitions, kind)
                raw_items = reader.read(item_pointer, item_count * item_stride) if item_count else b""
                for item_index in range(item_count):
                    budget.check()
                    offset = item_index * item_stride
                    item_datum = _dependency(reader, item_pointer + offset + item_layout["item"][0])
                    item = reader.tag(item_datum) if item_datum != NONE else None
                    weight = struct.unpack_from("<f", raw_items, offset + item_layout["weight"][0])[0]
                    if not math.isfinite(weight) or weight < 0:
                        raise SourceError("INTEGRITY", "Source item permutation has invalid weight")
                    weight_bits = struct.unpack_from("<I", raw_items, offset + item_layout["weight"][0])[0]
                    items.extend(ITEM.pack(collection_datum, item_index, item_datum, item.group if item else NONE,
                                           weight_bits))
                collection_offsets[collection_datum] = first, item_count, respawn
                traces.append({"collection": collection_datum, "records": item_count, "first": first,
                               "permutations_sha256": hashlib.sha256(raw_items).hexdigest(),
                               "default_spawn_time": respawn})
            else:
                first, item_count, respawn = collection_offsets[collection_datum]
        else:
            missing += 1
        types = tuple(struct.unpack_from("<h", raw, layout["type %u" % i][0])[0] for i in range(4))
        slayer = int(any(kind in slayer_types for kind in types))
        slayer_count += slayer
        pickups.extend(PICKUP.pack(*_position(raw, layout["position"][0]), index,
                                   struct.unpack_from("<I", raw, layout["flags"][0])[0], collection_datum,
                                   first, item_count, _angle(struct.unpack_from("<f", raw, layout["facing"][0])[0]),
                                   struct.unpack_from("<h", raw, layout["team index"][0])[0],
                                   struct.unpack_from("<h", raw, layout["spawn time"][0])[0], respawn,
                                   *types, slayer, 0))
    payload = struct.pack(">4s5I", b"HCPK", 1, count, PICKUP.size, len(items) // ITEM.size, ITEM.size)
    return payload + pickups + items, count, {"records": count, "slayer": slayer_count,
                                              "without_collection": missing, "collections": traces,
                                              "item_permutations": len(items) // ITEM.size}


def _flags(reader, definitions, record_limit, budget):
    count, pointer, stride, layout = _scenario_block(reader, definitions, "netgame flags")
    if count > record_limit:
        raise SourceError("CAPACITY", "Source netgame flag count exceeds map limit")
    records, from_ids, to_ids = bytearray(), Counter(), Counter()
    names = definitions.enums["ScenarioNetgameFlagType"]["options"]
    for index in range(count):
        budget.check()
        at = pointer + index * stride
        raw = reader.read(at, stride)
        kind = struct.unpack_from("<h", raw, layout["type"][0])[0]
        usage = struct.unpack_from("<h", raw, layout["usage id"][0])[0]
        if kind == names.index("teleport from"):
            from_ids[usage] += 1
        if kind == names.index("teleport to"):
            to_ids[usage] += 1
        records.extend(FLAG.pack(*_position(raw, layout["position"][0]), index,
                                 _dependency(reader, at + layout["weapon group"][0]),
                                 _angle(struct.unpack_from("<f", raw, layout["facing"][0])[0]), kind, usage, 0))
    payload = struct.pack(">4s3I", b"HCNF", 1, count, FLAG.size) + records
    return payload, count, {"records": count, "teleport_from": sum(from_ids.values()),
                            "teleport_to": sum(to_ids.values()),
                            "usage_ids_without_destination": sorted(from_ids.keys() - to_ids.keys()),
                            "usage_ids_without_entrance": sorted(to_ids.keys() - from_ids.keys()),
                            "usage_ids_with_multiple_destinations": sorted(k for k, v in to_ids.items() if v > 1)}


def _objects(reader, definitions, record_limit, budget):
    out, total, counts, absent = bytearray(), 0, {}, 0
    for kind, (name, palette_name) in enumerate(zip(OBJECTS, PALETTES, strict=True)):
        count, pointer, stride, layout = _scenario_block(reader, definitions, name)
        palettes, palette, palette_stride, palette_layout = _scenario_block(reader, definitions, palette_name)
        total += count
        if total > record_limit or palettes > record_limit:
            raise SourceError("CAPACITY", "Map object placement exceeds record limit")
        counts[name] = count
        for index in range(count):
            budget.check()
            raw = reader.read(pointer + index * stride, stride)

            def number(field, default=0, signed=False):
                if field not in layout:
                    return default
                offset, descriptor = layout[field]
                return int.from_bytes(raw[offset:offset + descriptor.size], "little", signed=signed)

            palette_index = number("type", signed=True)
            if palette_index < -1 or palette_index >= palettes:
                raise SourceError("INTEGRITY", "Original object placement has invalid palette index")
            datum = (_dependency(reader, palette + palette_index * palette_stride + palette_layout["name"][0])
                     if palette_index >= 0 else NONE)
            tag = reader.tag(datum) if datum != NONE else None
            angles = tuple(_angle(v) for v in struct.unpack_from("<3f", raw, layout["rotation"][0]))
            present = int("multiplayer team index" in layout)
            present |= 2 * int("multiplayer spawn flags" in layout)
            present |= 4 * int("bsp indices" in layout)
            absent += tag is None
            out.extend(OBJECT.pack(*_position(raw, layout["position"][0]), index, kind, datum,
                                   tag.group if tag else NONE, number("not placed"),
                                   number("multiplayer spawn flags"), present, *angles, palette_index,
                                   number("name", signed=True), number("desired permutation", signed=True),
                                   number("multiplayer team index", -1, signed=True),
                                   number("bsp indices", 65535)))
    payload = struct.pack(">4s3I", b"HCOP", 1, total, OBJECT.size) + out
    return payload, total, {"records": total, "by_kind": counts, "without_object_dependency": absent}


def cook_placements(reader, definitions, record_limit, budget):
    """Retain each original gameplay-relevant placement and choice input.

    The typed records expose authored inputs. Exact original placement blocks
    also remain in the map bank. Selection, respawn timers, teleporter action,
    scenery models, device behavior and map scripts are runtime concerns.
    """
    return (_pickups(reader, definitions, record_limit, budget),
            _flags(reader, definitions, record_limit, budget),
            _objects(reader, definitions, record_limit, budget))

"""Join one-way destination flags to active receiver scenery in the selected maps."""

from .cache_reader import CacheReader, ReadLimits, SourceError
from .map_runtime_placements import FLAG, OBJECT, OBJECTS, _flags, _objects
from .pc_cache_reader import PcCacheReader
from .source_catalog import MAPS


BASE_PATH = r"scenery\teleporter_base\teleporter_base"
ONE = 65536
# Reverse endpoints are within the simulation's one-unit arrival lock, including
# Infinity. The largest authored receiver offset is 1.265 units on Death Island.
RETURN_RADIUS = ONE
BASE_RADIUS = 2 * ONE


def _near(a, b, radius):
    return sum((a[i] - b[i]) ** 2 for i in range(3)) <= radius ** 2


def _match_sites(map_index, entrances, exits, bases):
    """Validate both ends of reverse links and require unique active scenery."""
    if entrances.keys() != exits.keys() or -1 in entrances:
        raise SourceError("INTEGRITY", "Teleporter usage IDs must pair uniquely")
    if len(entrances) > 64:
        raise SourceError("CAPACITY", "Teleporter count exceeds the target pad limit")
    sites = []
    used = set()
    for usage, destination in sorted(exits.items()):
        reverse = [other for other, start in entrances.items()
                   if other != usage and _near(destination, start, RETURN_RADIUS)
                   and _near(exits[other], entrances[usage], RETURN_RADIUS)]
        if len(reverse) > 1:
            raise SourceError("INTEGRITY", "Ambiguous reverse portal link")
        if reverse:
            continue
        matches = [row for row in bases if _near(row, destination, BASE_RADIUS)]
        if len(matches) != 1 or matches[0][3] in used:
            raise SourceError("INTEGRITY", "One-way exit must have one distinct active receiver")
        base = matches[0]
        used.add(base[3])
        sites.append({"map": map_index, "usage": usage, "exit": list(destination[:3]),
                      "position": list(base[:3]), "scenery_index": base[3], "yaw": base[10]})
    if len(used) != len(bases):
        raise SourceError("INTEGRITY", "Unmatched active receiver scenery")
    return sites


def _map_sites(reader, definitions, budget, map_index):
    # Reuse the runtime bank encoders for identical signed Q16 coordinates.
    flags = _flags(reader, definitions, 65535, budget)[0]
    options = definitions.enums["ScenarioNetgameFlagType"]["options"]
    entrances, exits = {}, {}
    tables = {options.index("teleport from"): entrances, options.index("teleport to"): exits}
    for row in FLAG.iter_unpack(memoryview(flags)[16:]):
        table = tables.get(row[6])
        if table is None:
            continue
        usage = row[7]
        if usage in table:
            raise SourceError("INTEGRITY", "Duplicate source teleporter usage ID")
        table[usage] = row

    objects = _objects(reader, definitions, 65535, budget)[0]
    bases = []
    for row in OBJECT.iter_unpack(memoryview(objects)[16:]):
        # The unused Blood Gulch base has no BSP membership.
        if row[4] != OBJECTS.index("scenery") or row[7] or not row[17]:
            continue
        tag = reader.tag(row[5])
        if tag and tag.group_name == "scen" and tag.name == BASE_PATH:
            bases.append(row)
    return _match_sites(map_index, entrances, exits, bases)


def receiver_sites(selected, definitions, budget):
    """Return per-map Q16 spawn keys and separate authored scenery positions."""
    def check():
        budget.check()
        return False

    result = []
    for index, (name, edition) in enumerate(MAPS):
        budget.check(stage="cook-teleporter-receivers", map=name)
        source = selected[f"{edition}:{name}"]
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(source["path"], limits=ReadLimits(), cancel=check)
        if (reader.sha256 != source["sha256"] or reader.header["name"] != name
                or reader.header["kind"] != 1):
            raise SourceError("INTEGRITY", "Receiver cache differs from selected multiplayer backup")
        rows = _map_sites(reader, definitions, budget, index)
        for row in rows:
            row["source_sha256"] = reader.sha256
        result.extend(rows)
        del reader
    if len(result) != 14:
        raise SourceError("INTEGRITY", "Expected 14 active receivers in the complete map set")
    return result

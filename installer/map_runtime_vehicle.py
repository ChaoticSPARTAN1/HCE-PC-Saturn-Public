"""Read vehicle option bounds from authored retail scenario placements."""

import hashlib
from pathlib import Path
import struct

from .cache_reader import Budget, SourceError
from .map_runtime import INDEX_ENTRY, INDEX_HEADER, OBJECTS, _json, _read
from .map_runtime_placements import OBJECT
from .source_catalog import MAPS


VARIANTS = (
    "HC_WARTHOG_XBOX", "HC_WARTHOG_PC", "HC_ROCKET_WARTHOG", "HC_GHOST_XBOX",
    "HC_GHOST_PC", "HC_SCORPION", "HC_BANSHEE", "HC_GUN_TURRET", "HC_WRAITH",
    "HC_PELICAN", "HC_SPIRIT",
)

SOURCES = {
    ("xbox", "vehicles\\warthog\\warthog"): "HC_WARTHOG_XBOX",
    ("pc", "vehicles\\warthog\\mp_warthog"): "HC_WARTHOG_PC",
    ("pc", "vehicles\\rwarthog\\rwarthog"): "HC_ROCKET_WARTHOG",
    ("xbox", "vehicles\\ghost\\ghost_mp"): "HC_GHOST_XBOX",
    ("pc", "vehicles\\ghost\\ghost_mp"): "HC_GHOST_PC",
    ("xbox", "vehicles\\scorpion\\scorpion_mp"): "HC_SCORPION",
    ("pc", "vehicles\\scorpion\\scorpion_mp"): "HC_SCORPION",
    ("pc", "vehicles\\banshee\\banshee_mp"): "HC_BANSHEE",
    ("pc", "vehicles\\c gun turret\\c gun turret_mp"): "HC_GUN_TURRET",
}


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _vehicle_rows(bank, row, canonical, index):
    if len(bank) < INDEX_HEADER.size or _sha(bank) != row["map_sha256"]:
        raise SourceError("INTEGRITY", "Vehicle lookup map bank differs from the cooked map")
    if _sha(canonical) != row["canonical_sha256"]:
        raise SourceError("INTEGRITY", "Vehicle lookup source world differs from the original map")
    world = _json(canonical)
    header = INDEX_HEADER.unpack_from(bank)
    if (header[0] != b"HCMAP001" or header[2] != index or header[-1].hex() != row["source_sha256"]
            or world["source_sha256"] != row["source_sha256"]
            or header[9] > (len(bank) - INDEX_HEADER.size) // INDEX_ENTRY.size):
        raise SourceError("INTEGRITY", "Vehicle lookup source identities differ")
    entries = (INDEX_ENTRY.unpack_from(bank, INDEX_HEADER.size + n * INDEX_ENTRY.size)
               for n in range(header[9]))
    payloads = [entry for entry in entries if entry[0] == OBJECTS]
    if len(payloads) > 1:
        raise SourceError("INTEGRITY", "Multiple authored object sections")
    if not payloads:
        return []
    _, _, _, count, offset, size, *_ = payloads[0]
    if size != 16 + count * OBJECT.size or offset > len(bank) or size > len(bank) - offset:
        raise SourceError("INTEGRITY", "Invalid authored object section bounds")
    if struct.unpack_from(">4s3I", bank, offset) != (b"HCOP", 1, count, OBJECT.size):
        raise SourceError("INTEGRITY", "Invalid authored object header")
    tags = {tag["datum"]: tag for tag in world["tag_graph"]["nodes"]}
    sites = []
    for record in OBJECT.iter_unpack(memoryview(bank)[offset + 16:offset + size]):
        if record[4] != 2:
            continue
        x, y, z, source_index, _, datum, group, not_placed, flags, present, yaw, pitch, roll, palette, _, _, team, bsp = record
        tag = tags.get(datum)
        if datum != 0xFFFFFFFF and (tag is None or tag["class"] != "vehi"
                                    or group != int.from_bytes(b"vehi", "big")):
            raise SourceError("INTEGRITY", "Vehicle placement tag differs from original dependency graph")
        path = tag["name"] if tag else None
        sites.append({
            "source_index": source_index, "datum": datum, "tag_path": path, "palette_index": palette,
            "variant": SOURCES.get((row["edition"], path)), "position_q16": [x, y, z],
            "rotation_bam16": [yaw, pitch, roll], "team_raw": team, "bsp_indices_raw": bsp,
            "spawn_flags_raw": flags, "not_placed_raw": not_placed, "fields_present": present,
        })
    return sites


def build_vehicle_policy(*, runtime_root, source_build, definitions, cancel=None, progress=None):
    """Return evidence for bounded existing-site options, including unqualified rows."""
    runtime_root, source_build = Path(runtime_root), Path(source_build)
    runtime_raw = _read(runtime_root / "MAP_BUILD.json", 4 << 20)
    runtime = _json(runtime_raw)
    original = _read(source_build / "SOURCE_BUILD.json", 1 << 20)
    if (runtime.get("schema") != "saturn-map-runtime-v1" or runtime["source_build_sha256"] != _sha(original)
            or definitions.source_manifest_sha256 != runtime["layout_manifest_sha256"]
            or [(row["map"], row["edition"]) for row in runtime["maps"]] != list(MAPS)):
        raise SourceError("INTEGRITY", "Vehicle policy does not match verified source and map inventories")
    flags = definitions.bitfields["ScenarioVehicleMultiplayerSpawnFlags"]["fields"]
    allowed_mask = 1 << flags.index("slayer allowed")
    default_mask = 1 << flags.index("slayer default")
    rows = []
    budget = Budget(120, cancel, progress)
    for index, row in enumerate(runtime["maps"]):
        name, edition = row["map"], row["edition"]
        budget.check(stage="vehicle-sites", map=name, maps_done=index, maps_total=len(MAPS))
        filename = "MAP%02u.HCM" % index
        if row["map_file"] != filename:
            raise SourceError("INTEGRITY", "Vehicle policy map filename is not canonical")
        bank = _read(runtime_root / filename, 256 << 20)
        canonical = _read(source_build / "canonical" / (name + ".json"), 256 << 20)
        sites = _vehicle_rows(bank, row, canonical, index)
        if len(sites) != row["placement_tables"]["objects"]["by_kind"]["vehicles"]:
            raise SourceError("INTEGRITY", "Vehicle policy omits an authored source site")
        known = True
        allowed, defaults = [[0] * len(VARIANTS) for _ in range(2)], [[0] * len(VARIANTS) for _ in range(2)]
        for site in sites:
            variant = site["variant"]
            team = site["team_raw"]
            if edition == "xbox":
                # Retail Xbox multiplayer scenarios predate PC's multiplayer spawn
                # flag bitfield: authored scenario vehicle entries with zero spawn
                # flags and clear not-placed bit spawn directly in Slayer/CTF.
                if (variant is None or team not in (0, 1) or site["fields_present"] & 3 != 3
                        or site["spawn_flags_raw"] != 0):
                    site["slayer_allowed_flag"] = False
                    site["slayer_default_flag"] = False
                    site["policy_origin"] = "xbox-unqualified"
                    known = False
                    continue
                placed = not (site["not_placed_raw"] & 1)
                site["slayer_allowed_flag"] = placed
                site["slayer_default_flag"] = placed
                site["policy_origin"] = "xbox-authored-scenario-vehicle"
            else:
                site["slayer_allowed_flag"] = bool(site["spawn_flags_raw"] & allowed_mask)
                site["slayer_default_flag"] = bool(site["spawn_flags_raw"] & default_mask)
                site["policy_origin"] = "pc-multiplayer-spawn-flags"
                if variant is None or team not in (0, 1) or site["fields_present"] & 3 != 3:
                    known = False
                    continue
            ordinal = VARIANTS.index(variant)
            allowed[team][ordinal] += site["slayer_allowed_flag"]
            defaults[team][ordinal] += site["slayer_default_flag"]
        rows.append({
            "map": name, "map_index": index, "edition": edition, "source_sha256": row["source_sha256"],
            "map_bank_sha256": row["map_sha256"], "canonical_sha256": row["canonical_sha256"],
            "authored_sites": sites, "slayer_site_policy_known": known,
            "slayer_allowed_sites_by_source_team": allowed if known else None,
            "slayer_default_sites_by_source_team": defaults if known else None,
        })
    return {
        "schema": "saturn-vehicle-site-policy-v1", "map_count": len(rows),
        "runtime_manifest_sha256": _sha(runtime_raw), "source_build_sha256": _sha(original),
        "layout_manifest_sha256": definitions.source_manifest_sha256,
        "source_team_ids": [0, 1], "vehicle_variant_order": VARIANTS, "maps": rows,
        "limitations": [
            "Counts cover original scenario sites and authored Xbox/PC multiplayer spawn policy. Indoor maps without authored scenario vehicles remain empty.",
            "Raw Xbox and PC spawn flag and team bytes remain retained verbatim on every site record.",
        ],
    }

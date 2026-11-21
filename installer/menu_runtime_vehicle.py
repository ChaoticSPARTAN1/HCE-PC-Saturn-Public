"""Encode source-qualified Slayer vehicle options for the Saturn menu."""

from .cache_reader import SourceError
from .map_runtime_vehicle import VARIANTS
from .source_catalog import MAPS


def _site_counts(value):
    if (type(value) is not list or len(value) != 2 or
            any(type(side) is not list or len(side) != len(VARIANTS) for side in value) or
            any(type(count) is not int or not 0 <= count <= 255 for side in value for count in side)):
        raise SourceError("INTEGRITY", "Invalid source vehicle site counts")
    return "{" + ", ".join("{" + ", ".join(map(str, side)) + "}" for side in value) + "}"


def menu_vehicle_policy_header(report, *, expected_runtime_manifest_sha256):
    """Return deterministic C for the original map policy bound to a verified map cook."""
    if (report.get("schema") != "saturn-vehicle-site-policy-v1" or
            report.get("runtime_manifest_sha256") != expected_runtime_manifest_sha256 or
            report.get("source_team_ids") != [0, 1] or
            tuple(report.get("vehicle_variant_order", ())) != VARIANTS or
            report.get("map_count") != len(MAPS)):
        raise SourceError("INTEGRITY", "Menu vehicle policy differs from the verified map cook")
    rows = report.get("maps", ())
    if [(row.get("map"), row.get("edition")) for row in rows] != list(MAPS):
        raise SourceError("INTEGRITY", "Menu vehicle policy map order differs from the original inventory")
    output = [
        "#ifndef HC_COOKED_MENU_VEHICLE_POLICY_H",
        "#define HC_COOKED_MENU_VEHICLE_POLICY_H",
        '#include "hc/menu.h"',
        "",
        "static const HcMenuVehiclePolicy hc_cooked_menu_vehicle_policy[HC_MAPS] = {",
    ]
    for index, row in enumerate(rows):
        qualified = row.get("slayer_site_policy_known")
        allowed = row.get("slayer_allowed_sites_by_source_team")
        defaults = row.get("slayer_default_sites_by_source_team")
        if row.get("map_index") != index or type(qualified) is not bool:
            raise SourceError("INTEGRITY", "Invalid menu vehicle policy row")
        if qualified:
            output.append(f"    {{.map = {index}, .qualified = 1,")
            output.append(f"     .allowed = {_site_counts(allowed)}, .defaults = {_site_counts(defaults)}}},")
        else:
            if allowed is not None or defaults is not None:
                raise SourceError("INTEGRITY", "Unqualified menu vehicle policy supplies site counts")
            output.append(f"    {{.map = {index}}},")
    output.extend(("};", "", "#endif", ""))
    return "\n".join(output).encode("ascii")

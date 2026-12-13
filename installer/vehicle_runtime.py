"""Bind original Slayer placements and the vehicle atlas to a disc build."""

import math
import zlib

from .cache_reader import SourceError
from .gameplay_runtime import NTSC_TICKS
from .gameplay_vehicle_sprites import DIRECTIONS, FRAME, HEADER, MAX_HEIGHT, MAX_WIDTH, _sha
from .gameplay_vehicle_sources import (
    MOUNT_LAYOUT,
    MULTIPLAYER_VARIANTS,
    TRIGGER_MARKERS,
    VEHICLE_GRAVITY,
    WARTHOG_VARIANTS,
    vehicle_rules_lines,
)
from .map_runtime_vehicle import VARIANTS
from .source_catalog import MAPS


def _texture_rows(atlas):
    if len(atlas) < HEADER.size:
        raise SourceError("INTEGRITY", "Original vehicle atlas is truncated")
    magic, version, directions, count, offset = HEADER.unpack_from(atlas)
    if (magic, version, directions) != (b"HCVS", 1, DIRECTIONS) or not 0 < count <= 2 * len(VARIANTS) * DIRECTIONS:
        raise SourceError("INTEGRITY", "Original vehicle atlas header differs")
    if offset != HEADER.size + count * FRAME.size or offset >= len(atlas):
        raise SourceError("INTEGRITY", "Original vehicle atlas index escapes the file")
    frames = {}
    cursor = offset
    for edition, variant, direction, reserved, width, height, left, top, scale, start, crc in FRAME.iter_unpack(atlas[HEADER.size:offset]):
        key = edition, variant, direction
        size = width * height * 2
        if (edition > 1 or variant >= len(VARIANTS) or direction >= DIRECTIONS or reserved or key in frames or
                not 0 < width <= MAX_WIDTH or width % 8 or not 0 < height <= MAX_HEIGHT or
                not 0 <= -left <= width or not 0 <= -top <= height or not 0 < scale <= 65536 or
                offset + start != cursor or size > len(atlas) - cursor or
                zlib.crc32(atlas[cursor:cursor + size]) != crc):
            raise SourceError("INTEGRITY", "Original vehicle atlas frame differs")
        frames[key] = (cursor, crc, scale, width, height, -left, -top)
        cursor += size
    if cursor != len(atlas) or any((e, v, d) not in frames for e, v, _ in frames for d in range(DIRECTIONS)):
        raise SourceError("INTEGRITY", "Original vehicle atlas is incomplete")
    return frames


def vehicle_source_header(atlas, expected, policy, maps):
    if len(atlas) > 256 << 10 or _sha(atlas) != expected:
        raise SourceError("INTEGRITY", "Vehicle atlas differs from the owned-input cook")
    rows = policy.get("maps", ())
    if (tuple(policy.get("vehicle_variant_order", ())) != VARIANTS or
            [(row["map"], row["edition"]) for row in rows] != list(MAPS) or len(maps) != len(MAPS)):
        raise SourceError("INTEGRITY", "Vehicle placement policy does not cover the original map order")
    frames = _texture_rows(atlas)
    sites, placements = [], []
    for index, (row, cooked) in enumerate(zip(rows, maps)):
        _, bank_sha = cooked["inputs"]["WORLD.HCM"]
        if (row["map_index"], row["source_sha256"], row["map_bank_sha256"]) != (index, cooked["source_sha256"], bank_sha):
            raise SourceError("INTEGRITY", "Original vehicle placement and installed map identities differ")
        first = len(sites)
        edition = int(row["edition"] == "pc")
        variants = set()
        if row["slayer_site_policy_known"]:
            ids = set()
            for site in row["authored_sites"]:
                if not site["slayer_default_flag"]:
                    continue
                source_id = site["source_index"]
                variant = site["variant"]
                # The explicit multiplayer flags select these sites. The other
                # placement bits describe campaign difficulty and appearance.
                if (not site["slayer_allowed_flag"] or site["not_placed_raw"] & 1 or site["team_raw"] not in (0, 1) or
                        source_id in ids or not 0 <= source_id <= 65535 or variant not in VARIANTS):
                    raise SourceError("INTEGRITY", "Original default Slayer vehicle placement differs")
                kind = VARIANTS.index(variant)
                if (edition, kind, 0) not in frames:
                    raise SourceError("MISSING_SOURCE", "Original placed vehicle has no model texture")
                position, rotation = site["position_q16"], site["rotation_bam16"]
                if (len(position) != 3 or not all(-(1 << 31) <= p < 1 << 31 for p in position) or
                        len(rotation) != 3 or not all(0 <= angle <= 65535 for angle in rotation)):
                    raise SourceError("INTEGRITY", "Original vehicle placement transform escapes its bounds")
                yaw = rotation[0] * math.tau / 65536
                basis = tuple(round(f(yaw) * 32767) for f in (math.cos, math.sin))
                sites.append((position, rotation, basis, source_id, kind))
                ids.add(source_id)
                variants.add(kind)
        texture_bytes = sum((frame[3] * frame[4] * 2 + 31) & ~31 for kind in variants
                            for frame in (frames[edition, kind, d] for d in range(DIRECTIONS)))
        placements.append((first, len(sites) - first, texture_bytes, sum(1 << variant for variant in variants)))
    if not sites or len(sites) > 192:
        raise SourceError("CAPACITY", "Default Slayer vehicle placements exceed the native site budget")
    result = [f"enum {{ VEHICLE_DISC_BYTES = {len(atlas)} }};",
              "static const VehicleMap vehicle_maps[HC_MAPS] = {"]
    result.extend("    {%u,%u,%u,%u}," % row for row in placements)
    result.extend(("};", "static const VehicleSite vehicle_sites[] = {"))
    for position, rotation, basis, source, kind in sites:
        values = ["{" + ",".join(map(str, row)) + "}" for row in (position, rotation, basis)]
        result.append("    {" + ",".join((*values, str(source), str(kind))) + "},")
    result.extend(("};", "static const VehicleFrame vehicle_frames[2][HC_VEHICLE_COUNT][VEHICLE_DIRECTIONS] = {"))
    for edition in range(2):
        result.append(f"    [{edition}] = {{")
        for kind in range(len(VARIANTS)):
            if (edition, kind, 0) not in frames:
                continue
            result.append(f"        [{kind}] = {{")
            for direction in range(DIRECTIONS):
                offset, crc, scale, width, height, left, top = frames[edition, kind, direction]
                result.append(f"            {{{offset},UINT32_C(0x{crc:08x}),{scale},{width},{height},{left},{top}}},")
            result.append("        },")
        result.append("    },")
    return "\n".join((*result, "};", "")).encode("ascii")


def _weapon_id_for_trigger(variant, trigger_index, explosive):
    if variant == "HC_ROCKET_WARTHOG":
        return 3  # HC_ROCKET_LAUNCHER
    if variant in ("HC_WARTHOG_XBOX", "HC_WARTHOG_PC"):
        return 1  # HC_ASSAULT_RIFLE
    if variant in ("HC_SCORPION_XBOX", "HC_SCORPION_PC", "HC_SCORPION"):
        return 3 if trigger_index == 0 or explosive else 1
    if variant == "HC_BANSHEE":
        return 8 if trigger_index == 1 or explosive else 5  # HC_FUEL_ROD / HC_PLASMA_RIFLE
    return 5  # HC_PLASMA_RIFLE (Ghost / Gun Turret)


def _mount_fields(weapon, index, count, pivots, fixed):
    trigger = weapon["triggers"][index]
    positions = trigger.get("bind_positions") or ()
    nodes = weapon.get("mount_pivots")
    if (trigger.get("marker") != TRIGGER_MARKERS[index] or len(positions) != count
            or not isinstance(nodes, dict) or set(nodes) != set(pivots)):
        raise SourceError("MISSING_SOURCE", "Prepare game assets again to bind original vehicle trigger markers")
    xyz = [fixed(position) for position in positions]
    if len(set(xyz)) != count or "{0,0,0}" in xyz:
        raise SourceError("INTEGRITY", "Original vehicle trigger positions collapse at runtime precision")
    fields = [f".muzzle = {xyz[0]}", f".muzzle_count = {count}"]
    if count > 1:
        fields.append(".muzzle_extra = {" + ", ".join(xyz[1:]) + "}")
    for axis, name in zip(("yaw", "pitch"), pivots):
        fields.append(f".{axis}_pivot = {fixed(nodes[name])}")
    return ", ".join(fields)


def _vehicle_weapon_entry(source, trigger, trigger_index, mount_fields):
    def q16(value):
        return round(value * 65536)

    proj = trigger["projectile"]
    terminal = trigger.get("terminal_damage") or ()
    impact = trigger.get("impact_damage")
    explosive = int(bool(terminal) and impact is None)
    dmg = terminal[0] if explosive else (impact or terminal[0])
    inner, outer = dmg["radius"]
    impulse = round(dmg["acceleration"][0] * 65536 / NTSC_TICKS) if explosive else 0
    spread = round(trigger["spread"][1] * 65536 / math.tau)
    return (
        mount_fields,
        int(trigger["interval_q16"]),
        q16(proj["initial_velocity"]),
        q16(proj["effective_range"]),
        q16(proj["air_gravity_scale"] * VEHICLE_GRAVITY),
        q16(proj["collision_radius"]),
        q16(dmg["damage_min"]),
        q16(dmg["damage_max"]),
        q16(dmg["damage_base"]),
        q16(dmg["flesh_modifier"]),
        q16(dmg["shield_modifier"]),
        q16(inner) if explosive else 0,
        q16(outer) if explosive else 0,
        q16(dmg["core_radius"]) if explosive else 0,
        max(0, min(65536, impulse)),
        min(16384, max(0, spread)),
        int(trigger["pellets"]),
        explosive,
        _weapon_id_for_trigger(source["variant"], trigger_index, explosive),
    )


SEAT_FLAG_THIRD_PERSON_CAMERA = 1 << 4


def _rad_to_bam16(radians):
    if not math.isfinite(radians):
        raise SourceError("INTEGRITY", "Original vehicle camera pitch range is non-finite")
    val = round(radians * 65536 / math.tau)
    return max(-16384, min(16384, val))


def _seat_camera_spec(seat, default_track_points, vehicle_pitch_range, fixed, track_defs):
    flags = int(seat.get("flags", 0))
    role = seat.get("role", "driver")
    third_person = int(bool(flags & SEAT_FLAG_THIRD_PERSON_CAMERA) if role != "driver" else True)
    cam_bind = seat.get("camera_bind_position")
    if third_person:
        pivot = list(cam_bind) if cam_bind is not None else [0.0, 0.0, 0.0]
        tracks = seat.get("tracks") or ()
        pts = None
        for tr in tracks:
            cand = tr.get("points") or ()
            if len(cand) == 9:
                if cand[4]["orientation"] != [0, 0, 0, 1]:
                    raise SourceError("UNSUPPORTED_FORMAT", "Original vehicle follow-camera track differs")
                pts = cand
                break
        if pts is None:
            pts = default_track_points
        if len(pts) != 9:
            raise SourceError("UNSUPPORTED_FORMAT", "Original vehicle follow-camera track differs")
        tkey = tuple(fixed(pt["position"]) for pt in pts)
        tidx = track_defs.setdefault(tkey, len(track_defs))
        legacy_cam = pts[4]["position"]
    else:
        pivot = list(cam_bind) if cam_bind is not None else list(seat.get("bind_position") or [0.0, 0.0, 0.0])
        tidx = None
        legacy_cam = pivot

    pr = seat.get("pitch_range") or [0.0, 0.0]
    if len(pr) != 2:
        pr = [0.0, 0.0]
    if pr[0] == 0.0 and pr[1] == 0.0 and vehicle_pitch_range and len(vehicle_pitch_range) == 2:
        pr = vehicle_pitch_range
    p_min = _rad_to_bam16(min(pr[0], pr[1]))
    p_max = _rad_to_bam16(max(pr[0], pr[1]))
    rest = _rad_to_bam16(seat.get("pitch_auto_level", 0.0))
    return (fixed(pivot), tidx, p_min, p_max, third_person, rest), legacy_cam


def _format_seat_camera(spec):
    pivot_s, tidx, p_min, p_max, third_person, rest = spec
    track_s = f"&vehicle_cam_track_{tidx}" if tidx is not None else "NULL"
    return (
        f"{{.pivot = {pivot_s}, .track = {track_s}, "
        f".pitch_min = {p_min}, .pitch_max = {p_max}, "
        f".third_person = {third_person}, .valid = 1, .pitch_auto_level = {rest}}}"
    )


def chassis_supports(bank):
    """Select exposed points on the fixed chassis, excluding moving parts."""
    import struct
    from . import vehicle_blender as vb
    report = vb.verify_hybrid_bank(bank)
    names = {spec["id"]: spec["enum"] for spec in vb.VEHICLE_SPECS}
    result = {}
    for i in range(report["count"]):
        row = vb.BINARY_ROW.unpack_from(bank, vb.BINARY_HEADER.size + i * vb.BINARY_ROW.size)
        name = names[row[0]]
        if name in ("HC_GHOST_XBOX", "HC_GHOST_PC"):
            directions = ((4, 1, -1), (0, 1, -1), (4, 1, 1), (-4, 1, -1))
        elif name == "HC_SCORPION":
            directions = ((1, 1, -1), (0, 1, -1), (3, 1, 0), (-8, 1, 0), (-2, 1, 0))
        elif name == "HC_BANSHEE":
            directions = ((0, 1, -1), (-2, 1, 0))
        else:
            continue
        offset = row[-3]
        end, = struct.unpack_from(">H", bank, offset)
        if not end or row[10]:
            continue
        points = []
        for n in range(end):
            a, b, c = struct.unpack_from(">3i", bank, offset + vb.PARTS_HEADER_BYTES + n * 12)
            local = (c, a, b) if row[4] == vb.HC_VEHICLE_AXES_Y_UP_Z_FWD else (a, c, -b)
            if any(abs(x) >= 16 << 20 for x in local):
                raise SourceError("INTEGRITY", "Vehicle support vertex exceeds local bounds")
            points.append(tuple(round(x / 16) for x in local))
        chosen = []
        for f, side, up in directions:
            for sign in (-1, 1):
                point = max(points, key=lambda p: f*p[0] + side*sign*p[1] + up*p[2])
                if point not in chosen:
                    chosen.append(point)
        if name == "HC_SCORPION":
            # Include the lower tread edges between the front and rear corners.
            middle = [p for p in points if abs(p[0])*2 <= max(abs(q[0]) for q in points)]
            for sign in (-1, 1):
                if middle:
                    point = max(middle, key=lambda p: sign*p[1] - p[2])
                    if point not in chosen:
                        chosen.append(point)
        result[name] = tuple(chosen)
    return result


def chassis_lines(source, supports):
    lines = vehicle_rules_lines(source)
    points = supports.get(source.get("vehicle_id", source["variant"]), ())
    if points:
        lines.extend([f"    .probe_count = {len(points)},", "    .probe = {"])
        lines.extend("        {%d,%d,%d}," % p for p in points)
        lines.append("    },")
    # Integer bounds for the two endpoints and all interpolated positions.
    # A quarter-wave sample pair has norm at most 65538. Linear interpolation
    # and truncation can move a pair outward by less than two more Q16 units.
    from .gameplay_vehicle_sources import _select_hull_points
    radius = 0
    low, high = 1 << 31, -(1 << 31)
    for sphere in _select_hull_points(source["physics"]["mass_points"]):
        x, y, z = (round(v * 65536) for v in sphere["position"])
        r = round(sphere["radius"] * 65536)
        radial = math.isqrt(x*x + y*y) + 1
        radius = max(radius, radial + (radial + 16383)//16384 + r)
        low, high = min(low, z-r), max(high, z+r)
    if points:
        extent = max(math.isqrt(x*x + y*y + z*z) + 1 for x, y, z in points)
        # Three rotations, each with length growth bounded by 1/16384.
        extent += (extent + 4095)//4096
        radius = max(radius, extent)
        high = max(high, extent)
    if max(radius, abs(low), abs(high)) <= 16 * 65536:
        lines.append(f"    .body_extent = {{{radius},{low},{high}}},")
        if points:
            rx = max(abs(p[0]) for p in points)
            ry = max(abs(p[1]) for p in points)
            rz = min(0, min(p[2] for p in points))
            lines.append(f"    .support_extent = {{{rx},{ry},{rz}}},")
    return lines


def warthog_drive_header(report, maps, supports=None):
    rows = report.get("maps", ())
    if (report.get("schema") not in ("saturn-warthog-sources-v1", "saturn-vehicle-sources-v1")
            or report.get("map_count") != len(MAPS)
            or len(rows) != len(MAPS) or len(maps) != len(MAPS)):
        raise SourceError("INTEGRITY", "Vehicle driving source inventory differs")

    def fixed(points):
        if len(points) != 3 or not all(math.isfinite(v) and abs(v) < 16 for v in points):
            raise SourceError("INTEGRITY", "Original vehicle position escapes its bound")
        return "{" + ",".join(str(round(v * 65536)) for v in points) + "}"

    weapon_defs = {}
    track_defs = {}
    sources, pairs = {}, []
    for row, cooked in zip(rows, maps):
        if (row["map"], row["edition"], row["source_sha256"]) != (
                cooked["map"], cooked["edition"], cooked["source_sha256"]):
            raise SourceError("INTEGRITY", "Original vehicle driving map differs from the installed map")
        qualified = {}
        entries = row.get("multiplayer_vehicles", row["vehicles"])
        for source in entries:
            variant = source["variant"]
            vehicle_id = source.get("vehicle_id", variant)
            if variant not in MULTIPLAYER_VARIANTS or vehicle_id not in VARIANTS or vehicle_id in qualified:
                raise SourceError("INTEGRITY", "Original vehicle driving variant differs")
            driver = source["driver"]
            loose = driver["tracks"][0]
            points = loose["points"]
            if (len(points) != 9 or points[4]["orientation"] != [0, 0, 0, 1]
                    or not 0 < source["bounding_radius"] < 16):
                raise SourceError("UNSUPPORTED_FORMAT", "Original vehicle follow-camera track differs")
            if variant in WARTHOG_VARIANTS and loose["source"]["path"] != "camera\\warthog_driver_loose":
                raise SourceError("UNSUPPORTED_FORMAT", "Original Warthog follow-camera track differs")
            veh_pitch = (source.get("motion_extra") or {}).get("pitch range")
            driver_cam_spec, driver_cam = _seat_camera_spec(
                {**driver, "role": "driver"}, points, veh_pitch, fixed, track_defs
            )
            gunner = source.get("gunner")
            passenger = source.get("passenger")
            if variant in WARTHOG_VARIANTS and gunner is None:
                raise SourceError("MISSING_SOURCE", f"Original Warthog variant '{variant}' lacks required gunner seat")
            has_gunner = int(gunner is not None)
            has_passenger = int(passenger is not None)
            gunner_mount = fixed(gunner["bind_position"]) if gunner else "{0,0,0}"
            if gunner:
                gunner_cam_spec, g_legacy = _seat_camera_spec(
                    {**gunner, "role": "gunner"}, points, veh_pitch, fixed, track_defs
                )
                gunner_cam = fixed(g_legacy)
            else:
                gunner_cam_spec = None
                gunner_cam = "{0,0,0}"
            passenger_mount = fixed(passenger["bind_position"]) if passenger else "{0,0,0}"
            if passenger:
                passenger_cam_spec, p_legacy = _seat_camera_spec(
                    {**passenger, "role": "passenger"}, points, veh_pitch, fixed, track_defs
                )
                passenger_cam = fixed(p_legacy)
            else:
                passenger_cam_spec = None
                passenger_cam = "{0,0,0}"
            vclass = source.get("vehicle_class", "HC_VCLASS_WARTHOG")
            counts, pivots = MOUNT_LAYOUT[vclass]
            mounted = source.get("weapons") or ()
            if len(mounted) != 1 or len(mounted[0]["triggers"]) != len(counts):
                raise SourceError("MISSING_SOURCE", "Original vehicle weapon inventory differs")
            refs = [None, None]
            for i, count in enumerate(counts):
                mount_fields = _mount_fields(mounted[0], i, count, pivots, fixed)
                wkey = _vehicle_weapon_entry(source, mounted[0]["triggers"][i], i, mount_fields)
                refs[i] = weapon_defs.setdefault(wkey, len(weapon_defs))
            primary_ref, secondary_ref = refs
            splatter = (
                round(source["movement"]["maximum forward speed"] * 65536 / 2)
                if vclass != "HC_VCLASS_TURRET" else 0
            )
            key = (
                tuple(chassis_lines(source, supports or {})),
                fixed(driver["bind_position"]),
                fixed(driver_cam),
                round(source["bounding_radius"] * 65536),
                has_gunner, has_passenger,
                gunner_mount, gunner_cam,
                passenger_mount, passenger_cam,
                primary_ref, secondary_ref,
                splatter,
                driver_cam_spec, gunner_cam_spec, passenger_cam_spec,
            )
            qualified[vehicle_id] = sources.setdefault(key, len(sources))
        pairs.append(qualified)

    lines = []
    for tkey, tindex in track_defs.items():
        pts_s = ", ".join(tkey)
        lines.append(f"static const HcVehicleCameraTrack vehicle_cam_track_{tindex} = {{{{{pts_s}}}}};")
    for wkey, windex in weapon_defs.items():
        (muzzle_s, interval_q16, velocity, rng, gravity, radius, dmin, dmax, dbase,
         flesh, shield, b_in, b_out, b_core, b_imp, spread, pellets, explosive, wid) = wkey
        lines.append(
            f"static const HcVehicleWeaponRules vehicle_weapon_{windex} = {{"
            f"{muzzle_s}, .interval_q16 = {interval_q16}u, "
            f".velocity = {velocity}, .range = {rng}, .gravity = {gravity}, .radius = {radius}, "
            f".damage_min = {dmin}, .damage_max = {dmax}, .damage_base = {dbase}, "
            f".flesh_modifier = {flesh}, .shield_modifier = {shield}, "
            f".blast_inner = {b_in}, .blast_outer = {b_out}, .blast_core = {b_core}, .blast_impulse = {b_imp}, "
            f".spread = {spread}, .pellets = {pellets}, .explosive = {explosive}, .weapon_id = {wid}, .ready = 1}};"
        )
    for key, index in sources.items():
        (rules, mount, camera, radius, has_gunner, has_passenger,
         g_mount, g_cam, p_mount, p_cam, p_weap, s_weap, splatter,
         d_cam_spec, g_cam_spec, p_cam_spec) = key
        extras = [f".driver_cam = {_format_seat_camera(d_cam_spec)}"]
        if has_gunner:
            extras.append(f".has_gunner = 1, .gunner_mount = {g_mount}, .gunner_camera = {g_cam}")
            if g_cam_spec is not None:
                extras.append(f".gunner_cam = {_format_seat_camera(g_cam_spec)}")
        if has_passenger:
            extras.append(f".has_passenger = 1, .passenger_mount = {p_mount}, .passenger_camera = {p_cam}")
            if p_cam_spec is not None:
                extras.append(f".passenger_cam = {_format_seat_camera(p_cam_spec)}")
        if p_weap is not None:
            extras.append(f".primary_weapon = &vehicle_weapon_{p_weap}")
        if s_weap is not None:
            extras.append(f".secondary_weapon = &vehicle_weapon_{s_weap}")
        if splatter:
            extras.append(f".splatter_speed = {splatter}")
        extra_tail = (",\n  " + ", ".join(extras)) if extras else ""
        lines.extend((
            f"static const HcMatchWarthogSource warthog_source_{index} = {{",
            "  .chassis = {",
            *rules,
            "  },",
            f"  .mount = {mount}, .camera = {camera}, .radius = {radius}{extra_tail}",
            "};",
        ))
    lines.append("static const HcMatchWarthogSource *const warthog_sources[HC_MAPS][HC_VEHICLE_COUNT] = {")
    for index, row in enumerate(pairs):
        if row:
            refs = ", ".join(f"[{vid}] = &warthog_source_{src}" for vid, src in row.items())
            lines.append(f"    [{index}] = {{{refs}}},")
    return "\n".join((*lines, "};", "")).encode("ascii")

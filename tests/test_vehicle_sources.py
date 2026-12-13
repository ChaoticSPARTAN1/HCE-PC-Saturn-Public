"""Unit tests for Phase 4 multi-vehicle source extraction, Xbox+PC spawn policy, and runtime headers."""

import copy
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import types
import unittest
import zlib

from installer.cache_reader import SourceError
from installer.gameplay_vehicle_sources import (
    MAX_MASS_POINTS,
    MOUNT_LAYOUT,
    VehicleSource,
    MULTIPLAYER_VARIANTS,
    WARTHOG_VARIANTS,
    _select_hull_points,
    vehicle_rules_lines,
)
from installer.gameplay_vehicle_sprites import DIRECTIONS, FRAME, HEADER
from installer.map_runtime import INDEX_ENTRY, INDEX_HEADER, OBJECTS
from installer.map_runtime_placements import OBJECT
from installer.map_runtime_vehicle import SOURCES, VARIANTS, build_vehicle_policy
from installer.source_catalog import MAPS
from installer.vehicle_runtime import vehicle_source_header, warthog_drive_header


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _mass_points(count, radius=0.3):
    return [
        {"name": f"mp{i}", "position": [float(i) * 0.1 - 0.5, 0.2 if i % 2 else -0.2, 0.1], "radius": radius}
        for i in range(count)
    ]


def _camera_track(path, pos):
    pts = [{"position": list(pos), "orientation": [0, 0, 0, 1]} for _ in range(9)]
    return {"source": {"path": path, "datum": 1, "class": "trak", "root_sha256": "0" * 64}, "points": pts}


def _vehicle_source_entry(
    variant,
    vehicle_id,
    vehicle_class,
    *,
    mass_count=15,
    fwd=0.25,
    rev=0.1,
    acc=0.003,
    dec=0.01,
    lturn=30.0,
    rturn=-30.0,
    trate=180.0,
    wheel_circ=1.0,
    yaw_rate=60.0,
    track_path="camera\\warthog_driver_loose",
    cam_pos=(-2.75, 0.0, 0.68),
    has_gunner=False,
    has_passenger=False,
    secondary=False,
):
    driver = {
        "seat": 0, "flags": 0x14, "marker": "driver",
        "marker_instances": [{"region index": 0, "permutation index": 0, "node index": 0,
                              "translation": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0]}],
        "bind_position": [-0.02, 0.16, 0.39],
        "tracks": [_camera_track(track_path, cam_pos)],
        "yaw_rate": yaw_rate,
        "pitch_rate": 30.0,
    }
    gunner = None
    if has_gunner:
        gunner = {
            "seat": 2, "role": "gunner", "label": "W-gunner", "flags": 0x198, "marker": "gunner",
            "camera_marker": "camera gunner",
            "camera_bind_position": [-0.224, 0.0, 0.813],
            "pitch_range": [-0.349066, 0.610865],
            "bind_position": [-0.62, 0.0, 0.75],
            "tracks": [_camera_track(track_path, cam_pos)],
        }
    passenger = None
    if has_passenger:
        passenger = {
            "seat": 1, "role": "passenger", "label": "W-passenger", "flags": 0x60, "marker": "passenger",
            "camera_marker": "camera rider",
            "camera_bind_position": [0.072, -0.159, 0.806],
            "pitch_range": [-0.872665, 1.570796],
            "bind_position": [-0.11, -0.16, 0.58],
            "tracks": [_camera_track(track_path, cam_pos)],
        }
    triggers = [{
        "rof": [8.0, 15.0],
        "interval_q16": 131072,
        "cadence_source": "maximum rate of fire",
        "pellets": 1,
        "spread": [0.01, 0.03],
        "heat_per_round": 0.0,
        "projectile": {
            "source": {"path": "veh\\proj", "datum": 10, "class": "proj", "root_sha256": "1" * 64},
            "initial_velocity": 9.7667, "final_velocity": 0.3333,
            "maximum_range": 0.0, "air_damage_range": [0.0, 100.0], "effective_range": 100.0,
            "air_gravity_scale": 1.0, "collision_radius": 0.0,
        },
        "impact_damage": {
            "source": {"path": "veh\\dmg", "datum": 11, "class": "jpt!", "root_sha256": "2" * 64},
            "damage_base": 16.0, "damage_min": 16.0, "damage_max": 24.0,
            "radius": [0.0, 0.0], "core_radius": 0.0, "acceleration": [0.0, 0.0, 0.0],
            "flesh_modifier": 1.0, "shield_modifier": 1.0,
        },
        "terminal_damage": [],
    }]
    if secondary:
        triggers.append({
            "rof": [0.0, 0.0],
            "interval_q16": 7864320,
            "cadence_source": "magazine.chamber time",
            "pellets": 1,
            "spread": [0.01, 0.02],
            "heat_per_round": 0.0,
            "projectile": {
                "source": {"path": "veh\\shell", "datum": 12, "class": "proj", "root_sha256": "3" * 64},
                "initial_velocity": 3.3333, "final_velocity": 3.3333,
                "maximum_range": 1000.0, "air_damage_range": [1000.0, 1000.0], "effective_range": 1000.0,
                "air_gravity_scale": 0.0, "collision_radius": 0.0,
            },
            "impact_damage": None,
            "terminal_damage": [{
                "source": {"path": "veh\\blast", "datum": 13, "class": "jpt!", "root_sha256": "4" * 64},
                "damage_base": 80.0, "damage_min": 351.0, "damage_max": 351.0,
                "radius": [1.5, 3.25], "core_radius": 0.0, "acceleration": [4.0, 0.0, 0.0],
                "flesh_modifier": 1.0, "shield_modifier": 1.0,
            }],
        })
    counts, pivots = MOUNT_LAYOUT[vehicle_class]
    for index, trigger in enumerate(triggers):
        trigger["marker"] = ("primary trigger", "secondary trigger")[index]
        trigger["bind_positions"] = [[0.25 + index, side * 0.125, 0.75] for side in range(counts[index])]
    return {
        "variant": variant,
        "vehicle_id": vehicle_id,
        "vehicle_class": vehicle_class,
        "bounding_radius": 1.1,
        "movement": {
            "maximum forward speed": fwd, "maximum reverse speed": rev,
            "speed acceleration": acc, "speed deceleration": dec,
            "maximum left turn": lturn, "maximum right turn": rturn,
            "wheel circumference": wheel_circ, "turn rate": trate,
        },
        "physics": {
            "fields": {"radius": -1.0, "ground depth": 0.15},
            "mass_points": _mass_points(mass_count),
            "powered": [{"name": "front", "flags": 0}, {"name": "rear", "flags": 0}],
        },
        "driver": driver,
        "gunner": gunner,
        "passenger": passenger,
        "weapons": [{"source": {"path": "veh\\weap", "datum": 9, "class": "weap", "root_sha256": "5" * 64},
                     "mount_pivots": {name: [0.125, 0.0, 0.25 * i] for i, name in enumerate(pivots)},
                     "triggers": triggers}],
    }


def _atlas_bytes(editions_variants):
    records, payload = [], bytearray()
    pixel = b"\x80\x00" * (8 * 8)
    crc = zlib.crc32(pixel)
    for edition, kind in sorted(editions_variants):
        for direction in range(DIRECTIONS):
            records.append((edition, kind, direction, 0, 8, 8, -4, -4, 4096, len(payload), crc))
            payload.extend(pixel)
    offset = HEADER.size + len(records) * FRAME.size
    return HEADER.pack(b"HCVS", 1, DIRECTIONS, len(records), offset) + b"".join(FRAME.pack(*r) for r in records) + payload


class VehiclePhase4Tests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="hce-saturn-veh-")
        self.root = Path(self.temporary.name)

    def tearDown(self):
        self.temporary.cleanup()

    def _build_synthetic_policy_inputs(self, *, xbox_bad_flag=False):
        source_build = self.root / "worlds"
        runtime_root = source_build / "saturn-maps"
        canonical_dir = source_build / "canonical"
        runtime_root.mkdir(parents=True, exist_ok=True)
        canonical_dir.mkdir(parents=True, exist_ok=True)
        source_build_raw = json.dumps({"schema": "source-build-v1"}).encode("ascii")
        (source_build / "SOURCE_BUILD.json").write_bytes(source_build_raw)
        layout_sha = "1" * 64
        defs = types.SimpleNamespace(
            source_manifest_sha256=layout_sha,
            bitfields={"ScenarioVehicleMultiplayerSpawnFlags": {"fields": ["slayer default", "ctf default", "koth default", "oddball default", "unused0", "unused1", "unused2", "unused3", "slayer allowed"]}},
        )
        map_rows = []
        vehi_group = int.from_bytes(b"vehi", "big")
        for index, (name, edition) in enumerate(MAPS):
            src_sha = _sha(f"{edition}:{name}".encode())
            nodes = []
            obj_records = bytearray()
            if name == "bloodgulch":
                tags = [(0xE1740001, "vehicles\\warthog\\warthog"),
                        (0xE1740002, "vehicles\\ghost\\ghost_mp"),
                        (0xE1740003, "vehicles\\scorpion\\scorpion_mp")]
                for datum, tpath in tags:
                    nodes.append({"datum": datum, "class": "vehi", "name": tpath})
                for si, (datum, _) in enumerate(tags):
                    flags = 1 if xbox_bad_flag and si == 0 else 0
                    obj_records.extend(OBJECT.pack(
                        100000 + si * 1000, 200000, 30000, si, 2, datum, vehi_group,
                        0, flags, 3, 4096, 0, 0, si, -1, -1, 0, 1,
                    ))
            elif name == "dangercanyon":
                tags = [(0xE1740010, "vehicles\\warthog\\mp_warthog"),
                        (0xE1740011, "vehicles\\rwarthog\\rwarthog")]
                for datum, tpath in tags:
                    nodes.append({"datum": datum, "class": "vehi", "name": tpath})
                # Site 0: slayer allowed + default; Site 1: slayer allowed only (not default)
                obj_records.extend(OBJECT.pack(
                    50000, -50000, 10000, 0, 2, tags[0][0], vehi_group,
                    0, (1 << 0) | (1 << 8), 3, 0, 0, 0, 0, -1, -1, 0, 1,
                ))
                obj_records.extend(OBJECT.pack(
                    60000, -60000, 10000, 1, 2, tags[1][0], vehi_group,
                    0, (1 << 8), 3, 0, 0, 0, 1, -1, -1, 1, 1,
                ))
            count = len(obj_records) // OBJECT.size
            hcop = struct.pack(">4s3I", b"HCOP", 1, count, OBJECT.size) + obj_records
            data_offset = INDEX_HEADER.size + INDEX_ENTRY.size
            entry = INDEX_ENTRY.pack(OBJECTS, 0, 0, count, data_offset, len(hcop), zlib.crc32(hcop), 0, 0, 0, 0, 0, 0, 0, 0, 0)
            bank = INDEX_HEADER.pack(
                b"HCMAP001", 1, index, int(edition == "pc"), 1, 0, 0, 0, 0, 1,
                data_offset, data_offset + len(hcop), 0, zlib.crc32(entry), 0, bytes.fromhex(src_sha),
            ) + entry + hcop
            map_file = f"MAP{index:02d}.HCM"
            (runtime_root / map_file).write_bytes(bank)
            canonical = json.dumps({"source_sha256": src_sha, "tag_graph": {"nodes": nodes}}).encode("ascii")
            (canonical_dir / f"{name}.json").write_bytes(canonical)
            map_rows.append({
                "map": name, "edition": edition, "map_file": map_file,
                "map_sha256": _sha(bank), "canonical_sha256": _sha(canonical), "source_sha256": src_sha,
                "placement_tables": {"objects": {"by_kind": {"vehicles": count}}},
            })
        runtime_doc = {
            "schema": "saturn-map-runtime-v1",
            "source_build_sha256": _sha(source_build_raw),
            "layout_manifest_sha256": layout_sha,
            "maps": map_rows,
        }
        (runtime_root / "MAP_BUILD.json").write_text(json.dumps(runtime_doc), encoding="ascii")
        return runtime_root, source_build, defs, map_rows

    def test_vehicle_policy_admits_xbox_authored_sites_and_pc_defaults_only(self):
        runtime_root, source_build, defs, map_rows = self._build_synthetic_policy_inputs()
        policy = build_vehicle_policy(runtime_root=runtime_root, source_build=source_build, definitions=defs)
        by_map = {row["map"]: row for row in policy["maps"]}
        # Indoor Xbox map stays empty with zero invented sites
        self.assertTrue(by_map["beavercreek"]["slayer_site_policy_known"])
        self.assertEqual(by_map["beavercreek"]["authored_sites"], [])
        # Outdoor Xbox Blood Gulch admits all 3 authored sites
        bg = by_map["bloodgulch"]
        self.assertTrue(bg["slayer_site_policy_known"])
        self.assertEqual(len(bg["authored_sites"]), 3)
        self.assertTrue(all(s["slayer_default_flag"] and s["slayer_allowed_flag"] for s in bg["authored_sites"]))
        self.assertEqual({s["policy_origin"] for s in bg["authored_sites"]}, {"xbox-authored-scenario-vehicle"})
        # PC Danger Canyon keeps default vs non-default distinction
        dc = by_map["dangercanyon"]
        self.assertTrue(dc["slayer_site_policy_known"])
        self.assertEqual([s["slayer_default_flag"] for s in dc["authored_sites"]], [True, False])

        # Vehicle source header includes both Xbox and PC default sites
        atlas = _atlas_bytes({
            (0, VARIANTS.index("HC_WARTHOG_XBOX")),
            (0, VARIANTS.index("HC_GHOST_XBOX")),
            (0, VARIANTS.index("HC_SCORPION")),
            (1, VARIANTS.index("HC_WARTHOG_PC")),
        })
        cooked_maps = [
            {"index": i, "map": r["map"], "edition": r["edition"], "source_sha256": r["source_sha256"],
             "inputs": {"WORLD.HCM": (runtime_root / r["map_file"], r["map_sha256"])}}
            for i, r in enumerate(map_rows)
        ]
        header = vehicle_source_header(atlas, _sha(atlas), policy, cooked_maps).decode("ascii")
        self.assertIn("{0,3,", header)  # bloodgulch 3 sites
        self.assertIn("{3,1,", header)  # dangercanyon 1 default site

        # Unexpected non-zero Xbox spawn flag fails closed (policy unknown)
        rt_bad, sb_bad, defs_bad, _ = self._build_synthetic_policy_inputs(xbox_bad_flag=True)
        bad_policy = build_vehicle_policy(runtime_root=rt_bad, source_build=sb_bad, definitions=defs_bad)
        bad_bg = next(r for r in bad_policy["maps"] if r["map"] == "bloodgulch")
        self.assertFalse(bad_bg["slayer_site_policy_known"])

    def test_all_9_multiplayer_variants_hull_selection_and_rules_lines(self):
        self.assertEqual(
            set(MULTIPLAYER_VARIANTS),
            {
                "HC_WARTHOG_XBOX", "HC_WARTHOG_PC", "HC_ROCKET_WARTHOG",
                "HC_GHOST_XBOX", "HC_GHOST_PC",
                "HC_SCORPION_XBOX", "HC_SCORPION_PC",
                "HC_BANSHEE", "HC_GUN_TURRET",
            },
        )
        # Hull point cap keeps <=15 verbatim and caps >15 deterministically to 15 in tag order
        self.assertEqual(len(_select_hull_points(_mass_points(5))), 5)
        reduced = _select_hull_points(_mass_points(22))
        self.assertEqual(len(reduced), MAX_MASS_POINTS)
        self.assertEqual(reduced, _select_hull_points(_mass_points(22)))

        # Verify rules lines for Ghost, Scorpion, Banshee, Gun Turret
        ghost = _vehicle_source_entry(
            "HC_GHOST_PC", "HC_GHOST_PC", "HC_VCLASS_GHOST",
            mass_count=5, fwd=0.225, rev=0.0, acc=0.005, dec=0.0,
            lturn=0.0, rturn=0.0, trate=0.0, wheel_circ=0.0, yaw_rate=80.0,
        )
        g_lines = "\n".join(vehicle_rules_lines(ghost))
        self.assertIn(".vehicle_class = HC_VCLASS_GHOST", g_lines)
        self.assertIn(".point_count = 5", g_lines)
        self.assertIn(".strafe_speed =", g_lines)
        self.assertIn(".hover_height =", g_lines)

        turret = _vehicle_source_entry(
            "HC_GUN_TURRET", "HC_GUN_TURRET", "HC_VCLASS_TURRET",
            mass_count=4, fwd=0.0, rev=0.0, acc=0.0, dec=0.0,
            lturn=0.0, rturn=0.0, trate=0.0, wheel_circ=0.0, yaw_rate=90.0,
            track_path="camera\\vehicle_small_tight", cam_pos=(-2.05, 0.0, 0.42),
        )
        t_lines = "\n".join(vehicle_rules_lines(turret))
        self.assertIn(".vehicle_class = HC_VCLASS_TURRET", t_lines)
        self.assertIn(".turret_turn_step =", t_lines)
        self.assertNotIn(".forward_speed =", t_lines)

        banshee_entry = _vehicle_source_entry(
            "HC_BANSHEE", "HC_BANSHEE", "HC_VCLASS_BANSHEE",
            mass_count=15, fwd=0.22, rev=0.03, acc=0.008, dec=0.016,
            lturn=1.5708, rturn=0.0, trate=0.13, wheel_circ=0.0, yaw_rate=80.0,
        )
        b_lines = "\n".join(vehicle_rules_lines(banshee_entry))
        self.assertIn(".vehicle_class = HC_VCLASS_BANSHEE", b_lines)
        self.assertIn(".max_climb_speed = 14418", b_lines)
        self.assertIn(".altitude_ceiling = 4194304", b_lines)

        # Warthog with wrong mass-point count fails closed
        bad_hog = _vehicle_source_entry("HC_WARTHOG_PC", "HC_WARTHOG_PC", "HC_VCLASS_WARTHOG", mass_count=10)
        with self.assertRaises(SourceError):
            vehicle_rules_lines(bad_hog)

    def test_trigger_markers_preserve_barrel_order_and_reject_different_permutations(self):
        source = VehicleSource(None, types.SimpleNamespace(fourcc_struct=lambda _: "Model"))
        model = types.SimpleNamespace(group="mode", address=0)
        source.rows = lambda *args: [(0, "ModelNode")]
        source.text = lambda *args: "node"
        transforms = [(((0, -1, 0), (1, 0, 0), (0, 0, 1)), (2, 1, 0))]
        markers = [{"node index": 0, "region index": 0, "permutation index": perm,
                    "translation": (1, side, 0), "rotation": (0, 0, 0, 1)}
                   for perm in (0, 1) for side in (1, -1)]
        source.model_marker = lambda *args: markers
        weapons = [{"triggers": [{}]}]
        source._bind_trigger_markers(model, transforms, "HC_VCLASS_GHOST", weapons)
        self.assertEqual(weapons[0]["triggers"][0]["bind_positions"], [(1, 2, 0), (3, 2, 0)])
        markers[-1]["translation"] = (1, 0, 0)
        with self.assertRaises(SourceError):
            source._bind_trigger_markers(model, transforms, "HC_VCLASS_GHOST", weapons)
        markers[-1]["node index"] = 1
        with self.assertRaises(SourceError):
            source._bind_trigger_markers(model, transforms, "HC_VCLASS_GHOST", weapons)

    def test_warthog_drive_header_emits_all_classes_seats_weapons_and_is_deterministic(self):
        hog = _vehicle_source_entry(
            "HC_WARTHOG_PC", "HC_WARTHOG_PC", "HC_VCLASS_WARTHOG",
            has_gunner=True, has_passenger=True,
        )
        scorpion = _vehicle_source_entry(
            "HC_SCORPION_PC", "HC_SCORPION", "HC_VCLASS_SCORPION",
            mass_count=18, fwd=0.14, rev=0.12, acc=0.002, dec=0.006,
            lturn=0.0, rturn=0.0, trate=0.0, wheel_circ=2.0, yaw_rate=50.0,
            track_path="camera\\scorpion_driver_loose", cam_pos=(-4.61, 0.0, 2.16),
            has_passenger=True, secondary=True,
        )
        banshee = _vehicle_source_entry(
            "HC_BANSHEE", "HC_BANSHEE", "HC_VCLASS_BANSHEE",
            mass_count=22, fwd=0.22, rev=0.03, acc=0.008, dec=0.016,
            lturn=1.5708, rturn=0.0, trate=0.13, wheel_circ=0.0, yaw_rate=80.0,
            track_path="camera\\banshee_driver_loose", cam_pos=(-2.93, 0.0, 1.18),
            secondary=True,
        )
        hog["driver"]["pitch_auto_level"] = -0.3141592741012573
        maps_meta = []
        report_maps = []
        for idx, (name, edition) in enumerate(MAPS):
            sha = _sha(f"{edition}:{name}".encode())
            maps_meta.append({"index": idx, "map": name, "edition": edition, "source_sha256": sha})
            if name == "deathisland":
                report_maps.append({
                    "map": name, "edition": edition, "source_sha256": sha,
                    "vehicles": [hog],
                    "multiplayer_vehicles": [hog, scorpion, banshee],
                })
            else:
                report_maps.append({
                    "map": name, "edition": edition, "source_sha256": sha,
                    "vehicles": [], "multiplayer_vehicles": [],
                })
        report = {"schema": "saturn-warthog-sources-v1", "map_count": len(MAPS), "maps": report_maps}
        first = warthog_drive_header(report, maps_meta)
        second = warthog_drive_header(report, maps_meta)
        self.assertEqual(first, second)
        text = first.decode("ascii")
        for token in (
            "static const HcVehicleWeaponRules vehicle_weapon_0",
            ".muzzle = {16384,0,49152}, .muzzle_count = 2, .muzzle_extra = {{16384,8192,49152}}",
            ".muzzle = {81920,0,49152}, .muzzle_count = 1",
            ".yaw_pivot = {8192,0,0}, .pitch_pivot = {8192,0,16384}",
            ".has_gunner = 1",
            ".has_passenger = 1",
            ".primary_weapon = &vehicle_weapon_",
            ".secondary_weapon = &vehicle_weapon_",
            "warthog_sources[HC_MAPS][HC_VEHICLE_COUNT]",
            "[HC_WARTHOG_PC] =",
            "[HC_SCORPION] =",
            "[HC_BANSHEE] =",
        ):
            self.assertIn(token, text)

        for positions in (None, [], [[0, 0, 0]], [[float("nan"), 1, 2]]):
            stale = copy.deepcopy(report)
            row = next(row for row in stale["maps"] if row["map"] == "deathisland")
            trigger = row["multiplayer_vehicles"][0]["weapons"][0]["triggers"][0]
            trigger["bind_positions"] = positions
            with self.assertRaises(SourceError):
                warthog_drive_header(stale, maps_meta)

        # Backward compatibility with legacy Warthog-only report (no multiplayer_vehicles key)
        legacy = copy.deepcopy(report)
        for row in legacy["maps"]:
            del row["multiplayer_vehicles"]
        legacy_hdr = warthog_drive_header(legacy, maps_meta).decode("ascii")
        self.assertIn("[HC_WARTHOG_PC] =", legacy_hdr)
        self.assertNotIn("[HC_BANSHEE] =", legacy_hdr)

        # Authentic Open CE seat camera pivots, 9-point tracks, and pitch ranges (zero hardcoded gunner hack)
        self.assertIn("static const HcVehicleCameraTrack vehicle_cam_track_0 =", text)
        self.assertIn(".camera = {-180224,0,44564}", text)
        self.assertIn(".driver_cam = {.pivot = {0,0,0}, .track = &vehicle_cam_track_0,", text)
        self.assertIn(".gunner_cam = {.pivot = {-14680,0,53281}, .track = &vehicle_cam_track_0,", text)
        self.assertIn(".passenger_cam = {.pivot = {4719,-10420,52822}, .track = NULL,", text)
        self.assertIn(".third_person = 0, .valid = 1, .pitch_auto_level = 0}", text)
        self.assertIn(".third_person = 1, .valid = 1, .pitch_auto_level = -3277}", text)
        del hog["driver"]["pitch_auto_level"]
        self.assertNotIn(".pitch_auto_level = -3277", warthog_drive_header(report, maps_meta).decode("ascii"))
        self.assertNotIn("-148767", text)

        # Warthog / Rocket Warthog without gunner seat must fail closed
        hog_no_gunner = _vehicle_source_entry(
            "HC_ROCKET_WARTHOG", "HC_ROCKET_WARTHOG", "HC_VCLASS_WARTHOG",
            has_gunner=False, has_passenger=True,
        )
        bad_report = copy.deepcopy(report)
        for row in bad_report["maps"]:
            if row["map"] == "deathisland":
                row["multiplayer_vehicles"] = [hog_no_gunner]
        with self.assertRaises(SourceError):
            warthog_drive_header(bad_report, maps_meta)


if __name__ == "__main__":
    unittest.main()

"""Unit tests for unified combined playtest assembly and fail-closed verification."""

import hashlib
import json
import struct
import zlib
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from installer.build_disc import QUALIFIED_MAPS, build_combined_playtest
from installer.cache_reader import SourceError

ROOT = Path(__file__).resolve().parents[1]


def _sha(data):
    return hashlib.sha256(data).hexdigest()


class HillBankTests(unittest.TestCase):
    def test_editions_and_fail_closed_checks(self):
        from installer.gameplay_ctf_flags import _hill_pack
        from tools.build_saturn_render_scene import validate_hill_bank
        import struct
        frames = [struct.pack(">16H", 0, c, *([0]*14)) + bytes([17]*384)
                  for c in (0x8111, 0x8222)]
        data = _hill_pack([frame*24 for frame in frames])
        validate_hill_bank(data, _sha(data))
        for address in (0, 7, 8, 12, 25, 2048, 12287, 12288, 21000, 22527):
            changed = bytearray(data)
            changed[address] ^= 1
            with self.assertRaises(SourceError):
                validate_hill_bank(changed, _sha(changed))
        with self.assertRaises(SourceError):
            validate_hill_bank(data, "0"*64)
        with self.assertRaises(SourceError):
            _hill_pack([frames[0]*24])
        empty = _hill_pack([bytes(9984), frames[1]*24])
        with self.assertRaises(SourceError):
            validate_hill_bank(empty, _sha(empty))


class BuildCombinedPlaytestTests(unittest.TestCase):
    def setUp(self):
        self.work = ROOT / ".private/build"
        self.work.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="build-disc-test-", dir=self.work)
        self.base = Path(self.temporary.name)
        self.assertTrue(self.base.absolute().is_relative_to(self.work.absolute()))

    def tearDown(self):
        self.assertTrue(self.base.absolute().is_relative_to(self.work.absolute()))
        self.temporary.cleanup()

    def _write_file(self, root, rel, payload):
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        data = payload if isinstance(payload, bytes) else json.dumps(payload, sort_keys=True).encode("utf-8")
        path.write_bytes(data)
        return path, _sha(data)

    def _build_cook(
        self,
        name,
        *,
        include_plasma=True,
        include_vehicles=True,
        include_vehicle_drive=True,
        include_weapon_effects=True,
        include_impact_materials=True,
        separate_impact_folder=False,
        tamper_vehicle_map_sha=False,
        tamper_muzzle_source_sha=False,
        objective_schema=None,
    ):
        assets = self.base / name
        assets.mkdir()
        reports = {}

        def add_manifest(rel, doc):
            _, digest = self._write_file(assets, rel, doc)
            reports[rel] = digest
            return digest

        map_build_sha = add_manifest("worlds/saturn-maps/MAP_BUILD.json", {"schema": "saturn-map-runtime-v1"})

        _, vm_sha = self._write_file(assets, "viewmodels/MATCHFP.HCF", b"matchfp-bytes")
        vm_manifest = {"schema": "saturn-gameplay-sprites-v3" if include_plasma else "saturn-gameplay-sprites-v2",
                       "file": "MATCHFP.HCF", "sha256": vm_sha}
        if include_plasma:
            _, plasma_sha = self._write_file(assets, "viewmodels/PLASMAFP.HCB", b"plasmafp-bytes")
            _, meter_sha = self._write_file(assets, "viewmodels/PLASMAMETER.hsp", b"plasmameter-bytes")
            vm_manifest["banded"] = {"file": "PLASMAFP.HCB", "sha256": plasma_sha}
            vm_manifest["plasma_meter_source"] = {"file": "PLASMAMETER.hsp", "sha256": meter_sha}
        add_manifest("viewmodels/MANIFEST.json", vm_manifest)

        _, sfx_sha = self._write_file(assets, "match-audio/MATCHSFX.HCA", b"matchsfx-bytes")
        add_manifest("match-audio/MANIFEST.json", {"schema": "saturn-gameplay-sfx-v7", "file": "MATCHSFX.HCA", "sha256": sfx_sha})

        _, vox_sha = self._write_file(assets, "multiplayer-audio/MATCHVOX.HCV", b"matchvox-bytes")
        import struct
        header = struct.pack(">4sIII", b"HCVA", 1, 19, 38)
        _, ann_sha = self._write_file(assets, "multiplayer-audio/MATCHANN.HVA", header)
        add_manifest("multiplayer-audio/MANIFEST.json", {
            "schema": "saturn-multiplayer-event-audio-v1",
            "resident": {"file": "MATCHVOX.HCV", "sha256": vox_sha},
            "stream": {"file": "MATCHANN.HVA", "sha256": ann_sha},
        })

        if objective_schema:
            _, flag_sha = self._write_file(assets, "ctf-flags/CTFFLAG.HCF", b"flag-bank")
            add_manifest("ctf-flags/MANIFEST.json", {
                "schema": objective_schema, "file": "CTFFLAG.HCF", "sha256": flag_sha,
            })

        _, act_sha = self._write_file(assets, "actor-colors/ACTORCOL.HCC", b"actorcol-bytes")
        _, ded_sha = self._write_file(assets, "actor-colors/ACTORDED.HCC", b"actorded-bytes")
        add_manifest("actor-colors/MANIFEST.json", {
            "schema": "saturn-actor-color-sprites-v1",
            "file": "ACTORCOL.HCC", "sha256": act_sha,
            "death": {"file": "ACTORDED.HCC", "sha256": ded_sha},
        })

        _, ret_sha = self._write_file(assets, "reticles/RETICLE.HUD", b"reticle-bytes")
        add_manifest("reticles/MANIFEST.json", {"schema": "saturn-reticles-v1", "file": "RETICLE.HUD", "sha256": ret_sha})

        _, ammo_sha = self._write_file(assets, "ammo-hud/AMMO.HUD", b"ammo-bytes")
        add_manifest("ammo-hud/MANIFEST.json", {"schema": "saturn-ammo-hud-v1", "file": "AMMO.HUD", "sha256": ammo_sha})

        _, rifle_sha = self._write_file(assets, "rifle-display/RIFLE.HUD", b"rifle-bytes")
        add_manifest("rifle-display/MANIFEST.json", {"schema": "saturn-rifle-display-v1", "file": "RIFLE.HUD", "sha256": rifle_sha})

        _, hud_sha = self._write_file(assets, "player-hud/PLAYER.HUD", b"player-hud-bytes")
        add_manifest("player-hud/MANIFEST.json", {"schema": "saturn-player-hud-v3", "file": "PLAYER.HUD", "sha256": hud_sha})

        if include_vehicles:
            _, veh_sha = self._write_file(assets, "vehicle-sprites/VEHICLES.HCS", b"vehicles-hcs-bytes")
            add_manifest("vehicle-sprites/MANIFEST.json", {
                "schema": "saturn-vehicle-sprites-v1",
                "file": "VEHICLES.HCS", "sha256": veh_sha,
            })
            add_manifest("vehicles/VEHICLE-SITES.json", {
                "schema": "saturn-vehicle-site-policy-v1",
                "runtime_manifest_sha256": "0" * 64 if tamper_vehicle_map_sha else map_build_sha,
                "maps": [],
            })
            if include_vehicle_drive:
                add_manifest("vehicles/WARTHOG-SOURCES.json", {
                    "schema": "saturn-warthog-sources-v1",
                    "variants": 1,
                })

        if include_weapon_effects:
            _, fx_sha = self._write_file(assets, "weapon-effects/WEAPON-FX.hsp", b"weapon-fx-bytes")
            add_manifest("weapon-effects/MANIFEST.json", {
                "schema": "saturn-weapon-effect-source-v1",
                "file": "WEAPON-FX.hsp", "sha256": fx_sha,
                "impact_materials": include_impact_materials,
            })
            _, muzzle_sha = self._write_file(assets, "muzzle/MUZZLE.hsp", b"muzzle-hsp-bytes")
            add_manifest("muzzle/MANIFEST.json", {
                "schema": "saturn-muzzle-viewport-spans-v1",
                "source_sha256": "f" * 64 if tamper_muzzle_source_sha else fx_sha,
                "sha256": muzzle_sha,
            })

        if separate_impact_folder:
            _, imp_sha = self._write_file(assets, "impact-effects/WEAPON-FX.hsp", b"impact-fx-bytes")
            add_manifest("impact-effects/MANIFEST.json", {
                "schema": "saturn-weapon-effect-source-v1",
                "file": "WEAPON-FX.hsp", "sha256": imp_sha,
            })

        rules_path, rules_sha = self._write_file(assets, "gameplay/gameplay_rules.h", b"// rules\n")
        grenade_path, grenade_sha = self._write_file(assets, "grenade-effects/GRENADE-FX.hsp", b"grenade-fx")

        game_data = {
            "schema": "saturn-game-data-v1",
            "status": "RUNTIME_INPUTS_PREPARED",
            "map_count": len(QUALIFIED_MAPS),
            "reports": reports,
        }
        _, expected = self._write_file(assets, "GAME_DATA.json", game_data)
        menu = {
            "maps": [
                {"index": i, "effects": (grenade_path, grenade_sha), "rules": (rules_path, rules_sha)}
                for i in QUALIFIED_MAPS
            ]
        }
        return assets, expected, menu

    def _run_build(self, assets, expected, menu, out_name, *, package_mismatch=False, **kwargs):
        captured = {}
        events = []

        def fake_build(*args, **build_kwargs):
            captured["args"] = args
            captured["kwargs"] = build_kwargs
            staging = Path(build_kwargs["output_dir"])
            staging.mkdir(parents=True, exist_ok=True)
            cue = b'FILE "scene.bin" BINARY\n'
            scene = b"saturn-scene-image"
            title = b"saturn-title-audio"
            (staging / "scene.cue").write_bytes(cue)
            (staging / "scene.bin").write_bytes(scene)
            (staging / "title.bin").write_bytes(title)
            return {
                "combined_maps": list(QUALIFIED_MAPS),
                "cue_sha256": _sha(cue),
                "bin_sha256": _sha(scene),
                "title_music_sha256": _sha(title),
            }

        def fake_package(cue_path, bin_path, kind):
            folder = Path(cue_path).parent
            return {
                "kind": kind,
                "files": [
                    {"name": "scene.cue", "sha256": _sha((folder / "scene.cue").read_bytes())},
                    {"name": "scene.bin", "sha256": "0" * 64 if package_mismatch else _sha((folder / "scene.bin").read_bytes())},
                    {"name": "title.bin", "sha256": _sha((folder / "title.bin").read_bytes())},
                ],
            }

        output = self.base / out_name
        with (
            patch("tools.build_saturn_render_scene.installed_frontend", return_value=menu),
            patch("tools.build_saturn_render_scene.build", side_effect=fake_build),
            patch("tools.deploy_sd.package", side_effect=fake_package),
        ):
            result = build_combined_playtest(
                assets=assets, expected=expected, output=output, progress=events.append, **kwargs
            )
        return result, captured, events

    def test_defaults_auto_enable_all_verified_features(self):
        assets, expected, menu = self._build_cook("full-cook")
        result, captured, events = self._run_build(assets, expected, menu, "full-disc")
        self.assertEqual(result["map_count"], 19)
        self.assertTrue((self.base / "full-disc" / "scene.cue").is_file())
        self.assertEqual(
            result["features"],
            {
                "player_hud": True,
                "weapon_effects": True,
                "impact_effects": True,
                "plasma": True,
                "vehicles": True,
                "vehicle_drive": True,
                "vehicle_hybrid": False,
                "teleporters": False,
                "skyboxes": False,
                "proj_fx": False,
                "shield_fx": False,
                "ctf_flags": False,
                "hill_fx": False,
                "all_weapons": True,
            },
        )
        kw = captured["kwargs"]
        self.assertIsNotNone(kw["plasma_pack"])
        self.assertIsNotNone(kw["meter_pack"])
        self.assertTrue(kw["charge_audio"])
        self.assertIsNotNone(kw["tracer_pack"])
        self.assertIsNotNone(kw["muzzle_pack"])
        self.assertIsNotNone(kw["impact_pack"])
        self.assertIsNotNone(kw["vehicle_assets"])
        self.assertIsNotNone(kw["vehicle_drive_report"])
        self.assertEqual(
            [e["stage"] for e in events],
            ["build-verify", "build-vehicles", "build-effects", "build-compile", "build-package"],
        )

    def test_explicit_false_overrides_disable_features_cleanly(self):
        assets, expected, menu = self._build_cook("override-cook")
        result, captured, _ = self._run_build(
            assets, expected, menu, "override-disc",
            plasma_enabled=False, vehicle_preview=False, vehicle_drive=None,
            weapon_effects_enabled=False, impact_effects_enabled=False,
        )
        self.assertEqual(
            result["features"],
            {
                "player_hud": True,
                "weapon_effects": False,
                "impact_effects": False,
                "plasma": False,
                "vehicles": False,
                "vehicle_drive": False,
                "vehicle_hybrid": False,
                "teleporters": False,
                "skyboxes": False,
                "proj_fx": False,
                "shield_fx": False,
                "ctf_flags": False,
                "hill_fx": False,
                "all_weapons": True,
            },
        )
        kw = captured["kwargs"]
        self.assertIsNone(kw["vehicle_assets"])
        self.assertIsNone(kw["vehicle_drive_report"])
        self.assertNotIn("plasma_pack", kw)
        self.assertNotIn("meter_pack", kw)
        self.assertNotIn("tracer_pack", kw)
        self.assertNotIn("muzzle_pack", kw)
        self.assertNotIn("impact_pack", kw)

    def test_partial_cook_auto_detects_available_features_only(self):
        assets, expected, menu = self._build_cook(
            "minimal-cook",
            include_plasma=False,
            include_vehicles=False,
            include_vehicle_drive=False,
            include_weapon_effects=False,
        )
        result, captured, _ = self._run_build(assets, expected, menu, "minimal-disc")
        self.assertEqual(
            result["features"],
            {
                "player_hud": True,
                "weapon_effects": False,
                "impact_effects": False,
                "plasma": False,
                "vehicles": False,
                "vehicle_drive": False,
                "vehicle_hybrid": False,
                "teleporters": False,
                "skyboxes": False,
                "proj_fx": False,
                "shield_fx": False,
                "ctf_flags": False,
                "hill_fx": False,
                "all_weapons": False,
            },
        )
        self.assertIsNone(captured["kwargs"]["vehicle_assets"])
        self.assertIsNone(captured["kwargs"]["vehicle_drive_report"])

        assets2, expected2, menu2 = self._build_cook(
            "veh-no-drive-cook",
            include_plasma=False,
            include_vehicles=True,
            include_vehicle_drive=False,
            include_weapon_effects=False,
        )
        result2, captured2, _ = self._run_build(assets2, expected2, menu2, "veh-no-drive-disc")
        self.assertTrue(result2["features"]["vehicles"])
        self.assertFalse(result2["features"]["vehicle_drive"])
        self.assertIsNotNone(captured2["kwargs"]["vehicle_assets"])
        self.assertIsNone(captured2["kwargs"]["vehicle_drive_report"])

    def test_explicit_true_or_conflicting_arguments_fail_closed(self):
        assets, expected, menu = self._build_cook(
            "strict-cook",
            include_plasma=False,
            include_vehicles=False,
            include_vehicle_drive=False,
            include_weapon_effects=False,
        )
        with self.assertRaises(SourceError) as err:
            self._run_build(assets, expected, menu, "bad-drive-1", vehicle_preview=False, vehicle_drive=True)
        self.assertEqual(err.exception.code, "INVALID_ARGUMENT")

        with self.assertRaises(SourceError) as err:
            self._run_build(assets, expected, menu, "bad-drive-2", vehicle_drive=True)
        self.assertEqual(err.exception.code, "INVALID_ARGUMENT")

        with self.assertRaises(SourceError) as err:
            self._run_build(assets, expected, menu, "bad-veh", vehicle_preview=True)
        self.assertEqual(err.exception.code, "MISSING_SOURCE")

        with self.assertRaises(SourceError) as err:
            self._run_build(assets, expected, menu, "bad-plasma", plasma_enabled=True)
        self.assertEqual(err.exception.code, "INTEGRITY")

    def test_stale_objectives_require_repreparation(self):
        for version in (1, 2, 3, 4):
            name = f"objectives-{version}"
            args = self._build_cook(name, objective_schema=f"saturn-ctf-flag-sprites-v{version}")
            if version < 4:
                with self.assertRaisesRegex(SourceError, "Prepare game assets again") as err:
                    self._run_build(*args, name + "-disc")
                self.assertEqual(err.exception.code, "MISSING_SOURCE")
            else:
                result, captured, _ = self._run_build(*args, name + "-disc")
                self.assertTrue(result["features"]["ctf_flags"])
                self.assertEqual(captured["kwargs"]["ctf_flags_sha"], _sha(b"flag-bank"))

    def test_integrity_and_package_mismatches_fail_closed(self):
        assets, expected, menu = self._build_cook("tampered-sites", tamper_vehicle_map_sha=True)
        with self.assertRaises(SourceError) as err:
            self._run_build(assets, expected, menu, "tampered-sites-disc")
        self.assertEqual(err.exception.code, "INTEGRITY")

        assets2, expected2, menu2 = self._build_cook("tampered-muzzle", tamper_muzzle_source_sha=True)
        with self.assertRaises(SourceError) as err:
            self._run_build(assets2, expected2, menu2, "tampered-muzzle-disc")
        self.assertEqual(err.exception.code, "INTEGRITY")

        assets3, expected3, menu3 = self._build_cook("missing-plasma-file")
        (assets3 / "viewmodels/PLASMAFP.HCB").unlink()
        with self.assertRaises(SourceError) as err:
            self._run_build(assets3, expected3, menu3, "missing-plasma-disc")
        self.assertEqual(err.exception.code, "MISSING_SOURCE")

        assets4, expected4, menu4 = self._build_cook("bad-package")
        with self.assertRaises(SourceError) as err:
            self._run_build(assets4, expected4, menu4, "bad-package-disc", package_mismatch=True)
        self.assertEqual(err.exception.code, "INTEGRITY")
        self.assertFalse((self.base / "bad-package-disc").exists())

class ObjectiveBankTests(unittest.TestCase):
    @staticmethod
    def _checksums(bank, index):
        entry = 1832 + index * 16
        start, size = struct.unpack_from(">2I", bank, entry)
        struct.pack_into(">2I", bank, entry + 8, zlib.crc32(bank[start:start + 2048]),
                         zlib.crc32(bank[start + 2048:start + size]))

    def _bank(self):
        bank = bytearray((25 + 8 * 6) * 2048)
        struct.pack_into(">4sIII", bank, 0, b"HCFL", 4, 24, len(bank))
        for edition in range(2):
            struct.pack_into(">I", bank, 1824 + 4 * edition, zlib.crc32(bytes(400)))
        for index in range(24):
            geometry = (48, 80, 260, 32) if index % 12 >= 6 else (65536, 65536, 32768, 65536)
            start = (index + 1) * 2048
            struct.pack_into(">4H4i3I", bank, 16 + index * 36, *divmod(index, 12),
                             8, 8, *geometry, start, 128,
                             zlib.crc32(bank[start:start + 128]))
        for index in range(8):
            start = (25 + index * 6) * 2048
            struct.pack_into(">2I", bank, 1832 + index * 16, start, 6 * 2048)
            fp_count = 64 if index == 0 else 20
            struct.pack_into(">4s14H", bank, start, b"SWG1", index, fp_count, 6, 7, 16, 4,
                             5, 24, 32, 5, 9600 + 7 * 40, 0, 0, 0)
            struct.pack_into(">Q", bank, start + 144, 1 << (fp_count - 1))
            struct.pack_into(">5H", bank, start + 160, 1, 4, 7, 11, 15)
            for tile in range(25):
                struct.pack_into(">6h", bank, start + 176 + tile * 12, -512, 768, 256, 0, 0, -256)
            for sample in range(7):
                offset = 9600 + sample * 40
                y = (112 if index & 1 else 224) - 64
                struct.pack_into(">8H", bank, start + 32 + sample * 16,
                                 1 + 3 * sample, offset // 8, 8, 2, 200, y, 120, 64)
                struct.pack_into(">16H8s", bank, start + 2048 + offset, 0, *([0x8001] * 15), bytes([17] * 8))
            self._checksums(bank, index)
        return bank

    def test_two_editions_reject_corrupt_or_crossed_objectives(self):
        from tools.build_saturn_render_scene import validate_objective_bank
        bank = self._bank()
        validate_objective_bank(bank)
        for offset in (7, 11, 16, 16 + 2 * 36 + 3, 16 + 5 * 36 + 27, 1024, 1828, 16 + 9 * 36 + 23,
                       24 * 2048, 1832, 1836, 1840, 1844, 1960, 2047, 25 * 2048, 26 * 2048, -1):
            changed = bank.copy()
            changed[offset] ^= 1
            with self.assertRaises(SourceError):
                validate_objective_bank(changed)
        with self.assertRaises(SourceError):
            validate_objective_bank(bank[:-1])

    def test_swing_integrity_after_recalculating_checksums(self):
        from tools.build_saturn_render_scene import validate_objective_bank
        bank = self._bank()
        start = 31 * 2048  # First split-screen block.
        for offset, value in (
            (0, 0), (4, 2), (6, 65), (8, 20), (10, 6), (12, 4), (14, 16), (16, 6),
            (18, 23), (20, 16), (22, 4), (24, 9879), (26, 1),
            (32, 4), (34, 1199), (36, 168), (36, 9), (38, 3), (38, 130), (40, 201),
            (42, 49), (44, 0), (46, 0), (128, 20), (144, 1), (152, 1),
            (162, 1), (168, 16), (170, 1), (176, -513), (178, 769), (180, -257),
            (474, 257), (476, 1), (2046, 1), (2048 + 9600, 1), (2048 + 9630, 0),
            (2048 + 9880, 1),
        ):
            with self.subTest(offset=offset, value=value):
                changed = bank.copy()
                struct.pack_into(">h", changed, start + offset, value)
                self._checksums(changed, 1)
                with self.assertRaises(SourceError):
                    validate_objective_bank(changed)
        texels = start + 2048 + 9600 + 32
        bank[texels:texels + 8] = bytes(8)
        self._checksums(bank, 1)
        with self.assertRaises(SourceError):
            validate_objective_bank(bank)

    def test_not_enough_swing_data_and_trailing_sector(self):
        from tools.build_saturn_render_scene import validate_objective_bank
        bank = self._bank()
        for changed in (bank[:25 * 2048], bank[:-2048], bank + bytes(2048)):
            struct.pack_into(">I", changed, 12, len(changed))
            with self.assertRaises(SourceError):
                validate_objective_bank(changed)


if __name__ == "__main__":
    unittest.main()

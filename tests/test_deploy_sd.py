"""Exercise staged replacement and refusal boundaries on a private local fixture."""
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("deploy_sd", ROOT / "tools/deploy_sd.py")
DEPLOY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DEPLOY)


class DeploymentTests(unittest.TestCase):
    def setUp(self):
        work = ROOT / ".private/build"
        work.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="deploy-test-", dir=work)
        self.base = Path(self.temporary.name)
        self.base.resolve(strict=True).relative_to(work.resolve(strict=True))
        self.volume = self.base / "volume"
        (self.volume / "SAROO/ISO").mkdir(parents=True)
        (self.volume / "SAROO/saroocfg.txt").write_text("unchanged", encoding="ascii")
        source = self.base / "source"
        source.mkdir()
        self.cue, self.binary = source / "proof.cue", source / "proof.bin"
        self.cue.write_text('FILE "proof.bin" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n', encoding="ascii")
        data = bytearray(2048)
        data[:16] = b"SEGA SEGASATURN "
        data[32:40] = b"HCESAT01"
        self.binary.write_bytes(data)

    def tearDown(self):
        self.base.resolve(strict=True).relative_to((ROOT / ".private/build").resolve(strict=True))
        self.temporary.cleanup()

    def test_first_copy_and_previous_build_backup(self):
        original_guards = DEPLOY.guard_hashes(self.volume)
        first = DEPLOY.package(self.cue, self.binary)
        initial = DEPLOY.stage_build(self.volume, self.cue, self.binary, first, "generation-1")
        self.assertIsNone(initial["backup"])
        self.binary.write_bytes(self.binary.read_bytes() + bytes(2048))
        second = DEPLOY.package(self.cue, self.binary)
        result = DEPLOY.stage_build(self.volume, self.cue, self.binary, second, "generation-2")
        old = self.volume / result["backup"]
        DEPLOY.check_files(old, first)
        DEPLOY.check_files(self.volume / result["target"], second)
        self.assertEqual(original_guards, DEPLOY.guard_hashes(self.volume))

    def test_unknown_existing_target_refused(self):
        target = self.volume / "SAROO/ISO/HALO_CE_SATURN"
        target.mkdir()
        sentinel = target / "keep.txt"
        sentinel.write_text("keep", encoding="ascii")
        with self.assertRaises(ValueError):
            DEPLOY.stage_build(self.volume, self.cue, self.binary,
                               DEPLOY.package(self.cue, self.binary), "refused")
        self.assertEqual("keep", sentinel.read_text(encoding="ascii"))
        self.assertFalse((self.volume / "SAROO/BUILD_STAGING").exists())

    def test_audio_variant_rejects_other_products_and_retains_prior_audio(self):
        with self.assertRaises(ValueError):DEPLOY.package(self.cue,self.binary,"audio")
        data=bytearray(self.binary.read_bytes());data[32:40]=b"HCESAT03"
        self.binary.write_bytes(data)
        package=DEPLOY.package(self.cue,self.binary,"audio")
        first=DEPLOY.stage_build(self.volume,self.cue,self.binary,package,"audio-1")
        self.assertEqual(first["target"],"SAROO/ISO/HCE_PC_SATURN_AUDIO")
        self.binary.write_bytes(self.binary.read_bytes()+bytes(2048))
        next_package=DEPLOY.package(self.cue,self.binary,"audio")
        second=DEPLOY.stage_build(self.volume,self.cue,self.binary,next_package,"audio-2")
        DEPLOY.check_files(self.volume/second["backup"],package)
        DEPLOY.check_files(self.volume/second["target"],next_package)

    def test_menu_variant_has_its_own_product_and_namespace(self):
        with self.assertRaises(ValueError):DEPLOY.package(self.cue,self.binary,"menu")
        data=bytearray(self.binary.read_bytes());data[32:40]=b"HCESAT04";self.binary.write_bytes(data)
        with self.assertRaises(ValueError):DEPLOY.package(self.cue,self.binary,"audio")
        package=DEPLOY.package(self.cue,self.binary,"menu")
        result=DEPLOY.stage_build(self.volume,self.cue,self.binary,package,"menu-1")
        self.assertEqual(result["target"],"SAROO/ISO/HCE_PC_SATURN_MENU")
        self.assertFalse((self.volume/"SAROO/ISO/HCE_PC_SATURN_AUDIO").exists())
        DEPLOY.check_files(self.volume/result["target"],package)

    def test_interaction_variant_rejects_every_other_product(self):
        with self.assertRaises(ValueError):
            DEPLOY.package(self.cue, self.binary, "interaction")
        data = bytearray(self.binary.read_bytes())
        data[32:40] = b"HCESAT05"
        self.binary.write_bytes(data)
        for variant in ("main", "input", "audio", "menu", "navigation"):
            with self.assertRaises(ValueError):
                DEPLOY.package(self.cue, self.binary, variant)
        package = DEPLOY.package(self.cue, self.binary, "interaction")
        result = DEPLOY.stage_build(self.volume, self.cue, self.binary, package, "interaction-1")
        self.assertEqual(result["target"], "SAROO/ISO/HCE_PC_SATURN_INTERACTION")
        DEPLOY.check_files(self.volume / result["target"], package)

    def test_navigation_backup_and_cross_product_refusal(self):
        guards = DEPLOY.guard_hashes(self.volume)
        for variant, build in DEPLOY.BUILDS.items():
            data = bytearray(self.binary.read_bytes())
            data[32:40] = build["product"]
            self.binary.write_bytes(data)
            if variant != "navigation":
                with self.assertRaises(ValueError):
                    DEPLOY.package(self.cue, self.binary, "navigation")
        data = bytearray(self.binary.read_bytes())
        data[32:40] = b"HCESAT06"
        self.binary.write_bytes(data)
        first = DEPLOY.package(self.cue, self.binary, "navigation")
        for variant in DEPLOY.BUILDS:
            if variant != "navigation":
                with self.assertRaises(ValueError):
                    DEPLOY.package(self.cue, self.binary, variant)
        DEPLOY.stage_build(self.volume, self.cue, self.binary, first, "navigation-1")
        self.binary.write_bytes(self.binary.read_bytes() + bytes(2048))
        current = DEPLOY.package(self.cue, self.binary, "navigation")
        result = DEPLOY.stage_build(self.volume, self.cue, self.binary, current, "navigation-2")
        self.assertEqual(result["target"], "SAROO/ISO/HCE_PC_SATURN_NAVIGATION")
        DEPLOY.check_files(self.volume / result["backup"], first)
        DEPLOY.check_files(self.volume / result["target"], current)
        self.assertEqual(guards, DEPLOY.guard_hashes(self.volume))

    def test_malformed_or_foreign_package_refused(self):
        self.cue.write_text('FILE "../outside.bin" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n', encoding="ascii")
        with self.assertRaises(ValueError):
            DEPLOY.package(self.cue, self.binary)
        self.cue.write_text('FILE "proof.bin" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n', encoding="ascii")
        data = bytearray(self.binary.read_bytes())
        data[32:40] = b"OTHER001"
        self.binary.write_bytes(data)
        with self.assertRaises(ValueError):
            DEPLOY.package(self.cue, self.binary)

    def test_source_changes_do_not_replace_current_build(self):
        first = DEPLOY.package(self.cue, self.binary)
        DEPLOY.stage_build(self.volume, self.cue, self.binary, first, "current")
        data = bytearray(self.binary.read_bytes())
        data[-1] = 1
        self.binary.write_bytes(data)
        with self.assertRaises(ValueError):
            DEPLOY.stage_build(self.volume, self.cue, self.binary, first, "changed")
        DEPLOY.check_files(self.volume / "SAROO/ISO/HALO_CE_SATURN", first)

    def test_input_variant_is_separate_and_rejects_cross_product_images(self):
        main = DEPLOY.package(self.cue, self.binary)
        DEPLOY.stage_build(self.volume, self.cue, self.binary, main, "main")
        with self.assertRaises(ValueError):
            DEPLOY.stage_build(self.volume, self.cue, self.binary,
                               {**main, "project": "halo-ce-saturn-input"}, "cross-product")
        with self.assertRaises(ValueError):
            DEPLOY.package(self.cue, self.binary, "input")
        data = bytearray(self.binary.read_bytes())
        data[32:40] = b"HCESAT02"
        self.binary.write_bytes(data)
        with self.assertRaises(ValueError):
            DEPLOY.package(self.cue, self.binary)
        inputs = DEPLOY.package(self.cue, self.binary, "input")
        result = DEPLOY.stage_build(self.volume, self.cue, self.binary, inputs, "input")
        self.assertEqual(result["target"], "SAROO/ISO/HALO_CE_SATURN_INPUT")
        DEPLOY.check_files(self.volume / "SAROO/ISO/HALO_CE_SATURN", main)
        DEPLOY.check_files(self.volume / result["target"], inputs)
        with self.assertRaises(ValueError):
            DEPLOY.stage_build(self.volume, self.cue, self.binary, {**inputs, "project": "foreign"}, "refuse")


if __name__ == "__main__":
    unittest.main()

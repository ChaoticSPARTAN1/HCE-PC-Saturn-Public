import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from installer.cache_reader import Cancelled, SourceError
from installer.identify import check_game_files
from installer.source_catalog import REQUIRED
from test_cache_reader import cache_bytes, resource_bytes
from test_xiso import disc_fixture

ROOT = Path(__file__).resolve().parents[1]


class IdentificationRunTests(unittest.TestCase):
    def setUp(self):
        self.work = ROOT / ".private/build"
        self.work.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="identify-test-", dir=self.work)
        self.base = Path(self.temporary.name)
        self.base.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.pc, self.xbox = self.base / "pc", self.base / "xbox"
        self.pc.mkdir()
        self.xbox.mkdir()
        for name, edition in REQUIRED:
            path = (self.xbox if edition == "xbox" else self.pc) / (name + ".map")
            if name in ("sounds", "bitmaps"):
                payload = resource_bytes(1 if name == "bitmaps" else 2)
            else:
                payload = cache_bytes(name, 5 if edition == "xbox" else 7,
                                      2 if name == "ui" else 0 if name == "a50" else 1)
            path.write_bytes(payload)
        self.image = self.base / "original.iso"
        self.image.write_bytes(disc_fixture()[0])

    def tearDown(self):
        self.base.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.temporary.cleanup()

    def test_disc_check_binds_all_xbox_cache_rows_and_persists_report(self):
        output = self.base / "disc-run"
        result = check_game_files(xbox_input=self.image, pc_maps=self.pc, output=output)
        self.assertTrue(result["identification_complete"])
        self.assertFalse(result["conversion_ready"])
        xbox = [row for row in result["sources"] if row["origin"] == "xbox"]
        self.assertEqual(len(xbox), 14)
        image_hash = hashlib.sha256(self.image.read_bytes()).hexdigest()
        for row in xbox:
            self.assertEqual(row["lineage"]["image_sha256"], image_hash)
            self.assertEqual(row["lineage"]["cache_sha256"], row["sha256"])
            self.assertEqual(row["hash_identity"], "matched-expectation")
        saved = json.loads((output / "catalogue.json").read_text())
        self.assertEqual(result, saved)
        self.assertEqual(len(saved["source_check_recipe"]["tools"]), 4)

    def test_folder_check_cannot_claim_disc_lineage(self):
        result = check_game_files(xbox_input=self.xbox, pc_maps=self.pc, output=self.base / "folder-run")
        self.assertTrue(result["identification_complete"])
        self.assertNotIn("extraction_manifest_sha256", result)
        self.assertTrue(all(isinstance(row["lineage"], str) for row in result["sources"]))

    def test_cancel_during_extract_leaves_no_completed_catalogue(self):
        output = self.base / "cancel-run"
        stopped = False

        def progress(event):
            nonlocal stopped
            if event.get("stage") == "extract-disc":
                stopped = True

        with self.assertRaises(Cancelled):
            check_game_files(xbox_input=self.image, pc_maps=self.pc, output=output,
                             cancel=lambda: stopped, progress=progress)
        self.assertFalse((output / "catalogue.json").exists())
        self.assertFalse((output / "xbox-maps/EXTRACTION.json").exists())

    def test_mismatch_and_missing_pc_fail_or_report_incomplete(self):
        output = self.base / "mismatch-run"
        with self.assertRaises(SourceError):
            check_game_files(xbox_input=self.image, pc_maps=self.pc, output=output,
                             expected_hashes={"xbox:beavercreek": "0" * 64})
        self.assertFalse((output / "catalogue.json").exists())
        (self.pc / "sounds.map").unlink()
        result = check_game_files(xbox_input=self.xbox, pc_maps=self.pc, output=self.base / "incomplete-run")
        self.assertFalse(result["identification_complete"])
        self.assertFalse(result["conversion_ready"])
        with self.assertRaises(SourceError):
            check_game_files(xbox_input=self.xbox, pc_maps=self.pc, output=self.base / "incomplete-run")


if __name__ == "__main__":
    unittest.main()

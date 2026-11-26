import hashlib
from pathlib import Path
import tempfile
import unittest

from installer.cache_reader import Cancelled
from installer.source_catalog import MAPS, REQUIRED, SourceLimits, audit_sources
from test_cache_reader import cache_bytes, resource_bytes


class SourceCatalogueTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.xbox = self.root / "xbox"
        self.pc = self.root / "pc"
        self.normalized = self.root / "normalized"
        for folder in (self.xbox, self.pc, self.normalized):
            folder.mkdir()
        for name, edition in REQUIRED:
            path = (self.xbox if edition == "xbox" else self.pc) / (name + ".map")
            if name in ("sounds", "bitmaps"):
                payload = resource_bytes(1 if name == "bitmaps" else 2)
            else:
                payload = cache_bytes(name, 5 if edition == "xbox" else 7, 2 if name == "ui" else 0 if name == "a50" else 1)
            path.write_bytes(payload)
        for name, edition in MAPS:
            if edition == "pc":
                (self.normalized / (name + ".map")).write_bytes(cache_bytes(name))

    def tearDown(self):
        self.temporary.cleanup()

    def audit(self, **kwargs):
        return audit_sources(xbox_maps=self.xbox, pc_maps=self.pc, limits=SourceLimits(), **kwargs)

    def test_complete_inventory_remains_conversion_unready(self):
        result = self.audit()
        self.assertEqual(len(MAPS), 19)
        self.assertEqual(len(result["sources"]), 24)
        self.assertTrue(result["identification_complete"])
        self.assertFalse(result["conversion_ready"])

    def test_missing_resource_is_not_silently_substituted(self):
        (self.pc / "sounds.map").unlink()
        result = self.audit()
        self.assertFalse(result["identification_complete"])
        self.assertEqual(next(r for r in result["sources"] if r["key"] == "pc:sounds")["status"], "MISSING_SOURCE")

    def test_wrong_edition_and_mismatched_expected_hash(self):
        (self.xbox / "beavercreek.map").write_bytes(cache_bytes("beavercreek", 7))
        result = self.audit(expected_hashes={"pc:ui": "0" * 64})
        statuses = {r["key"]: r["status"] for r in result["sources"]}
        self.assertEqual(statuses["xbox:beavercreek"], "UNSUPPORTED_EDITION")
        self.assertEqual(statuses["pc:ui"], "INTEGRITY")

    def test_derived_lineage_is_explicit_and_hash_bound(self):
        result = self.audit(normalized_maps=self.normalized)
        derived = [r for r in result["sources"] if r["origin"] == "normalized-pc"]
        self.assertEqual(len(derived), 6)
        self.assertTrue(all(r["status"] == "DERIVED_UNVERIFIED" for r in derived))
        digest = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
        lineage = {"dangercanyon": {"source_sha256": digest(self.pc / "dangercanyon.map"),
                                   "output_sha256": digest(self.normalized / "dangercanyon.map"),
                                   "tool_sha256": "1" * 64, "recipe_sha256": "2" * 64}}
        result = self.audit(normalized_maps=self.normalized, normalized_lineage=lineage)
        row = next(r for r in result["sources"] if r["key"] == "normalized-pc:dangercanyon")
        self.assertEqual(row["status"], "DERIVED_BOUND")
        self.assertEqual(row["origin"], "normalized-pc")

    def test_total_budget_and_cancellation(self):
        result = audit_sources(xbox_maps=self.xbox, pc_maps=self.pc, limits=SourceLimits(total_input_bytes=1))
        self.assertFalse(result["identification_complete"])
        self.assertTrue(all(r["status"] == "CAPACITY" for r in result["sources"]))
        with self.assertRaises(Cancelled):
            self.audit(cancel=lambda: True)


if __name__ == "__main__":
    unittest.main()

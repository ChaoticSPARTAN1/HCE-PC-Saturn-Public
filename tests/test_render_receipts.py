"""Disc preparation must preserve the shared world and material receipt chain."""
import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from installer.cache_reader import SourceError
from tools.build_saturn_render_scene import _verify_render_receipts


class RenderReceiptTests(unittest.TestCase):
    def setUp(self):
        work = Path(__file__).resolve().parents[1] / ".private/build"
        work.mkdir(parents=True, exist_ok=True)
        temp = tempfile.TemporaryDirectory(dir=work)
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def _write(self, name, schema, **values):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        data = json.dumps({"schema": schema, **values}).encode()
        path.write_bytes(data)
        return hashlib.sha256(data).hexdigest()

    def _reports(self, linked=True):
        reports = {}
        source, materials = {}, {}
        if linked:
            source["source_build_sha256"] = self._write("worlds/SOURCE_BUILD.json", "world-source-build-v1")
            digest = self._write("render/MATERIAL_INPUTS.json", "saturn-environment-material-inputs-v1")
            reports["render/MATERIAL_INPUTS.json"] = materials["material_inputs_sha256"] = digest
        maps = self._write("worlds/saturn-maps/MAP_BUILD.json", "saturn-map-runtime-v1", **source)
        reports["worlds/saturn-maps/MAP_BUILD.json"] = maps
        reports["render/RENDER_BUILD.json"] = self._write(
            "render/RENDER_BUILD.json", "saturn-render-runtime-v1", map_build_sha256=maps, **source, **materials)
        return reports

    def test_indirect_links_and_legacy_inventory(self):
        _verify_render_receipts(self.root, self._reports(linked=False))
        _verify_render_receipts(self.root, self._reports())

    def test_changed_shared_inputs_rejected(self):
        for name in ("worlds/SOURCE_BUILD.json", "render/MATERIAL_INPUTS.json"):
            with self.subTest(name=name):
                reports = self._reports()
                with (self.root / name).open("ab") as file:
                    file.write(b" ")
                with self.assertRaisesRegex(SourceError, "differs from its receipt"):
                    _verify_render_receipts(self.root, reports)

    def test_conflicting_nested_and_direct_links_rejected(self):
        for name in ("worlds/SOURCE_BUILD.json", "render/MATERIAL_INPUTS.json"):
            with self.subTest(name=name):
                reports = self._reports()
                reports[name] = "0" * 64
                with self.assertRaisesRegex(SourceError, "Conflicting render input"):
                    _verify_render_receipts(self.root, reports)

    def test_render_bound_to_wrong_map_build_rejected(self):
        reports = self._reports()
        reports["render/RENDER_BUILD.json"] = self._write(
            "render/RENDER_BUILD.json", "saturn-render-runtime-v1", map_build_sha256="0" * 64)
        with self.assertRaisesRegex(SourceError, "render and map receipts disagree"):
            _verify_render_receipts(self.root, reports)

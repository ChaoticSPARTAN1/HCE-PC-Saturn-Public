"""Transaction checks with synthetic producers; real source tests stay private."""
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import tempfile
import types
import unittest
from unittest.mock import patch

from installer.build_sources import SourceBuildLimits, build_source_data
from installer.cache_reader import Cancelled, SourceError
from installer.source_catalog import REQUIRED
from installer.source_pack import SourcePack


class SourceBuildTransactionTests(unittest.TestCase):
    def setUp(self):
        self.work=Path(__file__).resolve().parents[1]/".private/build"
        self.work.mkdir(parents=True,exist_ok=True)
        self.temporary=tempfile.TemporaryDirectory(prefix="source-build-",dir=self.work)
        self.base=Path(self.temporary.name)
        self.base.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        rows=[]
        for name,edition in REQUIRED:
            folder=self.base/edition
            folder.mkdir(exist_ok=True)
            path=folder/(name+".map")
            path.write_bytes((edition+":"+name).encode())
            rows.append({"key":edition+":"+name,"status":"IDENTIFIED","path":str(path),
                         "sha256":hashlib.sha256(path.read_bytes()).hexdigest()})
        self.catalogue={"schema":"source-catalogue-v1","identification_complete":True,"sources":rows}
        self.args={"catalogue":self.catalogue,"output":self.base/"converted","layout_reader":"unused",
                   "definitions_root":"unused","layout_manifest":"unused","palette_path":"unused"}
        self.stack=ExitStack()
        self.stack.enter_context(patch("installer.build_sources.load_layouts",return_value=types.SimpleNamespace(
            reader_sha256="1"*64,source_manifest_sha256="2"*64)))
        self.stack.enter_context(patch("installer.build_sources.load_palette",return_value=bytes(1024)))
        def reader(path,**kwargs):
            if kwargs.get("cancel"):
                kwargs["cancel"]()
            path=Path(path)
            return types.SimpleNamespace(path=path,sha256=hashlib.sha256(path.read_bytes()).hexdigest(),
                                         header={"name":path.stem,"kind":1})
        for key in ("CacheReader","PcCacheReader"):
            self.stack.enter_context(patch("installer.build_sources."+key,side_effect=reader))
        for key in ("extract_world","extract_pc_world"):
            self.stack.enter_context(patch("installer.build_sources."+key,side_effect=lambda r,*a,**k:{"source":r.sha256}))
        def producer(r,*args,**kwargs):
            return SourcePack({"schema":"source-pack-v1","source_sha256":r.sha256,"target_ready":False,
                               "counts":{"synthetic":1}},(("mesh.bin",b"fixture"),))
        for key in ("prepare_world_pack","prepare_pc_world_pack"):
            self.stack.enter_context(patch("installer.build_sources."+key,side_effect=producer))

    def tearDown(self):
        self.stack.close()
        self.base.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.temporary.cleanup()

    def test_complete_transaction_promotes_source_only_marker(self):
        result=build_source_data(**self.args)
        self.assertEqual(result["map_count"],19)
        self.assertFalse(result["game_ready"])
        self.assertEqual(result,json.loads((self.args["output"]/"SOURCE_BUILD.json").read_text()))
        self.assertEqual(len(list((self.args["output"]/"worlds").glob("*.hcsw"))),19)
        self.assertFalse((self.base/"converted.partial").exists())
        with self.assertRaises(SourceError):
            build_source_data(**self.args)

    def test_cancellation_after_first_pack_never_promotes_partial_data(self):
        stopped=False
        def progress(event):
            nonlocal stopped
            if event.get("maps_done")==1:
                stopped=True
        with self.assertRaises(Cancelled):
            build_source_data(**self.args,cancel=lambda:stopped,progress=progress)
        self.assertFalse(self.args["output"].exists())
        self.assertFalse((self.base/"converted.partial/SOURCE_BUILD.json").exists())
        self.assertTrue((self.base/"converted.partial/worlds/beavercreek.hcsw").is_file())

    def test_incomplete_changed_sources_and_output_budget_fail_closed(self):
        self.catalogue["identification_complete"]=False
        with self.assertRaises(SourceError):
            build_source_data(**self.args)
        self.assertFalse(self.args["output"].exists())
        self.catalogue["identification_complete"]=True
        path=Path(self.catalogue["sources"][0]["path"])
        original=path.read_bytes()
        path.write_bytes(original+b"changed")
        with self.assertRaises(SourceError):
            build_source_data(**(self.args|{"output":self.base/"changed"}))
        self.assertFalse((self.base/"changed").exists())
        self.assertFalse((self.base/"changed.partial/SOURCE_BUILD.json").exists())
        path.write_bytes(original)
        with self.assertRaises(SourceError):
            build_source_data(**self.args,limits=SourceBuildLimits(total_output_bytes=64))
        self.assertFalse(self.args["output"].exists())
        self.assertFalse((self.base/"converted.partial/SOURCE_BUILD.json").exists())


if __name__=="__main__":
    unittest.main()

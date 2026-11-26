import copy
import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from installer.cache_reader import CacheReader, SourceError
from installer.provenance import xbox_extraction_lineage
from installer.xiso import XBOX_CACHES


class ExtractionBindingTests(unittest.TestCase):
    def setUp(self):
        self.work=Path(__file__).resolve().parents[1]/".private/build"
        self.work.mkdir(parents=True,exist_ok=True)
        self.temporary=tempfile.TemporaryDirectory(prefix="provenance-",dir=self.work)
        self.root=Path(self.temporary.name)
        self.root.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.reader=object.__new__(CacheReader)
        self.reader.header={"version":5,"name":"beavercreek"}
        self.reader.path=self.root/"beavercreek.map"
        self.reader.path.write_bytes(b"fixture")
        self.reader.sha256=hashlib.sha256(b"fixture").hexdigest()
        self.manifest={"schema":"owned-xbox-extraction-v1","status":"VERIFIED_EXTRACTION",
                       "image_bytes":100000,"image_sha256":"1"*64,"extractor_sha256":"2"*64,
                       "partition_offset":0,"files":[{"output":name,"path":"maps/"+name,
                           "offset":index*1000,"bytes":7,"sha256":self.reader.sha256}
                           for index,name in enumerate(XBOX_CACHES)]}
        self.path=self.root/"EXTRACTION.json"

    def tearDown(self):
        self.root.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.temporary.cleanup()

    def write(self,manifest=None):
        self.path.write_text(json.dumps(manifest or self.manifest))

    def test_explicit_hash_bound_receipt_retains_original_image_extent(self):
        self.write()
        digest=hashlib.sha256(self.path.read_bytes()).hexdigest()
        result=xbox_extraction_lineage(self.reader,self.path,expected_manifest_sha256=digest)
        self.assertEqual(result["cache"]["sha256"],self.reader.sha256)
        self.assertEqual(result["extraction_receipt_sha256"],digest)
        self.assertEqual(result["iso_sha256"],"1"*64)
        with self.assertRaises(SourceError):
            xbox_extraction_lineage(self.reader,self.path,expected_manifest_sha256="0"*64)

    def test_cache_hash_missing_members_duplicate_and_unsafe_extent_refused(self):
        for change in (lambda m:m["files"].pop(),
                       lambda m:m["files"].__setitem__(1,copy.deepcopy(m["files"][0])),
                       lambda m:m["files"][0].__setitem__("sha256","0"*64),
                       lambda m:m["files"][0].__setitem__("path","../beavercreek.map"),
                       lambda m:m["files"][0].__setitem__("bytes",100001),
                       lambda m:m["files"][1].__setitem__("offset",1)):
            manifest=copy.deepcopy(self.manifest)
            change(manifest)
            self.write(manifest)
            with self.assertRaises(SourceError):
                xbox_extraction_lineage(self.reader,self.path)


if __name__=="__main__":
    unittest.main()

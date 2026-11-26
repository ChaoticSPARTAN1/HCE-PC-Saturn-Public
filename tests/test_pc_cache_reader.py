import hashlib
from pathlib import Path
import struct
import tempfile
import unittest

from installer.cache_reader import Cancelled, ReadLimits, SourceError
from installer.pc_cache_reader import PcCacheReader
from test_cache_reader import cache_bytes

BASE = PcCacheReader.TAG_BASE


def pc_cache_bytes():
    data = bytearray(cache_bytes(version=7))
    data[2048:2304] = bytes(256)
    struct.pack_into("<4I", data, 2048, BASE + 40, 0x10000, 0, 2)
    data[2084:2088] = b"sgat"
    for index, (group, datum, name_at, address) in enumerate([
        (0x73636e72, 0x10000, 120, BASE + 256),
        (0x6269746d, 0x20001, 160, BASE + 1800)]):
        struct.pack_into("<8I", data, 2088 + index * 32, group, 0xffffffff, 0xffffffff,
                         datum, BASE + name_at, address, 0, 0)
    data[2168:2188] = b"levels\\test\\fixture\0"
    data[2208:2224] = b"bitmaps\\fixture\0"
    return data


class PcReaderTests(unittest.TestCase):
    def setUp(self):
        self.work = Path(__file__).resolve().parents[1] / ".private/build"
        self.work.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="pc-cache-", dir=self.work)
        Path(self.temporary.name).resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.path = Path(self.temporary.name) / "fixture.map"
        self.data = pc_cache_bytes()
        self.path.write_bytes(self.data)

    def tearDown(self):
        Path(self.temporary.name).resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.temporary.cleanup()

    def test_identity_virtual_bounds_and_stale_generation(self):
        reader = PcCacheReader(self.path, limits=ReadLimits())
        self.assertEqual(reader.sha256, hashlib.sha256(self.data).hexdigest())
        self.assertEqual(reader.scenario.name, "levels\\test\\fixture")
        self.assertEqual(reader.load_bsps(), [])
        for address, size in ((BASE - 1, 1), (BASE + 2047, 2), (BASE, -1)):
            with self.assertRaises(SourceError):
                reader.read(address, size)
        with self.assertRaises(SourceError):
            reader.tag(0x30001)

    def test_wrong_edition_table_signature_and_external_tags(self):
        for at, payload in ((64, b"unsupported\0"), (2084, b"bad!"),
                            (2088 + 24, struct.pack("<I", 1)),
                            (2048, struct.pack("<I", BASE + 39))):
            self.path.write_bytes(pc_cache_bytes())
            with self.path.open("r+b") as stream:
                stream.seek(at)
                stream.write(payload)
            with self.assertRaises(SourceError):
                PcCacheReader(self.path, limits=ReadLimits())

    def test_limits_and_cancellation(self):
        with self.assertRaises(SourceError):
            PcCacheReader(self.path, limits=ReadLimits(input_bytes=2048))
        with self.assertRaises(Cancelled):
            PcCacheReader(self.path, limits=ReadLimits(), cancel=lambda: True)


if __name__ == "__main__":
    unittest.main()

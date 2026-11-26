from pathlib import Path
import struct
import tempfile
import types
import unittest

from installer.cache_reader import Cancelled, ReadLimits, SourceError, Tag
from installer.pc_cache_reader import PcCacheReader
from installer.source_bitmaps import PixelLimits
from installer.source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records, pc_image_layout


def resource_bytes(payload, name="bitmap_fixture_0"):
    paths = 16 + len(payload)
    names = name.encode("ascii") + b"\0"
    index = paths + len(names)
    return struct.pack("<4I", 1, paths, index, 1) + payload + names + struct.pack("<3I", 0, len(payload), 16)


def bitmap_fixture(width=1, height=1, fmt=0, mipmaps=0, kind=0, size=1, external=True):
    base = PcCacheReader.TAG_BASE
    reader = object.__new__(PcCacheReader)
    reader.data = bytearray(8192)
    reader.regions = [(base, 2048, 4096)]
    reader.limits = ReadLimits()
    reader.header = {"tag_offset": 2048, "tag_bytes": 4096}
    reader.sha256 = "0" * 64
    tag = Tag(0, 0x10000, 0x6269746d, (), "bitmap_fixture", base + 256, 0)
    struct.pack_into("<iI", reader.data, 2304, 1, base + 512)
    struct.pack_into("<4sHHHHHHhhHxxII", reader.data, 2560, b"mtib", width, height, 1, kind, fmt,
                     256 if external else 0, 0, 0, mipmaps, 16 if external else 7000, size)
    field = types.SimpleNamespace(name="bitmap data")
    definitions = types.SimpleNamespace(size=lambda _: 48, fields=lambda _: [(0, field)])
    return reader, definitions, tag


class PcBitmapTests(unittest.TestCase):
    def setUp(self):
        self.work = Path(__file__).resolve().parents[1] / ".private/build"
        self.work.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="pc-pixels-", dir=self.work)
        Path(self.temporary.name).resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.path = Path(self.temporary.name) / "bitmaps.map"

    def tearDown(self):
        Path(self.temporary.name).resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.temporary.cleanup()

    def test_resource_binding_alpha_and_completed_immutability_check(self):
        self.path.write_bytes(resource_bytes(b"\x7f"))
        reader, definitions, tag = bitmap_fixture()
        with PcBitmapResources(self.path) as resources:
            record = pc_bitmap_records(reader, definitions, tag, resources, limits=PixelLimits())[0]
            result = decode_pc_image(reader, tag, record, resources, limits=PixelLimits())
            self.assertEqual(result.rgba, bytes((255, 255, 255, 127)))
            self.assertEqual(result.provenance["storage"], "pc-resource")
            self.assertFalse(resources.verified_complete)
        self.assertTrue(resources.verified_complete)
        with self.assertRaises(SourceError):
            resources.read(16, 1)

    def test_pc_small_dxt_mips_are_retained_not_xbox_tail_excluded(self):
        white_block = struct.pack("<HHI", 0xffff, 0, 0)
        self.path.write_bytes(resource_bytes(white_block * 2))
        reader, definitions, tag = bitmap_fixture(2, 2, 14, 1, size=16)
        with PcBitmapResources(self.path) as resources:
            record = pc_bitmap_records(reader, definitions, tag, resources, limits=PixelLimits())[0]
            layout = pc_image_layout(record, limits=PixelLimits())
            self.assertEqual([level["mip"] for level in layout["levels"]], [0, 1])
            self.assertEqual(decode_pc_image(reader, tag, record, resources, limits=PixelLimits()).rgba, bytes((255,)) * 16)
            self.assertEqual(decode_pc_image(reader, tag, record, resources, limits=PixelLimits(), mip=1).rgba, bytes((255,)) * 4)

    def test_native_cube_face_chains_and_inline_storage(self):
        self.path.write_bytes(resource_bytes(bytes((0, 51, 102, 153, 204, 255))))
        reader, definitions, tag = bitmap_fixture(kind=2, size=6)
        with PcBitmapResources(self.path) as resources:
            record = pc_bitmap_records(reader, definitions, tag, resources, limits=PixelLimits())[0]
            for face in range(6):
                result = decode_pc_image(reader, tag, record, resources, limits=PixelLimits(), face=face)
                self.assertEqual(result.rgba[-1], face * 51)
        reader, definitions, tag = bitmap_fixture(external=False)
        reader.data[7000] = 123
        record = pc_bitmap_records(reader, definitions, tag, None, limits=PixelLimits())[0]
        self.assertEqual(decode_pc_image(reader, tag, record, None, limits=PixelLimits()).rgba[-1], 123)

    def test_wrong_resource_extent_mip_layout_and_missing_source_rejected(self):
        self.path.write_bytes(resource_bytes(b"x", "wrong_name"))
        reader, definitions, tag = bitmap_fixture()
        with PcBitmapResources(self.path) as resources:
            with self.assertRaises(SourceError):
                pc_bitmap_records(reader, definitions, tag, resources, limits=PixelLimits())
        with self.assertRaises(SourceError):
            pc_bitmap_records(reader, definitions, tag, None, limits=PixelLimits())
        reader, definitions, tag = bitmap_fixture(size=2, external=False)
        with self.assertRaises(SourceError):
            pc_bitmap_records(reader, definitions, tag, None, limits=PixelLimits())

    def test_resource_changes_limits_and_cancellation_are_not_accepted(self):
        self.path.write_bytes(resource_bytes(b"x"))
        resources = PcBitmapResources(self.path)
        altered = bytearray(self.path.read_bytes())
        altered[16] ^= 1
        self.path.write_bytes(altered)
        with self.assertRaises(SourceError):
            resources.close()
        self.assertFalse(resources.verified_complete)
        with self.assertRaises(SourceError):
            PcBitmapResources(self.path, limits=ReadLimits(input_bytes=16))
        with self.assertRaises(Cancelled):
            PcBitmapResources(self.path, cancel=lambda: True)
        with self.assertRaises(SourceError):
            PcBitmapResources(self.path, expected_sha256="0" * 64)
        with self.assertRaises(SourceError):
            PcBitmapResources(self.path, metadata_bytes=1)


if __name__ == "__main__":
    unittest.main()

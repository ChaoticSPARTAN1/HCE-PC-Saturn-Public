import hashlib
from pathlib import Path
import struct
import tempfile
import unittest

from installer.cache_reader import Cancelled, SourceError
from installer.xiso import DiscLimits, MAGIC, SECTOR, XBOX_CACHES, extract_xbox_maps, inventory_disc
from test_cache_reader import cache_bytes

ROOT = Path(__file__).resolve().parents[1]


def disc_fixture():
    data = bytearray(90 * SECTOR)
    header = 32 * SECTOR
    data[header:header + 20] = MAGIC
    data[header + SECTOR - 20:header + SECTOR] = MAGIC
    struct.pack_into("<II", data, header + 20, 34, 56)
    offsets, cursor = [], 0
    for name in XBOX_CACHES:
        offsets.append(cursor)
        cursor += (14 + len(name) + 3) & ~3
    root = 34 * SECTOR
    struct.pack_into("<HHIIBB", data, root, 0, 6, 35, cursor, 0x10, 4)
    data[root + 14:root + 18] = b"maps"
    struct.pack_into("<HHIIBB", data, root + 24, 0, 0, 85, 10, 0x20, 11)
    data[root + 38:root + 49] = b"default.xbe"
    table = 35 * SECTOR
    for i, (name, offset) in enumerate(zip(XBOX_CACHES, offsets)):
        payload = cache_bytes(name=name[:-4], kind=2 if name == "ui.map" else 1)
        sector = 36 + i * 3
        struct.pack_into("<HHIIBB", data, table + offset, 0,
                         offsets[i + 1] // 4 if i + 1 < len(offsets) else 0,
                         sector, len(payload), 0x20, len(name))
        data[table + offset + 14:table + offset + 14 + len(name)] = name.encode("ascii")
        data[sector * SECTOR:sector * SECTOR + len(payload)] = payload
    return data, offsets


class DiscTests(unittest.TestCase):
    def setUp(self):
        self.work = ROOT / ".private/build"
        self.work.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="disc-test-", dir=self.work)
        self.base = Path(self.temporary.name)
        self.base.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.image = self.base / "fixture.iso"
        self.data, self.offsets = disc_fixture()
        self.image.write_bytes(self.data)

    def tearDown(self):
        self.base.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.temporary.cleanup()

    def rewrite(self):
        self.image.write_bytes(self.data)

    def test_complete_selection_and_original_immutability(self):
        original = hashlib.sha256(self.image.read_bytes()).hexdigest()
        inventory = inventory_disc(self.image)
        self.assertEqual(15, len(inventory))
        output = self.base / "extracted"
        result = extract_xbox_maps(self.image, output, expected_image_sha256=original)
        self.assertEqual("VERIFIED_EXTRACTION", result["status"])
        self.assertEqual(14, len(result["files"]))
        self.assertFalse((output / "default.xbe").exists())
        self.assertEqual(original, hashlib.sha256(self.image.read_bytes()).hexdigest())
        self.assertTrue((output / "EXTRACTION.json").is_file())
        with self.assertRaises(SourceError):
            extract_xbox_maps(self.image, output)

    def test_bad_volume_and_child_pointer(self):
        self.data[32 * SECTOR] ^= 1
        self.rewrite()
        with self.assertRaises(SourceError):
            inventory_disc(self.image)
        self.data, _ = disc_fixture()
        struct.pack_into("<H", self.data, 35 * SECTOR + 2, 65535)
        self.rewrite()
        with self.assertRaises(SourceError):
            inventory_disc(self.image)

    def test_directory_cycle_and_path_escape(self):
        second = 35 * SECTOR + self.offsets[1]
        struct.pack_into("<H", self.data, second + 2, self.offsets[1] // 4)
        self.rewrite()
        with self.assertRaises(SourceError):
            inventory_disc(self.image)
        self.data, _ = disc_fixture()
        self.data[35 * SECTOR + 14:35 * SECTOR + 17] = b"../"
        self.rewrite()
        with self.assertRaises(SourceError):
            inventory_disc(self.image)

    def test_hash_or_missing_selection_refused_before_output(self):
        output = self.base / "refused"
        with self.assertRaises(SourceError):
            extract_xbox_maps(self.image, output, expected_image_sha256="0" * 64)
        self.assertFalse(output.exists())
        self.data[35 * SECTOR + 14] = ord("z")
        self.rewrite()
        with self.assertRaises(SourceError):
            extract_xbox_maps(self.image, output)
        self.assertFalse(output.exists())

    def test_limits_and_cancellation(self):
        with self.assertRaises(SourceError):
            inventory_disc(self.image, limits=DiscLimits(image_bytes=1024))
        with self.assertRaises(Cancelled):
            extract_xbox_maps(self.image, self.base / "cancelled", cancel=lambda: True)
        self.assertFalse((self.base / "cancelled").exists())

    def test_output_boundaries_are_checked_before_creating_directories(self):
        for output in (ROOT / "outside-private", ROOT.parent / "outside-project"):
            with self.assertRaises(SourceError):
                extract_xbox_maps(self.image, output)
            self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()

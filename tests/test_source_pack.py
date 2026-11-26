from fractions import Fraction
import json
import struct
import unittest
from installer.cache_reader import SourceError
from installer.source_pack import PackLimits, SourcePack, encode_mesh, encode_pack, fixed, inspect_pack
from installer.source_world import WorldLimits, extract_world
from test_cache_reader import world_fixture


class SourcePackTests(unittest.TestCase):
    def test_fixed_axes_rounding_overflow_and_no_uv_clamp(self):
        self.assertEqual(fixed(Fraction(1, 131072)), 1)
        self.assertEqual(fixed(Fraction(-1, 131072)), -1)
        for value in [float("inf"), float("nan"), 32768]:
            with self.assertRaises(SourceError):
                fixed(value)
        reader, definitions = world_fixture()
        world = extract_world(reader, definitions, limits=WorldLimits())
        mesh, metadata = encode_mesh(world, limits=PackLimits())
        self.assertEqual(metadata["triangles"], 1)
        self.assertEqual(struct.unpack_from(">3i", mesh, 24), tuple(x * 65536 for x in (-20, 2, 8)))
        self.assertEqual(struct.unpack_from(">2i", mesh, 36), (-16384, 98304))
        self.assertLess(struct.unpack_from(">i", mesh, 44)[0], -65536)

    def test_mesh_rejects_coordinate_change_or_missing_ownership(self):
        reader, definitions = world_fixture()
        world = extract_world(reader, definitions, limits=WorldLimits())
        world["bsps"][0]["materials"][0]["vertices"][0]["position"] = (99, 0, 0)
        with self.assertRaises(SourceError):
            encode_mesh(world, limits=PackLimits())

    def test_container_repeatability_hashes_and_range_validation(self):
        pack = SourcePack({"schema": "source-pack-v1", "target_ready": False}, (("mesh.bin", b"mesh"), ("source.bin", b"source")))
        encoded = encode_pack(pack, limit=4096)
        self.assertEqual(encoded, encode_pack(pack, limit=4096))
        self.assertEqual(len(inspect_pack(encoded, limit=4096)["chunks"]), 2)
        corrupted = bytearray(encoded)
        corrupted[-1] ^= 1
        with self.assertRaises(SourceError):
            inspect_pack(corrupted, limit=4096)
        with self.assertRaises(SourceError):
            inspect_pack(encoded + b"x", limit=4096)
        with self.assertRaises(SourceError):
            encode_pack(pack, limit=10)
        with self.assertRaises(SourceError):
            encode_pack(SourcePack(pack.metadata, (("../escape", b"x"),)), limit=4096)


if __name__ == "__main__":
    unittest.main()

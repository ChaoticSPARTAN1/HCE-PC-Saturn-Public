import struct
import unittest

from installer.cache_reader import Cancelled, SourceError
from installer.source_pack import PackLimits
from installer.source_pc_pack import encode_pc_mesh
from installer.source_pc_world import extract_pc_world
from installer.source_world import WorldLimits
from test_source_pc_world import pc_world_fixture


class PcMeshPackTests(unittest.TestCase):
    def world(self):
        reader, definitions = pc_world_fixture()
        return extract_pc_world(reader, definitions, limits=WorldLimits())

    def test_all_native_geometry_and_normal_frames_encoded(self):
        world = self.world()
        payload, metadata = encode_pc_mesh(world)
        self.assertEqual(struct.unpack(">4s5I", payload[:24]), (b"HCM2", 1, 3, 1, 64, 24))
        self.assertEqual(len(payload), 24 + 3 * 64 + 24)
        first = struct.unpack_from(">16i", payload, 24)
        self.assertEqual(first[:3], (-1310720, 131072, 524288))
        self.assertEqual(first[7:10], (0, 0, 1 << 30))
        self.assertEqual(struct.unpack_from(">6I", payload, 24 + 3 * 64), (0, 1, 2, 0, 0, 0))
        self.assertLessEqual(metadata["position_max_error_source_units"], 1 / (65536 * 32))
        self.assertEqual((payload, metadata), encode_pc_mesh(world))

    def test_mutated_geometry_indices_and_vectors_cannot_reuse_retained_raw(self):
        for name in ("position", "normal", "uv"):
            world = self.world()
            values = list(world["bsps"][0]["materials"][0]["vertices"][0][name])
            values[0] += 1
            world["bsps"][0]["materials"][0]["vertices"][0][name] = values
            with self.assertRaises(SourceError):
                encode_pc_mesh(world)
        world = self.world()
        world["bsps"][0]["surfaces"][0][0] = 3
        with self.assertRaises(SourceError):
            encode_pc_mesh(world)

    def test_limits_and_cancel_preserve_source_snapshot(self):
        world = self.world()
        with self.assertRaises(SourceError):
            encode_pc_mesh(world, limits=PackLimits(vertices=2))
        with self.assertRaises(Cancelled):
            encode_pc_mesh(world, cancel=lambda: True)
        self.assertEqual(world["counts"]["vertices"], 3)


if __name__ == "__main__":
    unittest.main()

from fractions import Fraction
import hashlib
import struct
import unittest

from installer.cache_reader import Cancelled, SourceError
from installer.collision_pack import encode_collision_locator, quantize_plane
from test_source_collision import collision_fixture


class CollisionPackTests(unittest.TestCase):
    def test_complete_binary_layout_and_repeatability(self):
        source = collision_fixture()
        first, manifest = encode_collision_locator(source)
        second, other = encode_collision_locator(source)
        self.assertEqual(first, second)
        self.assertEqual(manifest, other)
        self.assertEqual(struct.unpack(">4s7I", first[:32]), (b"HCCL", 1, 1, 1, 1, 32, 56, 68))
        self.assertEqual(struct.unpack_from(">4iQ", first, 32), (0, 0, 1 << 30, 0, 0))
        self.assertEqual(manifest["payload_sha256"], hashlib.sha256(first).hexdigest())

    def test_conservative_exact_plane_error_at_domain_extremes(self):
        source = [0.3, -0.4, 0.5, 123.456789]
        plane = quantize_plane(source)
        for x in (-(1 << 31), 0, (1 << 31) - 1):
            for y in (-(1 << 31), 0, (1 << 31) - 1):
                for z in (-(1 << 31), 0, (1 << 31) - 1):
                    point = (x, y, z)
                    exact = sum(Fraction(v) * Fraction(p, 1 << 16)
                                for v, p in zip(source[:3], point)) - Fraction(source[3])
                    fixed = sum(v * p for v, p in zip(plane["normal"], point)) - plane["distance"] * (1 << 30)
                    self.assertLessEqual(abs(exact * (1 << 46) - fixed), plane["error_q46"])

    def test_outside_arithmetic_envelope_and_cancel_refused(self):
        for source in ((1.1, 0, 0, 0), (1, 1, 1, 0), (0, 0, 0, 0), (1, 0, 0, 40000)):
            with self.assertRaises(SourceError):
                quantize_plane(source)
        with self.assertRaises(Cancelled):
            encode_collision_locator(collision_fixture(), cancel=lambda: True)


if __name__ == "__main__":
    unittest.main()

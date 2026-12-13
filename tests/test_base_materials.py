"""Numerical contracts for the optional static sign and panel pass."""
from collections import Counter
import struct
from types import SimpleNamespace
import unittest

import numpy as np

from installer.base_materials import _add, _panel_pass, _project, _tint
from installer.cache_reader import SourceError
from installer.source_bitmaps import DecodedImage
from installer.source_surface_cache import decode_clut4, encode_clut4


_SIZE = dict(width=16, height=8)


class DecalProjection(unittest.TestCase):
    def setUp(self):
        self.face = np.array([[0, .5, .5], [0, -.5, .5], [0, -.5, -.5], [0, .5, -.5]])
        self.sign = dict(position=(-.001, 0, 0), radius=.5, yaw=0)
        self.plane = DecodedImage(2, 2, bytes(range(16)), {})

    def test_axis_snap_and_quad_order(self):
        samples = _project(self.face, self.sign, self.plane)
        self.assertEqual(samples.shape, (128, 3))
        self.assertEqual(samples[[0, 15, -1, -16], 0].tolist(), [0, 4, 12, 8])
        # Triangle texture coordinates collapse the bottom edge to the last corner.
        tri = _project(self.face[:3], self.sign, self.plane)
        self.assertTrue((tri[-16:, 0] == 12).all())

    def test_no_back_projection_or_distant_receiver(self):
        self.assertIsNone(_project(self.face[::-1], self.sign, self.plane))
        self.assertIsNone(_project(self.face + [0.01, 0, 0], self.sign, self.plane))
        self.assertIsNone(_project(self.face + [0, 2, 0], self.sign, self.plane))
        self.assertIsNone(_project(self.face * 0, self.sign, self.plane))

    def test_aspect_preserving_stripe_no_wrap(self):
        image = DecodedImage(4, 1, b"\xff" * 16, {})
        projected = _project(self.face, self.sign, image)
        self.assertTrue((projected[:48] == 0).all())
        self.assertTrue((projected[48:80] == 255).all())
        self.assertTrue((projected[80:] == 0).all())

    def test_add_saturates_without_filling_transparent_texels(self):
        patch, _ = encode_clut4([0, 0x8010] * 64, **_SIZE)
        overlay = np.zeros((128, 3), dtype=int)
        self.assertEqual(_add(patch, overlay), patch)
        overlay[:, 0] = 255
        self.assertEqual(decode_clut4(_add(patch, overlay), **_SIZE), (0, 0x801f) * 64)


class LampPalette(unittest.TestCase):
    def setUp(self):
        self.patch, _ = encode_clut4([0, 0xffff] * 64, **_SIZE)

    def test_tint_only_edits_palette_and_preserves_black(self):
        changed = _tint(self.patch, (1, 0, 0))
        self.assertEqual(self.patch[32:], changed[32:])
        self.assertEqual(decode_clut4(changed, **_SIZE), (0, 0x801f) * 64)
        self.assertEqual(_tint(self.patch, (0, 0, 0)), self.patch)
        self.assertEqual(_tint(self.patch, (1, 1, 1)), self.patch)
        black, _ = encode_clut4([0x8000] * 128, **_SIZE)
        self.assertEqual(_tint(black, (1, .3, .5)), black)

    def test_invalid_tint_fails_closed(self):
        for invalid in (-1, float("nan"), 1.1):
            with self.assertRaises(SourceError):
                _tint(self.patch, (1, invalid, .5))

    def test_same_shader_deduplicated_once_unrelated_share_refused(self):
        lamp = SimpleNamespace(name=r"levels\test\bloodgulch\shaders\bloodgulch light blue",
                               group_name="sotr", datum=5, group=1, address=0)
        data = struct.pack("<3fH12xI", 0, 0, .5, 3, 7)
        reader = SimpleNamespace(tag=lambda datum: lamp, read=lambda at, n: data[at:at+n],
                                 block=lambda at, size: (1, 14))
        layouts = {1: ((0, "tint color"), (12, "framebuffer blend function"), (14, "maps")),
                   2: ((0, "map"),)}
        definitions = SimpleNamespace(fourcc_struct=lambda g: g, size=lambda _: 16,
                                      fields=lambda g: [(at, SimpleNamespace(name=k, struct=2))
                                                        for at, k in layouts[g]])
        world = dict(bsps=[dict(materials=[dict(shader_datum=5, first_surface=0, surface_count=2)])])
        patches = [self.patch]
        args = reader, definitions, world, {(7, 0): True}, [0], [0, 0], patches
        with self.assertRaises(SourceError):
            _panel_pass(*args, Counter([0, 0, 0]))
        self.assertEqual(patches, [self.patch])
        result = _panel_pass(*args, Counter([0, 0]))
        self.assertEqual(patches, [_tint(self.patch, (0, 0, .5))])
        self.assertEqual(result[0]["surfaces"], 2)


if __name__ == "__main__":
    unittest.main()

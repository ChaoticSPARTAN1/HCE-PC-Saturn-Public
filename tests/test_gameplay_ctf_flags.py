"""Source-free checks for the combined flag and Oddball sprite bank."""

import hashlib
import struct
import unittest
from unittest.mock import patch
import zlib

from installer import gameplay_ctf_flags as flags
from installer.cache_reader import SourceError


class ObjectiveSpriteTests(unittest.TestCase):
    def test_disc_order_alignment_and_payload_hashes(self):
        bank = bytearray(2048)
        rows = []
        offset = 2048
        for i in range(24):
            edition, slot = divmod(i, 12)
            ball = slot % 3 == 2
            if slot < 6:
                size = (48, 41) if ball else (48, 90)
                extent = (4915, 4198, 2458, 4096) if ball else (35105, 65822, 5851, 58973)
            elif slot < 9:
                size = (104, 60) if ball else (160, 112)
                extent = (208, 120, 112, 104) if ball else (320, 224, 0, 0)
            else:
                size = (120, 59) if ball else (128, 56)
                extent = (120, 59, 144, 53) if ball else (256, 112, 0, 0)
            payload = bytes(2 * size[0] * size[1])
            flags._append_sprite(bank, rows, edition, slot, (size, payload, extent), {})
            self.assertEqual(struct.unpack_from(">4H4i3I", bank, 16 + i * 36),
                             (edition, slot, *size, *extent, offset, len(payload), zlib.crc32(payload)))
            self.assertEqual(rows[i]["kind"], "ball" if ball else "flag")
            self.assertEqual(rows[i]["pose"], ("ground", "held", "first-person", "first-person")[slot // 3])
            if slot >= 6:
                self.assertEqual(rows[i]["display_rect"], [*extent[2:], *extent[:2]])
                self.assertEqual(rows[i]["viewport_height"], 112 if slot >= 9 else 224)
            self.assertEqual(rows[i]["edition"], ("xbox", "pc")[edition])
            self.assertEqual(rows[i]["pixel_sha256"], hashlib.sha256(payload).hexdigest())
            offset += (len(payload) + 2047) // 2048 * 2048
            self.assertEqual(len(bank), offset)
        self.assertEqual(offset, 362496)

    def test_first_person_crop_respects_sector_budget_and_viewport(self):
        for slot, size, extent in [
            (6, (160, 112), (320, 224, 1, 0)),
            (7, (160, 113), (320, 224, 0, 0)),
            (8, (160, 112), (320, 224, 0, 0)),
            (9, (128, 56), (256, 112, 0, 1)),
            (11, (128, 69), (256, 112, 0, 0)),
        ]:
            with self.subTest(slot=slot, size=size, extent=extent):
                with self.assertRaises(SourceError):
                    flags._append_sprite(bytearray(2048), [{}] * slot, 0, slot,
                                         (size, bytes(size[0]*size[1]*2), extent), {})

    def test_first_person_filter_keeps_odd_bottom_right_crop(self):
        raster = flags._Raster(224)
        raster.pixels[105 * 320 + 120] = 0x8000
        raster.pixels[-1] = raster.pixels[-2] = 0x801F
        size, pixels, extent = flags._pack_first_person(raster)
        self.assertEqual(size, (104, 60))
        self.assertEqual(extent, (208, 120, 112, 104))
        self.assertEqual(pixels[-2:], b"\x80\x1f")

    def test_bad_slots_lengths_and_extents_leave_bank_intact(self):
        bank = bytearray(2048)
        rows = []
        for slot, size, length, extent in [
            (2, (8, 1), 16, (8, 1, 4, 1)),
            (0, (7, 1), 14, (8, 1, 4, 1)),
            (0, (8, 1), 15, (8, 1, 4, 1)),
            (0, (8, 1), 16, (8, 1, 4, 2)),
            (0, (8, 1), 16, (8, 1, -1, 1)),
        ]:
            with self.subTest(slot=slot, size=size, length=length, extent=extent):
                with self.assertRaises(SourceError):
                    flags._append_sprite(bank, rows, 0, slot, (size, bytes(length), extent), {})
                self.assertFalse(rows)
                self.assertEqual(bank, bytes(2048))

    def test_missing_or_offscreen_ball_fails_closed(self):
        with self.assertRaises(SourceError):
            flags._ball_raster([], (0, 0, 0))
        with self.assertRaises(SourceError):
            flags._ball_raster([([(0, 1, 0, 0, 0)] * 3, None)], (0, 0, 0))

    def test_ball_anchor_uses_ground_marker_and_faces_negative_x(self):
        with patch.object(flags, "_Raster") as raster:
            view = raster.return_value
            view.width, view.height = 320, 112
            view.crop.return_value = ((136, 44, 48, 41), bytes(3936), 1)
            ground = (1, 2, 3)
            vertices = [(1, 2, 3, 0, 0), (0.875, 2, 3, 1, 0), (1, 2.03125, 3.03125, 0, 1)]
            size, _, extent = flags._ball_raster([(vertices, None)], ground)
            view._projected.assert_called_once_with(
                (160, 84, 1, 0, 0), (160, 84, 1.125, 1, 0), (180, 64, 1, 0, 1),
                None, perspective=False)
            self.assertEqual(size, (48, 41))
            self.assertEqual(extent, (4915, 4198, 2458, 4096))


if __name__ == "__main__":
    unittest.main()

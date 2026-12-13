import struct
import unittest
from installer.cache_reader import SourceError
from installer.relief import _fallback_light


class FallbackLightTests(unittest.TestCase):
    def setUp(self):
        self.low = struct.pack(">16H", 0, 0x801f, 0x83e0, *([0]*13)) + bytes([0x12]*64)
        self.tile = bytearray(628)
        self.tile[14:42] = self.tile[86:114] = struct.pack(">14H", 0xfc00, 0x8000, *([0]*12))
        self.tile[42:48] = bytes([0, 0, 127, 127, 0, 0])
        self.tile[116:] = bytes([0x22, 0x11]*256)

    def test_maps_by_source_position_without_replacing_color(self):
        row = _fallback_light(self.low, self.tile)
        self.assertEqual(row[:28], self.low[2:30])
        self.assertEqual(row[28:], bytes([0x10] + [255]*6 + [0]))

    def test_water_mip_averages_original_channels(self):
        from installer.relief import _ocean_mips
        plane = (4, 2, bytes(range(32)))
        result = _ocean_mips(plane)
        self.assertEqual(result[1], (2, 1, bytes([10,11,12,13,18,19,20,21])))
        self.assertEqual(result[2], (1, 1, bytes([14,15,16,17])))
        self.assertFalse(_ocean_mips(result[2]))

    def test_four_row_footprint(self):
        self.tile[116:] = bytes([0x11]*16 + [0x22]*48)*8
        self.assertEqual(_fallback_light(self.low, self.tile)[28], 0x11)

    def test_rejects_unknown_palette_and_masked_texels(self):
        for index in (0, 15):
            with self.subTest(index=index):
                self.assertEqual(_fallback_light(self.low[:32]+bytes([index])+self.low[33:], self.tile), bytes(36))
        self.tile[86] ^= 1
        self.assertEqual(_fallback_light(self.low, self.tile), bytes(36))

    def test_zero_normals_and_short_buffers(self):
        self.tile[42:84] = bytes(42)
        self.assertEqual(_fallback_light(self.low, self.tile), bytes(36))
        with self.assertRaises(SourceError):
            _fallback_light(self.low, self.tile[:-1])

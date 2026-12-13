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

    def test_diffuse_uses_source_pixels_grouped_by_final_palette_slot(self):
        from installer.relief import _diffuse_response
        data = bytes(self.tile[84:116]) + bytes([0x21, 0x12])
        material = [(255, 0, 0), (0, 0, 255), (0, 255, 0), (255, 0, 0)]
        before = bytes(self.tile[:84])
        row = _diffuse_response(before, data, material)
        self.assertEqual(row[:14], before[:14])
        self.assertEqual(row[42:], before[42:])
        self.assertEqual(struct.unpack_from(">2H", row, 14), (0xc200, 0x801f))
        self.tile[:84] = row
        self.assertEqual(_fallback_light(self.low, self.tile), bytes(36))
        remap = _fallback_light(self.low, self.tile, diffuse_response=True)
        self.assertEqual(remap[:28], self.low[2:30])
        self.assertEqual(remap[28], 0x10)
        self.tile[86] ^= 128
        self.assertEqual(_fallback_light(self.low, self.tile, diffuse_response=True), bytes(36))

    def test_diffuse_preserves_disabled_lighting_and_rejects_masked_entries(self):
        from installer.relief import _diffuse_response
        material = [(255, 0, 0), (0, 255, 0)]
        for indices in (0x10, 0x1f):
            data = bytes(self.tile[84:116]) + bytes([indices])
            self.assertEqual(_diffuse_response(bytes(84), data, material), bytes(84))
            with self.assertRaises(SourceError):
                _diffuse_response(bytes(self.tile[:84]), data, material)

    def test_diffuse_lookup_follows_footprints_and_keeps_exact_colors(self):
        from installer.relief import _response_map
        keep = bytes([255]*7)
        self.assertEqual(_response_map(self.low, self.tile), keep)
        self.tile[14:18] = struct.pack(">2H", 0x801f, 0xfc00)
        self.assertEqual(_response_map(self.low, self.tile), bytes([0x10])+keep[1:])
        self.tile[14:18] = struct.pack(">2H", 0x83e0, 0x801f)
        self.assertEqual(_response_map(self.low, self.tile), keep)
        self.tile[116] = 0xf1
        self.assertEqual(_response_map(self.low, self.tile), keep)

    def test_diffuse_lookup_keeps_closer_baked_value(self):
        from installer.relief import _response_map
        self.tile[14:18] = struct.pack(">2H", 0x8000, 0x801e)
        self.tile[116:] = bytes([0x12]*512)
        low = struct.pack(">16H", 0, 0x800f, 0x83e0, *([0]*13)) + self.low[32:]
        self.assertEqual(_response_map(low, self.tile)[0], 0xf0)

    def test_compact_rows_skip_direct_records(self):
        from installer.relief import _fallback_bank
        self.tile[14:18] = struct.pack(">2H", 0x801f, 0xfc00)
        grid = struct.pack(">I2H", 2, 2, 1) + self.tile * 2
        stats = {}
        rows = _fallback_bank(grid, 0, [self.low]*2, bytes([0,0,0,1]), stats)
        self.assertEqual(stats["fallback_lights"], 1)
        self.assertEqual(struct.unpack_from(">3H", rows), (1,0,1))
        self.assertEqual(rows[6:34], self.low[2:30])
        self.assertEqual(rows[42:], (bytes([0x10])+bytes([255]*6))*2)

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

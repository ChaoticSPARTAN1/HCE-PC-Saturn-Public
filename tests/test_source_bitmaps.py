import struct
import types
import unittest
from installer.cache_reader import CacheReader, Cancelled, ReadLimits, SourceError
from installer.source_bitmaps import BitmapRecord, PixelLimits, bitmap_records, decode_image, decode_pixels, image_layout, unswizzle


class BitmapTests(unittest.TestCase):
    def decode(self, data, fmt, width=4, height=4, **kwargs):
        return decode_pixels(data, fmt, width, height, limits=PixelLimits(), **kwargs)

    def test_dxt1_endpoints_interpolation_and_transparency(self):
        block = struct.pack("<HHI", 0xf800, 0x07e0, 0xe4e4e4e4)
        rgba = self.decode(block, 14)
        self.assertEqual([tuple(rgba[i:i + 4]) for i in range(0, 16, 4)],
                         [(255, 0, 0, 255), (0, 255, 0, 255), (170, 85, 0, 255), (85, 170, 0, 255)])
        self.assertEqual(self.decode(struct.pack("<HHI", 0, 65535, 0xffffffff), 14)[3::4], bytes(16))

    def test_dxt3_explicit_alpha(self):
        alpha = sum(index << (index * 4) for index in range(16)).to_bytes(8, "little")
        rgba = self.decode(alpha + struct.pack("<HHI", 65535, 0, 0), 15)
        self.assertEqual(rgba[3::4], bytes(index * 17 for index in range(16)))
        self.assertEqual(rgba[:3], b"\xff\xff\xff")

    def test_dxt5_alpha_interpolation_and_sentinel_entries(self):
        indices = sum((index % 8) << (index * 3) for index in range(16)).to_bytes(6, "little")
        color = struct.pack("<HHI", 65535, 0, 0)
        rgba = self.decode(bytes([255, 0]) + indices + color, 16)
        self.assertEqual(rgba[3:32:4], bytes([255, 0, 218, 182, 145, 109, 72, 36]))
        rgba = self.decode(bytes([0, 255]) + indices + color, 16)
        self.assertEqual(rgba[3:32:4], bytes([0, 255, 51, 102, 153, 204, 0, 255]))

    def test_rgb_alpha_luminance_and_palette_channels(self):
        self.assertEqual(self.decode(bytes([30, 20, 10, 40]), 11, 1, 1), bytes([10, 20, 30, 40]))
        self.assertEqual(self.decode(bytes([30, 20, 10, 40]), 10, 1, 1), bytes([10, 20, 30, 255]))
        self.assertEqual(self.decode(struct.pack("<H", 0xf800), 6, 1, 1), bytes([255, 0, 0, 255]))
        self.assertEqual(self.decode(struct.pack("<H", 0x7c00), 8, 1, 1), bytes([255, 0, 0, 0]))
        self.assertEqual(self.decode(struct.pack("<H", 0xa123), 9, 1, 1), bytes([17, 34, 51, 170]))
        self.assertEqual(self.decode(bytes([55]), 0, 1, 1), bytes([255, 255, 255, 55]))
        self.assertEqual(self.decode(bytes([55]), 1, 1, 1), bytes([55, 55, 55, 255]))
        self.assertEqual(self.decode(bytes([55]), 2, 1, 1), bytes([55, 55, 55, 55]))
        self.assertEqual(self.decode(bytes([55, 99]), 3, 1, 1), bytes([55, 55, 55, 99]))
        palette = bytearray(1024)
        palette[20:24] = bytes([40, 10, 20, 30])
        self.assertEqual(self.decode(bytes([5]), 17, 1, 1, palette=palette), bytes([10, 20, 30, 40]))
        with self.assertRaises(SourceError):
            self.decode(bytes([5]), 17, 1, 1)

    def test_rectangular_morton_order_and_linear_pixels(self):
        expected = bytes(range(16))
        # Xbox address order for an 8 by 2 image: x0,y0,x1,x2.
        storage = bytearray(16)
        for y in range(2):
            for x in range(8):
                address = (x & 1) | (y << 1) | ((x & 2) << 1) | ((x & 4) << 1)
                storage[address] = expected[y * 8 + x]
        self.assertEqual(unswizzle(storage, 8, 2, 1, limits=PixelLimits()), expected)
        rgba = self.decode(storage, 1, 8, 2, swizzled=True)
        self.assertEqual(rgba[0::4], expected)

    def test_cube_face_padding_and_invalid_compressed_mip_tail(self):
        record = BitmapRecord(0, 4, 4, 1, 2, 6, 0, 0, 2048, 768, 0, "0" * 64)
        storage = bytearray(2048 + 768)
        for face in range(6):
            storage[2048 + face * 128:2048 + face * 128 + 32] = struct.pack("<H", face << 11) * 16
        reader = types.SimpleNamespace(data=storage, sha256="0" * 64)
        tag = types.SimpleNamespace(datum=1, name="fixture")
        result = decode_image(reader, tag, record, limits=PixelLimits(), face=5)
        self.assertEqual(result.provenance["source_offset"], 2048 + 5 * 128)
        self.assertEqual(result.rgba[:4], bytes([41, 0, 0, 255]))
        compressed = BitmapRecord(0, 8, 8, 1, 0, 14, 0, 3, 2048, 128, 0, "0" * 64)
        layout = image_layout(compressed, limits=PixelLimits())
        self.assertEqual([x["mip"] for x in layout["levels"]], [0, 1])
        self.assertEqual(layout["invalid_declared_mips"], [2, 3])

    def test_malformed_lengths_dimensions_and_cancellation(self):
        for payload, fmt, width, height in [(bytes(7), 14, 4, 4), (bytes(8), 14, 0, 4), (bytes(8), 18, 4, 4)]:
            with self.assertRaises(SourceError):
                self.decode(payload, fmt, width, height)
        with self.assertRaises(SourceError):
            unswizzle(bytes(6), 3, 2, 1, limits=PixelLimits())
        with self.assertRaises(Cancelled):
            self.decode(bytes(8), 14, cancel=lambda: True)
        with self.assertRaises(SourceError):
            self.decode(bytes(8), 14, swizzled=True)
        forged = BitmapRecord(0, 8, 8, 1, 0, 14, 0, 1000000, 2048, 128, 0, "0" * 64)
        with self.assertRaises(SourceError):
            image_layout(forged, limits=PixelLimits())

    def test_descriptor_source_addresses_and_unsupported_channels(self):
        base = CacheReader.TAG_BASE
        reader = object.__new__(CacheReader)
        reader.data = bytearray(4096)
        reader.regions = [(base, 3000, 1096)]
        reader.limits = ReadLimits()
        reader.header = {"tag_offset": 3000, "tag_bytes": 1096}
        struct.pack_into("<iI", reader.data, 3000, 1, base + 32)
        descriptor = struct.pack("<4sHHHHHHhhHxxII", b"mtib", 8, 8, 1, 0, 6, 8, 0, 0, 0, 2048, 128)
        reader.data[3032:3032 + len(descriptor)] = descriptor
        field = types.SimpleNamespace(name="bitmap data")
        definitions = types.SimpleNamespace(fields=lambda _: [(0, field)], size=lambda _: 48)
        tag = types.SimpleNamespace(group_name="bitm", indexed=0, address=base)
        self.assertEqual(bitmap_records(reader, definitions, tag, limits=PixelLimits())[0].offset, 2048)
        for at, fmt, value in [(3032 + 14, "<H", 1 << 8), (3032 + 24, "<I", 4090),
                               (3032 + 4, "<H", 4097), (3032 + 12, "<H", 18)]:
            original = bytes(reader.data)
            struct.pack_into(fmt, reader.data, at, value)
            with self.subTest(at=at), self.assertRaises(SourceError):
                bitmap_records(reader, definitions, tag, limits=PixelLimits())
            reader.data[:] = original


if __name__ == "__main__":
    unittest.main()

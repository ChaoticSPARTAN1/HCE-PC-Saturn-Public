import struct
from types import SimpleNamespace
import unittest
from installer.cache_reader import SourceError
from installer.source_surface_cache import PatchLimits, decode_clut4, encode_clut4, make_patch_cache, patch_admission


class PatchTests(unittest.TestCase):
    def test_exact_small_palette_transparency_and_nibble_order(self):
        pixels = (0, 0x801f, 0x83e0, 0xfc00) * 16
        encoded, decoded = encode_clut4(pixels, width=8, height=8)
        self.assertEqual(decoded, pixels)
        self.assertEqual(decode_clut4(encoded, width=8, height=8), pixels)
        self.assertEqual(encoded[32] >> 4, 0)
        self.assertNotEqual(encoded[32] & 15, 0)
        self.assertEqual(struct.unpack_from(">H", encoded, 30)[0], 0)

    def test_palette_reduction_is_deterministic_and_reserves_end_code(self):
        pixels = tuple(0x8000 | i * 127 for i in range(64))
        first, decoded = encode_clut4(pixels, width=8, height=8)
        self.assertEqual(encode_clut4(pixels, width=8, height=8)[0], first)
        self.assertLessEqual(len(set(decoded)), 14)
        self.assertFalse(any(n == 15 for b in first[32:] for n in (b >> 4, b & 15)))

    def test_malformed_pixels_dimensions_and_reserved_codes_fail(self):
        for kwargs in ({"surfaces": 0}, {"bytes": -1}, {"seconds": float("nan")}):
            with self.assertRaises(SourceError):
                PatchLimits(**kwargs)
        for width, height, pixels in [(7, 8, (0,) * 56), (8, 8, (1,) * 64), (8, 8, (0,) * 63)]:
            with self.assertRaises(SourceError):
                encode_clut4(pixels, width=width, height=height)
        valid, _ = encode_clut4((0x801f,) * 64, width=8, height=8)
        for payload in (valid[:-1], valid[:32] + b"\xff" + valid[33:]):
            with self.assertRaises(SourceError):
                decode_clut4(payload, width=8, height=8)
        with self.assertRaises(SourceError):
            encode_clut4((0,) * 64, width=8, height=8, opaque_colors=2.5)

    def test_residency_deduplicates_views_and_reports_unsupported_and_overflow(self):
        patches = (b"x" * 160, b"y" * 160)
        result = patch_admission((0, 0, 1, 65535), patches, (0, 1, 2, 3), capacity_bytes=160)
        self.assertEqual((result["unique_patches"], result["payload_bytes"], result["unsupported_source_surfaces"]), (2, 320, [3]))
        self.assertFalse(result["fits_payload"])
        self.assertFalse(result["qualified_final_visual"])

    def test_rectangular_source_sampling_has_exact_layout_and_unchanged_source_inventory(self):
        class Reader:
            sha256 = "fixture"
            def tag(self, datum):
                return SimpleNamespace(group_name="senv", datum=datum, address=0)
            def read(self, address, size):
                return struct.pack("<I", 2) if (address, size) == (12, 4) else b"\0\0"
        class Definitions:
            def fields(self, name):
                return [(0, SimpleNamespace(name="base map")), (16, SimpleNamespace(name="shader environment flags"))]
        bsp = {"surfaces": [(0, 1, 2)], "lightmaps_bitmap_datum": 3, "lightmaps": [{"bitmap_index": -1}],
            "materials": [{"index": 0, "shader_datum": 1, "first_surface": 0, "surface_count": 1, "lightmap": 0,
                "vertices": [{"uv": uv} for uv in ((0, 0), (1, 0), (0, 1))]}]}
        original = bytes(c for y in range(4) for x in range(4) for c in (x * 64, y * 64, 16, 255))
        metadata, patches, samples = make_patch_cache(Reader(), Definitions(), bsp, lambda d, i: (4, 4, original), limits=PatchLimits(), width=16, height=8)
        self.assertEqual((metadata["width"], metadata["height"], len(patches[0]), len(samples)), (16, 8, 96, 512))
        self.assertEqual(metadata["surface_patches"], [0])
        self.assertEqual(len(decode_clut4(patches[0], width=16, height=8)), 128)


if __name__ == "__main__":
    unittest.main()

"""Unit tests for the owned-source Saturn teleporter shield shader cooker (TELEPORT.HCT)."""

import struct
from types import SimpleNamespace
import unittest
import zlib

from installer.cache_reader import SourceError
from installer.gameplay_teleporter_fx import (
    BLEND_HALF,
    CLUT_STRUCT,
    DEFAULT_FLAGS,
    DEFAULT_FRAME_TICKS,
    FORMAT_CLUT4,
    HEADER,
    MAX_CLUT_COLORS,
    ROW,
    SECTOR_BYTES,
    _evaluate_chicago_shader_pixel,
    _evaluate_generic_shader_pixel,
    _quantize_clut4,
    _rgb555,
    encode_teleporter_pack,
    verify_teleporter_pack,
)


def _make_frame(frame_idx, width=32, height=32, seed=1):
    pixels = []
    for y in range(height):
        for x in range(width):
            if (x - 16) ** 2 + (y - 16) ** 2 > 196:
                pixels.append(0)
            else:
                g = min(1.0, ((x + y + frame_idx * 3 + seed) % 32) / 31.0)
                pixels.append(_rgb555(0.03, max(0.1, g), 0.08))
    palette, payload, opaque = _quantize_clut4(pixels, width, height)
    return {
        "frame": frame_idx,
        "width": width,
        "height": height,
        "format": FORMAT_CLUT4,
        "blend": BLEND_HALF,
        "frame_ticks": DEFAULT_FRAME_TICKS,
        "flags": DEFAULT_FLAGS,
        "extent": (59871, 78759, 29935, 78759),
        "payload": payload,
        "palette": palette,
        "opaque_pixels": opaque,
        "crc32": zlib.crc32(payload) & 0xFFFFFFFF,
    }


def _solid_image(width, height, rgba):
    return SimpleNamespace(width=width, height=height, rgba=bytes(rgba) * (width * height))


class TeleporterFxTests(unittest.TestCase):
    def test_rgb555_saturn_channel_order(self):
        # Saturn VDP1 RGB555: 0x8000 | R | (G << 5) | (B << 10)
        self.assertEqual(_rgb555(1.0, 0.0, 0.0), 0x8000 | 31)
        self.assertEqual(_rgb555(0.0, 1.0, 0.0), 0x8000 | (31 << 5))
        self.assertEqual(_rgb555(0.0, 0.0, 1.0), 0x8000 | (31 << 10))
        self.assertEqual(_rgb555(0.0, 0.0, 0.0), 0x8000)

    def test_clut4_quantization_limits_and_nibble_packing(self):
        # 24 distinct green shades + transparent border -> must quantize to <= 14 colors,
        # index 0 = transparent (0x0000), index 15 = 0x0000, left pixel in high nibble.
        pixels = ([0] + [_rgb555(0.0, i / 31.0, 0.05) for i in range(1, 32)] * 3)[:64]
        pal1, payload1, opaque1 = _quantize_clut4(pixels, 8, 8)
        pal2, payload2, opaque2 = _quantize_clut4(pixels, 8, 8)

        self.assertEqual(payload1, payload2)
        self.assertEqual(pal1, pal2)
        self.assertEqual(opaque1, 63)
        self.assertEqual(opaque2, 63)
        self.assertEqual(pal1[0], 0)
        self.assertEqual(pal1[15], 0)
        used = [c for c in pal1 if c != 0]
        self.assertLessEqual(len(used), MAX_CLUT_COLORS)
        self.assertEqual(len(payload1), 32 + 32)
        # Pixel 0 is transparent (high nibble 0), pixel 1 is opaque (low nibble != 0).
        first_byte = payload1[32]
        self.assertEqual(first_byte >> 4, 0)
        self.assertNotEqual(first_byte & 0xF, 0)
        # Palette in payload is big-endian 16 x uint16.
        self.assertEqual(list(CLUT_STRUCT.unpack_from(payload1, 0)), pal1)

    def test_clut4_rejects_empty_frame(self):
        with self.assertRaises(SourceError) as ctx:
            _quantize_clut4([0] * 64, 8, 8)
        self.assertEqual(ctx.exception.code, "INTEGRITY")

    def test_generic_shader_combiner_evaluation(self):
        # Single-stage combiner: r0.rgb = map0.rgb * constant0.rgb, r0.a = map0.a
        img = _solid_image(4, 4, (0, 255, 64, 200))
        maps = [{
            "image": img, "u_clamped": False, "v_clamped": False,
            "u_scale": 1.0, "v_scale": 1.0, "u_offset": 0.0, "v_offset": 0.0,
            "u_anim_function": 0, "u_anim_period": 1.0, "u_anim_phase": 0.0, "u_anim_scale": 1.0,
            "v_anim_function": 0, "v_anim_period": 1.0, "v_anim_phase": 0.0, "v_anim_scale": 1.0,
        }]
        stages = [{
            "flags": 4,
            "color0_lower": (1.0, 0.0, 0.5, 0.5),
            "color0_upper": (1.0, 0.0, 1.0, 1.0),
            "color1": (0.0, 0.0, 0.0, 0.0),
            "in_a": 5, "in_a_map": 0,   # map color 0
            "in_b": 13, "in_b_map": 0,  # constant color 0
            "in_c": 0, "in_c_map": 0,
            "in_d": 0, "in_d_map": 0,
            "out_ab": 0, "out_ab_fn": 0, "out_cd": 0, "out_cd_fn": 0,
            "out_mux_sum": 1, "out_map_color": 0,
            "in_a_alpha": 5, "in_a_map_alpha": 0,  # map alpha 0
            "in_b_alpha": 1, "in_b_map_alpha": 0,  # one
            "in_c_alpha": 0, "in_c_map_alpha": 0,
            "in_d_alpha": 0, "in_d_map_alpha": 0,
            "out_ab_alpha": 0, "out_cd_alpha": 0,
            "out_mux_sum_alpha": 1, "out_map_alpha": 0,
        }]
        lo = _evaluate_generic_shader_pixel(maps, stages, 0.5, 0.5, 0.0, 0.0)
        hi = _evaluate_generic_shader_pixel(maps, stages, 0.5, 0.5, 0.0, 1.0)
        self.assertAlmostEqual(lo[1], 0.5, places=2)
        self.assertAlmostEqual(hi[1], 1.0, places=2)
        self.assertAlmostEqual(lo[3], 200 / 255.0, places=2)

    def test_chicago_shader_multistage_blend(self):
        dust = _solid_image(4, 4, (128, 128, 128, 255))
        mask = _solid_image(4, 4, (0, 255, 0, 200))
        common = {
            "u_clamped": False, "v_clamped": False,
            "u_scale": 1.0, "v_scale": 1.0, "u_offset": 0.0, "v_offset": 0.0,
            "u_anim_function": 0, "u_anim_period": 1.0, "u_anim_phase": 0.0, "u_anim_scale": 1.0,
            "v_anim_function": 0, "v_anim_period": 1.0, "v_anim_phase": 0.0, "v_anim_scale": 1.0,
        }
        maps = [
            {**common, "image": dust, "color_function": 2, "alpha_function": 2},  # multiply
            {**common, "image": mask, "color_function": 0, "alpha_function": 0},
        ]
        r, g, b, a = _evaluate_chicago_shader_pixel(maps, 0.5, 0.5, 0.0)
        self.assertAlmostEqual(r, 0.0, places=3)
        self.assertAlmostEqual(g, 128 / 255.0, places=3)
        self.assertAlmostEqual(b, 0.0, places=3)
        self.assertAlmostEqual(a, 200 / 255.0, places=3)

    def test_pack_roundtrip_and_determinism(self):
        xbox = [_make_frame(i, seed=1) for i in range(8)]
        pc = [_make_frame(i, seed=7) for i in range(8)]
        pack1 = encode_teleporter_pack([(0, xbox), (1, pc)])
        pack2 = encode_teleporter_pack([(0, xbox), (1, pc)])
        self.assertEqual(pack1, pack2)
        self.assertEqual(len(pack1), 17 * SECTOR_BYTES)

        parsed = verify_teleporter_pack(pack1)
        self.assertEqual(parsed["total_rows"], 16)
        self.assertEqual(parsed["counts"], {0: 8, 1: 8})
        for idx, row in enumerate(parsed["rows"]):
            self.assertEqual(row["offset"], SECTOR_BYTES * (1 + idx))
            self.assertEqual(row["bytes"], 544)
            self.assertEqual(row["format"], FORMAT_CLUT4)
            self.assertEqual(row["blend"], BLEND_HALF)

    def test_receiver_pairs_and_positions(self):
        from installer.gameplay_teleporter_fx import (
            BLEND_OPAQUE, FLAG_RECEIVER_BASE, FLAG_RECEIVER_CONE, RECEIVER_ROWS,
        )
        # Structural fixtures only, with unique spawn keys and noncoincident pivots.
        sites = [dict(map=j, exit=(1, 2, 3), position=(2, 4, 6)) for j in range(14)]
        first = _make_frame(0)
        frames = [first] + [dict(first, frame=j+1,
                         flags=FLAG_RECEIVER_CONE if j%2 else FLAG_RECEIVER_BASE,
                         blend=BLEND_HALF if j%2 else BLEND_OPAQUE)
                         for j in range(RECEIVER_ROWS)]
        data = encode_teleporter_pack([(0, frames), (1, frames)], sites)
        result = verify_teleporter_pack(data)
        self.assertEqual(result["version"], 2)
        self.assertEqual(result["sites"][4], (4,1,2,3,2,4,6))
        self.assertEqual(result["rows"][0]["offset"], SECTOR_BYTES*2)
        for off in (SECTOR_BYTES + 8, HEADER.size + ROW.size + 11, HEADER.size + 2*ROW.size + 9):
            damaged = bytearray(data)
            damaged[off] ^= 1
            with self.assertRaises(SourceError):
                verify_teleporter_pack(damaged)
        for bad in (sites[:-1], sites[:-1]+sites[:1], sites[:-1]+[dict(sites[-1],map=19)]):
            with self.assertRaises(SourceError):
                encode_teleporter_pack([(0, frames), (1, frames)], bad)
        with self.assertRaises(SourceError):
            encode_teleporter_pack([(0,frames[:-1]), (1,frames)], sites)

    def test_verify_rejects_corrupt_crc_header_and_bounds(self):
        xbox = [_make_frame(0, seed=1)]
        pc = [_make_frame(0, seed=2)]
        valid = bytearray(encode_teleporter_pack([(0, xbox), (1, pc)]))

        # 1. Corrupt payload byte -> CRC32 mismatch.
        bad_crc = bytearray(valid)
        bad_crc[SECTOR_BYTES + 40] ^= 0xFF
        with self.assertRaises(SourceError) as ctx:
            verify_teleporter_pack(bytes(bad_crc))
        self.assertEqual(ctx.exception.code, "INTEGRITY")

        # 2. Bad magic.
        bad_magic = bytearray(valid)
        bad_magic[0:4] = b"NOPE"
        with self.assertRaises(SourceError) as ctx:
            verify_teleporter_pack(bytes(bad_magic))
        self.assertEqual(ctx.exception.code, "INTEGRITY")

        # 3. Non-sector-aligned truncation.
        with self.assertRaises(SourceError) as ctx:
            verify_teleporter_pack(bytes(valid[:-1]))
        self.assertEqual(ctx.exception.code, "INTEGRITY")

        # 4. Out-of-range anchor_y (> height).
        bad_extent = bytearray(valid)
        row = list(ROW.unpack_from(bad_extent, HEADER.size))
        row[11] = row[9] + 1  # anchor_y > height
        ROW.pack_into(bad_extent, HEADER.size, *row)
        with self.assertRaises(SourceError) as ctx:
            verify_teleporter_pack(bytes(bad_extent))
        self.assertEqual(ctx.exception.code, "INTEGRITY")

        # 5. Missing PC edition (only Xbox rows).
        one_edition = bytearray(SECTOR_BYTES)
        f = xbox[0]
        ROW.pack_into(
            one_edition, HEADER.size,
            0, 0, f["width"], f["height"], f["format"], f["blend"], f["frame_ticks"], f["flags"],
            *f["extent"], SECTOR_BYTES, len(f["payload"]), f["crc32"],
        )
        one_edition.extend(f["payload"])
        one_edition.extend(bytes(-len(one_edition) % SECTOR_BYTES))
        HEADER.pack_into(one_edition, 0, b"HCTP", 1, 1, len(one_edition))
        with self.assertRaises(SourceError) as ctx:
            verify_teleporter_pack(bytes(one_edition))
        self.assertEqual(ctx.exception.code, "MISSING_SOURCE")


if __name__ == "__main__":
    unittest.main()

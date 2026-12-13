import struct
import unittest

from installer.cache_reader import SourceError
from installer.gameplay_actor_colors import (
    CLUT4_FLAG,
    CLUT4_OPAQUE_COLORS,
    COLORS,
    LIVE_POSES,
    RASTER_HEIGHT,
    TEAM_COLORS,
    V4_ANGLES,
    V4_POSES,
    encode_actor_bank_v3,
    encode_actor_bank_v4,
)
from installer.source_surface_cache import decode_clut4


def _make_masked_sprite(width, height, seed):
    pixels = []
    for y in range(height):
        for x in range(width):
            if x == 0 or y == 0:
                pixels.append(0)
                continue
            mask = 255 if (x + y) % 2 == 0 else 0
            r = (40 + x * 7 + seed * 11) & 255
            g = (60 + y * 9 + seed * 5) & 255
            b = (80 + (x + y) * 3 + seed * 13) & 255
            pixels.append((1 << 32) | (mask << 24) | (b << 16) | (g << 8) | r)
    return (width, height), pixels, {"pose": f"pose-{seed}"}


class ActorColorV3Tests(unittest.TestCase):
    def test_live_pose_recipe_has_eight_poses(self):
        self.assertEqual(len(LIVE_POSES), 8)
        self.assertEqual([row[0] for row in LIVE_POSES],
                         ["idle", "run-0", "run-1", "run-2", "run-3", "crouch", "airborne", "fire"])
        self.assertEqual(CLUT4_OPAQUE_COLORS, 14)
        self.assertEqual(RASTER_HEIGHT, 96)

    def test_encode_actor_bank_v3_layout_and_clut4_roundtrip(self):
        dims = [(32, 62), (32, 61), (32, 54), (32, 62), (32, 54), (32, 43), (32, 66), (32, 65)]
        editions = [
            tuple(_make_masked_sprite(w, h, i + ed * 16) for i, (w, h) in enumerate(dims))
            for ed in range(2)
        ]
        profile_colors = [((i * 13) & 255, (i * 29) & 255, (i * 47) & 255) for i in range(COLORS)]
        bank, meta = encode_actor_bank_v3(editions, profile_colors, TEAM_COLORS)

        magic, version, colors, pose_count, flags = struct.unpack_from(">4s4H", bank, 0)
        self.assertEqual(magic, b"HCCS")
        self.assertEqual(version, 3)
        self.assertEqual(colors, COLORS)
        self.assertEqual(pose_count, 8)
        self.assertEqual(flags, CLUT4_FLAG)

        expected_stride = sum(32 + (w * h) // 2 for w, h in dims)
        expected_total = 12 + 2 * 8 * 4 + 2 * (COLORS + len(TEAM_COLORS)) * expected_stride
        self.assertEqual(len(bank), expected_total)
        self.assertEqual(len(meta), 2)
        self.assertEqual(meta[0]["color_stride"], expected_stride)
        self.assertEqual(meta[0]["offset"], 12 + 2 * 8 * 4)
        self.assertEqual(meta[1]["offset"], meta[0]["offset"] + COLORS * expected_stride)
        self.assertEqual(meta[0]["team_offset"], meta[1]["offset"] + COLORS * expected_stride)
        self.assertEqual(meta[1]["team_offset"], meta[0]["team_offset"] + len(TEAM_COLORS) * expected_stride)

        # Verify VRAM budget for 4 distinct FFA actors fits <= 32 KB.
        self.assertLessEqual(meta[0]["vram_bytes_per_actor"] * 4, 32 * 1024)

        # Verify every pose frame in both profile and team blocks decodes cleanly.
        for ed_idx, ed_meta in enumerate(meta):
            for base_offset, count in ((ed_meta["offset"], COLORS), (ed_meta["team_offset"], len(TEAM_COLORS))):
                for c in range(count):
                    for p_idx, (w, h) in enumerate(dims):
                        p_off = base_offset + c * expected_stride + ed_meta["poses"][p_idx]["pose_offset"]
                        fbytes = 32 + (w * h) // 2
                        frame = bank[p_off:p_off + fbytes]
                        decoded = decode_clut4(frame, width=w, height=h)
                        self.assertEqual(len(decoded), w * h)
                        self.assertEqual(decoded[0], 0)
                        self.assertTrue(any(px & 0x8000 for px in decoded))

        # Verify red and blue team poses produce distinct CLUT palettes.
        red_off = meta[0]["team_offset"]
        blue_off = meta[0]["team_offset"] + expected_stride
        self.assertNotEqual(bank[red_off:red_off + 32], bank[blue_off:blue_off + 32])

    def test_encode_actor_bank_v3_rejects_bad_counts(self):
        pose = _make_masked_sprite(16, 8, 0)
        colors = [(255, 0, 0)] * COLORS
        with self.assertRaises(SourceError):
            encode_actor_bank_v3([(pose,)], colors)
        with self.assertRaises(SourceError):
            encode_actor_bank_v3([(pose,), (pose, pose)], colors)
        with self.assertRaises(SourceError):
            encode_actor_bank_v3([(pose,), (pose,)], colors[:-1])


class ActorColorV4CubemapSpecularTests(unittest.TestCase):
    def _make_v4_edition(self, edition_name):
        pose_dims = tuple((row[5], row[6]) for row in V4_POSES)
        tiles = []
        for p_idx, (w, h) in enumerate(pose_dims):
            for a_idx in range(len(V4_ANGLES)):
                grid = [0] * (w * h)
                for y in range(2, h - 2):
                    for x in range(4, w - 4):
                        border = (x == 4 or x == w - 5 or y == 2 or y == h - 3)
                        if border:
                            mask = 255
                            fresnel = 230
                            noise = ((x * 29 + y * 43 + p_idx * 17 + a_idx * 13) & 255)
                            sr5, sg5, sb5 = 10, 11, 10
                        elif (x + y) % 5 == 0:
                            mask = 0
                            fresnel = 30
                            noise = 60
                            sr5, sg5, sb5 = 3, 3, 3
                        else:
                            mask = 255
                            fresnel = 90 + ((x * 7 + y * 5) & 63)
                            noise = 110
                            # Simulate owned cyborg reflection cubemap specular highlight ramp.
                            grad = 4 + ((x + y) % 10)
                            sr5, sg5, sb5 = grad, min(31, grad + 1), grad
                        r = 90 + ((x * 5) & 63)
                        g = 95 + ((y * 3) & 63)
                        b = 90 + (((x + y) * 3) & 63)
                        grid[y * w + x] = (
                            (sb5 << 59)
                            | (sg5 << 54)
                            | (sr5 << 49)
                            | (1 << 48)
                            | (noise << 40)
                            | (fresnel << 32)
                            | (mask << 24)
                            | (b << 16)
                            | (g << 8)
                            | r
                        )
                tiles.append(((w, h), grid))
        return {
            "edition": edition_name,
            "map": "beavercreek" if edition_name == "xbox" else "timberland",
            "pose_dims": pose_dims,
            "tiles": tuple(tiles),
            "poses": [],
            "noise": {},
            "trace": {},
        }

    def test_mounted_animation_order_and_sprite_budget(self):
        self.assertEqual([p[1] for p in V4_POSES[14:]], [
            "W-driver unarmed idle", "W-gunner fixed idle", "W-passenger rifle idle",
            "G-driver unarmed idle", "GT-gunner fixed idle", "scorpionLF rifle idle"])
        total = 4 * 13 * 32
        for pose in V4_POSES:
            tile_bytes = pose[5] * pose[6] // 2
            self.assertEqual(tile_bytes % 32, 0)
            total += tile_bytes * len(V4_ANGLES)
        self.assertLessEqual((total + 127) & ~127, 48 * 1024)

    def test_black_armor_renders_glossy_gunmetal_from_cubemap_specular(self):
        editions = [self._make_v4_edition("xbox"), self._make_v4_edition("pc")]
        profile_colors = [(255, 255, 255), (0, 0, 0)] + [
            ((i * 29) & 255, (i * 53) & 255, (i * 89) & 255) for i in range(2, COLORS)
        ]
        bank, meta = encode_actor_bank_v4(editions, profile_colors, TEAM_COLORS)
        self.assertEqual(bank[:4], b"HCCS")
        for ed_meta in meta:
            # Color 1 is Black (0, 0, 0) in Halo CE multiplayer profile palette.
            black_off = ed_meta["profile_clut_offset"] + 1 * 32
            black_clut = struct.unpack_from(">16H", bank, black_off)
            self.assertEqual(black_clut[0], 0)
            # Armor ramp (indices 5..11) must NOT collapse to flat 0x8000 pitch black!
            armor_lums = []
            for entry in black_clut[5:12]:
                self.assertTrue(entry & 0x8000)
                r, g, b = entry & 31, (entry >> 5) & 31, (entry >> 10) & 31
                armor_lums.append(r + g + b)
            self.assertTrue(all(lum >= 12 for lum in armor_lums), f"Black armor too dark: {armor_lums}")
            self.assertGreater(max(armor_lums), min(armor_lums), "Black armor lacks specular shading gradient")
            # Fresnel rim indices 12..15 must also reflect cubemap sheen.
            for entry in black_clut[12:16]:
                r, g, b = entry & 31, (entry >> 5) & 31, (entry >> 10) & 31
                self.assertGreaterEqual(r + g + b, 24)


if __name__ == "__main__":
    unittest.main()

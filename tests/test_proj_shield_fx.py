"""Unit tests for the owned-source projectile and shield FX disc-bank cooker."""

import json
from pathlib import Path
import shutil
import struct
import unittest
from uuid import uuid4

from installer.cache_reader import SourceError
from installer.gameplay_proj_shield_fx import (
    EDITION_PC,
    EDITION_XBOX,
    PROJ_BLEND_HALF,
    PROJ_BLEND_MESH,
    PROJ_BLEND_OPAQUE,
    PROJ_FILENAME,
    PROJ_FLAG_AGE_INDEXED,
    PROJ_FLAG_STREAK,
    PROJ_FLAME_COOKED_FRAMES,
    PROJ_FLAME_MAX_FRAMES,
    PROJ_FRAME,
    PROJ_HEADER,
    PROJ_SCHEMA,
    PROJ_SLOT,
    PROJ_TEX_CLUT4,
    PROJ_VISUAL_COUNT,
    PROJ_VISUAL_FLAMETHROWER,
    PROJ_VISUAL_FUEL_ROD,
    PROJ_VISUAL_NEEDLER,
    PROJ_VISUAL_PLASMA_PISTOL_CHARGED,
    PROJ_VISUAL_PLASMA_PISTOL_TAP,
    PROJ_VISUAL_PLASMA_RIFLE,
    PROJ_VISUAL_ROCKET,
    PROJ_VISUAL_TANK_SHELL,
    PROJ_VISUAL_GUN_TURRET,
    Q16_ONE,
    SECTOR_BYTES,
    SHIELD_BLEND_HALF,
    SHIELD_BLEND_MESH,
    SHIELD_BLEND_OPAQUE,
    SHIELD_FILENAME,
    SHIELD_FRAME,
    SHIELD_FX_COUNT,
    SHIELD_FX_DEPLETE,
    SHIELD_FX_HIT,
    SHIELD_FX_OVERSHIELD,
    SHIELD_HEADER,
    SHIELD_SCHEMA,
    SHIELD_SLOT,
    ProjSlotSpec,
    ShieldSlotSpec,
    build_projectile_fx_pack,
    build_shield_fx_pack,
    encode_projectile_fx_bank,
    encode_shield_fx_bank,
    quantize_clut4_frame,
    resample_rgba,
    validate_projectile_fx_bank,
    validate_shield_fx_bank,
)
from installer.source_pack import SourcePack, encode_pack
from installer.source_surface_cache import decode_clut4


def _rgba_disc(width, height, color, *, alpha=255, bg=(0, 0, 0, 255)):
    """Build a simple deterministic test RGBA bitmap (test fixture only)."""
    out = bytearray(width * height * 4)
    cx = (width - 1) * 0.5
    cy = (height - 1) * 0.5
    rx = max(1.0, width * 0.35)
    ry = max(1.0, height * 0.35)
    for y in range(height):
        for x in range(width):
            dx = (x - cx) / rx
            dy = (y - cy) / ry
            idx = (y * width + x) * 4
            if dx * dx + dy * dy <= 1.0:
                out[idx : idx + 4] = bytes((color[0], color[1], color[2], alpha))
            else:
                out[idx : idx + 4] = bytes(bg)
    return bytes(out)


def _make_proj_slots():
    tap = (quantize_clut4_frame(_rgba_disc(24, 24, (80, 220, 90)), 24, 24, 16, 16, blend=PROJ_BLEND_HALF),)
    charged = (quantize_clut4_frame(_rgba_disc(32, 32, (120, 255, 130)), 32, 32, 16, 16, blend=PROJ_BLEND_HALF),)
    rifle = (quantize_clut4_frame(_rgba_disc(32, 32, (60, 180, 255)), 32, 32, 16, 16, blend=PROJ_BLEND_HALF),)
    needler_x = (quantize_clut4_frame(_rgba_disc(32, 32, (180, 20, 200)), 32, 32, 16, 16, blend=PROJ_BLEND_HALF),)
    needler_p = (quantize_clut4_frame(_rgba_disc(32, 32, (200, 30, 220)), 32, 32, 16, 16, blend=PROJ_BLEND_HALF),)
    fuel = (quantize_clut4_frame(_rgba_disc(32, 32, (60, 240, 120)), 32, 32, 16, 16, blend=PROJ_BLEND_HALF),)
    flame = tuple(
        quantize_clut4_frame(
            _rgba_disc(36, 36, (255, min(255, 100 + i * 2), 24)),
            36,
            36,
            16,
            16,
            blend=PROJ_BLEND_HALF,
        )
        for i in range(PROJ_FLAME_MAX_FRAMES)
    )
    rocket = (
        quantize_clut4_frame(
            _rgba_disc(32, 32, (200, 200, 200), alpha=220, bg=(0, 0, 0, 0)),
            32,
            32,
            16,
            16,
            blend=PROJ_BLEND_HALF,
            additive=False,
            tint=(1.0, 0.75, 0.2),
        ),
    )
    tank = (quantize_clut4_frame(_rgba_disc(32, 32, (240, 220, 150)), 32, 32, 16, 16, blend=PROJ_BLEND_HALF),)
    turret = (quantize_clut4_frame(_rgba_disc(32, 32, (255, 150, 150)), 32, 32, 16, 16, blend=PROJ_BLEND_HALF),)

    slots = []
    for ed in (EDITION_XBOX, EDITION_PC):
        ext = (Q16_ONE // 4, Q16_ONE // 4, Q16_ONE // 8, Q16_ONE // 8)
        slots.extend(
            (
                ProjSlotSpec(ed, PROJ_VISUAL_PLASMA_PISTOL_TAP, 1, PROJ_BLEND_HALF, 0, 256, 0, ext, tap),
                ProjSlotSpec(ed, PROJ_VISUAL_PLASMA_PISTOL_CHARGED, 1, PROJ_BLEND_HALF, PROJ_FLAG_STREAK, 256, Q16_ONE // 2, ext, charged),
                ProjSlotSpec(ed, PROJ_VISUAL_PLASMA_RIFLE, 1, PROJ_BLEND_HALF, PROJ_FLAG_STREAK, 256, Q16_ONE // 2, ext, rifle),
                ProjSlotSpec(ed, PROJ_VISUAL_NEEDLER, 1, PROJ_BLEND_HALF, PROJ_FLAG_STREAK, 256, Q16_ONE // 3, ext, needler_x if ed == EDITION_XBOX else needler_p),
                ProjSlotSpec(ed, PROJ_VISUAL_FUEL_ROD, 1, PROJ_BLEND_HALF, PROJ_FLAG_STREAK, 256, Q16_ONE, ext, fuel),
                ProjSlotSpec(ed, PROJ_VISUAL_FLAMETHROWER, 1, PROJ_BLEND_HALF, PROJ_FLAG_AGE_INDEXED, 512, 0, ext, flame),
                ProjSlotSpec(ed, PROJ_VISUAL_ROCKET, 1, PROJ_BLEND_HALF, PROJ_FLAG_STREAK, 256, Q16_ONE, ext, rocket),
                ProjSlotSpec(ed, PROJ_VISUAL_TANK_SHELL, 1, PROJ_BLEND_HALF, PROJ_FLAG_STREAK, 256, Q16_ONE, ext, tank),
                ProjSlotSpec(ed, PROJ_VISUAL_GUN_TURRET, 1, PROJ_BLEND_HALF, PROJ_FLAG_STREAK, 256, Q16_ONE // 2, ext, turret),
            )
        )
    return slots


def _make_shield_slots():
    hit = tuple(
        quantize_clut4_frame(_rgba_disc(32, 32, (255, 200 - i * 8, 90)), 32, 32, 24, 24, blend=SHIELD_BLEND_HALF)
        for i in range(8)
    )
    deplete = tuple(
        quantize_clut4_frame(_rgba_disc(36, 24, (255, 220 - i * 12, 80)), 36, 24, 32, 24, blend=SHIELD_BLEND_HALF)
        for i in range(4)
    )
    overshield = tuple(
        quantize_clut4_frame(_rgba_disc(36, 24, (120, 140 + i * 12, 255)), 36, 24, 32, 24, blend=SHIELD_BLEND_MESH)
        for i in range(5)
    )
    slots = []
    for ed in (EDITION_XBOX, EDITION_PC):
        slots.extend(
            (
                ShieldSlotSpec(ed, SHIELD_FX_HIT, 2, SHIELD_BLEND_HALF, 320, hit),
                ShieldSlotSpec(ed, SHIELD_FX_DEPLETE, 3, SHIELD_BLEND_HALF, 384, deplete),
                ShieldSlotSpec(ed, SHIELD_FX_OVERSHIELD, 3, SHIELD_BLEND_MESH, 320, overshield),
            )
        )
    return slots


class ProjShieldFxQuantizeTests(unittest.TestCase):
    def test_resample_and_clut4_deterministic_and_reserved_indices(self):
        src = _rgba_disc(36, 36, (250, 140, 32))
        a = quantize_clut4_frame(src, 36, 36, 16, 16, blend=PROJ_BLEND_HALF, additive=True)
        b = quantize_clut4_frame(src, 36, 36, 16, 16, blend=PROJ_BLEND_HALF, additive=True)
        self.assertEqual(a, b)
        self.assertEqual(len(a.payload), 32 + 16 * 16 // 2)
        decoded = decode_clut4(a.payload, width=16, height=16)
        self.assertEqual(decoded[0], 0)
        self.assertTrue(any(pixel & 0x8000 for pixel in decoded))
        table = struct.unpack_from(">16H", a.payload, 0)
        self.assertEqual(table[0], 0)
        self.assertEqual(table[15], 0)

    def test_quantize_fails_closed_on_empty_or_bad_inputs(self):
        empty = bytes(16 * 16 * 4)
        with self.assertRaises(SourceError):
            quantize_clut4_frame(empty, 16, 16, 16, 16, blend=PROJ_BLEND_HALF)
        solid = _rgba_disc(16, 16, (200, 100, 50))
        with self.assertRaises(SourceError):
            quantize_clut4_frame(solid, 16, 16, 12, 16, blend=PROJ_BLEND_HALF)
        with self.assertRaises(SourceError):
            quantize_clut4_frame(solid, 16, 16, 16, 16, blend=PROJ_BLEND_HALF, tint=(1.5, 1.0, 1.0))
        with self.assertRaises(SourceError):
            resample_rgba(solid[:-4], 16, 16, 8, 8)


class ProjFxBankContractTests(unittest.TestCase):
    def test_roundtrip_and_edition_dedup(self):
        slots = _make_proj_slots()
        bank = encode_projectile_fx_bank(slots)
        self.assertEqual(len(bank) % SECTOR_BYTES, 0)
        summary = validate_projectile_fx_bank(bank)
        self.assertEqual(summary["slot_rows"], 18)
        # 67 shared frames + 2 edition-distinct needler frames = 69 unique rows.
        self.assertEqual(summary["frame_rows"], 69)
        self.assertEqual(summary["index_bytes"], SECTOR_BYTES)
        self.assertEqual(summary["editions"][EDITION_XBOX]["frames"], 68)
        self.assertEqual(summary["editions"][EDITION_PC]["frames"], 68)
        self.assertEqual(summary["editions"][EDITION_XBOX]["vram_bytes"], 68 * 160)
        self.assertEqual(len(summary["editions"][EDITION_XBOX]["slots"]), PROJ_VISUAL_COUNT)
        self.assertEqual(len(summary["editions"][EDITION_PC]["slots"]), PROJ_VISUAL_COUNT)

    def test_corruption_and_bounds_fail_closed(self):
        bank = bytearray(encode_projectile_fx_bank(_make_proj_slots()))

        bad_magic = bytearray(bank)
        bad_magic[0:4] = b"XXXX"
        with self.assertRaises(SourceError):
            validate_projectile_fx_bank(bytes(bad_magic))

        bad_crc = bytearray(bank)
        bad_crc[SECTOR_BYTES + 40] ^= 0xFF
        with self.assertRaises(SourceError):
            validate_projectile_fx_bank(bytes(bad_crc))

        bad_size = bytearray(bank[:-SECTOR_BYTES])
        with self.assertRaises(SourceError):
            validate_projectile_fx_bank(bytes(bad_size))

        # Corrupt slot 0 trail_length_q16 to negative.
        bad_trail = bytearray(bank)
        struct.pack_into(">i", bad_trail, PROJ_HEADER.size + 12, -1)
        with self.assertRaises(SourceError):
            validate_projectile_fx_bank(bytes(bad_trail))

        # Corrupt slot 0 frame_ticks to 0.
        bad_ticks = bytearray(bank)
        bad_ticks[PROJ_HEADER.size + 2] = 0
        with self.assertRaises(SourceError):
            validate_projectile_fx_bank(bytes(bad_ticks))

    def test_non_flame_slot_frame_cap_enforced(self):
        fr = quantize_clut4_frame(_rgba_disc(16, 16, (100, 200, 100)), 16, 16, 16, 16, blend=PROJ_BLEND_OPAQUE)
        ext = (Q16_ONE // 4, Q16_ONE // 4, Q16_ONE // 8, Q16_ONE // 8)
        too_many = [ProjSlotSpec(EDITION_XBOX, PROJ_VISUAL_ROCKET, 1, PROJ_BLEND_OPAQUE, 0, 256, 0, ext, (fr,) * 17)]
        with self.assertRaises(SourceError):
            encode_projectile_fx_bank(too_many)


class ShieldFxBankContractTests(unittest.TestCase):
    def test_roundtrip_and_blend_enum_order(self):
        slots = _make_shield_slots()
        bank = encode_shield_fx_bank(slots)
        self.assertEqual(len(bank) % SECTOR_BYTES, 0)
        summary = validate_shield_fx_bank(bank)
        self.assertEqual(summary["slot_rows"], 6)
        self.assertEqual(summary["frame_rows"], 17)
        self.assertEqual(summary["index_bytes"], SECTOR_BYTES)
        self.assertEqual(summary["editions"][EDITION_XBOX]["frames"], 17)
        self.assertEqual(summary["editions"][EDITION_PC]["frames"], 17)
        self.assertEqual(summary["editions"][EDITION_XBOX]["vram_bytes"], 8 * 320 + 4 * 416 + 5 * 416)
        self.assertEqual(summary["editions"][EDITION_XBOX]["slots"][SHIELD_FX_HIT]["blend"], SHIELD_BLEND_HALF)
        self.assertEqual(summary["editions"][EDITION_XBOX]["slots"][SHIELD_FX_OVERSHIELD]["blend"], SHIELD_BLEND_MESH)

    def test_corruption_and_bounds_fail_closed(self):
        bank = bytearray(encode_shield_fx_bank(_make_shield_slots()))

        bad_magic = bytearray(bank)
        bad_magic[0:4] = b"HCPF"
        with self.assertRaises(SourceError):
            validate_shield_fx_bank(bytes(bad_magic))

        bad_crc = bytearray(bank)
        bad_crc[SECTOR_BYTES + 32] ^= 0x55
        with self.assertRaises(SourceError):
            validate_shield_fx_bank(bytes(bad_crc))

        bad_blend = bytearray(bank)
        bad_blend[SHIELD_HEADER.size + 3] = 3
        with self.assertRaises(SourceError):
            validate_shield_fx_bank(bytes(bad_blend))

        # Exceeding 32 frames per edition fails closed.
        fr = quantize_clut4_frame(_rgba_disc(16, 16, (100, 180, 255)), 16, 16, 16, 16, blend=SHIELD_BLEND_OPAQUE)
        overflow = [
            ShieldSlotSpec(EDITION_XBOX, SHIELD_FX_HIT, 1, SHIELD_BLEND_OPAQUE, 256, (fr,) * 16),
            ShieldSlotSpec(EDITION_XBOX, SHIELD_FX_DEPLETE, 1, SHIELD_BLEND_OPAQUE, 256, (fr,) * 16),
            ShieldSlotSpec(EDITION_XBOX, SHIELD_FX_OVERSHIELD, 1, SHIELD_BLEND_OPAQUE, 256, (fr,) * 1),
        ]
        with self.assertRaises(SourceError):
            encode_shield_fx_bank(overflow)


class EndToEndFixtureCookTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(".private/build") / f"test-proj-shield-fx-{uuid4().hex}"
        self.root.mkdir(parents=True, exist_ok=False)

    def tearDown(self):
        if self.root.exists():
            shutil.rmtree(self.root)

    def _build_fixture_inputs(self):
        chunks = {}

        def add_seq(page_seqs, seq_key, tag, datum, frames_rgba, w, h):
            frames = []
            for idx, rgba in enumerate(frames_rgba):
                cname = f"frames/{seq_key}-{idx}.rgba"
                chunks[cname] = rgba
                frames.append({"chunk": cname, "image": 0, "rect": [0, 0, w, h], "registration": None, "uv": None})
            page_seqs[seq_key] = {"datum": datum, "sequence": 0, "tag": tag, "frames": frames}

        def emitter_raw(a, r, g, b):
            buf = bytearray(232)
            struct.pack_into("<4f", buf, 176, a, r, g, b)
            struct.pack_into("<4f", buf, 192, a, r, g, b)
            return buf.hex()

        maps = []
        gameplay_dir = self.root / "gameplay"
        gameplay_dir.mkdir()
        for ed_name, map_name, src_sha, nd_color in (
            ("xbox", "beavercreek", "aa" * 32, (180, 20, 200)),
            ("pc", "dangercanyon", "bb" * 32, (200, 30, 220)),
        ):
            seqs = {}
            add_seq(seqs, "tap-0", "effects\\decals\\bullet holes\\bitmaps\\plasma green inner glow", 101, [_rgba_disc(24, 24, (60, 200, 70))], 24, 24)
            add_seq(seqs, "chg-0", "weapons\\plasma pistol\\bitmaps\\pistol charged contrail", 102, [_rgba_disc(32, 32, (80, 240, 100))], 32, 32)
            add_seq(seqs, "pr-0", "weapons\\plasma rifle\\bitmaps\\plasma rifle contrail", 103, [_rgba_disc(32, 32, (60, 180, 255))], 32, 32)
            add_seq(seqs, "nd-0", "weapons\\needler\\bitmaps\\needler contrail", 104, [_rgba_disc(32, 32, nd_color)], 32, 32)
            add_seq(seqs, "rk-0", "weapons\\rocket launcher\\bitmaps\\exhaust contrail", 105, [_rgba_disc(32, 32, (192, 192, 192), alpha=200, bg=(0, 0, 0, 0))], 32, 32)
            add_seq(seqs, "smk-0", "effects\\particles\\solid\\bitmaps\\smoke", 111, [_rgba_disc(24, 24, (180, 180, 180), alpha=200, bg=(0, 0, 0, 0)) for _ in range(3)], 24, 24)
            add_seq(seqs, "flr-0", "effects\\particles\\lens flare\\bitmaps\\flares_generic", 108, [_rgba_disc(24, 24, (255, 220, 140))], 24, 24)
            add_seq(seqs, "orb-0", "effects\\particles\\lens flare\\bitmaps\\flares pr overcharge", 109, [_rgba_disc(24, 24, (120, 255, 130))], 24, 24)
            add_seq(seqs, "sn-0", "weapons\\sniper rifle\\bitmaps\\sniper contrail", 110, [_rgba_disc(32, 32, (240, 220, 180))], 32, 32)
            add_seq(seqs, "sh-hit-0", "effects\\particles\\energy\\bitmaps\\shield c generic", 201, [_rgba_disc(32, 32, (180, 180, 160)) for _ in range(8)], 32, 32)
            add_seq(seqs, "sh-dep-0", "effects\\particles\\energy\\bitmaps\\shield jackal spark", 202, [_rgba_disc(36, 24, (200, 200, 180)) for _ in range(4)], 36, 24)
            add_seq(seqs, "sh-os-0", "effects\\particles\\energy\\bitmaps\\shield jackal bolt", 203, [_rgba_disc(36, 24, (140, 80, 240)) for _ in range(5)], 36, 24)
            weapons = [
                {"weapon": 3, "triggers": [{"attachments": [{"tag": {"class": "cont", "path": "weapons\\rocket launcher\\exhaust"}, "contrail": {"sequences": ["rk-0"], "states": [{"width": 0.15, "color_lower": [1.0, 0.98, 0.74, 0.0], "color_upper": [1.0, 1.0, 0.73, 0.24]}]}}]}]},
                {"weapon": 4, "triggers": [{"attachments": [{"tag": {"class": "cont", "path": "weapons\\needler\\needler"}, "contrail": {"sequences": ["nd-0"], "states": [{"width": 0.04, "color_lower": [1.0, 1.0, 1.0, 1.0], "color_upper": [1.0, 1.0, 1.0, 1.0]}]}}]}]},
                {"weapon": 5, "triggers": [{"attachments": [{"tag": {"class": "cont", "path": "weapons\\plasma rifle\\plasma"}, "contrail": {"sequences": ["pr-0"], "states": [{"width": 0.10, "color_lower": [1.0, 1.0, 1.0, 1.0], "color_upper": [1.0, 1.0, 1.0, 1.0]}]}}]}]},
                {"weapon": 7, "triggers": [{}, {"attachments": [{"tag": {"class": "cont", "path": "weapons\\plasma rifle\\plasma charged bolt"}, "contrail": {"sequences": ["chg-0"], "states": [{"width": 0.50, "color_lower": [1.0, 1.0, 1.0, 1.0], "color_upper": [1.0, 1.0, 1.0, 1.0]}]}}]}]},
            ]
            if ed_name == "pc":
                add_seq(seqs, "fr-0", "weapons\\fuel rod gun\\bitmaps\\shadow beam contrail", 106, [_rgba_disc(32, 32, (80, 220, 130))], 32, 32)
                add_seq(seqs, "fl-0", "weapons\\flamethrower\\bitmaps\\cloud fire", 107, [_rgba_disc(36, 36, (250, 130 + (i % 60), 24)) for i in range(60)], 36, 36)
                weapons.append({"weapon": 8, "triggers": [{"attachments": [{"tag": {"class": "cont", "path": "weapons\\plasma_cannon\\plasma_cannon_tail"}, "contrail": {"sequences": ["fr-0"], "states": [{"width": 0.15, "color_lower": [1.0, 0.0, 1.0, 0.0], "color_upper": [1.0, 0.0, 1.0, 0.0]}]}}]}]})

            page = {
                "map": map_name,
                "edition": ed_name,
                "source_sha256": src_sha,
                "imported_weapons": [{"weapon": 8}, {"weapon": 9}] if ed_name == "xbox" else [],
                "sequences": seqs,
                "weapons": weapons,
                "surface_effects": {
                    "cyb_hit": {
                        "source": {"path": "weapons\\assault rifle\\effects\\impact cyborg shield"},
                        "events": [{"particles": [{"emitter": {"bitmap": {"path": "effects\\particles\\energy\\bitmaps\\shield jackal spark"}, "raw": emitter_raw(1.0, 1.0, 0.816, 0.392)}}]}],
                    }
                },
            }
            page_chunk = f"pages/{ed_name}-{map_name}.json"
            chunks[page_chunk] = json.dumps(page, sort_keys=True).encode("utf-8")
            maps.append({"map": map_name, "edition": ed_name, "source_sha256": src_sha, "chunk": page_chunk})

            gp_doc = {
                "edition": ed_name,
                "map": map_name,
                "source_sha256": src_sha,
                "source": {
                    "health": {
                        "shield_effects": {
                            "damaged": None,
                            "recharging": None,
                            "depleted": {
                                "source": {"class": "effe", "datum": 999, "path": "characters\\cyborg\\cyborg shield depletion"},
                                "events": [
                                    {
                                        "event": 0,
                                        "particles": [
                                            {
                                                "emitter": 1,
                                                "bitmap": {"class": "bitm", "datum": 202, "path": "effects\\particles\\energy\\bitmaps\\shield jackal spark"},
                                                "raw": emitter_raw(1.0, 1.0, 0.835, 0.333),
                                            }
                                        ],
                                    }
                                ],
                            },
                        }
                    }
                },
            }
            (gameplay_dir / f"{map_name}.json").write_text(json.dumps(gp_doc, sort_keys=True), encoding="utf-8")

        raw_pack = encode_pack(
            SourcePack({"schema": "source-pack-v1", "content": "weapon-firing-sprites-v1", "maps": maps}, tuple(sorted(chunks.items()))),
            limit=32 << 20,
        )
        wfx_path = self.root / "WEAPON-FX.hsp"
        wfx_path.write_bytes(raw_pack)
        return wfx_path, gameplay_dir

    def test_repeat_cook_determinism_and_fail_closed_checks(self):
        wfx_path, gameplay_dir = self._build_fixture_inputs()

        p1 = build_projectile_fx_pack(effect_pack=wfx_path, output=self.root / "proj-a")
        p2 = build_projectile_fx_pack(effect_pack=wfx_path, output=self.root / "proj-b")
        self.assertEqual(p1["schema"], PROJ_SCHEMA)
        self.assertEqual(p1["sha256"], p2["sha256"])
        rk_ev = [row for row in p1["slots"] if row["kind"] == PROJ_VISUAL_ROCKET]
        self.assertEqual(len(rk_ev), 2)
        for row in rk_ev:
            self.assertEqual(len(row["frames"]), 5)  # 1 exhaust flare + 1 contrail + 3 smoke puffs
            self.assertIn("smoke_tag", row)
        fl_ev = [row for row in p1["slots"] if row["kind"] == PROJ_VISUAL_FLAMETHROWER]
        self.assertEqual(len(fl_ev), 2)
        for row in fl_ev:
            self.assertEqual(len(row["frames"]), PROJ_FLAME_COOKED_FRAMES)
            self.assertEqual(row["frames"][0]["width"], 24)
            self.assertEqual(row["frames"][0]["height"], 24)
            self.assertEqual(row["frames"][0]["blend"], PROJ_BLEND_OPAQUE)
            self.assertEqual(row["frames"][-1]["blend"], PROJ_BLEND_HALF)
        bank_summary = validate_projectile_fx_bank((self.root / "proj-a" / PROJ_FILENAME).read_bytes())
        for ed in (EDITION_XBOX, EDITION_PC):
            fl_slot = bank_summary["editions"][ed]["slots"][PROJ_VISUAL_FLAMETHROWER]
            self.assertEqual(fl_slot["count"], PROJ_FLAME_COOKED_FRAMES)
            self.assertEqual(fl_slot["blend"], PROJ_BLEND_OPAQUE)
            self.assertEqual(fl_slot["scale_end_q8"], 560)
            self.assertGreater(fl_slot["trail_length_q16"], 0)
            self.assertLessEqual(bank_summary["editions"][ed]["vram_bytes"], 14336)
        self.assertEqual((self.root / "proj-a" / PROJ_FILENAME).read_bytes(), (self.root / "proj-b" / PROJ_FILENAME).read_bytes())
        self.assertEqual((self.root / "proj-a/MANIFEST.json").read_bytes(), (self.root / "proj-b/MANIFEST.json").read_bytes())

        s1 = build_shield_fx_pack(effect_pack=wfx_path, gameplay_root=gameplay_dir, output=self.root / "shield-a")
        s2 = build_shield_fx_pack(effect_pack=wfx_path, gameplay_root=gameplay_dir, output=self.root / "shield-b")
        self.assertEqual(s1["schema"], SHIELD_SCHEMA)
        self.assertEqual(s1["sha256"], s2["sha256"])
        self.assertEqual((self.root / "shield-a" / SHIELD_FILENAME).read_bytes(), (self.root / "shield-b" / SHIELD_FILENAME).read_bytes())
        self.assertEqual((self.root / "shield-a/MANIFEST.json").read_bytes(), (self.root / "shield-b/MANIFEST.json").read_bytes())

        # Wrong expected SHA must fail closed.
        with self.assertRaises(SourceError):
            build_projectile_fx_pack(effect_pack=wfx_path, expected_effect_sha="00" * 32, output=self.root / "proj-bad")

        # Tampered gameplay source_sha256 must fail closed.
        bc = json.loads((gameplay_dir / "beavercreek.json").read_text(encoding="utf-8"))
        bc["source_sha256"] = "ff" * 32
        (gameplay_dir / "beavercreek.json").write_text(json.dumps(bc), encoding="utf-8")
        with self.assertRaises(SourceError):
            build_shield_fx_pack(effect_pack=wfx_path, gameplay_root=gameplay_dir, output=self.root / "shield-bad")


if __name__ == "__main__":
    unittest.main()

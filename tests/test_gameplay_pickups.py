"""Unit and contract tests for owned-source Saturn map pickup sprites (PICKUPS.HCP)."""

import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

from installer.cache_reader import SourceError
from installer.dependencies import saturn_toolchain, world_dependencies
from installer.gameplay_pickups import (
    PICKUP_FLAG_GRENADE,
    PICKUP_FLAG_HALF_TRANS,
    PICKUP_FLAG_POWERUP,
    PICKUP_FLAG_PRESENT,
    PICKUP_SPECS,
    PICKUPS_CLUT_BYTES,
    PICKUPS_ENTRY,
    PICKUPS_FILENAME,
    PICKUPS_HEADER,
    PICKUPS_MAGIC,
    PICKUPS_MAX_VRAM_BYTES,
    PICKUPS_SLAB_ROW_BYTES,
    PICKUPS_SLAB_START,
    PICKUPS_SLOTS,
    PICKUPS_TABLE_OFFSET,
    PICKUPS_VERSION,
    PickupSlotData,
    _measure_opaque_bounds,
    _world_extent_for_slot,
    build_pickup_sprite_bundle,
    encode_pickup_bank,
    render_pickup_preview_png,
    validate_pickup_bank,
)
from installer.source_pack import fixed
from installer.source_surface_cache import decode_clut4, encode_clut4, rgb555
from installer.source_world import load_layouts

ROOT = Path(__file__).resolve().parents[1]


def _synthetic_slot(slot, dst_w, dst_h, frames, flags, color_rgb):
    """Build a valid CLUT4 PickupSlotData for pure format/packing tests."""
    c = rgb555(*color_rgb)
    colors = []
    for f in range(frames):
        for y in range(dst_h):
            for x in range(dst_w):
                # Distinct pattern per frame so all 4 yaw frames are non-trivial.
                colors.append(c if ((x + y + f) & 1) == 0 else 0)
    packed, _ = encode_clut4(colors, width=dst_w, height=dst_h * frames)
    world_w = fixed(0.19 if (flags & PICKUP_FLAG_GRENADE) else (0.44 if dst_w == 40 else 0.34))
    world_h = int(round(world_w * (dst_h / float(dst_w))))
    return PickupSlotData(
        slot=slot,
        width=dst_w,
        height=dst_h,
        frame_count=frames,
        flags=flags | PICKUP_FLAG_PRESENT,
        clut=packed[:PICKUPS_CLUT_BYTES],
        pixels=packed[PICKUPS_CLUT_BYTES:],
        world_w_q16=world_w,
        world_h_q16=world_h,
        anchor_x_q16=world_w // 2,
        anchor_y_q16=world_h,
    )


def _make_sample_editions():
    xbox_slots = []
    pc_slots = []
    for slot, _name, _grp, _path, w, h, frames, flags, opt_xbox in PICKUP_SPECS:
        color = (40 + slot * 12, 180 - slot * 5, 90 + (slot % 5) * 30)
        if opt_xbox:
            xbox_slots.append(PickupSlotData(slot, 0, 0, 0, 0, b"", b"", 0, 0, 0, 0))
        else:
            xbox_slots.append(_synthetic_slot(slot, w, h, frames, flags, color))
        pc_slots.append(_synthetic_slot(slot, w, h, frames, flags, color))
    return xbox_slots, pc_slots


class PickupBankPackingTests(unittest.TestCase):
    def test_pack_alignment_budgets_and_roundtrip(self):
        xbox_slots, pc_slots = _make_sample_editions()
        bank = encode_pickup_bank((xbox_slots, pc_slots))
        summary = validate_pickup_bank(bank)

        self.assertEqual(summary["slot_count"], PICKUPS_SLOTS)
        self.assertEqual(summary["xbox_slab_bytes"], 8832)
        self.assertEqual(summary["pc_slab_bytes"], 9344)
        self.assertLessEqual(summary["xbox_slab_bytes"], PICKUPS_MAX_VRAM_BYTES)
        self.assertLessEqual(summary["pc_slab_bytes"], PICKUPS_MAX_VRAM_BYTES)
        self.assertEqual(summary["xbox_slab_bytes"] % PICKUPS_SLAB_ROW_BYTES, 0)
        self.assertEqual(summary["pc_slab_bytes"] % PICKUPS_SLAB_ROW_BYTES, 0)
        self.assertEqual(summary["jo_sprites_per_edition"], 1)
        self.assertEqual(summary["file_bytes"], PICKUPS_SLAB_START + 8832 + 9344)
        self.assertEqual(summary["present_slots"]["xbox"], [i for i in range(15) if i != 8])
        self.assertEqual(summary["present_slots"]["pc"], list(range(15)))

        # Verify header offsets & 32-byte alignment directly.
        magic, ver, slots, xb_sz, pc_sz, xb_off, pc_off, fbytes, _crc = PICKUPS_HEADER.unpack_from(bank, 0)
        self.assertEqual((magic, ver, slots), (PICKUPS_MAGIC, PICKUPS_VERSION, PICKUPS_SLOTS))
        self.assertEqual(xb_off, PICKUPS_SLAB_START)
        self.assertEqual(xb_off % 32, 0)
        self.assertEqual(pc_off, xb_off + xb_sz)
        self.assertEqual(pc_off % 32, 0)
        self.assertEqual(fbytes, len(bank))

        # Verify 4-frame spinning powerups share one 32-byte CLUT and decode cleanly.
        for ed_idx, slab_off in ((0, xb_off), (1, pc_off)):
            for pslot, expect_half in ((13, False), (14, True)):
                off = PICKUPS_TABLE_OFFSET + (ed_idx * PICKUPS_SLOTS + pslot) * PICKUPS_ENTRY.size
                w, h, frames, flags, c_div8, p_div8, ww, wh, ax, ay = PICKUPS_ENTRY.unpack_from(bank, off)
                self.assertEqual((w, h, frames), (32, 32, 4))
                self.assertTrue(flags & PICKUP_FLAG_POWERUP)
                self.assertEqual(bool(flags & PICKUP_FLAG_HALF_TRANS), expect_half)
                self.assertEqual((c_div8 * 8) % 32, 0)
                self.assertEqual((p_div8 * 8) % 32, 0)
                self.assertEqual(ax, ww // 2)
                self.assertEqual(ay, wh)
                clut = bank[slab_off + c_div8 * 8 : slab_off + c_div8 * 8 + PICKUPS_CLUT_BYTES]
                for f in range(4):
                    pix = bank[slab_off + p_div8 * 8 + f * 512 : slab_off + p_div8 * 8 + (f + 1) * 512]
                    decoded = decode_clut4(clut + pix, width=32, height=32)
                    self.assertTrue(any(px & 0x8000 for px in decoded))

    def test_corruption_and_fail_closed_guards(self):
        xbox_slots, pc_slots = _make_sample_editions()
        bank = bytearray(encode_pickup_bank((xbox_slots, pc_slots)))

        # Corrupt magic
        bad_magic = bytearray(bank)
        bad_magic[:4] = b"NOPE"
        with self.assertRaises(SourceError):
            validate_pickup_bank(bytes(bad_magic))

        # Corrupt CRC32 (flip one payload byte)
        bad_crc = bytearray(bank)
        bad_crc[-1] ^= 0x01
        with self.assertRaises(SourceError):
            validate_pickup_bank(bytes(bad_crc))

        # Truncated payload
        with self.assertRaises(SourceError):
            validate_pickup_bank(bytes(bank[:-4]))

        # Absent slot with non-zero fields rejected at encode time
        bad_xbox = list(xbox_slots)
        bad_xbox[8] = PickupSlotData(8, 40, 24, 1, 0, b"", b"", 0, 0, 0, 0)
        with self.assertRaises(SourceError):
            encode_pickup_bank((bad_xbox, pc_slots))

        # Budget overflow rejected at encode time
        huge_pc = [_synthetic_slot(s, 32, 32, 4, PICKUP_FLAG_POWERUP, (200, 120, 60)) for s in range(15)]
        with self.assertRaises(SourceError):
            encode_pickup_bank((xbox_slots, huge_pc))

    def test_preview_png_encoder(self):
        xbox_slots, pc_slots = _make_sample_editions()
        bank = encode_pickup_bank((xbox_slots, pc_slots))
        with tempfile.TemporaryDirectory() as tmp:
            png_path = Path(tmp) / "preview.png"
            w, h = render_pickup_preview_png(bank, png_path, scale=2)
            raw = png_path.read_bytes()
            self.assertEqual(raw[:8], b"\x89PNG\r\n\x1a\n")
            self.assertGreater(w, 0)
            self.assertGreater(h, 0)

    def test_pixel_grounded_anchors_and_retail_powerup_sizing(self):
        # Simulate a 40x24 weapon sprite with opaque pixels on rows [10..22], cols [2..37].
        w, h = 40, 24
        pixels = [0] * (w * h)
        c = rgb555(180, 180, 190)
        for py in range(10, 23):
            for px in range(2, 38):
                pixels[py * w + px] = c
        ob = _measure_opaque_bounds(pixels, w, h, 1)
        self.assertEqual(ob, (2, 37, 10, 22))
        ww, wh, ax, ay = _world_extent_for_slot(6, w, h, ((0.0, 0.388), (0.0, 0.030), (0.0, 0.082)), ob)
        self.assertGreaterEqual(ax, 0)
        self.assertLessEqual(ax, ww)
        self.assertGreaterEqual(ay, 0)
        self.assertLessEqual(ay, wh)
        vis_bottom_wu = (wh / 65536.0) * ((ob[3] + 1.0) / float(h))
        self.assertAlmostEqual(ay / 65536.0, vis_bottom_wu, delta=0.001)
        # Retail-proportional Shotgun (~0.42 wu), Health Pack (~0.24 wu), Overshield (<=0.31), Camo (<=0.36).
        self.assertAlmostEqual(ww / 65536.0, 0.42, delta=0.03)
        hp_w, hp_h, _, _ = _world_extent_for_slot(12, 24, 24, ((0.0, 0.16), (0.0, 0.20), (0.0, 0.08)))
        self.assertLessEqual(hp_h / 65536.0, 0.28)
        self.assertAlmostEqual(hp_w / 65536.0, 0.24, delta=0.02)
        os_w, os_h, _, _ = _world_extent_for_slot(13, 32, 32, ((0.0, 0.238), (0.0, 0.238), (0.0, 0.238)))
        self.assertLessEqual(os_h / 65536.0, 0.31)
        self.assertGreaterEqual(os_w / 65536.0, 0.26)
        cm_w, cm_h, _, _ = _world_extent_for_slot(14, 32, 32, ((0.0, 0.308), (0.0, 0.308), (0.0, 0.307)))
        self.assertLessEqual(cm_h / 65536.0, 0.36)
        self.assertGreaterEqual(cm_w / 65536.0, 0.30)


class PickupCLayerContractTests(unittest.TestCase):
    def test_c_constants_and_vdp1_discipline(self):
        h_text = (ROOT / "target/saturn/pickup_layer.h").read_text(encoding="utf-8")
        c_text = (ROOT / "target/saturn/pickup_layer.c").read_text(encoding="utf-8")

        self.assertIn("HC_SATURN_PICKUP_SLOTS = 15", h_text)
        self.assertIn("HC_SATURN_PICKUP_MAX_VRAM_BYTES = 9600", h_text)
        self.assertIn("HCPU_HEADER_BYTES = 32u", c_text)
        self.assertIn("HCPU_ENTRY_BYTES = 24u", c_text)
        self.assertIn("HCPU_SLAB_START = 768u", c_text)
        self.assertIn("JO_VDP1_CMD_SCALED_SPRITE", c_text)
        self.assertIn("JO_VDP1_COLOR_CALC_HALF_TRANSPARENT", c_text)
        self.assertNotIn("JO_VDP1_CMD_POLYGON", c_text)
        for forbidden in ("malloc(", "calloc(", "realloc("):
            self.assertNotIn(forbidden, c_text)
        # Ensure all 3 pickup sources and powerup enum kinds are handled.
        for sym in (
            "weapon_sites",
            "weapon_available_at",
            "grenade_sites",
            "grenade_available_at",
            "dropped_weapons",
            "HC_PICKUP_WEAPON",
            "HC_PICKUP_HEALTH",
            "HC_PICKUP_OVERSHIELD",
            "HC_PICKUP_CAMO",
            "LIFT_GROUND_Q16 = 655",
            "LIFT_POWERUP_Q16 = 1311",
            "hc_collision_sweep",
            "LOS_CLEAR_FRACTION",
            "los_valid",
            "los_vis",
        ):
            self.assertIn(sym, c_text)

    def test_sh2_gcc_compile_and_zero_64bit_div(self):
        try:
            dep = saturn_toolchain(ROOT)
        except SourceError:
            self.skipTest("Local Saturn SH-2 toolchain not present")
        cc = dep / "Compiler/WINDOWS/bin/sh-elf-gcc.exe"
        if not cc.is_file():
            self.skipTest("sh-elf-gcc.exe not present")

        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "pickup_layer.o"
            cmd = [
                str(cc),
                "-m2",
                "-mb",
                "-Os",
                "-std=gnu99",
                "-fms-extensions",
                "-fno-common",
                "-ffast-math",
                "-fno-ident",
                "-fno-unwind-tables",
                "-fno-asynchronous-unwind-tables",
                "-fno-builtin",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Werror=incompatible-pointer-types",
                "-DJO_NTSC_VERSION",
                "-DJO_FRAMERATE=1",
                "-DJO_COMPILE_WITH_3D_SUPPORT",
                "-DJO_COMPILE_WITH_FS_SUPPORT",
                "-DJO_VDP1_MAX_COMMANDS=96",
                "-DJO_GLOBAL_MEMORY_SIZE_FOR_MALLOC=32768",
                "-DJO_MAX_SPRITE=960",
                "-DJO_MAX_FILE_IN_IMAGE_PACK=1",
                "-DJO_MAP_MAX_LAYER=1",
                "-DJO_MAX_SPRITE_ANIM=1",
                "-DJO_MAX_FS_BACKGROUND_JOBS=5",
                "-DHC_RENDER_PROBE_VIEWS=2",
                f"-I{ROOT / 'include'}",
                f"-I{ROOT / 'target/saturn'}",
                "-isystem",
                str(dep / "jo_engine"),
                "-c",
                str(ROOT / "target/saturn/pickup_layer.c"),
                "-o",
                str(obj),
            ]
            subprocess.run(cmd, check=True, capture_output=True)
            raw = obj.read_bytes()
            self.assertEqual(raw[:4], b"\x7fELF")
            e_shoff, = struct.unpack_from(">I", raw, 32)
            e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(">3H", raw, 46)
            shs = [struct.unpack_from(">10I", raw, e_shoff + i * e_shentsize) for i in range(e_shnum)]
            shstr = raw[shs[e_shstrndx][4] : shs[e_shstrndx][4] + shs[e_shstrndx][5]]

            def _cstr(buf, off):
                return buf[off : buf.index(0, off)].decode("ascii", "replace")

            strtab = symtab = None
            for sh in shs:
                name = _cstr(shstr, sh[0])
                if name == ".strtab":
                    strtab = raw[sh[4] : sh[4] + sh[5]]
                elif name == ".symtab":
                    symtab = raw[sh[4] : sh[4] + sh[5]]
            undef = []
            for off in range(0, len(symtab), 16):
                st_name, _val, _sz, _info, _other, st_shndx = struct.unpack_from(">3I2BH", symtab, off)
                if st_shndx == 0 and st_name:
                    undef.append(_cstr(strtab, st_name))
            for forbidden in ("udivdi3", "divdi3", "umoddi3", "moddi3", "malloc", "calloc", "realloc"):
                self.assertFalse(any(forbidden in sym for sym in undef), f"Forbidden symbol {forbidden} linked")


class OwnedSourceCookIntegrationTests(unittest.TestCase):
    def test_owned_xbox_and_pc_pickup_cook_resolves_swapped_powerup_models(self):
        cat_path = ROOT / ".private/source-catalogue/catalogue-final.json"
        if not cat_path.is_file():
            self.skipTest("Local private owned-source catalogue not present")
        deps = world_dependencies(ROOT)
        defs = load_layouts(
            reader_path=deps["layout_reader"],
            definition_root=deps["definitions_root"],
            manifest_path=deps["layout_manifest"],
        )
        catalogue = json.loads(cat_path.read_bytes())
        out_dir = ROOT / ".private/build/unittest-pickups-cook"
        if out_dir.exists():
            shutil.rmtree(out_dir)
        try:
            report = build_pickup_sprite_bundle(
                catalogue=catalogue,
                definitions=defs,
                output=out_dir,
                palette=deps["palette"],
            )
            bank_path = out_dir / PICKUPS_FILENAME
            self.assertTrue(bank_path.is_file())
            self.assertTrue((out_dir / "MANIFEST.json").is_file())
            summary = validate_pickup_bank(bank_path.read_bytes())
            self.assertLessEqual(summary["xbox_slab_bytes"], PICKUPS_MAX_VRAM_BYTES)
            self.assertLessEqual(summary["pc_slab_bytes"], PICKUPS_MAX_VRAM_BYTES)
            self.assertEqual(summary["jo_sprites_per_edition"], 1)

            # Verify retail Halo CE swapped powerup model resolution via eqip.model dependency!
            bank_bytes = bank_path.read_bytes()
            _, _, _, _, _, xb_off, pc_off, _, _ = PICKUPS_HEADER.unpack_from(bank_bytes, 0)
            for ed_idx, (ed, slab_off) in enumerate((("xbox", xb_off), ("pc", pc_off))):
                slots = {row["slot"]: row for row in report["editions"][ed]["slots"]}
                self.assertEqual(slots[13]["tag_path"], "powerups\\over shield")
                self.assertEqual(slots[13]["model_path"], "powerups\\active camoflage\\active camoflage")
                self.assertEqual(slots[14]["tag_path"], "powerups\\active camouflage")
                self.assertEqual(slots[14]["model_path"], "powerups\\over shield\\over shield")
                self.assertEqual(slots[12]["tag_path"], "powerups\\health pack")
                self.assertEqual(slots[12]["model_path"], "powerups\\healthpack\\healthpack")
                # Check retail-proportional world extents (no oversized powerups).
                self.assertGreaterEqual(slots[10]["world_extent_q16"][0], fixed(0.18))
                self.assertGreaterEqual(slots[11]["world_extent_q16"][0], fixed(0.18))
                self.assertGreaterEqual(slots[0]["world_extent_q16"][0], fixed(0.24))
                self.assertLessEqual(slots[12]["world_extent_q16"][1], fixed(0.28))
                self.assertLessEqual(slots[13]["world_extent_q16"][1], fixed(0.31))
                self.assertLessEqual(slots[14]["world_extent_q16"][1], fixed(0.36))

                # Verify tight bottom-anchor alignment on every present cooked frame in PICKUPS.HCP.
                for slot_idx in range(PICKUPS_SLOTS):
                    ent_off = PICKUPS_TABLE_OFFSET + (ed_idx * PICKUPS_SLOTS + slot_idx) * PICKUPS_ENTRY.size
                    w, h, frames, flags, c_div8, p_div8, ww, wh, ax, ay = PICKUPS_ENTRY.unpack_from(
                        bank_bytes, ent_off
                    )
                    if not (flags & PICKUP_FLAG_PRESENT):
                        continue
                    self.assertGreaterEqual(ax, 0)
                    self.assertLessEqual(ax, ww)
                    self.assertGreaterEqual(ay, 0)
                    self.assertLessEqual(ay, wh)
                    clut = bank_bytes[slab_off + c_div8 * 8 : slab_off + c_div8 * 8 + PICKUPS_CLUT_BYTES]
                    frame_bytes = (w * h) // 2
                    for f in range(frames):
                        pix = bank_bytes[
                            slab_off + p_div8 * 8 + f * frame_bytes : slab_off + p_div8 * 8 + (f + 1) * frame_bytes
                        ]
                        decoded = decode_clut4(clut + pix, width=w, height=h)
                        opaque_ys = [py for py in range(h) for px in range(w) if decoded[py * w + px] & 0x8000]
                        self.assertTrue(opaque_ys)
                        vis_bottom_wu = (wh / 65536.0) * ((max(opaque_ys) + 1.0) / float(h))
                        anchor_y_wu = ay / 65536.0
                        self.assertLessEqual(
                            abs(anchor_y_wu - vis_bottom_wu),
                            0.02,
                            f"{ed} slot {slot_idx} frame {f}: anchor_y={anchor_y_wu:.4f} vs vis_bottom={vis_bottom_wu:.4f}",
                        )

            self.assertFalse(report["editions"]["xbox"]["slots"][8]["present"])
            self.assertTrue(report["editions"]["pc"]["slots"][8]["present"])
        finally:
            if out_dir.exists():
                shutil.rmtree(out_dir)


if __name__ == "__main__":
    unittest.main()

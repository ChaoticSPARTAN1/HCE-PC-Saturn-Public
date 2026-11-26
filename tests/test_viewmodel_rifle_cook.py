"""Unit and host C contract tests for unified MATCHFP.HCB (v4), Needler crystal passes,
per-weapon reload/melee/overheat keyframes, dynamic single-slot viewmodels, and RIFLE.HUD."""

from array import array
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

from installer.cache_reader import SourceError
from installer.gameplay_runtime_sprites import (
    BANDED_POSE_CAPS,
    ROW,
    SECTOR,
    _CoreCrystalShader,
    _GlassCrystalShader,
    _Raster,
    _Texture,
    _banded_pixels,
    _composite_self_illum,
    _select_melee_keyframes,
    _select_overheat_keyframes,
    _select_reload_keyframes,
    _unified_banded_bank,
)


ROOT = Path(__file__).resolve().parents[1]

VM_JO_STUB_H = """\
#ifndef HC_TEST_VM_JO_H
#define HC_TEST_VM_JO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int32_t jo_fixed;

#define JO_VDP1_CMD_NORMAL_SPRITE 0x0000u
#define JO_VDP1_CMD_SCALED_SPRITE 0x0001u
#define JO_VDP1_COLOR_MODE_RGB 0x0028u
#define JO_VDP1_END_CODE_DISABLE 0x0080u
#define JO_VDP1_WINDOW_IN 0x0400u
#define JO_VDP1_MESH 0x0100u
#define JO_VDP1_COLOR_CALC_HALF_TRANSPARENT 0x0003u
#define JO_VDP1_COLOR_CALC_GOURAUD 0x0004u
#define JO_VDP1_NO_GOURAUD 0u
#define JO_COLOR_SATURN_RGB(r, g, b) ((uint16_t)(0x8000u | ((r) & 31u) | (((g) & 31u) << 5) | (((b) & 31u) << 10)))

typedef struct {
    int left, top, right, bottom, origin_x, origin_y, center_x, center_y;
} jo_vdp1_window;

typedef struct {
    uint16_t ctrl, link, pmod, colr, srca, size;
    int16_t xa, ya, xb, yb, xc, yc, xd, yd;
    uint16_t grda, reserved;
} jo_vdp1_command;

typedef struct {
    unsigned short width, height;
    void *data;
} jo_img;

typedef struct {
    uint16_t adr;
} jo_sprite_def;

extern uint16_t mock_vdp1_fb[256 * 512];
extern uint8_t mock_vdp1_vram[512 * 1024];
extern jo_vdp1_window __jo_vdp1_windows[2];
extern int __jo_vdp1_current_window;
extern jo_sprite_def __jo_sprite_def[64];

#define JO_VDP1_FB ((uintptr_t)mock_vdp1_fb)
#define JO_VDP1_VRAM ((uintptr_t)mock_vdp1_vram)

int jo_sprite_count(void);
size_t jo_sprite_free_memory(void);
int jo_sprite_add(const jo_img *img);
void jo_sprite_free_from(int first);
void jo_dma_copy(const void *src, void *dst, size_t bytes);
void *jo_malloc(size_t bytes);
void jo_free(const void *p);
#endif
"""


def _find_host_cc():
    for cand in ("gcc", "clang", r"C:\msys64\ucrt64\bin\gcc.exe", r"C:\msys64\mingw64\bin\gcc.exe"):
        found = shutil.which(cand) or (cand if Path(cand).is_file() else None)
        if found:
            return found
    return None


def _solid_rgb555_sprite(w, h, color=0x8421):
    pixels = array("H", [color]) * (w * h)
    if struct.pack("=H", 1) != struct.pack(">H", 1):
        pixels.byteswap()
    return pixels.tobytes()


class ViewmodelAndRifleCookTests(unittest.TestCase):
    def test_keyframe_selectors_strictly_increasing(self):
        r = _select_reload_keyframes(87)
        self.assertEqual(len(r), 3)
        self.assertTrue(0 < r[0] < r[1] < r[2] < 87)

        m = _select_melee_keyframes(36, 6)
        self.assertEqual(len(m), 3)
        self.assertEqual(m[1], 6)
        self.assertTrue(0 <= m[0] < m[1] < m[2] < 36)

        oh_open = _select_overheat_keyframes(58, 21)
        oh_vent = _select_overheat_keyframes(50, 9)
        self.assertEqual(len(oh_open), 2)
        self.assertEqual(len(oh_vent), 2)
        self.assertTrue(0 < oh_open[0] < oh_open[1] < 58)
        self.assertTrue(0 < oh_vent[0] < oh_vent[1] < 50)

    def test_self_illumination_compositing(self):
        base = bytes([20, 30, 40, 255, 20, 30, 40, 255])
        mp = bytes([0, 0, 0, 255, 0, 255, 0, 255])
        out = _composite_self_illum(base, mp, (1.0, 0.5, 1.0))
        self.assertEqual(tuple(out[:4]), (20, 30, 40, 255))
        self.assertEqual(tuple(out[4:8]), (255, 158, 255, 255))

    def test_translucent_crystal_passes_respect_opaque_depth(self):
        # Opaque weapon triangle at closer depth occludes a crystal behind it; crystal in front draws!
        raster = _Raster(224, track_arms=True)
        opaque_tex = _Texture(1, 1, bytes([40, 40, 60, 255]), False, (1.0, 1.0), {"two_sided": True})
        # Opaque quad at d=0.5 covering center
        raster.triangle(
            ((0.5, -0.05, -0.05, 0.0, 0.0, -1.0, 0.0, 0.0),
             (0.5,  0.05, -0.05, 1.0, 0.0, -1.0, 0.0, 0.0),
             (0.5,  0.00,  0.05, 0.5, 1.0, -1.0, 0.0, 0.0)),
            opaque_tex, is_arm=True,
        )
        arm_before = sum(raster.is_arm)
        self.assertGreater(arm_before, 0)

        glass = _GlassCrystalShader(None, None, (0.9, 0.4, 0.9), (0.6, 0.3, 0.8), (0.6, 0.7, 1.0),
                                    (1.0, 1.0), {"two_sided": True})
        mask_tex = _Texture(1, 1, bytes([255, 120, 255, 255]), False, (1.0, 1.0), {})
        core = _CoreCrystalShader((mask_tex,), (1.0, 0.5, 1.0), "add", (1.0, 1.0), {"two_sided": True})

        # Crystal BEHIND opaque geometry (d=1.0 > 0.5 -> smaller 1/d) must be occluded.
        behind = (
            ((1.0, -0.02, -0.02, 0.0, 0.0, -1.0, 0.0, 0.0),
             (1.0,  0.02, -0.02, 1.0, 0.0, -1.0, 0.0, 0.0),
             (1.0,  0.00,  0.02, 0.5, 1.0, -1.0, 0.0, 0.0)),
            glass,
        )
        self.assertEqual(raster.paint_translucent([behind]), 0)

        # Crystal IN FRONT of opaque geometry (d=0.3 < 0.5 -> larger 1/d) renders glass + additive core!
        front_tri = (
            (0.3, -0.02, -0.02, 0.0, 0.0, -1.0, 0.0, 0.0),
            (0.3,  0.02, -0.02, 1.0, 0.0, -1.0, 0.0, 0.0),
            (0.3,  0.00,  0.02, 0.5, 1.0, -1.0, 0.0, 0.0),
        )
        changed = raster.paint_translucent([(front_tri, glass), (front_tri, core)])
        self.assertGreater(changed, 0)
        # Crystal pixels must clear arm ownership so shield FX never leaks onto Needler crystals.
        self.assertLess(sum(raster.is_arm), arm_before)

    def test_scaled_raster_bounds_in_viewport_coords(self):
        raster = _Raster(224, scale_x=2, scale_y=1)
        tex = _Texture(1, 1, bytes([200, 100, 50, 255]), False, (1.0, 1.0), {"two_sided": True})
        raster.triangle(
            ((0.4, -0.05, -0.05, 0.0, 0.0),
             (0.4,  0.05, -0.05, 1.0, 0.0),
             (0.4,  0.00,  0.05, 0.5, 1.0)),
            tex,
        )
        (x, y, w, h), pixels, vis = raster.crop()
        self.assertGreater(vis, 0)
        self.assertEqual(w % 8, 0)
        self.assertLessEqual(x + w * 2, 320)
        self.assertLessEqual(y + h, 224)
        self.assertEqual(len(pixels), w * h * 2)

    def test_unified_banded_bank_dedup_and_caps(self):
        pix = _solid_rgb555_sprite(16, 16, 0x8421)
        entries = [
            ((0, 0, 1, 0, 0), (16, 20, 16, 16), pix, 1, 0, 0, {"weapon": "assault rifle"}),
            ((0, 0, 1, 7, 0), (16, 20, 16, 16), pix, 9, 17, 1, {"weapon": "assault rifle"}),
            ((0, 0, 1, 8, 0), (16, 20, 16, 16), pix, 9, 17, 1, {"weapon": "assault rifle"}),
            ((0, 0, 4, 0, 4), (32, 32, 16, 16), pix, 2, 0, 0, {"weapon": "needler"}),
        ]
        blob, manifest = _unified_banded_bank(entries)
        magic, version, stride, count, total = struct.unpack_from(">4s2H2I", blob, 0)
        self.assertEqual((magic, version, stride, count, total), (b"HCFB", 4, ROW, 4, len(blob)))
        # AR reload-empty (row 1) and reload-full (row 2) share the same offset within AR group!
        off1 = struct.unpack_from(">I", blob, 16 + 1 * ROW + 4)[0]
        off2 = struct.unpack_from(">I", blob, 16 + 2 * ROW + 4)[0]
        self.assertEqual(off1, off2)
        # Needler (row 3) is in a separate weapon group and MUST NOT reuse AR's offset!
        off3 = struct.unpack_from(">I", blob, 16 + 3 * ROW + 4)[0]
        self.assertNotEqual(off3, off1)
        self.assertEqual(blob[16 + 3 * ROW + 28], 4)  # sub_frame = 4
        self.assertEqual(blob[16 + 1 * ROW + 29], 1)  # scale_code = 1
        self.assertLessEqual(manifest["max_texture_bytes"]["solo"], BANDED_POSE_CAPS[0])

        # Oversized split pose (> 24 KiB) fails closed.
        big_pix = _solid_rgb555_sprite(240, 100, 0x8421)
        with self.assertRaises(SourceError):
            _unified_banded_bank([((0, 1, 0, 0, 0), (0, 0, 240, 100), big_pix, 0, 0, 0, {})])

    def test_host_c_fp_sprite_and_viewmodel_rifle_contracts(self):
        cc = _find_host_cc()
        if not cc:
            self.skipTest("No host C compiler available")
        env = os.environ.copy()
        env["PATH"] = str(Path(cc).parent) + os.pathsep + env.get("PATH", "")
        with tempfile.TemporaryDirectory(prefix="vm-rifle-test-") as tmp:
            tmp_dir = Path(tmp)
            stub_dir = tmp_dir / "stub" / "jo"
            stub_dir.mkdir(parents=True)
            (stub_dir / "jo.h").write_text(VM_JO_STUB_H, encoding="ascii")
            (stub_dir / "vdp1_command_pipeline.h").write_text("#include <jo/jo.h>\n", encoding="ascii")

            fp_exe = tmp_dir / ("fp_sprite_contracts" + (".exe" if os.name == "nt" else ""))
            subprocess.run([
                cc, "-std=c99", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-Iinclude", "src/fp_sprite.c", "src/map_bank.c", "tests/fp_sprite_contracts.c",
                "-o", str(fp_exe),
            ], cwd=ROOT, env=env, check=True)
            subprocess.run([str(fp_exe)], cwd=ROOT, env=env, check=True)

            vm_exe = tmp_dir / ("viewmodel_rifle_contracts" + (".exe" if os.name == "nt" else ""))
            subprocess.run([
                cc, "-std=c99", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-Iinclude", "-Itarget/saturn", f"-I{tmp_dir / 'stub'}",
                "src/fp_sprite.c", "src/map_bank.c", "src/effect_blend.c",
                "target/saturn/viewmodel_layer.c", "target/saturn/rifle_display.c",
                "tests/viewmodel_rifle_contracts.c",
                "-o", str(vm_exe),
            ], cwd=ROOT, env=env, check=True)
            subprocess.run([str(vm_exe)], cwd=ROOT, env=env, check=True)


if __name__ == "__main__":
    unittest.main()

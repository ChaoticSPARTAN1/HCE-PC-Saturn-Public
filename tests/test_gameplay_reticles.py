"""Unit and C-contract tests for Saturn reticle and zoomed scope cooking/rendering."""

from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

from PIL import Image

from installer.cache_reader import SourceError
from installer.gameplay_reticles import (
    _project,
    decode_scope_rle2,
    encode_scope_rle2,
)

ROOT = Path(__file__).resolve().parents[1]

HOST_JO_H = """\
#ifndef HC_HOST_RETICLE_JO_H
#define HC_HOST_RETICLE_JO_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#define JO_TV_WIDTH_2 160
#define JO_MAX_SPRITE 16
#define JO_VDP1_WINDOW_COUNT 2
#define JO_VDP1_MAX_KEY 0x7fff
#define JO_VDP1_NO_PALETTE 0u
#define JO_VDP1_CMD_SCALED_SPRITE 0x0001u
#define JO_VDP1_H_FLIP 0x0010u
#define JO_VDP1_COLOR_MODE_16_LOOKUP 0x0008u
#define JO_VDP1_COLOR_MODE_RGB 0x0028u
#define JO_VDP1_END_CODE_DISABLE 0x0080u
#define JO_VDP1_WINDOW_IN 0x0200u
#define JO_VDP1_COLOR_CALC_HALF_TRANSPARENT 0x0003u
#define JO_VDP1_MESH 0x0100u
extern uint16_t hc_host_vdp1_fb[512u * 256u];
#define JO_VDP1_FB ((uintptr_t)hc_host_vdp1_fb)
typedef int32_t jo_fixed;
typedef uint16_t jo_angle;
typedef uint16_t jo_color;
typedef struct { uint16_t width, height; jo_color *data; } jo_img;
typedef struct { uint16_t adr; } jo_texture_definition;
typedef struct {
    int16_t left, top, right, bottom;
    int16_t origin_x, origin_y;
    int16_t center_x, center_y;
} jo_vdp1_window;
typedef struct {
    unsigned short ctrl, link, pmod, colr, srca, size;
    short xa, ya, xb, yb, xc, yc, xd, yd;
    unsigned short grda, dummy;
} jo_vdp1_command;
extern jo_vdp1_window __jo_vdp1_windows[JO_VDP1_WINDOW_COUNT];
extern int __jo_vdp1_current_window;
extern jo_fixed __jo_vdp1_projection_distance;
extern jo_fixed __jo_vdp1_near_z;
extern unsigned short __jo_vdp1_display_level;
extern int __jo_vdp1_depth_bias;
extern jo_texture_definition __jo_sprite_def[JO_MAX_SPRITE];
extern unsigned short __jo_sprite_lut[JO_MAX_SPRITE];
extern const jo_fixed __jo_sin_table[1025];
void __jo_vdp1_update_near_clip(void);
int jo_sprite_count(void);
int jo_get_last_sprite_id(void);
unsigned int jo_sprite_free_memory(void);
void jo_sprite_free_from(int);
int jo_sprite_add(const jo_img *);
int jo_sprite_add_4bits_lut(const unsigned char *, unsigned short, unsigned short, const jo_color *);
void jo_3d_get_matrix(jo_fixed *);
static inline jo_fixed jo_sin_angle(jo_angle a) { return (jo_fixed)(a ? a : 1); }
static inline jo_fixed jo_cos_angle(jo_angle a) { (void)a; return 65536; }
static inline jo_fixed jo_fixed_div(jo_fixed a, jo_fixed b) { return b ? (jo_fixed)(((int64_t)a << 16) / b) : 0; }
#endif
"""

HOST_VDP1_H = """\
#ifndef HC_HOST_VDP1_PIPE_H
#define HC_HOST_VDP1_PIPE_H
#include <jo/jo.h>
#endif
"""


def _find_host_cc():
    for cand in ("gcc", "clang", r"C:\msys64\ucrt64\bin\gcc.exe", r"C:\msys64\mingw64\bin\gcc.exe"):
        found = shutil.which(cand) or (cand if Path(cand).is_file() else None)
        if found:
            return found
    return None


class GameplayReticlesScopeTests(unittest.TestCase):
    def test_rle2_roundtrip_including_long_runs(self):
        w, h = 150, 4
        grid = [
            [0] * 150,
            [1] * 20 + [2] + [0] * 60 + [3] * 12 + [0] * 36 + [2] + [1] * 20,
            [3] * 75 + [2] * 75,
            [1, 2, 3, 0] * 37 + [1, 2],
        ]
        encoded = encode_scope_rle2(grid, w, h)
        self.assertLess(len(encoded), w * h)
        decoded = decode_scope_rle2(encoded, w, h)
        self.assertEqual(decoded, grid)

    def test_rle2_rejects_invalid_inputs(self):
        with self.assertRaises(SourceError):
            encode_scope_rle2([[0, 4]], 2, 1)
        with self.assertRaises(SourceError):
            encode_scope_rle2([[0, 1]], 3, 1)
        with self.assertRaises(SourceError):
            decode_scope_rle2(bytes([0x00]), 4, 1)

    def test_micro_reticle_preserves_ring_and_center_dot(self):
        # 18x18 canvas containing a 9x9 ring + 1px center dot (same footprint as sniper central reticle).
        img = Image.new("RGBA", (18, 18), (0, 0, 0, 0))
        px = img.load()
        for i in range(4, 13):
            px[i, 4] = px[i, 12] = px[4, i] = px[12, i] = (255, 255, 255, 255)
        px[8, 8] = (255, 255, 255, 255)
        tint = 0xFF2896FF
        x, y, w, h, rgba = _project(img, (0, 0, 1.0, 1.0, 2, tint), split=0)
        self.assertEqual((x, y, w, h), (-4, -4, 9, 9))
        out = Image.frombytes("RGBA", (w, h), rgba)
        # Center dot must retain full #2896FF tint rather than being erased by bilinear blur.
        self.assertEqual(out.getpixel((4, 4))[:3], (40, 150, 255))

    def test_larger_reticle_preserves_peak_tint_after_downscale(self):
        # 28x28 canvas with 1px bright ring; peak luminance must stay near tint (40, 150, 255).
        img = Image.new("RGBA", (28, 28), (0, 0, 0, 0))
        px = img.load()
        for i in range(4, 24):
            px[i, 4] = px[i, 23] = px[4, i] = px[23, i] = (255, 255, 255, 255)
        _, _, w, h, rgba = _project(img, (0, 0, 1.0, 1.0, 0, 0x002896FF), split=0)
        out = Image.frombytes("RGBA", (w, h), rgba)
        self.assertGreaterEqual(out.split()[2].getextrema()[1], 240)

    def test_c_reticle_scope_contracts(self):
        cc = _find_host_cc()
        if cc is None:
            self.skipTest("No host C compiler available")
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            (tdir / "jo").mkdir()
            (tdir / "jo/jo.h").write_text(HOST_JO_H, encoding="ascii")
            (tdir / "jo/vdp1_command_pipeline.h").write_text(HOST_VDP1_H, encoding="ascii")
            exe = tdir / "reticle_scope_contracts.exe"
            cmd = [
                cc, "-std=gnu99", "-O2", "-Wall", "-Wextra",
                "-Werror=incompatible-pointer-types",
                "-DHC_RENDER_PROBE_RETICLES",
                f"-I{tdir}",
                f"-I{ROOT / 'include'}",
                f"-I{ROOT / 'target/saturn'}",
                str(ROOT / "tests/reticle_scope_contracts.c"),
                str(ROOT / "target/saturn/reticle_layer.c"),
                str(ROOT / "target/saturn/shield_fx_layer.c"),
                "-o", str(exe),
            ]
            env = os.environ.copy()
            env["PATH"] = str(Path(cc).parent) + os.pathsep + env.get("PATH", "")
            res = subprocess.run(cmd, capture_output=True, text=True, env=env)
            self.assertEqual(res.returncode, 0, f"Compile failed:\n{res.stdout}\n{res.stderr}")
            self.assertEqual(res.stderr.strip(), "", f"Compiler warnings:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, env=env)
            self.assertEqual(run.returncode, 0, f"C contract failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("reticle_scope_contracts: PASS", run.stdout)


if __name__ == "__main__":
    unittest.main()

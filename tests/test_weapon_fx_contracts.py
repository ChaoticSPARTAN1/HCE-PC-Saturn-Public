"""Unit + host C contract tests for unified WEAPFX.HCS, Rocket smoke/exhaust, Flamethrower,
and event-driven 3P flashes + Active Camo / Overshield."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from installer.cache_reader import SourceError
from installer.gameplay_muzzle import (
    WEAPFX_FLAMETHROWER,
    WEAPFX_HEADER,
    WEAPFX_WEAPONS,
    WeapFxAnchor,
    encode_weap_fx_bank,
    quantize_weapfx_clut4,
    validate_weap_fx_bank,
)


ROOT = Path(__file__).resolve().parents[1]

FX_HOST_STUBS_H = """\
#ifndef FX_HOST_STUBS_H
#define FX_HOST_STUBS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hc/core.h"

typedef uint16_t jo_color;
typedef int32_t jo_fixed;

#define JO_WORK_RAM_HIGH ((uintptr_t)0)
#define JO_VDP1_MAX_KEY 4095
#define JO_VDP1_NO_PALETTE 0xffffu
#define JO_VDP1_CMD_NORMAL_SPRITE 0x0000u
#define JO_VDP1_CMD_SCALED_SPRITE 0x0001u
#define JO_VDP1_CMD_DISTORTED_SPRITE 0x0002u
#define JO_VDP1_CMD_POLYGON 0x0004u
#define JO_VDP1_H_FLIP 0x0010u
#define JO_VDP1_COLOR_MODE_RGB 0x0028u
#define JO_VDP1_COLOR_MODE_16_LOOKUP 0x0008u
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
    uint16_t ctrl, pmod, colr, srca, size, grda;
    int16_t xa, ya, xb, yb, xc, yc, xd, yd;
} jo_vdp1_command;

typedef struct {
    uint16_t width, height;
    jo_color *data;
} jo_img;

typedef struct {
    uint16_t adr;
} jo_sprite_def;

extern uint16_t mock_vdp1_fb[256 * 512];
extern uint8_t mock_vdp1_vram[512 * 1024];
#define JO_VDP1_FB ((uintptr_t)mock_vdp1_fb)
#define JO_VDP1_VRAM ((uintptr_t)mock_vdp1_vram)

extern jo_vdp1_window __jo_vdp1_windows[2];
extern int __jo_vdp1_current_window;
extern int32_t __jo_vdp1_projection_distance;
extern int32_t __jo_vdp1_near_z;
extern int __jo_vdp1_depth_bias;
extern jo_sprite_def __jo_sprite_def[128];
extern uint16_t __jo_sprite_lut[128];

void *jo_malloc(size_t n);
void jo_free(const void *p);
void jo_dma_copy(const void *src, void *dst, size_t n);
int jo_sprite_count(void);
unsigned jo_sprite_free_memory(void);
int jo_sprite_add(const jo_img *img);
int jo_sprite_add_4bits_lut(const unsigned char *p, int w, int h, const jo_color *lut);
void jo_sprite_free_from(int id);
void jo_3d_get_matrix(jo_fixed out[12]);
unsigned jo_sqrt(unsigned v);
static inline int32_t jo_fixed_div(int32_t a, int32_t b) {
    return b ? (int32_t)(((int64_t)a << 16) / (int64_t)b) : 0;
}

enum { FX_MAX_CMDS = 256, FX_MAX_PAINTS = 32 };
#endif
"""

PLASMA_METER_SOURCE_H = """\
static const uint8_t meter_tint[HC_WEAPONS][3] = { [5] = {204,255,204}, [7] = {204,255,204} };
static const uint8_t meter_palette[1][7] = { {0, 0, 0, 0, 255, 255, 255} };
static const uint8_t meter_pixels[5] = {0};
static const MeterRow meter_rows[2][2][HC_WEAPONS][28] = {{{{{0}}}}};
"""

TRACER_SOURCE_H = """\
#define TRACER_WIDTH 32
#define TRACER_HEIGHT 32
#define TRACER_POINTS_PER_TICK 1
#define TRACER_LIFETIME_US 100000
#define TRACER_ALPHA 255
#define TRACER_HALF_WIDTH_NATIVE 16384
#define SNIPER_TRAIL_REPEATS 1
static const uint8_t dummy_tracer_tex[32 * 32 * 4] = {0};
static const uint8_t *const tracer_textures[2] = {dummy_tracer_tex, dummy_tracer_tex};
static const IndexedTrail sniper_textures[2] = {{NULL, NULL}, {NULL, NULL}};
static const SniperState sniper_states[2] = {{1000, 1000, 16384, {255,255,255,255}}, {1000, 1000, 16384, {255,255,255,0}}};
"""


def _rgba_disc(w, h, color):
    buf = bytearray(w * h * 4)
    cx, cy = (w - 1) * 0.5, (h - 1) * 0.5
    rx, ry = max(1.0, w * 0.35), max(1.0, h * 0.35)
    for y in range(h):
        for x in range(w):
            dx, dy = (x - cx) / rx, (y - cy) / ry
            if dx * dx + dy * dy <= 1.0:
                i = (y * w + x) * 4
                buf[i : i + 4] = bytes((color[0], color[1], color[2], 255))
    return bytes(buf)


def _make_weap_fx_bank():
    dims = (32, 64, 32, 48, 32, 48, 48, 48, 32, 0)
    counts = (2, 4, 2, 2, 2, 2, 2, 2, 2, 0)
    ed_sprites = []
    flash_first = [0xFF] * WEAPFX_WEAPONS
    flash_count = [0] * WEAPFX_WEAPONS
    for ed in range(2):
        sprs = []
        # 9 weapons (AR: 64x64 x 4; Rocket/PR/Shotgun/PP: 48x48 x 2; others: 32x32 x 2) = 20 sprites
        for w in range(WEAPFX_WEAPONS):
            if w == WEAPFX_FLAMETHROWER:
                continue
            if ed == 0:
                flash_first[w] = len(sprs)
                flash_count[w] = counts[w]
            dim = dims[w]
            for v in range(counts[w]):
                rgba = _rgba_disc(dim, dim, (220 - w * 10, 180 + v * 15, 140 + ed * 30))
                sprs.append(quantize_weapfx_clut4(rgba, dim, dim, dim, dim))
        # 2 charge sprites (32x32)
        for c in range(2):
            sprs.append(quantize_weapfx_clut4(_rgba_disc(32, 32, (60, 255, 80 + c * 20)), 32, 32, 32, 32))
        # 4 PP vent + 4 PR vent sprites (16x16)
        for k in range(4):
            sprs.append(
                quantize_weapfx_clut4(
                    _rgba_disc(16, 16, (220, 220, 220)), 16, 16, 16, 16,
                    tint=(0.05, 1.0, 0.0), xbox_vent_tint=True,
                )
            )
        for k in range(4):
            sprs.append(
                quantize_weapfx_clut4(
                    _rgba_disc(16, 16, (220, 220, 220)), 16, 16, 16, 16,
                    tint=(0.0, 1.0, 1.0), xbox_vent_tint=True,
                )
            )
        ed_sprites.append(tuple(sprs))

    slot_map = {
        "flash_first": flash_first,
        "flash_count": flash_count,
        "charge_first": 20,
        "charge_count": 2,
        "vent_pp_first": 22,
        "vent_pp_count": 4,
        "vent_pr_first": 26,
        "vent_pr_count": 4,
    }
    anchors = []
    for _ed in range(2):
        ed_anc = []
        for lay in range(2):
            lay_anc = []
            for w in range(WEAPFX_WEAPONS):
                split = lay == 1
                lay_anc.append(
                    WeapFxAnchor(
                        trigger_x=185 if split else 210,
                        trigger_y=76 if split else 151,
                        charge_x=186 if split else 212,
                        charge_y=85 if split else 169,
                        vent_open_x0=216 if split else 273,
                        vent_open_y0=56 if split else 111,
                        vent_open_x1=227 if split else 295,
                        vent_open_y1=68 if split else 136,
                        vent_idle_x=192 if split else 223,
                        vent_idle_y=76 if split else 151,
                        flash_size_px=0 if w == WEAPFX_FLAMETHROWER else (20 if split else 32),
                        charge_min_px=10 if split else 14,
                        charge_max_px=26 if split else 40,
                        has_vents=1 if w in (5, 7, 8) else 0,
                    )
                )
            ed_anc.append(lay_anc)
        anchors.append(ed_anc)
    return encode_weap_fx_bank(tuple(ed_sprites), slot_map, anchors), ed_sprites, slot_map, anchors


def _find_cc():
    for candidate in (
        os.environ.get("CC"),
        shutil.which("cc"),
        shutil.which("gcc"),
        shutil.which("clang"),
    ):
        if candidate and Path(candidate).exists():
            return candidate
    return None


class WeapFxAtlasTests(unittest.TestCase):
    def test_light_offsets_extend_only_the_checked_tail(self):
        original, sprites, slots, anchors = _make_weap_fx_bank()
        values = [1, -2, 3, 4, -5, 6, 7, -8, 9, 10, -11, 12]
        def encode(v):
            return encode_weap_fx_bank(sprites, slots, anchors, light_markers=v)
        extended = encode(values)
        self.assertEqual(original[20:], extended[20:-24])
        self.assertEqual(validate_weap_fx_bank(extended)["slab_bytes"],
                         validate_weap_fx_bank(original)["slab_bytes"])
        for bad in [values[:-1], [0] + values[1:], values[:-1] + [32768]]:
            with self.assertRaises(SourceError):
                encode(bad)
        for bank in [extended[:-1], extended[:-1] + bytes(1), original + bytes(24)]:
            with self.assertRaises(SourceError):
                validate_weap_fx_bank(bank)

    def test_weapfx_roundtrip_budget_and_fail_closed(self):
        bank, ed_sprites, slot_map, anchors = _make_weap_fx_bank()
        summary = validate_weap_fx_bank(bank)
        self.assertEqual(summary["sprite_count"], 30)
        self.assertLessEqual(summary["slab_bytes"], 25 * 1024)
        self.assertEqual(summary["flash_weapons"], list(range(9)))
        self.assertNotIn(WEAPFX_FLAMETHROWER, summary["flash_weapons"])

        # Bad magic fails closed.
        bad = bytearray(bank)
        bad[0:4] = b"XXXX"
        with self.assertRaises(SourceError):
            validate_weap_fx_bank(bytes(bad))

        # Bad CRC fails closed.
        bad_crc = bytearray(bank)
        bad_crc[WEAPFX_HEADER.size + 10] ^= 0xFF
        with self.assertRaises(SourceError):
            validate_weap_fx_bank(bytes(bad_crc))

        # Assigning a ballistic flash to Flamethrower must fail closed.
        bad_slots = dict(slot_map)
        bad_slots["flash_first"] = list(slot_map["flash_first"])
        bad_slots["flash_count"] = list(slot_map["flash_count"])
        bad_slots["flash_first"][WEAPFX_FLAMETHROWER] = 0
        bad_slots["flash_count"][WEAPFX_FLAMETHROWER] = 1
        with self.assertRaises(SourceError):
            encode_weap_fx_bank(tuple(ed_sprites), bad_slots, anchors)


class WeaponFxContractTests(unittest.TestCase):
    def test_saturn_weapon_fx_contracts(self):
        cc = _find_cc()
        if not cc:
            self.skipTest("No host C99 compiler available")
        with tempfile.TemporaryDirectory() as td:
            stubs = Path(td)
            (stubs / "jo").mkdir()
            (stubs / "fx_host_stubs.h").write_text(FX_HOST_STUBS_H, encoding="ascii")
            (stubs / "jo" / "jo.h").write_text('#include "fx_host_stubs.h"\n', encoding="ascii")
            (stubs / "jo" / "vdp1_command_pipeline.h").write_text('#include "fx_host_stubs.h"\n', encoding="ascii")
            (stubs / "plasma_meter_source.h").write_text(PLASMA_METER_SOURCE_H, encoding="ascii")
            (stubs / "tracer_source.h").write_text(TRACER_SOURCE_H, encoding="ascii")
            (stubs / "weapon_impact_source.h").write_text("""
static const uint8_t combine_routes[HC_MAPS][2] = {{1,1}};
static const uint8_t test_pixel[] = {255,0,0,255};
static const ImpactFrame impact_frames[] = {
    {{test_pixel,4,1,1,HC_EFFECT_ADD},{65536,65536,32768,32768},{0,65536}}
};
static const ImpactProgram impact_programs[] = {{15,{16384,16384},{0}}};
static const uint8_t impact_routes[HC_MAPS][HC_WEAPONS][HC_MATCH_MATERIAL_TYPES] = {
    [0] = {[HC_FLAMETHROWER] = {[0] = 1}}
};
static const HcEffectFrame decal_frames[1] = {{0}};
static const ImpactDecalSpec decal_specs[1] = {{0}};
static const uint8_t decal_map_edition[HC_MAPS] = {0};
static const uint8_t decal_routes[2][HC_WEAPONS][HC_MATCH_MATERIAL_TYPES] = {{{0}}};
""", encoding="ascii")

            exe = stubs / ("weapon_fx_contracts" + (".exe" if os.name == "nt" else ""))
            sources = [
                ROOT / "tests" / "weapon_fx_contracts.c",
                ROOT / "target" / "saturn" / "muzzle_layer.c",
                ROOT / "target" / "saturn" / "viewmodel_layer.c",
                ROOT / "target" / "saturn" / "plasma_meter_layer.c",
                ROOT / "target" / "saturn" / "actor_layer.c",
                ROOT / "target" / "saturn" / "tracer_layer.c",
                ROOT / "target" / "saturn" / "weapon_impact_layer.c",
                ROOT / "src" / "effect_blend.c",
                ROOT / "src" / "map_bank.c",
                ROOT / "src" / "fp_sprite.c",
                ROOT / "src" / "grenade_vfx.c",
                ROOT / "src" / "actor_color_sprite.c",
                ROOT / "src" / "session.c",
                ROOT / "src" / "menu.c",
                ROOT / "src" / "input.c",
                ROOT / "src" / "core.c",
                ROOT / "src" / "registry.c",
            ]
            cmd = [
                cc, "-std=gnu99", "-O2", "-UNDEBUG",
                "-DHC_SATURN_WEAPFX_LINKED",
                "-Wall", "-Wextra", "-Wno-unused-function",
                f"-I{stubs}", f"-I{ROOT / 'include'}", f"-I{ROOT / 'target' / 'saturn'}",
                *[str(s) for s in sources],
                "-o", str(exe),
            ]
            env = os.environ.copy()
            if Path(cc).is_absolute():
                env["PATH"] = str(Path(cc).parent) + os.pathsep + env.get("PATH", "")
            subprocess.run(cmd, cwd=ROOT, env=env, check=True)
            res = subprocess.run([str(exe)], cwd=ROOT, env=env, capture_output=True, text=True, check=False)
            if res.returncode != 0:
                self.fail(f"weapon_fx_contracts exited {res.returncode}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}")
            self.assertIn("ALL WEAPON FX CONTRACT TESTS PASSED!", res.stdout)


class DroppedWeaponVisibilityTests(unittest.TestCase):
    def test_body_does_not_borrow_live_capsule_priority(self):
        root = ROOT / "target/saturn"
        actor = " ".join((root / "actor_layer.c").read_text().split())
        pickup = (root / "pickup_layer.c").read_text()
        self.assertIn("elapsed = state->airborne_ticks;", actor)
        self.assertIn("actor_depth = alive ? (seat_pose ? (int)depth : closer_depth) - radius_jo : (int)depth;", actor)
        self.assertIn("key_raw = actor_depth + __jo_vdp1_depth_bias;", actor)
        self.assertIn("key_raw = (int)c->depth + __jo_vdp1_depth_bias - 2;", pickup)
        self.assertIn("hc_collision_sweep(", pickup)


class SkyBlendTests(unittest.TestCase):
    def test_glow_sky_occlusion_and_view_bounds(self):
        cc = _find_cc()
        if not cc:
            self.skipTest("Host C compiler unavailable")
        root = ROOT / "target/saturn"
        src = (root / "skybox_layer.c").read_text()
        hdr = (root / "skybox_layer.h").read_text()
        glow = hdr[hdr.index("typedef struct {"):hdr.index("HcStatus hc_sky_paint_glow")]
        helpers = src[src.index("static struct { uint16_t yaw;"):src.index("static SkyWindow capture_window")]
        code = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
enum { HC_VIEWS=2, HC_OK=0, SKY_LAST_ROW=254, SKY_HORIZON_ROW=168, SKY_ZMX_Q16=0x7000, SKY_ZMY_Q16=0x8ccc };
typedef int HcStatus;
typedef struct { int left, top, right, bottom, center_x, center_y; } jo_vdp1_window;
static jo_vdp1_window __jo_vdp1_windows[2]={{0,0,7,3,4,1},{0,4,7,7,4,5}};
static uint16_t bitmap_data[65536], colors[256], texture[64], frame[512*8];
static bool sky_active;
#define SKY_VRAM_BITMAP_ADDR ((uintptr_t)bitmap_data)
#define SKY_CRAM_BANK1_ADDR ((uintptr_t)colors)
#define JO_VDP1_VRAM ((uintptr_t)texture)
#define JO_VDP1_FB ((uintptr_t)frame)
""" + glow + helpers + r"""
int main(void) {
    const jo_vdp1_window *w = __jo_vdp1_windows;
    hc_sky_paint_camera(0,0,0);
    hc_sky_paint_camera(1,32768,0);
    bitmap_data[168*256]=0x0102;
    bitmap_data[168*256+128]=0x0304;
    colors[1]=0x800e; colors[2]=0x87c0; colors[3]=0x8142; colors[4]=0x9010;
    assert(!hc_sky_paint_pixel(w,4,2));
    sky_active=true;
    assert(hc_sky_paint_pixel(w,4,2)==colors[1]);
    assert(hc_sky_paint_pixel(w,7,2)==colors[2]);
    assert(hc_sky_paint_pixel(w+1,4,6)==colors[3]);
    assert(hc_sky_paint_pixel(w+1,7,6)==colors[4]);
    hc_sky_paint_camera(0,0,-9102);
    bitmap_data[254*256]=0x0303;
    bitmap_data[255*256]=0x0404;
    assert(hc_sky_paint_pixel(w,4,2)==colors[3]);
    hc_sky_paint_camera(0,0,0);
    texture[0]=0x1110; texture[1]=0x1111;
    texture[16+1]=0x801f;
    HcSkyGlow g={4,2,0,4,8,1,8,1,0,0};
    frame[2*512+5]=0x8840;
    frame[2*512+6]=0x003f;
    assert(hc_sky_paint_glow(&g,w)==HC_OK);
    assert(frame[2*512+4]==0x801f);
    /* Preserve both destination channels and add half of the red glow.
       A second pass may saturate red but must not halve the existing light. */
    assert(frame[2*512+5]==0x884f);
    assert(hc_sky_paint_glow(&g,w)==HC_OK);
    assert(frame[2*512+4]==0x801f && frame[2*512+5]==0x885e);
    assert(frame[2*512+6]==0x003f);
    assert(!frame[2*512+7] && !frame[2*512+8] && !frame[6*512+4]);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            c = Path(tmp) / "sky.c"
            exe = c.with_suffix(".exe")
            c.write_text(code)
            subprocess.run([cc, "-std=c99", "-Wall", "-Werror", str(c), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


class SupercombineTests(unittest.TestCase):
    def test_unknown_emitters_are_rejected(self):
        from installer.weapon_impact_runtime import _combine_frames
        for event in [[], [{"particles": [], "systems": []}],
                      [{"particles": [{}], "systems": [{"types": []}]}]]:
            with self.assertRaises(SourceError):
                _combine_frames({"events": event}, {}, None, None)

    def test_saturated_cue_priority(self):
        cc = _find_cc()
        if not cc:
            self.skipTest("Host C compiler unavailable")
        src = (ROOT / "target/saturn/game_sfx_player.c").read_text()
        body = src[src.index("static uint8_t action_voices[2];"):src.index("/* Cache the map's own animation sounds.")]
        code = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
enum { HC_OK, HC_MISSING_SOURCE, HC_INTEGRITY, HC_CAPACITY,
       HC_SATURN_WEAPON_CHANNELS=8, HC_SATURN_WEAPON_CHANNEL=8, HC_SATURN_WEAPON_PARTS=2 };
typedef int HcStatus;
typedef int HcCollisionPoint;
typedef struct { int volume, pan; } jo_sound;
typedef struct { int parts, clips[2]; } HcSaturnWeaponCue;
typedef struct {
    unsigned next_channel, replaced, protected_channels;
    uint8_t blast_mask, voice_group[8];
    jo_sound clips[1];
    HcSaturnWeaponCue needler_supercombine;
} HcSaturnWeaponAudio;
static unsigned playing=255, stopped=0, last=99;
static bool jo_audio_is_channel_playing(unsigned n) {return (playing & (1u<<(n-8)))!=0;}
static void jo_audio_stop_channel(unsigned n) {stopped |= 1u<<(n-8);}
static void jo_audio_play_sound_on_channel(jo_sound *s,unsigned n) {last=n-8;}
static void spatial_attenuate(int p,int v,int *a,int *b) {}
""" + body + r"""
int main(void) {
    HcSaturnWeaponAudio a={0};
    HcSaturnWeaponCue shot={1,{0,0}}, pair={2,{0,0}};
    for(unsigned i=0;i<8;++i) a.voice_group[i]=1u<<i;
    a.needler_supercombine=shot;
    assert(play_weapon_cue(&a,&a.needler_supercombine,0,true,0)==HC_OK);
    assert(!last && a.blast_mask==1);
    a.next_channel=0; a.protected_channels=2; stopped=0;
    assert(play_weapon_cue(&a,&pair,0,true,0)==HC_OK);
    assert(last==3 && stopped==12 && a.blast_mask==1);
    a.next_channel=0; playing=254; stopped=0;
    assert(play_weapon_cue(&a,&shot,0,true,0)==HC_OK);
    assert(!last && !a.blast_mask && !stopped);
    a.blast_mask=255; playing=255; a.next_channel=1;
    assert(play_weapon_cue(&a,&shot,0,true,0)==HC_OK);
    assert(last==2 && stopped==12);
    /* A new shot should spare the playing reload, melee and blast. */
    for(unsigned i=0;i<8;++i) a.voice_group[i]=1u<<i;
    a.next_channel=0; a.protected_channels=0; a.blast_mask=1;
    action_voices[0]=2; action_voices[1]=4; stopped=0;
    assert(play_weapon_cue(&a,&shot,0,true,0)==HC_OK);
    assert(last==3 && stopped==8 && action_voices[0]==2 && action_voices[1]==4);
    playing=253; a.next_channel=1;
    assert(play_weapon_cue(&a,&shot,0,true,0)==HC_OK);
    assert(!action_voices[0] && action_voices[1]==4);
    a.protected_channels=255;
    assert(play_weapon_cue(&a,&shot,0,true,0)==HC_CAPACITY);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            c = Path(tmp) / "cue.c"
            exe = c.with_suffix(".exe")
            c.write_text(code)
            subprocess.run([cc, "-std=c99", "-Wall", "-Werror", str(c), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()

/* Host contract tests for 100% source-owned WEAPFX.HCS 1P/3P weapon flashes,
   Plasma Pistol overcharge glow + Plasma Pistol/Rifle/Fuel Rod vent steam,
   owned Rocket exhaust flare + 3 smoke puffs, Flamethrower near-clip/cluster guard,
   and 3P Active Camo (HALF_TRANSPARENT glass) + Overshield (additive gold-white). */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fx_host_stubs.h"
#include "disc_io.h"
#include "scene_transaction.h"
#include "hc/core.h"
#include "hc/fp_sprite.h"
#include "hc/sim.h"
#include "hc/grenade_vfx.h"
#include "hc/actor_color_sprite.h"
#include "hc/map_bank.h"
#include "hc/session.h"
#include "viewmodel_layer.h"
#include "muzzle_layer.h"
#include "plasma_meter_layer.h"
#include "actor_layer.h"
#include "tracer_layer.h"
#include "weapon_impact_layer.h"

/* ---- Shared mock definitions linked with the 5 real Saturn layer .c files ---- */
uint16_t mock_vdp1_fb[256 * 512];
uint8_t mock_vdp1_vram[512 * 1024];
jo_vdp1_window __jo_vdp1_windows[2];
int __jo_vdp1_current_window = 0;
int32_t __jo_vdp1_projection_distance = 160 * 65536;
int32_t __jo_vdp1_near_z = 65536;
int __jo_vdp1_depth_bias = 0;
jo_sprite_def __jo_sprite_def[128];
uint16_t __jo_sprite_lut[128];
int mock_sprite_count = 0;
unsigned mock_malloc_calls = 0u;
jo_fixed mock_matrix[12] = {
    65536, 0, 0,
    0, 65536, 0,
    0, 0, 65536,
    0, 0, 0
};

jo_vdp1_command recorded_cmds[FX_MAX_CMDS];
uint16_t recorded_keys[FX_MAX_CMDS];
unsigned recorded_cmd_count = 0u;
HcSaturnScenePaint recorded_paints[FX_MAX_PAINTS];
void *recorded_paint_ctx[FX_MAX_PAINTS];
unsigned recorded_paint_count = 0u;

const uint8_t *mock_disc_data = NULL;
uint32_t mock_disc_bytes = 0u;
bool mock_los_blocked = false;

void *jo_malloc(size_t n) { ++mock_malloc_calls; return malloc(n); }
void jo_free(const void *p) { free((void *)(uintptr_t)p); }
void jo_dma_copy(const void *src, void *dst, size_t n) { memcpy(dst, src, n); }
int jo_sprite_count(void) { return mock_sprite_count; }
unsigned jo_sprite_free_memory(void) { return 262144u; }
int jo_sprite_add(const jo_img *img) {
    (void)img;
    int id = mock_sprite_count++;
    __jo_sprite_def[id].adr = (uint16_t)(id * 16 + 16);
    return id;
}
int jo_sprite_add_4bits_lut(const unsigned char *p, int w, int h, const jo_color *lut) {
    (void)p; (void)w; (void)h; (void)lut;
    int id = mock_sprite_count++;
    __jo_sprite_def[id].adr = (uint16_t)(id * 16 + 16);
    __jo_sprite_lut[id] = (uint16_t)(id * 4 + 4);
    return id;
}
void jo_sprite_free_from(int id) { mock_sprite_count = id; }
void jo_3d_get_matrix(jo_fixed out[12]) { memcpy(out, mock_matrix, sizeof(mock_matrix)); }
unsigned jo_sqrt(unsigned v) {
    unsigned r = 0u, bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

int hc_saturn_scene_is_building(void) { return 0; }
HcStatus hc_saturn_scene_status(void) { return HC_OK; }
uint32_t hc_saturn_scene_command_mark(void) { return recorded_cmd_count; }
HcStatus hc_saturn_scene_append(const jo_vdp1_command *cmd, uint16_t key)
{
    assert(recorded_cmd_count < FX_MAX_CMDS);
    recorded_cmds[recorded_cmd_count] = *cmd;
    recorded_keys[recorded_cmd_count] = key;
    ++recorded_cmd_count;
    return HC_OK;
}
HcStatus hc_saturn_scene_paint(HcSaturnScenePaint fn, void *ctx, uint16_t key)
{
    (void)key;
    assert(recorded_paint_count < FX_MAX_PAINTS);
    recorded_paints[recorded_paint_count] = fn;
    recorded_paint_ctx[recorded_paint_count] = ctx;
    ++recorded_paint_count;
    return HC_OK;
}

HcStatus hc_saturn_disc_open(HcSaturnDiscFile *f, const char *name)
{
    (void)name;
    if (!mock_disc_data) return HC_MISSING_SOURCE;
    f->handle = (void *)1;
    f->bytes = mock_disc_bytes;
    return HC_OK;
}
HcStatus hc_saturn_disc_read(void *f, uint32_t off, uint32_t len, HcBuffer *dst)
{
    (void)f;
    if (!mock_disc_data || off + len > mock_disc_bytes || len > dst->capacity) return HC_CAPACITY;
    memcpy(dst->data, mock_disc_data + off, len);
    dst->used = len;
    return HC_OK;
}
HcStatus hc_saturn_disc_stream_read(void *s, uint32_t off, uint32_t len, HcBuffer *dst)
{
    return hc_saturn_disc_read(((HcSaturnDiscStream *)s)->file, off, len, dst);
}
void hc_saturn_disc_close(HcSaturnDiscFile *f) { f->handle = NULL; }

HcStatus hc_collision_sweep(const HcCollisionWireView *world, HcCollisionPoint from, HcCollisionPoint to,
                            HcSweepBody body, HcSweepScratch *scratch, HcSweepHit *out)
{
    (void)world; (void)from; (void)to; (void)body; (void)scratch;
    memset(out, 0, sizeof(*out));
    out->hit = mock_los_blocked ? 1u : 0u;
    return HC_OK;
}

HcStatus hc_match_camera(const HcMatch *match, uint8_t actor, HcCollisionPoint *out)
{
    if (!match || !out || actor >= HC_ACTORS) return HC_INVALID_ARGUMENT;
    *out = match->actors[actor].position;
    out->z += 57344;
    return HC_OK;
}

static void reset_scene(void)
{
    recorded_cmd_count = 0u;
    recorded_paint_count = 0u;
    memset(mock_vdp1_fb, 0, sizeof(mock_vdp1_fb));
}

static void setup_window(unsigned eye, bool split)
{
    __jo_vdp1_current_window = (int)eye;
    __jo_vdp1_windows[eye] = (jo_vdp1_window){
        .left = 8, .top = split ? (eye ? 116 : 4) : 20,
        .right = 311, .bottom = split ? (eye ? 219 : 107) : 203,
        .origin_x = 0, .origin_y = 0,
        .center_x = 160, .center_y = split ? (eye ? 168 : 56) : 112
    };
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffu);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    put_be16(p, (uint16_t)(v >> 16));
    put_be16(p + 2, (uint16_t)(v & 0xffffu));
}

static uint32_t build_test_weapfx_bank(uint8_t *buf, size_t cap)
{
    /* 30 sprites per edition: AR 64x64 x4 + 8 weapons x2 (48x48 / 32x32) + 2 charge 32x32 + 8 vent 16x16. */
    static const uint16_t dims[30] = {
        32, 32,             /* Pistol */
        64, 64, 64, 64,     /* Assault Rifle (64x64 x 4!) */
        32, 32,             /* Sniper */
        48, 48,             /* Rocket */
        32, 32,             /* Needler */
        48, 48,             /* Plasma Rifle */
        48, 48,             /* Shotgun */
        48, 48,             /* Plasma Pistol */
        32, 32,             /* Fuel Rod */
        32, 32,             /* PP Charge */
        16, 16, 16, 16,     /* PP Vent */
        16, 16, 16, 16      /* PR Vent */
    };
    static const uint8_t ffirst[HC_WEAPONS] = {0u, 2u, 6u, 8u, 10u, 12u, 14u, 16u, 18u, 0xffu};
    static const uint8_t fcount[HC_WEAPONS] = {2u, 4u, 2u, 2u, 2u, 2u, 2u, 2u, 2u, 0u};
    const unsigned sprite_count = 30u;
    unsigned cursor = 0u;
    uint16_t widths[30], heights[30], clut_div8[30], pix_div8[30];
    for (unsigned i = 0u; i < sprite_count; ++i) {
        const uint16_t d = dims[i];
        widths[i] = d;
        heights[i] = d;
        clut_div8[i] = (uint16_t)(cursor / 8u);
        pix_div8[i] = (uint16_t)((cursor + 32u) / 8u);
        cursor += 32u + (d * d) / 2u;
    }
    const uint32_t slab_bytes = ((cursor + 127u) / 128u) * 128u;
    const uint32_t anchor_bytes = 2u * 2u * HC_WEAPONS * 24u;
    const uint32_t file_bytes = 20u + sprite_count * 8u + 28u + anchor_bytes + 2u * slab_bytes;
    assert(file_bytes <= cap);
    memset(buf, 0, file_bytes);

    memcpy(buf, "HCWF", 4);
    put_be16(buf + 4, 1u);
    put_be16(buf + 6, (uint16_t)sprite_count);
    put_be32(buf + 8, slab_bytes);
    put_be32(buf + 12, file_bytes);

    uint32_t pos = 20u;
    for (unsigned i = 0u; i < sprite_count; ++i) {
        put_be16(buf + pos + 0, widths[i]);
        put_be16(buf + pos + 2, heights[i]);
        put_be16(buf + pos + 4, clut_div8[i]);
        put_be16(buf + pos + 6, pix_div8[i]);
        pos += 8u;
    }
    /* Slot map: weapons 0..8 (AR=4 variants, others=2), weapon 9 (Flamethrower) -> 0xFF/0 */
    for (unsigned w = 0u; w < HC_WEAPONS; ++w) {
        buf[pos + w] = ffirst[w];
        buf[pos + HC_WEAPONS + w] = fcount[w];
    }
    buf[pos + 20] = 20u; buf[pos + 21] = 2u; /* charge */
    buf[pos + 22] = 22u; buf[pos + 23] = 4u; /* PP vent */
    buf[pos + 24] = 26u; buf[pos + 25] = 4u; /* PR vent */
    pos += 28u;

    for (unsigned ed = 0u; ed < 2u; ++ed) {
        for (unsigned lay = 0u; lay < 2u; ++lay) {
            for (unsigned w = 0u; w < HC_WEAPONS; ++w) {
                const int16_t tx = lay ? 185 : 210;
                const int16_t ty = lay ? 76 : 151;
                const int16_t cx = lay ? 186 : 212;
                const int16_t cy = lay ? 85 : 169;
                put_be16(buf + pos + 0, (uint16_t)tx);
                put_be16(buf + pos + 2, (uint16_t)ty);
                put_be16(buf + pos + 4, (uint16_t)cx);
                put_be16(buf + pos + 6, (uint16_t)cy);
                put_be16(buf + pos + 8, (uint16_t)(lay ? 216 : 273));
                put_be16(buf + pos + 10, (uint16_t)(lay ? 56 : 111));
                put_be16(buf + pos + 12, (uint16_t)(lay ? 227 : 295));
                put_be16(buf + pos + 14, (uint16_t)(lay ? 68 : 136));
                put_be16(buf + pos + 16, (uint16_t)(lay ? 192 : 223));
                put_be16(buf + pos + 18, (uint16_t)(lay ? 76 : 151));
                buf[pos + 20] = (w == HC_FLAMETHROWER) ? 0u : (lay ? 20u : 32u);
                buf[pos + 21] = lay ? 10u : 14u;
                buf[pos + 22] = lay ? 26u : 40u;
                buf[pos + 23] = (w == HC_PLASMA_PISTOL || w == HC_PLASMA_RIFLE || w == HC_FUEL_ROD) ? 1u : 0u;
                pos += 24u;
            }
        }
    }

    for (unsigned ed = 0u; ed < 2u; ++ed) {
        for (unsigned i = 0u; i < sprite_count; ++i) {
            uint8_t *clut = buf + pos + (uint32_t)clut_div8[i] * 8u;
            uint8_t *pix = buf + pos + (uint32_t)pix_div8[i] * 8u;
            put_be16(clut + 2, 0xffffu);
            memset(pix, 0x11, ((size_t)widths[i] * heights[i]) / 2u);
        }
        pos += slab_bytes;
    }
    assert(pos == file_bytes);
    const uint32_t crc = hc_map_crc32(buf + 20u, file_bytes - 20u);
    put_be32(buf + 16, crc);
    return file_bytes;
}

static void assert_no_polygons_recorded(void)
{
    for (unsigned i = 0u; i < recorded_cmd_count; ++i) {
        assert((recorded_cmds[i].ctrl & 0x000fu) != JO_VDP1_CMD_POLYGON);
    }
}

static void test_weapfx_1p_flashes_and_plasma_fx(void)
{
    static uint8_t weapfx_buf[65536];
    const uint32_t weapfx_len = build_test_weapfx_bank(weapfx_buf, sizeof(weapfx_buf));
    mock_disc_data = weapfx_buf;
    mock_disc_bytes = weapfx_len;
    mock_malloc_calls = 0u;

    uint8_t scratch_buf[2048];
    size_t vram_bytes = 0u;
    unsigned spr_ids = 0u;
    assert(hc_saturn_muzzle_budget_disc(HC_XBOX, (HcBuffer){scratch_buf, sizeof(scratch_buf), 0u},
                                        &vram_bytes, &spr_ids) == HC_OK);
    assert(spr_ids == 1u);
    assert(vram_bytes > 0u && vram_bytes <= 25u * 1024u);

    const int sprites_before = jo_sprite_count();
    assert(hc_saturn_muzzle_open(1u, HC_XBOX, 0x3ffu, NULL) == HC_OK);
    assert(hc_saturn_muzzle_ready());
    assert(!hc_saturn_plasma_offset(true));
    assert(mock_malloc_calls == 0u); /* 0 bytes High WRAM heap! */
    assert(jo_sprite_count() == sprites_before + 1);
    assert((hc_saturn_muzzle_weapon_mask() & (1u << HC_FLAMETHROWER)) == 0u);
    assert(hc_saturn_muzzle_weapon_mask() == 0x1ffu);

    setup_window(0u, false);

    /* 1. Flash depth order, translucency, and non-sticking latch contract:
       - ALL 1P flashes emit at sort key = 1u (STRICTLY BEHIND 1P viewmodel at key 0u!).
       - Frame 0 emits 2 translucent HALF_TRANSPARENT CLUT4 passes (outer burst + core boost), 0 polygons.
       - Fast follow-up frame (age < follow_max) emits 1 translucent HALF_TRANSPARENT decay pass at key 1u.
       - Slow 5-FPS follow-up frame (age >= follow_max) expires cleanly so flashes NEVER hang at muzzle! */
    for (unsigned w = 0u; w < HC_WEAPONS; ++w) {
        hc_saturn_muzzle_reset(0u);
        hc_saturn_muzzle_record(0u, w, 100u, 1u);
        if (w == HC_FLAMETHROWER) {
            /* NO ballistic muzzle flash on HC_FLAMETHROWER! */
            reset_scene();
            assert(hc_saturn_muzzle_stage(0u, w, HC_FP_FIRE, 102u, 1u) == HC_OK);
            assert(recorded_cmd_count == 0u);
            assert(hc_saturn_muzzle_pixels(0u) == 0u);
            continue;
        }
        /* Frame 0 (even after 4 ticks / 7.5 FPS): guaranteed visible, 2-pass HALF_TRANSPARENT, BEHIND VM! */
        reset_scene();
        assert(hc_saturn_muzzle_stage(0u, w, HC_FP_FIRE, 104u, 1u) == HC_OK);
        assert(recorded_cmd_count == 2u);
        for (unsigned k = 0u; k < 2u; ++k) {
            assert((recorded_cmds[k].ctrl & 0x000fu) == JO_VDP1_CMD_SCALED_SPRITE);
            assert((recorded_cmds[k].pmod & JO_VDP1_COLOR_CALC_HALF_TRANSPARENT) != 0u);
            assert((recorded_cmds[k].pmod & JO_VDP1_COLOR_MODE_16_LOOKUP) != 0u);
            assert(recorded_keys[k] == 1u); /* STRICTLY BEHIND 1P viewmodel (key 0u)! */
        }
        /* Pass 2 (core boost) must be smaller than Pass 1 (full starburst). */
        const int outer_w = recorded_cmds[0].xc - recorded_cmds[0].xa + 1;
        const int core_w = recorded_cmds[1].xc - recorded_cmds[1].xa + 1;
        assert(core_w < outer_w);
        assert(hc_saturn_muzzle_pixels(0u) > 0u);
        assert_no_polygons_recorded();

        /* Slow-FPS next frame (+4 ticks later, age=8): MUST NOT stick at the muzzle! */
        reset_scene();
        assert(hc_saturn_muzzle_stage(0u, w, HC_FP_IDLE, 108u, 1u) == HC_OK);
        assert(recorded_cmd_count == 0u);
        assert(hc_saturn_muzzle_firing(0u, w, 108u, 1u) == 0u);

        /* Fast-FPS test: Frame 0 (age=0) 2-pass HALF_TRANSPARENT, Frame 1 (age=1) 1-pass HALF_TRANSPARENT! */
        hc_saturn_muzzle_reset(0u);
        hc_saturn_muzzle_record(0u, w, 200u, 1u);
        reset_scene();
        assert(hc_saturn_muzzle_stage(0u, w, HC_FP_FIRE, 200u, 1u) == HC_OK);
        assert(recorded_cmd_count == 2u);
        assert(recorded_keys[0] == 1u && recorded_keys[1] == 1u);
        assert((recorded_cmds[0].pmod & JO_VDP1_COLOR_CALC_HALF_TRANSPARENT) != 0u);
        reset_scene();
        assert(hc_saturn_muzzle_stage(0u, w, HC_FP_FIRE, 201u, 1u) == HC_OK);
        assert(recorded_cmd_count == 1u);
        assert(recorded_keys[0] == 1u);
        assert((recorded_cmds[0].pmod & JO_VDP1_COLOR_CALC_HALF_TRANSPARENT) != 0u);
        assert_no_polygons_recorded();
    }

    /* 2. Plasma Pistol overcharge glow (BEHIND VM at key 1u) + owned vent steam on PP & PR (OVER cowl at key 0u). */
    HcMatchRules rules = {0};
    HcMatchPlasmaTrigger ptrig = {.charge_ticks = 30u, .charged_ticks = 60u};
    rules.plasma_trigger = &ptrig;
    HcMatch match = {0};
    match.config.rules = &rules;
    match.tick = 10u;
    match.actors[0].alive = 1u;
    match.actors[0].active_weapon = 0u;

    HcMatchWeapon *wep = &match.actors[0].weapons[0];
    wep->id = HC_PLASMA_PISTOL;
    wep->charge_ticks = 4u;
    reset_scene();
    assert(hc_saturn_muzzle_stage_plasma_fx(&match, HC_XBOX, 1u, 0u, HC_FP_IDLE) == HC_OK);
    assert(recorded_cmd_count == 1u);
    assert(recorded_keys[0] == 1u); /* Strictly BEHIND 1P Plasma Pistol prongs! */
    assert((recorded_cmds[0].ctrl & 0x000fu) == JO_VDP1_CMD_SCALED_SPRITE);
    assert((recorded_cmds[0].pmod & JO_VDP1_COLOR_CALC_HALF_TRANSPARENT) != 0u);
    const int w_low = recorded_cmds[0].xc - recorded_cmds[0].xa + 1;

    wep->charge_ticks = 32u;
    reset_scene();
    assert(hc_saturn_muzzle_stage_plasma_fx(&match, HC_XBOX, 1u, 0u, HC_FP_OVERCHARGED) == HC_OK);
    assert(recorded_cmd_count == 1u);
    assert(recorded_keys[0] == 1u);
    const int w_full = recorded_cmds[0].xc - recorded_cmds[0].xa + 1;
    assert(w_full > w_low);
    assert_no_polygons_recorded();

    /* Charge glow must NOT float in mid-air during melee or secondary fire release! */
    reset_scene();
    assert(hc_saturn_muzzle_stage_plasma_fx(&match, HC_XBOX, 1u, 0u, HC_FP_MELEE) == HC_OK);
    assert(recorded_cmd_count == 0u);
    reset_scene();
    assert(hc_saturn_muzzle_stage_plasma_fx(&match, HC_XBOX, 1u, 0u, HC_FP_SECONDARY_FIRE) == HC_OK);
    assert(recorded_cmd_count == 0u);

    /* Plasma Pistol overheated open-cowl vent steam (key 0u = rises cleanly over open cowl). */
    wep->charge_ticks = 0u;
    wep->overheated = 1u;
    wep->heat = UINT32_C(1) << 24;
    reset_scene();
    assert(hc_saturn_muzzle_stage_plasma_fx(&match, HC_XBOX, 1u, 0u, HC_FP_OVERHEATED) == HC_OK);
    assert(recorded_cmd_count == 4u);
    for (unsigned k = 0u; k < 4u; ++k) assert(recorded_keys[k] == 0u);
    assert_no_polygons_recorded();

    /* Plasma Rifle overheated open-cowl vent steam. */
    memset(wep, 0, sizeof(*wep));
    wep->id = HC_PLASMA_RIFLE;
    wep->overheated = 1u;
    wep->heat = UINT32_C(1) << 24;
    reset_scene();
    assert(hc_saturn_muzzle_stage_plasma_fx(&match, HC_XBOX, 1u, 0u, HC_FP_OVERHEATED) == HC_OK);
    assert(recorded_cmd_count == 4u);
    for (unsigned k = 0u; k < 4u; ++k) assert(recorded_keys[k] == 0u);
    assert_no_polygons_recorded();

    hc_saturn_muzzle_close();
    assert(!hc_saturn_muzzle_ready());
    assert(jo_sprite_count() == sprites_before);
    printf("PASS: WEAPFX.HCS 1P flashes (0 heap, 0 Flame flash) + Plasma Pistol charge & PP/PR vent CLUT4 sprites\n");
}

static void test_rocket_owned_smoke_and_flamethrower_fix(void)
{
    static uint16_t dummy_rgb[8 * 8];
    for (unsigned i = 0u; i < 64u; ++i) dummy_rgb[i] = 0xffffu;
    /* Rocket slot: [0]=exhaust flare, [1]=contrail streak, [2..4]=3 owned smoke puffs */
    const HcSaturnProjectileSourceFrame rk_frames[5] = {
        {.pixels = dummy_rgb, .palette = NULL, .width = 8u, .height = 8u, .format = HC_PROJ_TEX_RGB555},
        {.pixels = dummy_rgb, .palette = NULL, .width = 8u, .height = 8u, .format = HC_PROJ_TEX_RGB555},
        {.pixels = dummy_rgb, .palette = NULL, .width = 8u, .height = 8u, .format = HC_PROJ_TEX_RGB555},
        {.pixels = dummy_rgb, .palette = NULL, .width = 8u, .height = 8u, .format = HC_PROJ_TEX_RGB555},
        {.pixels = dummy_rgb, .palette = NULL, .width = 8u, .height = 8u, .format = HC_PROJ_TEX_RGB555}
    };
    const HcSaturnProjectileSourceSlot rk_slot = {
        .frames = rk_frames, .frame_count = 5u, .frame_ticks = 1u,
        .blend_mode = HC_PROJ_BLEND_HALF,
        .flags = HC_PROJ_FLAG_STREAK | HC_PROJ_FLAG_HEAD_ORB,
        .scale_end_q8 = 256u, .trail_length_q16 = 72090,
        .extent = {23593, 23593, 11796, 11796}
    };
    const HcSaturnProjectileSourceSlot fl_slot = {
        .frames = rk_frames, .frame_count = 4u, .frame_ticks = 1u,
        .blend_mode = HC_PROJ_BLEND_HALF,
        .flags = HC_PROJ_FLAG_AGE_INDEXED,
        .scale_end_q8 = 512u, .trail_length_q16 = 0,
        .extent = {23593, 23593, 11796, 11796}
    };
    const HcSaturnProjectileSourceSlot nd_slot = {
        .frames = rk_frames, .frame_count = 2u, .frame_ticks = 1u,
        .blend_mode = HC_PROJ_BLEND_HALF,
        .flags = HC_PROJ_FLAG_STREAK | HC_PROJ_FLAG_HEAD_ORB,
        .scale_end_q8 = 256u, .trail_length_q16 = 32768,
        .extent = {11796, 11796, 5898, 5898}
    };
    HcSaturnProjectileSourceBank bank = {0};
    bank.slots[HC_PROJ_VISUAL_ROCKET] = &rk_slot;
    bank.slots[HC_PROJ_VISUAL_FLAMETHROWER] = &fl_slot;
    bank.slots[HC_PROJ_VISUAL_NEEDLER] = &nd_slot;

    HcSaturnProjectileLayer proj = {0};
    assert(hc_saturn_projectiles_open_bank(&proj, &bank) == HC_OK);

    HcMatchRules rules = {0};
    rules.weapons[HC_ROCKET_LAUNCHER].range = 8388608;
    rules.weapons[HC_FLAMETHROWER].projectile_lifetime_ticks = 40u;
    rules.weapons[HC_NEEDLER].range = 1638400;
    HcMatch match = {0};
    match.config.rules = &rules;
    match.config.roster = (HcRoster){1u, 0u, HC_GAMEPLAY};
    match.tick = 20u;
    /* Rocket flying laterally so contrail streak + flare + 3 smoke puffs ALL render. */
    match.projectiles[0] = (HcMatchProjectile){
        .position = {0, 4 * 65536, 0},
        .velocity = {26214, 0, 0},
        .range_left = 8388608 - 2 * 65536,
        .active = 1u, .owner = 0u, .weapon = HC_ROCKET_LAUNCHER
    };

    setup_window(0u, false);
    reset_scene();
    unsigned staged = 0u;
    assert(hc_saturn_projectiles_stage(&proj, &match, 0u, &staged) == HC_OK);
    /* Expect 1 flare + 3 smoke puffs (SCALED_SPRITE) + 1 contrail (DISTORTED_SPRITE) = 5 sprites, 0 polygons! */
    assert(staged == 5u);
    assert(recorded_cmd_count == 5u);
    assert_no_polygons_recorded();

    /* Flamethrower: 1P min_z = 0.55 wu clips puff at 0.45 wu; young max_px <= 18; cluster guard skips stacked puffs. */
    memset(match.projectiles, 0, sizeof(match.projectiles));
    /* Puff 0: 0.45 wu ahead of 1P viewer, age 6 -> clipped by 0.55 wu 1P min_z! */
    match.projectiles[0] = (HcMatchProjectile){
        .position = {0, 29491, 0}, /* 0.45 wu */
        .velocity = {0, 16384, 0},
        .lifetime_left = 34u, /* age = 6 */
        .active = 1u, .owner = 0u, .weapon = HC_FLAMETHROWER
    };
    reset_scene();
    staged = 0u;
    assert(hc_saturn_projectiles_stage(&proj, &match, 0u, &staged) == HC_OK);
    assert(staged == 0u);

    /* Puffs 1 & 2: stacked young puffs at 1.0 wu (within 6 px & 0.25 wu) -> cluster guard emits ONLY 1!
       Puff 3: separated downrange at 2.0 wu -> emits cleanly (total = 2)! */
    memset(match.projectiles, 0, sizeof(match.projectiles));
    match.projectiles[0] = (HcMatchProjectile){
        .position = {0, 65536, 0}, .velocity = {0, 16384, 0},
        .lifetime_left = 34u, /* age = 6 -> max_px = 18 + 24*6/40 = 21 */
        .active = 1u, .owner = 0u, .weapon = HC_FLAMETHROWER
    };
    match.projectiles[1] = (HcMatchProjectile){
        .position = {1024, 68000, 0}, .velocity = {0, 16384, 0},
        .lifetime_left = 33u, /* age = 7, stacked within 6 px & 0.25 wu of puff 0 */
        .active = 1u, .owner = 0u, .weapon = HC_FLAMETHROWER
    };
    match.projectiles[2] = (HcMatchProjectile){
        .position = {0, 2 * 65536, 0}, .velocity = {0, 16384, 0},
        .lifetime_left = 10u, /* age = 30 -> max_px = 18 + 24*30/40 = 36 */
        .active = 1u, .owner = 0u, .weapon = HC_FLAMETHROWER
    };
    reset_scene();
    staged = 0u;
    assert(hc_saturn_projectiles_stage(&proj, &match, 0u, &staged) == HC_OK);
    assert(staged == 2u);
    assert_no_polygons_recorded();
    /* Verify young puff size obeys age-progressive cap (<= 21 px). */
    const int young_w = recorded_cmds[0].xc - recorded_cmds[0].xa + 1;
    assert(young_w <= 21);

    /* 1P Needler flying straight ahead along +Y (view +Z):
       - Unstepped spawn-point projectile (travelled == 0, age == 0) is skipped (never hangs at muzzle).
       - Zero-velocity projectile is skipped.
       - Active 1P Needler at 0.75 wu emits BOTH diagonal streak (DISTORTED_SPRITE) + head orb, converging
         from lower-right barrel toward crosshair instead of freezing on (160, 112)! */
    memset(match.projectiles, 0, sizeof(match.projectiles));
    match.projectiles[0] = (HcMatchProjectile){
        .position = {0, 49152, 0}, /* 0.75 wu */
        .velocity = {0, 10923, 0},
        .range_left = 1638400, /* travelled == 0 */
        .active = 1u, .owner = 0u, .weapon = HC_NEEDLER
    };
    match.projectiles[1] = (HcMatchProjectile){
        .position = {0, 65536, 0},
        .velocity = {0, 0, 0}, /* zero velocity */
        .range_left = 1638400 - 65536,
        .active = 1u, .owner = 0u, .weapon = HC_NEEDLER
    };
    reset_scene();
    staged = 0u;
    assert(hc_saturn_projectiles_stage(&proj, &match, 0u, &staged) == HC_OK);
    assert(staged == 0u);

    match.projectiles[0].range_left = 1638400 - 49152; /* travelled = 0.75 wu */
    match.projectiles[1].active = 0u;
    reset_scene();
    staged = 0u;
    assert(hc_saturn_projectiles_stage(&proj, &match, 0u, &staged) == HC_OK);
    assert(staged == 2u); /* 1 diagonal streak + 1 head orb */
    bool saw_streak = false;
    for (unsigned k = 0u; k < recorded_cmd_count; ++k) {
        if ((recorded_cmds[k].ctrl & 0x000fu) == JO_VDP1_CMD_DISTORTED_SPRITE)
            saw_streak = true;
    }
    assert(saw_streak);
    assert_no_polygons_recorded();

    assert(hc_saturn_projectiles_close(&proj) == HC_OK);
    printf("PASS: Owned Rocket flare + 3 smoke puffs (0 polys) + Flamethrower 0.55 wu / cluster guard\n");
}

static void test_3p_event_flashes_camo_and_overshield(void)
{
    static uint8_t weapfx_buf[65536];
    const uint32_t weapfx_len = build_test_weapfx_bank(weapfx_buf, sizeof(weapfx_buf));
    mock_disc_data = weapfx_buf;
    mock_disc_bytes = weapfx_len;
    assert(hc_saturn_muzzle_open(1u, HC_XBOX, 0x3ffu, NULL) == HC_OK);

    HcMatchRules rules = {0};
    rules.biped.height[0] = 65536;
    rules.biped.height[1] = 45000;
    rules.biped.radius = 16384;
    rules.biped.eye_height[0] = 57344;
    rules.biped.shields = 65536;

    HcCollisionWireView dummy_world = {0};
    HcSweepScratch dummy_scratch = {0};
    HcMatch match = {0};
    match.config.rules = &rules;
    match.config.collision = &dummy_world;
    match.config.collision_scratch = &dummy_scratch;
    match.config.roster = (HcRoster){1u, 1u, HC_GAMEPLAY};
    match.tick = 50u;
    match.actors[0].alive = 1u;
    match.actors[0].kind = HC_HUMAN;
    match.actors[0].position = (HcCollisionPoint){0, 0, 0};
    match.actors[1].alive = 1u;
    match.actors[1].kind = HC_BOT;
    match.actors[1].generation = 1u;
    match.actors[1].position = (HcCollisionPoint){0, 4 * 65536, 0};
    match.actors[1].weapons[0].id = HC_ROCKET_LAUNCHER;
    match.actors[1].weapons[0].loaded = 2u;

    HcSaturnActorLayer layer = {0};
    layer.humans = 1u;
    layer.count = 2u;
    layer.width = 32u; layer.height = 40u; layer.ref_height = 40u;
    layer.pose_w[0] = 32u; layer.pose_h[0] = 40u;
    layer.pose_count = 1u; layer.angle_count = 1u;
    layer.is_clut4 = 1u;
    layer.is_shared_clut4 = 1u;
    for (unsigned s = 0u; s < HC_ACTOR_CLUT_SLOTS; ++s)
        layer.actor_clut[1][s] = (uint16_t)(100u + s);
    /* Verify default camo_blend is HC_ACTOR_CAMO_HALF! */
    assert(layer.camo_blend == HC_ACTOR_CAMO_HALF);

    setup_window(0u, false);
    mock_los_blocked = false;
    uint32_t mask = 0u;

    /* 1. Event-driven HC_MATCH_FIRED latches for 2 rendered frames across low-FPS ticks! */
    HcMatchEvent ev = {.kind = HC_MATCH_FIRED, .actor = 1u, .weapon = HC_ASSAULT_RIFLE, .vehicle_weapon = HC_VEH_WEP_NONE};
    HcMatchEvents evs = {.items = &ev, .capacity = 1u, .count = 1u};
    hc_saturn_actors_observe_events(&evs);

    for (unsigned f = 0u; f < 2u; ++f) {
        match.tick = 53u + f * 4u;
        reset_scene();
        assert(hc_saturn_actors_stage(&layer, &match, 0u, &mask) == HC_OK);
        assert(mask == (1u << 1));
        assert(recorded_cmd_count == 2u); /* actor sprite + 1 owned WEAPFX CLUT4 SCALED_SPRITE */
        assert(recorded_keys[1] < recorded_keys[0]); /* 3P flash draws IN FRONT OF facing opponent! */
        assert((recorded_cmds[1].ctrl & 0x000fu) == JO_VDP1_CMD_SCALED_SPRITE);
        assert((recorded_cmds[1].pmod & JO_VDP1_COLOR_CALC_HALF_TRANSPARENT) != 0u);
        const int fsz = recorded_cmds[1].xc - recorded_cmds[1].xa + 1;
        assert(fsz >= 8 && fsz <= 22);
        assert_no_polygons_recorded();
    }
    /* Frame 3: cleanly expired! */
    match.tick = 61u;
    reset_scene();
    assert(hc_saturn_actors_stage(&layer, &match, 0u, &mask) == HC_OK);
    assert(recorded_cmd_count == 1u);

    /* 2. HC_FLAMETHROWER event does NOT trigger a 3P ballistic muzzle flash. */
    ev.weapon = HC_FLAMETHROWER;
    hc_saturn_actors_observe_events(&evs);
    reset_scene();
    assert(hc_saturn_actors_stage(&layer, &match, 0u, &mask) == HC_OK);
    assert(recorded_cmd_count == 1u);

    /* 3. BSP-LOS occlusion blocks both actor and flash AND decays latch cleanly. */
    ev.weapon = HC_ROCKET_LAUNCHER;
    hc_saturn_actors_observe_events(&evs);
    mock_los_blocked = true;
    for (unsigned f = 0u; f < 2u; ++f) {
        reset_scene();
        assert(hc_saturn_actors_stage(&layer, &match, 0u, &mask) == HC_OK);
        assert(mask == 0u);
        assert(recorded_cmd_count == 0u);
    }
    mock_los_blocked = false;
    reset_scene();
    assert(hc_saturn_actors_stage(&layer, &match, 0u, &mask) == HC_OK);
    assert(mask == (1u << 1));
    assert(recorded_cmd_count == 1u); /* No stale ghost flash! */

    /* 4. 3P Active Camo defaults to HALF_TRANSPARENT (never dark MESH) with HC_ACTOR_CLUT_CAMO. */
    match.actors[1].camo_ticks = 300u;
    match.actors[1].overshield_ticks = 0u;
    reset_scene();
    assert(hc_saturn_actors_stage(&layer, &match, 0u, &mask) == HC_OK);
    assert(recorded_cmd_count == 1u);
    assert((recorded_cmds[0].pmod & JO_VDP1_COLOR_CALC_HALF_TRANSPARENT) != 0u);
    assert((recorded_cmds[0].pmod & JO_VDP1_MESH) == 0u);
    assert(recorded_cmds[0].colr == layer.actor_clut[1][HC_ACTOR_CLUT_CAMO]);

    /* 5. 3P Overshield + Active Camo together: ALWAYS HALF_TRANSPARENT + bright gold-white CLUT! */
    hc_saturn_actors_set_camo_blend(&layer, HC_ACTOR_CAMO_MESH);
    match.actors[1].overshield_ticks = 300u;
    reset_scene();
    assert(hc_saturn_actors_stage(&layer, &match, 0u, &mask) == HC_OK);
    assert(recorded_cmd_count == 1u);
    assert((recorded_cmds[0].pmod & JO_VDP1_COLOR_CALC_HALF_TRANSPARENT) != 0u);
    assert((recorded_cmds[0].pmod & JO_VDP1_MESH) == 0u);
    assert(recorded_cmds[0].colr == layer.actor_clut[1][HC_ACTOR_CLUT_OVERSHIELD_0] ||
           recorded_cmds[0].colr == layer.actor_clut[1][HC_ACTOR_CLUT_OVERSHIELD_1]);

    hc_saturn_muzzle_close();
    printf("PASS: Event-driven 3P owned flashes + Active Camo HALF_TRANSPARENT + Overshield+Camo\n");
}

static void test_v4_camo_and_overshield_vram_cluts(void)
{
    /* Build a minimal valid HCCS v4 ACTORCOL.HCC where Color 1 (Black) has pitch-black 0x8000
       entries, load it via hc_saturn_actors_open(), and verify VDP1 VRAM CLUTs for Camo & Overshield. */
    const uint16_t pose_count = HC_ACTOR_V4_POSES;
    const uint16_t angle_count = HC_ACTOR_V4_ANGLES;
    const uint32_t header_bytes = 16u + 8u * (uint32_t)pose_count;
    const uint32_t tile_bytes = (32u * 32u) / 2u; /* 512 B per tile, 32-byte aligned */
    const uint32_t ed_tiles_bytes = tile_bytes * pose_count * angle_count;
    const uint32_t prof_bytes = (uint32_t)HC_MENU_COLORS * HC_ACTOR_CLUT4_BYTES;
    const uint32_t team_bytes = (uint32_t)HC_ACTOR_TEAM_COLORS * HC_ACTOR_CLUT4_BYTES;
    const uint32_t total_bytes = header_bytes + 2u * ed_tiles_bytes + 2u * prof_bytes + 2u * team_bytes;

    uint8_t *bank = calloc(1u, total_bytes);
    assert(bank != NULL);
    memcpy(bank, "HCCS", 4);
    put_be16(bank + 4, 4u);
    put_be16(bank + 6, HC_MENU_COLORS);
    put_be16(bank + 8, pose_count);
    put_be16(bank + 10, angle_count);
    put_be16(bank + 12, 3u); /* V4_FLAG_SHARED_CLUT4 */
    put_be16(bank + 14, 40u);
    uint32_t pos = 16u;
    for (unsigned e = 0u; e < 2u; ++e) {
        for (unsigned p = 0u; p < pose_count; ++p) {
            put_be16(bank + pos + 0, 32u);
            put_be16(bank + pos + 2, 32u);
            pos += 4u;
        }
    }
    /* Nonzero tile nibbles */
    memset(bank + pos, 0x55, 2u * ed_tiles_bytes);
    pos += 2u * ed_tiles_bytes;
    /* Profile CLUTs: color 0 = white, color 1 = pitch black 0x8000 in indices 1..15 */
    for (unsigned e = 0u; e < 2u; ++e) {
        for (unsigned c = 0u; c < HC_MENU_COLORS; ++c) {
            uint8_t *clut = bank + pos + c * HC_ACTOR_CLUT4_BYTES;
            put_be16(clut + 0, 0u);
            const uint16_t val = (c == 1u) ? 0x8000u : 0xffffu;
            for (unsigned i = 1u; i < 16u; ++i)
                put_be16(clut + i * 2u, val);
        }
        pos += prof_bytes;
    }
    for (unsigned e = 0u; e < 2u; ++e) {
        for (unsigned c = 0u; c < HC_ACTOR_TEAM_COLORS; ++c) {
            uint8_t *clut = bank + pos + c * HC_ACTOR_CLUT4_BYTES;
            put_be16(clut + 0, 0u);
            for (unsigned i = 1u; i < 16u; ++i)
                put_be16(clut + i * 2u, 0x801fu);
        }
        pos += team_bytes;
    }
    assert(pos == total_bytes);

    mock_disc_data = bank;
    mock_disc_bytes = total_bytes;
    memset(mock_vdp1_vram, 0, sizeof(mock_vdp1_vram));

    HcProfile profiles[HC_HUMANS];
    memset(profiles, 0, sizeof(profiles));
    for (unsigned i = 0u; i < HC_HUMANS; ++i) {
        profiles[i].name[0] = 'P';
        profiles[i].name[1] = (char)('1' + i);
        profiles[i].color = (uint8_t)(i * 2u);
        assert(hc_input_make_profile(HC_PRESET_DIGITAL_CLASSIC, &profiles[i].controls) == HC_OK);
    }
    HcSession session;
    assert(hc_session_init(&session, profiles, 0u) == HC_OK);
    session.phase = HC_SESSION_PLAYING;
    session.launch.options.roster = (HcRoster){1u, 1u, HC_GAMEPLAY};
    session.launch.options.mode = HC_GAME_SLAYER;
    session.launch.human_port[0] = 0u;
    /* Actor 0 gets color 0 (White); Actor 1 (bot) gets color 1 (pitch-black test case). */
    HcMatch match = {0};
    match.config.mode = HC_GAME_SLAYER;
    match.config.variant = HC_MODE_SLAYER;

    uint8_t scratch[4096];
    HcSaturnActorLayer layer = {0};
    assert(hc_saturn_actors_open(&layer, HC_XBOX, &session, &match,
                                 (HcBuffer){scratch, sizeof(scratch), 0u}) == HC_OK);
    assert(layer.is_shared_clut4 == 1u);
    assert(layer.camo_blend == HC_ACTOR_CAMO_HALF);

    /* Inspect VDP1 VRAM CLUT for Actor 1 (Black armor): Active Camo must be luminous glass, never black! */
    const jo_color *camo_lut = (const jo_color *)(mock_vdp1_vram + 8u * (size_t)layer.actor_clut[1][HC_ACTOR_CLUT_CAMO]);
    assert(camo_lut[0] == 0u);
    assert(camo_lut[1] == JO_COLOR_SATURN_RGB(11u, 14u, 17u));
    assert(camo_lut[10] == JO_COLOR_SATURN_RGB(24u, 28u, 30u));
    assert(camo_lut[15] == JO_COLOR_SATURN_RGB(31u, 31u, 31u));
    for (unsigned i = 1u; i <= 15u; ++i) {
        const unsigned r = camo_lut[i] & 31u, g = (camo_lut[i] >> 5) & 31u, b = (camo_lut[i] >> 10) & 31u;
        assert(r >= 11u && g >= 14u && b >= 17u);
    }

    /* Overshield on pitch-black 0x8000 armor must lift visibly bright golden-white! */
    for (unsigned ph = 0u; ph < 2u; ++ph) {
        const jo_color *os_lut = (const jo_color *)(mock_vdp1_vram +
            8u * (size_t)layer.actor_clut[1][HC_ACTOR_CLUT_OVERSHIELD_0 + ph]);
        assert(os_lut[0] == 0u);
        for (unsigned i = 5u; i <= 11u; ++i) {
            const unsigned r = os_lut[i] & 31u, g = (os_lut[i] >> 5) & 31u;
            assert(r >= 12u && g >= 10u); /* Bright gold even on 0x8000 pitch-black input */
        }
        for (unsigned i = 12u; i <= 15u; ++i) {
            const unsigned r = os_lut[i] & 31u, g = (os_lut[i] >> 5) & 31u;
            assert(r >= 30u && g >= 23u);
        }
    }

    assert(hc_saturn_actors_close(&layer) == HC_OK);
    free(bank);
    printf("PASS: v4 VRAM CLUTs (luminous glass Camo + bright gold-white Overshield on Black armor)\n");
}

static void test_first_flame_contact(void)
{
    const HcCollisionPoint close = {0, 8192, 0};
    const HcMatchEvents empty = {0};
    hc_saturn_weapon_impacts_reset();
    hc_saturn_weapon_flame_contact(0u, 1u, close, 0u);
    hc_saturn_weapon_flame_contact(0u, 1u, close, 0u);
    hc_saturn_weapon_impacts_record(0u, 1u, &empty);
    for (unsigned view = 0; view < 2; ++view) {
        setup_window(view, true);
        reset_scene();
        assert(hc_saturn_weapon_impacts_stage(view, 1u) == HC_OK);
        assert(recorded_paint_count == 1u);
        assert(recorded_paints[0](recorded_paint_ctx[0], &__jo_vdp1_windows[view]) == HC_OK);
        const int y = __jo_vdp1_windows[view].center_y;
        assert(mock_vdp1_fb[y * 512 + 160] != 0u);
        assert(mock_vdp1_fb[(y + 20) * 512 + 160] == 0u);
        reset_scene();
        assert(hc_saturn_weapon_impacts_stage(view, 31u) == HC_OK);
        assert(recorded_paint_count == 0u);
    }
    hc_saturn_weapon_impacts_reset();
    setup_window(0u, false);
    hc_saturn_weapon_flame_contact(0u, 1u, close, 3u);
    hc_saturn_weapon_impacts_record(0u, 1u, &empty);
    assert(hc_saturn_weapon_impacts_stage(0u, 1u) == HC_OK);
    assert(recorded_paint_count == 0u);
}

static void test_light_offsets(void)
{
    static uint8_t buf[65536];
    uint32_t n = build_test_weapfx_bank(buf, sizeof(buf));
    mock_disc_data = buf;
    mock_disc_bytes = n + 24u;
    put_be16(buf + 4, 2u);
    put_be32(buf + 12, n + 24u);
    for (unsigned i = 0; i < 12; ++i) put_be16(buf + n + i * 2u, i + 1u);
    put_be32(buf + 16, hc_map_crc32(buf + 20, n + 4u));
    assert(hc_saturn_muzzle_open(2u, HC_PC, 0x3ffu, NULL) == HC_OK);
    assert(hc_saturn_plasma_offset(false)[0] == 7);
    assert(hc_saturn_plasma_offset(true)[2] == 12);
    hc_saturn_muzzle_close();
    assert(!hc_saturn_plasma_offset(false));
    assert(hc_saturn_muzzle_open(1u, HC_XBOX, 0x3ffu, NULL) == HC_OK);
    assert(hc_saturn_plasma_offset(false)[0] == 1);
    assert(hc_saturn_plasma_offset(true)[2] == 6);
    hc_saturn_muzzle_close();
    put_be16(buf + n, 0u);
    put_be32(buf + 16, hc_map_crc32(buf + 20, n + 4u));
    assert(hc_saturn_muzzle_open(1u, HC_XBOX, 0x3ffu, NULL) == HC_INTEGRITY);
}

int main(void)
{
    test_light_offsets();
    test_first_flame_contact();
    test_weapfx_1p_flashes_and_plasma_fx();
    test_rocket_owned_smoke_and_flamethrower_fix();
    test_3p_event_flashes_camo_and_overshield();
    test_v4_camo_and_overshield_vram_cluts();
    printf("ALL WEAPON FX CONTRACT TESTS PASSED!\n");
    return 0;
}

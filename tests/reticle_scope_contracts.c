/* Host C contract tests for Saturn reticle_layer and shield_fx_layer scope integration. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "reticle_layer.h"
#include "shield_fx_layer.h"
#include "disc_io.h"
#include "scene_transaction.h"

/* Simulated 512x256 RGB555 VDP1 framebuffer for host execution. */
uint16_t hc_host_vdp1_fb[512u * 256u];

jo_vdp1_window __jo_vdp1_windows[JO_VDP1_WINDOW_COUNT];
int __jo_vdp1_current_window = 0;
jo_fixed __jo_vdp1_projection_distance = 0;
jo_fixed __jo_vdp1_near_z = 0;
unsigned short __jo_vdp1_display_level = 8;
int __jo_vdp1_depth_bias = 0;
jo_texture_definition __jo_sprite_def[JO_MAX_SPRITE];
unsigned short __jo_sprite_lut[JO_MAX_SPRITE];
const jo_fixed __jo_sin_table[1025] = {0};

static const uint8_t *g_disc_blob;
static size_t g_disc_bytes;

typedef struct {
    HcSaturnScenePaint fn;
    void *ctx;
    int view;
} QueuedPaint;

static QueuedPaint g_paints[16];
static unsigned g_paint_count;

void __jo_vdp1_update_near_clip(void) {}
int jo_sprite_count(void) { return 0; }
int jo_get_last_sprite_id(void) { return 0; }
unsigned int jo_sprite_free_memory(void) { return 256u * 1024u; }
void jo_sprite_free_from(int x) { (void)x; }
int jo_sprite_add(const jo_img *i) { (void)i; return 0; }
int jo_sprite_add_4bits_lut(const unsigned char *p, unsigned short w, unsigned short h, const jo_color *pal)
{
    (void)p; (void)w; (void)h; (void)pal; return 0;
}
void jo_3d_get_matrix(jo_fixed *m) { memset(m, 0, sizeof(jo_fixed) * 12u); }

HcStatus hc_saturn_disc_open(HcSaturnDiscFile *f, const char *name)
{
    if (!f || !name || strcmp(name, "RETICLE.HUD") != 0 || !g_disc_blob) return HC_MISSING_SOURCE;
    f->bytes = (uint32_t)g_disc_bytes;
    return HC_OK;
}

HcStatus hc_saturn_disc_read(void *f, uint32_t offset, uint32_t bytes, HcBuffer *buf)
{
    (void)f;
    if (!g_disc_blob || offset + bytes > g_disc_bytes || bytes > buf->capacity) return HC_CAPACITY;
    memcpy(buf->data, g_disc_blob + offset, bytes);
    buf->used = bytes;
    return HC_OK;
}

void hc_saturn_disc_close(HcSaturnDiscFile *f) { (void)f; }
int hc_saturn_scene_is_building(void) { return 0; }
HcStatus hc_saturn_scene_status(void) { return HC_OK; }
uint32_t hc_saturn_scene_command_mark(void) { return 0; }
HcStatus hc_saturn_scene_append(const jo_vdp1_command *c, uint16_t d) { (void)c; (void)d; return HC_OK; }

HcStatus hc_saturn_scene_paint(HcSaturnScenePaint fn, void *ctx, uint16_t d)
{
    (void)d;
    if (g_paint_count >= 16u) return HC_CAPACITY;
    g_paints[g_paint_count++] = (QueuedPaint){fn, ctx, __jo_vdp1_current_window};
    return HC_OK;
}

uint32_t hc_map_crc32(const void *p, size_t n) { (void)p; (void)n; return 0; }
HcStatus hc_collision_sweep(const HcCollisionWireView *w, HcCollisionPoint a, HcCollisionPoint b,
                            HcSweepBody body, HcSweepScratch *s, HcSweepHit *h)
{
    (void)w; (void)a; (void)b; (void)body; (void)s; (void)h; return HC_OK;
}
HcStatus hc_match_camera(const HcMatch *m, uint8_t v, HcCollisionPoint *p)
{
    (void)m; (void)v; (void)p; return HC_OK;
}
HcStatus hc_grenade_billboard(const int32_t m[12], int32_t pd, int32_t nz, int16_t cx, int16_t cy,
                              HcCollisionPoint p, HcBillboardExtent e, HcEffectRect *r, uint16_t *d)
{
    (void)m; (void)pd; (void)nz; (void)cx; (void)cy; (void)p; (void)e; (void)r; (void)d; return HC_OK;
}
HcStatus hc_effect_blit_hud(volatile uint16_t *fb, unsigned w, unsigned h, HcEffectRect c,
                            HcEffectRect d, const HcEffectFrame *f, HcEffectBlendStats *s)
{
    (void)fb; (void)w; (void)h; (void)c; (void)d; (void)f; (void)s; return HC_OK;
}

static void flush_paints(void)
{
    for (unsigned i = 0; i < g_paint_count; ++i) {
        HcStatus st = g_paints[i].fn(g_paints[i].ctx, &__jo_vdp1_windows[g_paints[i].view]);
        assert(st == HC_OK);
    }
    g_paint_count = 0u;
}

static void put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_u32(uint8_t *p, uint32_t v) { put_u16(p, (uint16_t)(v >> 16)); put_u16(p + 2, (uint16_t)v); }

static size_t build_test_reticle_bank(uint8_t *buf, size_t cap, int with_scopes)
{
    const unsigned entries = 36u;
    const size_t header = 12u, row = 16u;
    const size_t rgba_off = header + entries * row;
    const uint8_t px[4] = { 40u, 150u, 255u, 255u }; /* 1x1 cyan reticle */
    assert(rgba_off + 4u <= cap);
    memset(buf, 0, cap);
    memcpy(buf, "HCHR", 4);
    put_u16(buf + 4, 1u);
    put_u16(buf + 6, (uint16_t)entries);
    uint8_t *p = buf + header;
    for (unsigned e = 0; e <= 1u; ++e) {
        for (unsigned layout = 0; layout < 2u; ++layout) {
            for (unsigned w = 0; w < (e == 0u ? 8u : (unsigned)HC_WEAPONS); ++w, p += row) {
                p[0] = (uint8_t)e;
                p[1] = (uint8_t)layout;
                p[2] = (uint8_t)w;
                p[3] = 0u;
                put_u16(p + 4, 0u);
                put_u16(p + 6, 0u);
                put_u16(p + 8, 1u);
                put_u16(p + 10, 1u);
                put_u32(p + 12, (uint32_t)rgba_off);
            }
        }
    }
    memcpy(buf + rgba_off, px, 4);
    size_t pos = rgba_off + 4u;
    if (with_scopes) {
        /* 3 scope rows for Xbox solo Sniper: mask (4x1 with codes 1,2,3,0), 2x badge (1x1 code 2), 10x badge (1x1 code 2). */
        const size_t ext_off = pos;
        const unsigned sc_count = 3u;
        const size_t blob0 = ext_off + 8u + sc_count * row;
        const uint8_t rle_mask[4] = { 0x01u, 0x02u, 0x03u, 0x00u }; /* 1x code1, 1x code2, 1x code3, 1x code0 */
        const uint8_t rle_badge[1] = { 0x02u };                     /* 1x code2 */
        const size_t blob1 = blob0 + 2u + sizeof(rle_mask);
        const size_t blob2 = blob1 + 2u + sizeof(rle_badge);
        pos = blob2 + 2u + sizeof(rle_badge) + 8u;
        assert(pos <= cap);

        memcpy(buf + ext_off, "HCSC", 4);
        put_u16(buf + ext_off + 4, (uint16_t)sc_count);
        put_u16(buf + ext_off + 6, 0u);

        uint8_t *sr = buf + ext_off + 8u;
        /* Row 0: mask at (-2, 1), 4x1 */
        sr[0] = HC_XBOX; sr[1] = 0u; sr[2] = HC_SNIPER_RIFLE; sr[3] = 0u;
        put_u16(sr + 4, (uint16_t)(int16_t)-2); put_u16(sr + 6, 1u);
        put_u16(sr + 8, 4u); put_u16(sr + 10, 1u);
        put_u32(sr + 12, (uint32_t)blob0);
        sr += row;
        /* Row 1: 2x badge at (4, 2), 1x1 */
        sr[0] = HC_XBOX; sr[1] = 0u; sr[2] = HC_SNIPER_RIFLE; sr[3] = 1u;
        put_u16(sr + 4, 4u); put_u16(sr + 6, 2u);
        put_u16(sr + 8, 1u); put_u16(sr + 10, 1u);
        put_u32(sr + 12, (uint32_t)blob1);
        sr += row;
        /* Row 2: 10x badge at (6, 2), 1x1 */
        sr[0] = HC_XBOX; sr[1] = 0u; sr[2] = HC_SNIPER_RIFLE; sr[3] = 2u;
        put_u16(sr + 4, 6u); put_u16(sr + 6, 2u);
        put_u16(sr + 8, 1u); put_u16(sr + 10, 1u);
        put_u32(sr + 12, (uint32_t)blob2);

        put_u16(buf + blob0, (uint16_t)sizeof(rle_mask));
        memcpy(buf + blob0 + 2u, rle_mask, sizeof(rle_mask));
        put_u16(buf + blob1, (uint16_t)sizeof(rle_badge));
        memcpy(buf + blob1 + 2u, rle_badge, sizeof(rle_badge));
        put_u16(buf + blob2, (uint16_t)sizeof(rle_badge));
        memcpy(buf + blob2 + 2u, rle_badge, sizeof(rle_badge));

        memcpy(buf + pos - 8u, "HCSZ", 4);
        put_u32(buf + pos - 4u, (uint32_t)ext_off);
    }
    put_u32(buf + 8, (uint32_t)pos);
    return pos;
}

static void setup_solo_window(void)
{
    __jo_vdp1_current_window = 0;
    __jo_vdp1_windows[0] = (jo_vdp1_window){
        .left = 8, .top = 20, .right = 311, .bottom = 203,
        .origin_x = 0, .origin_y = 0, .center_x = 160, .center_y = 111
    };
}

static void test_v1_compat_and_fail_closed(void)
{
    uint8_t bank[4096], storage_mem[4096];
    const size_t n = build_test_reticle_bank(bank, sizeof(bank), 0);
    g_disc_blob = bank;
    g_disc_bytes = n;
    HcSaturnReticleLayer ret = {0};
    HcBuffer storage = { storage_mem, sizeof(storage_mem), 0u };
    assert(hc_saturn_reticles_open(&ret, HC_XBOX, 1u, storage) == HC_OK);

    setup_solo_window();
    HcSaturnShieldFxLayer sh = {0};
    unsigned staged = 99u;
    assert(hc_saturn_scope_overlay_stage(&sh, HC_SNIPER_RIFLE, 1u, 512u, 0u, 1u, &staged) == HC_OK);
    assert(staged == 0u);
}

static void test_seat_layout_and_bounds(void)
{
    uint8_t bank[2048] = {0}, storage_mem[2048];
    HcSaturnReticleLayer ret = {0};
    HcBuffer storage = {storage_mem, sizeof(storage_mem), 0u};
    const unsigned total = 58, pixels = 12 + total*16;
    memcpy(bank, "HCHR", 4);
    put_u16(bank + 4, 2);
    put_u16(bank + 6, total);
    put_u32(bank + 8, pixels + total*4);
    unsigned i=0;
    for (unsigned ed=0; ed<2; ++ed)
        for (unsigned split=0; split<2; ++split)
            for (unsigned slot=0; slot<(ed ? 17u : 14u); ++slot) {
                if (!ed && (slot==8 || slot==9)) continue;
                uint8_t *row=bank+12+i*16;
                row[0]=ed; row[1]=split; row[2]=slot;
                put_u16(row+8,1); put_u16(row+10,1);
                put_u32(row+12,pixels+i*4);
                bank[pixels+i*4]=(uint8_t)(1+ed*64+split*32+slot);
                ++i;
            }
    assert(i==total);
    g_disc_blob=bank; g_disc_bytes=pixels+total*4;
    for (unsigned ed=0; ed<2; ++ed)
        for (unsigned split=0; split<2; ++split) {
            assert(hc_saturn_reticles_open(&ret,(HcEdition)ed,split+1,storage)==HC_OK);
            for (unsigned slot=0; slot<17; ++slot) {
                const unsigned expected_ed=ed || slot==8 || slot==9 || slot>=14;
                assert(ret.weapon[slot].frame.rgba);
                assert(ret.weapon[slot].frame.rgba[0]==1+expected_ed*64+split*32+slot);
            }
        }
    /* Version 3 preserves the layout but indexes an exact RGBA table. */
    uint8_t indexed[2048]={0};
    const unsigned start = pixels+1024;
    memcpy(indexed,bank,pixels);
    put_u16(indexed+4,3);
    put_u32(indexed+8,start+total);
    for (unsigned n=0; n<total; ++n) {
        put_u32(indexed+12+n*16+12,start+n);
        indexed[start+n]=(uint8_t)(255-n);
        indexed[pixels+4*(255-n)+2]=248;
        indexed[pixels+4*(255-n)+3]=255;
    }
    g_disc_blob=indexed; g_disc_bytes=start+total;
    setup_solo_window();
    assert(hc_saturn_reticles_open(&ret,HC_PC,1,storage)==HC_OK);
    memset(hc_host_vdp1_fb,0,sizeof(hc_host_vdp1_fb));
    assert(hc_saturn_reticle_stage_colored(&ret,HC_WEAPONS+HC_HUD_ROCKET_GUNNER,HC_RETICLE_NEUTRAL)==HC_OK);
    flush_paints();
    assert(hc_host_vdp1_fb[111*512+160]==0xfc00u);
    put_u32(indexed+12+12,start-1);
    assert(hc_saturn_reticles_open(&ret,HC_PC,1,storage)==HC_INTEGRITY);
    put_u32(indexed+12+12,start+total);
    assert(hc_saturn_reticles_open(&ret,HC_PC,1,storage)==HC_INTEGRITY);
    g_disc_blob=bank; g_disc_bytes=pixels+total*4;
    bank[12+8*16+2]=1;
    assert(hc_saturn_reticles_open(&ret,HC_XBOX,1,storage)==HC_INTEGRITY);
    bank[12+8*16+2]=10;
    put_u32(bank+12+8*16+12,g_disc_bytes-3);
    assert(hc_saturn_reticles_open(&ret,HC_XBOX,1,storage)==HC_INTEGRITY);
    g_disc_bytes=8;
    assert(hc_saturn_reticles_open(&ret,HC_PC,2,storage)==HC_INTEGRITY);
}

static void test_scope_rendering_and_states(void)
{
    uint8_t bank[4096], storage_mem[4096];
    const size_t n = build_test_reticle_bank(bank, sizeof(bank), 1);
    g_disc_blob = bank;
    g_disc_bytes = n;
    HcSaturnReticleLayer ret = {0};
    HcBuffer storage = { storage_mem, sizeof(storage_mem), 0u };
    assert(hc_saturn_reticles_open(&ret, HC_XBOX, 1u, storage) == HC_OK);

    setup_solo_window();
    HcSaturnShieldFxLayer sh = {0};
    unsigned staged = 0u;

    /* Unzoomed fails closed. */
    assert(hc_saturn_scope_overlay_stage(&sh, HC_SNIPER_RIFLE, 0u, 256u, 0u, 1u, &staged) == HC_OK);
    assert(staged == 0u);

    /* Unscoped weapon (Assault Rifle) fails closed. */
    assert(hc_saturn_scope_overlay_stage(&sh, HC_ASSAULT_RIFLE, 1u, 512u, 0u, 1u, &staged) == HC_OK);
    assert(staged == 0u);

    /* Sniper 2x Neutral: fills fb with mid-gray RGB555 (16,16,16) = 0x8000|16|(16<<5)|(16<<10) = 0xC210. */
    const uint16_t mid_gray = 0xC210u;
    for (unsigned i = 0; i < 512u * 256u; ++i) hc_host_vdp1_fb[i] = mid_gray;
    assert(hc_saturn_reticle_stage_colored(&ret, HC_SNIPER_RIFLE, HC_RETICLE_NEUTRAL) == HC_OK);
    assert(hc_saturn_scope_overlay_stage(&sh, HC_SNIPER_RIFLE, 1u, 512u, 0u, 1u, &staged) == HC_OK);
    assert(staged == 1u);
    flush_paints();

    /* Center (160, 111) got cyan neutral reticle added. */
    const uint16_t center_n = hc_host_vdp1_fb[111u * 512u + 160u];
    assert((center_n & 0x7c00u) > (mid_gray & 0x7c00u)); /* Blue increased */

    /* Mask row y=112, x=158..161: code1 darkened, code2 cyan rim, code3 cyan stadia, code0 untouched. */
    const uint16_t p_dark = hc_host_vdp1_fb[112u * 512u + 158u];
    const uint16_t p_rim  = hc_host_vdp1_fb[112u * 512u + 159u];
    const uint16_t p_stad = hc_host_vdp1_fb[112u * 512u + 160u];
    const uint16_t p_clr  = hc_host_vdp1_fb[112u * 512u + 161u];
    assert((p_dark & 31u) < (mid_gray & 31u));
    assert((p_rim & 0x7c00u) > (mid_gray & 0x7c00u));
    assert((p_stad & 0x7c00u) > (mid_gray & 0x7c00u));
    assert(p_clr == mid_gray);
    /* 2x badge at (164, 113) painted, 10x badge at (166, 113) NOT painted. */
    assert(hc_host_vdp1_fb[113u * 512u + 164u] != mid_gray);
    assert(hc_host_vdp1_fb[113u * 512u + 166u] == mid_gray);

    /* Sniper 10x Enemy Red: code 3 and center turn RED, 10x badge painted, 2x badge NOT painted. */
    for (unsigned i = 0; i < 512u * 256u; ++i) hc_host_vdp1_fb[i] = mid_gray;
    assert(hc_saturn_reticle_stage_colored(&ret, HC_SNIPER_RIFLE, HC_RETICLE_ENEMY) == HC_OK);
    assert(hc_saturn_scope_overlay_stage(&sh, HC_SNIPER_RIFLE, 2u, 2560u, 0u, 1u, &staged) == HC_OK);
    assert(staged == 1u);
    flush_paints();

    const uint16_t center_e = hc_host_vdp1_fb[111u * 512u + 160u];
    const uint16_t stad_e = hc_host_vdp1_fb[112u * 512u + 160u];
    assert((center_e & 31u) == 31u);           /* Red saturated */
    assert((stad_e & 31u) == 31u);             /* Stadia red saturated */
    assert(((stad_e >> 5) & 31u) < 24u);       /* Green low */
    assert(hc_host_vdp1_fb[113u * 512u + 164u] == mid_gray);
    assert(hc_host_vdp1_fb[113u * 512u + 166u] != mid_gray);

    /* Sniper 2x Ally Green: code 3 and center turn GREEN. */
    for (unsigned i = 0; i < 512u * 256u; ++i) hc_host_vdp1_fb[i] = mid_gray;
    assert(hc_saturn_reticle_stage_colored(&ret, HC_SNIPER_RIFLE, HC_RETICLE_ALLY) == HC_OK);
    assert(hc_saturn_scope_overlay_stage(&sh, HC_SNIPER_RIFLE, 1u, 512u, 0u, 1u, &staged) == HC_OK);
    flush_paints();
    const uint16_t stad_a = hc_host_vdp1_fb[112u * 512u + 160u];
    assert(((stad_a >> 5) & 31u) == 31u);      /* Green saturated */
}

static void test_corrupt_scope_trailers_fail_closed(void)
{
    uint8_t bank[4096], storage_mem[4096];
    const size_t n = build_test_reticle_bank(bank, sizeof(bank), 1);
    HcSaturnReticleLayer ret = {0};
    HcBuffer storage = { storage_mem, sizeof(storage_mem), 0u };

    /* 1. Corrupt HCSC magic. */
    uint8_t bad1[4096];
    memcpy(bad1, bank, n);
    const uint32_t ext_off = ((uint32_t)bad1[n-4] << 24) | ((uint32_t)bad1[n-3] << 16) |
                             ((uint32_t)bad1[n-2] << 8) | bad1[n-1];
    bad1[ext_off] = 'X';
    g_disc_blob = bad1; g_disc_bytes = n;
    assert(hc_saturn_reticles_open(&ret, HC_XBOX, 1u, storage) == HC_INTEGRITY);

    /* 2. Out-of-range ext_off. */
    uint8_t bad2[4096];
    memcpy(bad2, bank, n);
    put_u32(bad2 + n - 4u, 12u);
    g_disc_blob = bad2; g_disc_bytes = n;
    assert(hc_saturn_reticles_open(&ret, HC_XBOX, 1u, storage) == HC_INTEGRITY);

    /* 3. Truncated RLE length. */
    uint8_t bad3[4096];
    memcpy(bad3, bank, n);
    const uint32_t blob0 = ((uint32_t)bad3[ext_off+20] << 24) | ((uint32_t)bad3[ext_off+21] << 16) |
                           ((uint32_t)bad3[ext_off+22] << 8) | bad3[ext_off+23];
    put_u16(bad3 + blob0, 9999u);
    g_disc_blob = bad3; g_disc_bytes = n;
    assert(hc_saturn_reticles_open(&ret, HC_XBOX, 1u, storage) == HC_INTEGRITY);
}

static int render_verify_mode(const char *hud_path, const char *bg_path, const char *out_path,
                              int edition, int views, int weapon, int zoom_level, int state)
{
    FILE *fh = fopen(hud_path, "rb");
    if (!fh) return 2;
    fseek(fh, 0, SEEK_END);
    long hsz = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    if (hsz <= 0 || hsz > HC_SATURN_RETICLE_BYTES) { fclose(fh); return 3; }
    static uint8_t hud_file[HC_SATURN_RETICLE_BYTES];
    static uint8_t hud_storage[HC_SATURN_RETICLE_BYTES];
    if (fread(hud_file, 1, (size_t)hsz, fh) != (size_t)hsz) { fclose(fh); return 4; }
    fclose(fh);

    g_disc_blob = hud_file;
    g_disc_bytes = (size_t)hsz;
    HcSaturnReticleLayer ret = {0};
    HcBuffer storage = { hud_storage, sizeof(hud_storage), 0u };
    if (hc_saturn_reticles_open(&ret, (HcEdition)edition, (unsigned)views, storage) != HC_OK)
        return 5;

    FILE *fb_in = fopen(bg_path, "rb");
    if (!fb_in) return 6;
    static uint16_t bg_rgb565[320u * 240u];
    if (fread(bg_rgb565, 2, 320u * 240u, fb_in) != 320u * 240u) { fclose(fb_in); return 7; }
    fclose(fb_in);

    memset(hc_host_vdp1_fb, 0, sizeof(hc_host_vdp1_fb));
    for (unsigned y = 0; y < 224u; ++y) {
        for (unsigned x = 0; x < 320u; ++x) {
            const uint16_t v = bg_rgb565[y * 320u + x];
            const unsigned r = (v >> 11) & 31u;
            const unsigned g = (v >> 6) & 31u;
            const unsigned b = v & 31u;
            hc_host_vdp1_fb[y * 512u + x] = (uint16_t)(0x8000u | r | (g << 5) | (b << 10));
        }
    }

    HcSaturnShieldFxLayer sh = {0};
    for (int v = 0; v < views; ++v) {
        const int y = (views == 1) ? 20 : (32 + 88 * v);
        const int h = (views == 1) ? 184 : 80;
        __jo_vdp1_current_window = v;
        __jo_vdp1_windows[v] = (jo_vdp1_window){
            .left = 8, .top = y, .right = 311, .bottom = y + h - 1,
            .origin_x = 0, .origin_y = 0, .center_x = 160, .center_y = y + h / 2 - 1
        };
        const uint8_t v_zoom = (views == 2 && v == 1) ? 2u : (uint8_t)zoom_level;
        const uint8_t v_state = (views == 2 && v == 1) ? HC_RETICLE_ENEMY : (uint8_t)state;
        const uint16_t zf = v_zoom >= 2u ? 2560u : 512u;
        unsigned staged = 0u;
        if (hc_saturn_reticle_stage_colored(&ret, (HcWeaponId)weapon, v_state) != HC_OK) return 8;
        if (v_zoom > 0u) {
            if (hc_saturn_scope_overlay_stage(&sh, (HcWeaponId)weapon, v_zoom, zf,
                                              (uint8_t)v, (uint8_t)views, &staged) != HC_OK)
                return 9;
            if (staged != 1u) return 10;
        }
        flush_paints();
    }

    FILE *fo = fopen(out_path, "wb");
    if (!fo) return 11;
    for (unsigned y = 0; y < 224u; ++y) {
        if (fwrite(&hc_host_vdp1_fb[y * 512u], 2, 320u, fo) != 320u) { fclose(fo); return 12; }
    }
    fclose(fo);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 10 && strcmp(argv[1], "--render-verify") == 0) {
        return render_verify_mode(argv[2], argv[3], argv[4],
                                  atoi(argv[5]), atoi(argv[6]), atoi(argv[7]),
                                  atoi(argv[8]), atoi(argv[9]));
    }
    test_v1_compat_and_fail_closed();
    test_seat_layout_and_bounds();
    test_scope_rendering_and_states();
    test_corrupt_scope_trailers_fail_closed();
    puts("reticle_scope_contracts: PASS");
    return 0;
}

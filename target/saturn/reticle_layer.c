#include "reticle_layer.h"
#include "disc_io.h"
#ifdef HC_RENDER_PROBE_SKYBOX
#include "skybox_layer.h"
#endif
#include "scene_transaction.h"
#include <string.h>

enum {
    HEADER = 12, ROW = 16, ENTRIES = 2 * (8 + HC_WEAPONS),
    SCOPE_HEAD = 8, SCOPE_FOOT = 8,
    MAGIC_HCHR = 0x48434852u,
    MAGIC_HCSC = 0x48435343u,
    MAGIC_HCSZ = 0x4843535au
};

static const uint8_t *g_scope_bank;
static const uint8_t *g_reticle_colors;
static const uint8_t *g_scope_rows;
static uint16_t g_scope_count;
static uint16_t g_scope_mask;
static uint8_t g_scope_ed;
static uint8_t g_scope_layout;
static uint8_t g_ret_state[HC_VIEWS];
static uint8_t g_scope_args[HC_VIEWS][3];

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p) << 16 | u16(p + 2); }

static __attribute__((optimize("Os"))) HcStatus open_bank(
    const uint8_t *data, size_t bytes, HcEdition edition,
    unsigned views, HcSaturnReticleLayer *out)
{
    HcSaturnReticleLayer layer = {0};
    if (bytes < HEADER) return HC_INTEGRITY;
    const unsigned version = u16(data + 4);
    const unsigned count = ENTRIES + (version >= 2u ? 2u*(4u+HC_HUD_VEHICLES) : 0u);
    const unsigned stride = version == 3u ? 1u : 4u;
    const size_t payload = HEADER + ROW * count + (version == 3u ? 1024u : 0u);
    size_t rgba_end = payload;
    if (bytes < payload || u32(data) != MAGIC_HCHR || (version < 1u || version > 3u) ||
        u16(data + 6) != count || u32(data + 8) != bytes)
        return HC_INTEGRITY;
    const uint8_t *p = data + HEADER;
    const uint8_t want_layout = (uint8_t)(views - 1u);
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        for (unsigned layout = 0; layout < 2; ++layout) {
            const unsigned hands = e == HC_XBOX ? 8u : HC_WEAPONS;
            const unsigned seats = version >= 2u ? (e == HC_XBOX ? 4u : HC_HUD_VEHICLES) : 0u;
            for (unsigned i = 0; i < hands + seats; ++i, p += ROW) {
                const unsigned weapon = i < hands ? i : HC_WEAPONS + i - hands;
                int16_t x = (int16_t)u16(p + 4), y = (int16_t)u16(p + 6);
                unsigned w = u16(p + 8), h = u16(p + 10);
                uint32_t offset = u32(p + 12);
                if (p[0] != e || p[1] != layout || p[2] != weapon || p[3] ||
                    x < -160 || x > 160 || y < -112 || y > 112 || !w || w > 96u || !h || h > 96u ||
                    offset < payload || offset > bytes || w * h * stride > bytes - offset)
                    return HC_INTEGRITY;
                if (offset + w * h * stride > rgba_end) rgba_end = offset + w * h * stride;
                if ((e == (unsigned)edition || (edition == HC_XBOX && e == HC_PC &&
                        ((weapon >= HC_FUEL_ROD && weapon < HC_WEAPONS) || weapon >= HC_WEAPONS+4u))) &&
                    layout == want_layout)
                    layer.weapon[weapon] = (HcSaturnReticle){{data + offset, w * h * stride, w, h, HC_EFFECT_ADD}, x, y};
            }
        }
    }
    const uint8_t *scope_rows = NULL;
    uint16_t scope_count = 0u, scope_mask = 0u;
    if (bytes >= rgba_end + SCOPE_HEAD + SCOPE_FOOT && u32(data + bytes - SCOPE_FOOT) == MAGIC_HCSZ) {
        const size_t limit = bytes - SCOPE_FOOT;
        const uint32_t ext_off = u32(data + bytes - 4u);
        if (ext_off < rgba_end || ext_off > limit - SCOPE_HEAD || u32(data + ext_off) != MAGIC_HCSC)
            return HC_INTEGRITY;
        scope_count = u16(data + ext_off + 4u);
        if ((size_t)scope_count * ROW > limit - ext_off - SCOPE_HEAD) return HC_INTEGRITY;
        const size_t blob_min = ext_off + SCOPE_HEAD + (size_t)scope_count * ROW;
        scope_rows = data + ext_off + SCOPE_HEAD;
        const uint8_t *sr = scope_rows;
        for (unsigned i = 0; i < scope_count; ++i, sr += ROW) {
            const unsigned sw = u16(sr + 8), sh = u16(sr + 10);
            const uint32_t soff = u32(sr + 12);
            if (sr[0] > HC_PC || sr[1] >= HC_VIEWS || sr[2] >= HC_WEAPONS || sr[3] > 2u ||
                !sw || sw > 320u || !sh || sh > 224u || soff < blob_min || soff > limit || limit - soff < 2u)
                return HC_INTEGRITY;
            const unsigned rle_len = u16(data + soff);
            if (!rle_len || rle_len > limit - (soff + 2u)) return HC_INTEGRITY;
            if (sr[0] == (uint8_t)edition && sr[1] == want_layout && sr[3] == 0u)
                scope_mask |= (uint16_t)(1u << sr[2]);
        }
    }
    g_reticle_colors = version == 3u ? data + HEADER + ROW * count : NULL;
    g_scope_bank = scope_count ? data : NULL;
    g_scope_rows = scope_rows;
    g_scope_count = scope_count;
    g_scope_mask = scope_mask;
    g_scope_ed = (uint8_t)edition;
    g_scope_layout = want_layout;
    *out = layer;
    return HC_OK;
}

__attribute__((optimize("Os"))) HcStatus hc_saturn_reticles_open(
    HcSaturnReticleLayer *out, HcEdition edition, unsigned views, HcBuffer storage)
{
    HcSaturnDiscFile file = {0};
    if (!out || (unsigned)edition > HC_PC || !views || views > HC_VIEWS || !storage.data)
        return HC_INVALID_ARGUMENT;
    g_reticle_colors = NULL;
    g_scope_bank = NULL;
    g_scope_rows = NULL;
    g_scope_count = 0u;
    g_scope_mask = 0u;
    memset(g_ret_state, 0, sizeof(g_ret_state));
    HcStatus status = hc_saturn_disc_open(&file,"RETICLE.HUD");
    if (status == HC_OK && file.bytes > HC_SATURN_RETICLE_BYTES) status = HC_CAPACITY;
    if (status == HC_OK) status = hc_saturn_disc_read(&file,0,file.bytes,&storage);
    if (status == HC_OK) status = open_bank(storage.data,storage.used,edition,views,out);
    hc_saturn_disc_close(&file);
    return status;
}

static unsigned int add_tinted_rgb555(unsigned int dst, unsigned int sr, unsigned int sg, unsigned int sb)
{
    /* Ten-bit lanes saturate all three RGB555 channels branchlessly. */
    unsigned int rgb = (dst & 31u) | ((dst & 0x03e0u) << 5) | ((dst & 0x7c00u) << 10);
    unsigned int expanded = (rgb << 3) | ((rgb >> 2) & 0x00701c07u);
    unsigned int sum = expanded + (sr | (sg << 10) | (sb << 20));
    unsigned int overflow = sum & 0x10040100u;
    sum = (sum | (overflow - (overflow >> 8))) & 0x0ff3fcffu;
    return ((sum >> 3) & 31u) | ((sum >> 8) & 0x03e0u) | ((sum >> 13) & 0x7c00u);
}

static __attribute__((optimize("Os"))) HcStatus paint_reticle_tinted(
    const HcSaturnReticle *reticle, const jo_vdp1_window *window, uint8_t state)
{
    const HcEffectFrame *frame = &reticle->frame;
    const int dx = window->center_x + reticle->x;
    const int dy = window->center_y + reticle->y;
    const int left = dx > window->left ? dx : window->left;
    const int top = dy > window->top ? dy : window->top;
    const int right = dx + (int)frame->width < window->right + 1 ? dx + (int)frame->width : window->right + 1;
    const int bottom = dy + (int)frame->height < window->bottom + 1 ? dy + (int)frame->height : window->bottom + 1;
    if (left >= right || top >= bottom) return HC_OK;
    volatile uint16_t *fb = (volatile uint16_t *)JO_VDP1_FB;
    const uint8_t *colors = g_reticle_colors;
    const unsigned stride = colors ? 1u : 4u;
    for (int y = top; y < bottom; ++y) {
        const uint8_t *texel = frame->rgba + ((size_t)(y - dy) * frame->width + (size_t)(left - dx)) * stride;
        volatile uint16_t *pixel = fb + (size_t)y * 512u + left;
        for (int x = left; x < right; ++x, texel += stride, ++pixel) {
            const uint8_t *src = colors ? colors + 4u * *texel : texel;
            if (!src[3] || !(src[0] | src[1] | src[2])) continue;
            unsigned int old = *pixel;
#ifdef HC_RENDER_PROBE_SKYBOX
            if (!old) old = hc_sky_paint_pixel(window,x,y);
#endif
            if (old && !(old & 0x8000u)) continue;
            unsigned int sr = src[0], sg = src[1], sb = src[2];
            if (state != HC_RETICLE_NEUTRAL) {
                unsigned int lum = sr;
                if (sg > lum) lum = sg;
                if (sb > lum) lum = sb;
                if (state == HC_RETICLE_ENEMY) {
                    sr = lum; sg = lum >> 3; sb = lum >> 3;
                } else {
                    sr = lum >> 3; sg = lum; sb = lum >> 2;
                }
            }
            const unsigned int rgb = add_tinted_rgb555(old, sr, sg, sb);
            if (!old && !rgb) continue;
            if ((0x8000u | rgb) != old) *pixel = (uint16_t)(0x8000u | rgb);
        }
    }
    return HC_OK;
}

static HcStatus paint_reticle_neutral(void *context, const jo_vdp1_window *window)
{
    return paint_reticle_tinted((const HcSaturnReticle *)context, window, HC_RETICLE_NEUTRAL);
}

static HcStatus paint_reticle_enemy(void *context, const jo_vdp1_window *window)
{
    return paint_reticle_tinted((const HcSaturnReticle *)context, window, HC_RETICLE_ENEMY);
}

static HcStatus paint_reticle_ally(void *context, const jo_vdp1_window *window)
{
    return paint_reticle_tinted((const HcSaturnReticle *)context, window, HC_RETICLE_ALLY);
}

HcStatus hc_saturn_reticle_stage_colored(const HcSaturnReticleLayer *layer, unsigned weapon, uint8_t target_state)
{
    if (!layer || weapon >= HC_WEAPONS+HC_HUD_VEHICLES) return HC_INVALID_ARGUMENT;
    /* A legacy bank has no vehicle HUD. Never substitute a handheld sight. */
    if (weapon >= HC_WEAPONS && !layer->weapon[weapon].frame.rgba) return HC_OK;
    const HcSaturnReticle *reticle = &layer->weapon[weapon];
    if (!reticle->frame.rgba) return HC_MISSING_SOURCE;
    if ((unsigned)__jo_vdp1_current_window < HC_VIEWS)
        g_ret_state[__jo_vdp1_current_window] = target_state;
    HcSaturnScenePaint fn = paint_reticle_neutral;
    if (target_state == HC_RETICLE_ENEMY) fn = paint_reticle_enemy;
    else if (target_state == HC_RETICLE_ALLY) fn = paint_reticle_ally;
    return hc_saturn_scene_paint(fn, (void *)(uintptr_t)reticle, 0);
}

HcStatus hc_saturn_reticle_stage(HcSaturnReticleLayer *layer, HcWeaponId weapon)
{
    return hc_saturn_reticle_stage_colored(layer, weapon, HC_RETICLE_NEUTRAL);
}

static __attribute__((optimize("Os"))) void blit_rle2(
    const uint8_t *p, uint16_t len, int dx, int dy, int w, int h,
    const jo_vdp1_window *window, uint8_t state)
{
    static const uint8_t k_rgb[4][3] = {
        { 36u, 148u, 240u }, /* code 2: static cyan scope rim / ticks / badge */
        { 56u, 190u, 255u }, /* code 3 neutral: bright cyan aiming stadia */
        { 255u, 32u,  32u }, /* code 3 enemy: red target lock */
        { 32u, 255u,  64u }  /* code 3 ally: green friendly */
    };
    const uint8_t *end = p + len;
    const uint8_t *c3 = k_rgb[state <= HC_RETICLE_ALLY ? 1u + state : 1u];
    volatile uint16_t *fb = (volatile uint16_t *)JO_VDP1_FB;
    int x = 0, y = 0;
    while (p < end && y < h) {
        const uint8_t tok = *p++;
        int run = (tok >> 2) + 1;
        const unsigned code = tok & 3u;
        if (run > w - x) run = w - x;
        const int py = dy + y;
        if (code && py >= window->top && py <= window->bottom) {
            int x0 = dx + x, x1 = x0 + run;
            if (x0 < window->left) x0 = window->left;
            if (x1 > window->right + 1) x1 = window->right + 1;
            const uint8_t *c = (code == 2u) ? k_rgb[0] : c3;
            volatile uint16_t *dst = fb + (size_t)py * 512u + x0;
            for (; x0 < x1; ++x0, ++dst) {
                unsigned old = *dst;
#ifdef HC_RENDER_PROBE_SKYBOX
                /* The rim, badge and zoomed stadia are additive like the
                   unzoomed reticle. Code 1 is the deliberate scope mask. */
                if (!old && code != 1u) old = hc_sky_paint_pixel(window,x0,py);
#endif
                if (old && !(old & 0x8000u)) continue;
                const unsigned rgb = (code == 1u)
                    ? (((old >> 1) & 0x3defu) + 0x0400u)
                    : add_tinted_rgb555(old, c[0], c[1], c[2]);
                *dst = (uint16_t)(0x8000u | rgb);
            }
        }
        if ((x += run) >= w) { x = 0; ++y; }
    }
}

static __attribute__((optimize("Os"))) HcStatus paint_scope_rle(
    void *context, const jo_vdp1_window *window)
{
    const uint8_t *arg = (const uint8_t *)context;
    const uint8_t badge_kind = arg[1] >= 2u ? 2u : 1u;
    const uint8_t *sr = g_scope_rows;
    for (unsigned i = 0; i < g_scope_count; ++i, sr += ROW) {
        if (sr[0] != g_scope_ed || sr[1] != g_scope_layout || sr[2] != arg[0]) continue;
        if (sr[3] != 0u && sr[3] != badge_kind) continue;
        const uint32_t soff = u32(sr + 12);
        blit_rle2(g_scope_bank + soff + 2u, u16(g_scope_bank + soff),
                  window->center_x + (int16_t)u16(sr + 4),
                  window->center_y + (int16_t)u16(sr + 6),
                  u16(sr + 8), u16(sr + 10), window, arg[2]);
    }
    return HC_OK;
}

__attribute__((optimize("Os"))) HcStatus hc_saturn_reticle_scope_stage(
    HcWeaponId weapon, uint8_t zoom_level, uint16_t zoom_factor_q8,
    uint8_t view, uint8_t active_views, unsigned *staged_count)
{
    if (staged_count) *staged_count = 0u;
    if (!zoom_level || zoom_factor_q8 <= 256u || !g_scope_mask) return HC_OK;
    if ((unsigned)weapon >= HC_WEAPONS || view >= HC_VIEWS || !active_views ||
        active_views > HC_VIEWS || __jo_vdp1_current_window != (int)view)
        return HC_INVALID_ARGUMENT;
    if ((uint8_t)(active_views - 1u) != g_scope_layout || !(g_scope_mask & (1u << weapon)))
        return HC_OK;
    g_scope_args[view][0] = (uint8_t)weapon;
    g_scope_args[view][1] = zoom_level;
    g_scope_args[view][2] = g_ret_state[view];
    HcStatus status = hc_saturn_scene_paint(paint_scope_rle, g_scope_args[view], 1u);
    if (status == HC_OK && staged_count) *staged_count = 1u;
    return status;
}

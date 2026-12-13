#include "player_hud.h"
#include "ctf_flag_layer.h"
#include "disc_io.h"
#include "scene_transaction.h"
#ifdef HC_RENDER_PROBE_SKYBOX
#include "skybox_layer.h"
#endif

#include <string.h>

enum { HEADER_BYTES = 12, LAYOUT_BYTES = 16, ELEMENT_BYTES = 40, LAYOUT_COUNT = 4,
       ANCHOR_LEFT = 0, ANCHOR_RIGHT = 1, ANCHOR_BOTTOM = 2, ANCHOR_DYNAMIC = 3,
       METER_NONE = 0, METER_BASE = 1, METER_OVERLAY = 2,
       BATTERY_FLAG_OVERHEATED = 1u << 0, BATTERY_FLAG_HIGH_HEAT = 1u << 1,
       BATTERY_FLAG_FLASH_ON = 1u << 2, BATTERY_LEFT_OFFSET = 8, BATTERY_TOP_OFFSET = 10 };
enum { SHIELD_METER, SHIELD_FRAME, HEALTH_METER, SENSOR_BACK, SENSOR_FRONT, SENSOR_BLIP,
       GRENADE_FIRST, GRENADE_LAYERS = 4, GRENADE_DIGIT_FIRST = GRENADE_FIRST + HC_GRENADES * GRENADE_LAYERS,
       WAYPOINT_FIRST = GRENADE_DIGIT_FIRST + 10, WAYPOINT_STATES = 3, WAYPOINT_EDGE = 17 };
enum { WAYPOINT_HOME = 1, WAYPOINT_FLAG, WAYPOINT_BALL, WAYPOINT_CROWN, WAYPOINT_OFF,
       WAYPOINT_BLOCKED, WAYPOINT_RED = 0x80 };

static inline unsigned waypoint_element(unsigned encoded) {
    return WAYPOINT_FIRST + (encoded & ~WAYPOINT_RED) - 1u;
}

volatile uint32_t hc_player_hud_probe[HC_HUMANS * 4];

static HcMatchVariant hud_resolved_variant(const HcMatchConfig *config) {
    if (config->variant != HC_MODE_DEFAULT) return (HcMatchVariant)config->variant;
    return config->mode == HC_GAME_CTF ? HC_MODE_CTF : HC_MODE_SLAYER;
}

static bool hud_is_team_variant(const HcMatchConfig *config) {
    const HcMatchVariant v = hud_resolved_variant(config);
    return v == HC_MODE_CTF || v == HC_MODE_TEAM_SLAYER;
}

static const uint8_t hud_bit[8] = {1u, 2u, 4u, 8u, 16u, 32u, 64u, 128u};

static inline __attribute__((always_inline)) unsigned div255(unsigned x) {
    const unsigned t = x + 128u;
    return (t + (t >> 8)) >> 8;
}

#ifdef HC_RENDER_PROBE_COMBINED
enum { HUD_REGIONS = 4, HUD_PIXELS = 5376, HUD_TINT_RATIO = 10,
       LIVE_WIDTH = 150, LIVE_HEIGHT = 14, SCORE_WIDTH = 250, SCORE_HEIGHT = 78, SCORE_TEXT_RUNS = 10 + 4 * HC_ACTORS,
       SCORE_HEAD_Y = 15, SCORE_FIRST_Y = 30, SCORE_STEP = 12, SCORE_TIMER_X = SCORE_WIDTH - 55,
       SCORE_CLOCK = 1, SCORE_HEAD = 2, SCORE_ROW = 4, SCORE_ALL = 255,
       WHEEL_WIDTH = 250, WHEEL_HEIGHT = 64 };
typedef struct {
    jo_vdp1_window clip;
    uint16_t offset;
} HudRegion;

typedef struct {
    char text[HC_PROFILE_NAME + 9];
    uint16_t color;
    uint8_t x, y;
} ScoreRun;

typedef struct {
    ScoreRun runs[SCORE_TEXT_RUNS];
    const HcSaturnMenuAssets *font;
    uint32_t standing[HC_ACTORS];
    uint8_t slot[HC_ACTORS], actors, count, dirty_rows;
} ScoreList;

typedef struct {
    HudRegion regions[HC_HUMANS][HUD_REGIONS];
    HcSaturnHudPaint painted[HC_HUMANS];
    uint16_t pixels[HUD_PIXELS];
    uint16_t waypoint_pixels[HC_HUMANS][WAYPOINT_EDGE * WAYPOINT_EDGE];
    jo_vdp1_window waypoints[HC_HUMANS], visible_waypoints[HC_HUMANS];
    ScoreList score[HC_HUMANS];
    jo_vdp1_window scores[HC_HUMANS], visible_scores[HC_HUMANS];
    uint32_t score_seconds[HC_HUMANS], score_revision[HC_HUMANS];
    uint16_t drawn[HC_HUMANS][HUD_REGIONS];
    uint8_t damage_dir_mask[HC_HUMANS], visible_damage_dir[HC_HUMANS];
    const HcSaturnFpArmMask *arm_mask;
    jo_vdp1_window arm_clips[HC_HUMANS], visible_arm_clips[HC_HUMANS];
    uint32_t arm_fx_sig[HC_HUMANS], arm_tick[HC_HUMANS];
    int16_t arm_dx[HC_HUMANS], arm_dy[HC_HUMANS];
    int16_t visible_arm_dx[HC_HUMANS], visible_arm_dy[HC_HUMANS];
    uint8_t arm_mode[HC_HUMANS], arm_weapon[HC_HUMANS], arm_pose[HC_HUMANS], arm_recharge_q8[HC_HUMANS];
    uint8_t arm_mask_key[HC_HUMANS], visible_arm_key[HC_HUMANS], arm_views;
    HcSaturnHudWheel wheel[HC_HUMANS];
    const HcSaturnMenuAssets *wheel_font;
    jo_vdp1_window wheels[HC_HUMANS], visible_wheels[HC_HUMANS];
    uint32_t wheel_sig[HC_HUMANS];
    volatile int16_t flash_rgb[HC_HUMANS][3];
    volatile uint8_t dirty[HC_HUMANS], waypoint_dirty, score_dirty, damage_dirty, arm_dirty, wheel_dirty, flash_active;
    volatile uint32_t pending_tag;
    bool visible, callback_added, flash_hw_on;
    uint8_t radar_skip;
} HudPlane;

static HudPlane plane;
volatile uint32_t hc_player_hud_publish[3];
volatile uint32_t hc_player_hud_waypoint[HC_HUMANS * 3];
volatile uint32_t hc_player_hud_score_probe[HC_HUMANS];

/* Jo's shadow register path also applies the priority after the VBlank. */
void __jo_vdp2_set_priority(jo_scroll_screen screen, unsigned short priority);

static void copy_region(const jo_vdp1_window *clip, const uint16_t *source, bool transparent) {
    if (clip->right < clip->left || clip->bottom < clip->top) return;
    const unsigned width = (unsigned)(clip->right - clip->left + 1);
    volatile uint16_t *target = (volatile uint16_t *)JO_VDP2_VRAM_A0 +
        (unsigned)clip->top * JO_VDP2_WIDTH + clip->left;
    if (!transparent) {
        /* Transfer two RGB555 pixels per 32-bit VDP2 bus cycle to halve VRAM write stalls. */
        const unsigned lead = ((uintptr_t)target & 2u) ? 1u : 0u;
        for (int y = clip->top; y <= clip->bottom; ++y) {
            unsigned x = 0u;
            if (lead && width) {
                target[0] = source ? source[0] : 0u;
                x = 1u;
            }
            volatile uint32_t *dst32 = (volatile uint32_t *)(target + x);
            if (source) {
                while (x + 1u < width) {
                    const uint32_t p0 = source[x];
                    const uint32_t p1 = source[x + 1u];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                    *dst32++ = p0 | (p1 << 16);
#else
                    *dst32++ = (p0 << 16) | p1;
#endif
                    x += 2u;
                }
            } else {
                while (x + 1u < width) {
                    *dst32++ = 0u;
                    x += 2u;
                }
            }
            if (x < width) target[x] = source ? source[x] : 0u;
            if (source) source += width;
            target += JO_VDP2_WIDTH;
        }
        return;
    }
    for (int y = clip->top; y <= clip->bottom; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const uint16_t color = source ? source[x] : 0;
            if (color) target[x] = color;
        }
        if (source) source += width;
        target += JO_VDP2_WIDTH;
    }
}

typedef struct {
    volatile uint16_t *target;
    unsigned width, height;
} ScoreDestination;

static void score_pixel(void *context, int x, int y, uint16_t color, unsigned alpha) {
    ScoreDestination *destination = context;
    if ((unsigned)x >= destination->width || (unsigned)y >= destination->height) return;
    const unsigned r = div255((color & 31u) * alpha);
    const unsigned g = div255((color >> 5 & 31u) * alpha);
    const unsigned b = div255((color >> 10 & 31u) * alpha);
    volatile uint16_t *pixel = destination->target + (unsigned)y * JO_VDP2_WIDTH + x;
    /* Coverage arrives in raster order. A one-pixel shadow stays inside the
       same dirty rectangle and is overwritten by subsequent glyph pixels. */
    if (alpha >= 96u && (unsigned)(x + 1) < destination->width && (unsigned)(y + 1) < destination->height)
        pixel[JO_VDP2_WIDTH + 1] = JO_COLOR_SATURN_RGB(0,0,0);
    *pixel = JO_COLOR_SATURN_RGB(r,g,b);
}

/* Mark the contour before drawing the font coverage. Only score digits
   and the clock get the second pass, and only on a dirty score region.
   Stay within this viewport even if a glyph extends beyond the text run. */
static void score_edge(void *context, int x, int y, uint16_t color, unsigned alpha) {
    ScoreDestination *destination = context;
    (void)color;
    if (alpha < 112u || (unsigned)x >= destination->width || (unsigned)y >= destination->height) return;
    volatile uint16_t *p = destination->target + (unsigned)y * JO_VDP2_WIDTH + x;
    const uint16_t black = JO_COLOR_SATURN_RGB(0,0,0);
    if (x > 0) p[-1] = black;
    if (y > 0) p[-(int)JO_VDP2_WIDTH] = black;
    if ((unsigned)(x + 1) < destination->width) p[1] = black;
    if ((unsigned)(y + 1) < destination->height) p[JO_VDP2_WIDTH] = black;
}

static bool roster_panel(const jo_vdp1_window *clip) {
    return clip->right >= 0 && clip->bottom - clip->top + 1 == SCORE_HEIGHT;
}

/* The first two lines include lower-case descenders. Each profile row
   uses the menu's uppercase keyboard and fits in a 12-pixel band. */
static unsigned score_band(const ScoreRun *run) {
    if (run->y >= SCORE_FIRST_Y) return SCORE_ROW << ((run->y - SCORE_FIRST_Y) / SCORE_STEP);
    if (run->y == SCORE_HEAD_Y) return SCORE_HEAD;
    return run->x >= SCORE_TIMER_X ? SCORE_CLOCK : 0;
}

static void clear_score(const jo_vdp1_window *clip, unsigned rows) {
    if (rows == SCORE_ALL) {
        copy_region(clip, NULL, false);
        return;
    }
    for (unsigned i = 0; i < 2 + HC_ACTORS; ++i) {
        if (!(rows & (1u << i))) continue;
        jo_vdp1_window band = *clip;
        if (i == 0) band.left += SCORE_TIMER_X;
        band.top += i < 2 ? i * SCORE_HEAD_Y : SCORE_FIRST_Y + (i - 2) * SCORE_STEP;
        band.bottom = band.top + (i < 2 ? SCORE_HEAD_Y : SCORE_STEP) - 1;
        copy_region(&band, NULL, false);
    }
}

static void copy_score(const jo_vdp1_window *clip, unsigned eye, unsigned rows) {
    if (clip->right < clip->left) return;
    volatile uint16_t *target = (volatile uint16_t *)JO_VDP2_VRAM_A0 + (unsigned)clip->top * JO_VDP2_WIDTH + clip->left;
    const ScoreList *score = &plane.score[eye];
    ScoreDestination destination = {target, clip->right - clip->left + 1, clip->bottom - clip->top + 1};
    for (unsigned i = 0; i < score->count; ++i) {
        const ScoreRun *run = &score->runs[i];
        if (rows != SCORE_ALL && !(score_band(run) & rows)) continue;
        /* A Q's shadow must not spill into the next independently cleared row. */
        if (run->y >= SCORE_FIRST_Y) destination.height = run->y + SCORE_STEP;
        if (run->text[0] >= '0' && run->text[0] <= '9') {
            const char *end = run->text;
            while ((*end >= '0' && *end <= '9') || *end == ':') ++end;
            if (!*end)
                hc_saturn_menu_text_pixels(score->font, run->x, run->y, run->text, run->color, score_edge, &destination);
        }
        hc_saturn_menu_text_pixels(score->font, run->x, run->y, run->text, run->color, score_pixel, &destination);
    }
}

static void restore_hud_overlap(const jo_vdp1_window *cleared, unsigned eye) {
    for (unsigned i = 0; i < HUD_REGIONS; ++i) {
        const HudRegion *region = &plane.regions[eye][i];
        const jo_vdp1_window *clip = &region->clip;
        if (cleared->left <= clip->right && cleared->right >= clip->left &&
            cleared->top <= clip->bottom && cleared->bottom >= clip->top)
            plane.dirty[eye] |= 1u << i;
    }
}

typedef struct {
    volatile uint16_t *target;
    uint16_t bg;
    int clip_left, clip_right, clip_top, clip_bottom;
} WheelTextCtx;

static void wheel_text_pixel(void *context, int x, int y, uint16_t color, unsigned alpha) {
    const WheelTextCtx *ctx = context;
    if (x < ctx->clip_left || x > ctx->clip_right || y < ctx->clip_top || y > ctx->clip_bottom) return;
    const unsigned inv = 255u - alpha;
    const unsigned r = div255((color & 31u) * alpha + (ctx->bg & 31u) * inv);
    const unsigned g = div255(((color >> 5) & 31u) * alpha + ((ctx->bg >> 5) & 31u) * inv);
    const unsigned b = div255(((color >> 10) & 31u) * alpha + ((ctx->bg >> 10) & 31u) * inv);
    ctx->target[(unsigned)y * JO_VDP2_WIDTH + (unsigned)x] = JO_COLOR_SATURN_RGB(r, g, b);
}

static void wheel_fill_rect(volatile uint16_t *base, int x, int y, int w, int h, uint16_t color) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > WHEEL_WIDTH) w = WHEEL_WIDTH - x;
    if (y + h > WHEEL_HEIGHT) h = WHEEL_HEIGHT - y;
    if (w <= 0 || h <= 0) return;
    const uint32_t pair = ((uint32_t)color << 16) | color;
    for (int row = y; row < y + h; ++row) {
        volatile uint16_t *dst = base + (unsigned)row * JO_VDP2_WIDTH + (unsigned)x;
        int col = 0;
        if (((uintptr_t)dst & 2u) && col < w) {
            dst[0] = color;
            ++col;
        }
        volatile uint32_t *dst32 = (volatile uint32_t *)(dst + col);
        while (col + 1 < w) {
            *dst32++ = pair;
            col += 2;
        }
        if (col < w) dst[col] = color;
    }
}

static void wheel_stroke_rect(volatile uint16_t *base, int x, int y, int w, int h, uint16_t color) {
    if (w <= 0 || h <= 0) return;
    wheel_fill_rect(base, x, y, w, 1, color);
    wheel_fill_rect(base, x, y + h - 1, w, 1, color);
    wheel_fill_rect(base, x, y, 1, h, color);
    wheel_fill_rect(base, x + w - 1, y, 1, h, color);
}

static void wheel_plot(volatile uint16_t *base, int x, int y, uint16_t color) {
    if ((unsigned)x < WHEEL_WIDTH && (unsigned)y < WHEEL_HEIGHT)
        base[(unsigned)y * JO_VDP2_WIDTH + (unsigned)x] = color;
}

static const char *wheel_slot_label(const HcSaturnHudWheel *w, unsigned slot) {
    switch (slot) {
    case 0: return "CANCEL";
    case 1:
        switch ((HcSaturnHudUseLabel)w->use_label) {
        case HC_HUD_USE_PICKUP: return "A:PICKUP";
        case HC_HUD_USE_BOARD:  return "A:BOARD";
        case HC_HUD_USE_EXIT:   return "A:EXIT";
        default:                return "A:RELOAD";
        }
    case 2: return "C:SWAP";
    case 3: return w->next_plasma ? "X:PLASMA" : "X:FRAG";
    case 4: return w->zoomed ? "Y:UNZM" : "Y:ZOOM";
    case 5: return w->crouched ? "Z:STAND" : "Z:DUCK";
    case 6: return "B:LIGHT";
    case 7: return w->sandbox ? "L:SBOX" : "L:SCORE";
    case 8: return "PAUSE";
    default: return "";
    }
}

static uint32_t wheel_signature(const HcSaturnHudWheel *w) {
    if (!w || !w->open) return 0u;
    return 1u |
           ((uint32_t)(w->slot & 0x0Fu) << 1) |
           ((uint32_t)(w->chord_flash & 0x0Fu) << 5) |
           ((uint32_t)(w->use_label & 0x03u) << 9) |
           ((uint32_t)(w->crouched != 0u) << 11) |
           ((uint32_t)(w->zoomed != 0u) << 12) |
           ((uint32_t)(w->next_plasma != 0u) << 13) |
           ((uint32_t)(w->sandbox != 0u) << 14);
}

static __attribute__((optimize("Os"), noinline)) void draw_wheel(const jo_vdp1_window *clip, unsigned eye) {
    static const uint8_t cell_col[9] = {1, 1, 1, 0, 2, 0, 2, 0, 2};
    static const uint8_t cell_row[9] = {1, 0, 2, 1, 1, 0, 0, 2, 2};
    static const uint8_t col_x[3] = {1, 85, 169};
    static const uint8_t row_y[3] = {1, 23, 45};
    enum { CELL_W = 80, CELL_H = 18 };
    if (clip->right < clip->left || !plane.wheel_font || !plane.wheel_font->data) return;
    const HcSaturnHudWheel *w = &plane.wheel[eye];
    volatile uint16_t *base = (volatile uint16_t *)JO_VDP2_VRAM_A0 +
        (unsigned)clip->top * JO_VDP2_WIDTH + (unsigned)clip->left;
    const uint16_t bg_idle = JO_COLOR_SATURN_RGB(2, 7, 15);
    const uint16_t bg_center = JO_COLOR_SATURN_RGB(5, 13, 24);
    const uint16_t bg_sel = JO_COLOR_SATURN_RGB(22, 16, 3);
    const uint16_t bg_flash = JO_COLOR_SATURN_RGB(26, 20, 6);
    const uint16_t bd_idle = JO_COLOR_SATURN_RGB(8, 18, 28);
    const uint16_t bd_center = JO_COLOR_SATURN_RGB(18, 26, 31);
    const uint16_t bd_sel = JO_COLOR_SATURN_RGB(31, 27, 10);
    const uint16_t bd_flash = JO_COLOR_SATURN_RGB(31, 31, 31);
    const uint16_t fg_idle = JO_COLOR_SATURN_RGB(22, 28, 31);
    const uint16_t fg_muted = JO_COLOR_SATURN_RGB(14, 20, 26);
    const uint16_t fg_hi = JO_COLOR_SATURN_RGB(31, 31, 31);
    const uint16_t spoke_idle = JO_COLOR_SATURN_RGB(10, 22, 31);
    const uint16_t spoke_hi = JO_COLOR_SATURN_RGB(31, 27, 8);
    const unsigned active = w->chord_flash ? w->chord_flash : w->slot;

    /* Eight radial spokes linking the center hub to every compass wedge. */
    wheel_fill_rect(base, active == 1u ? 123 : 124, 19, active == 1u ? 4 : 2, 4, active == 1u ? spoke_hi : spoke_idle);
    wheel_fill_rect(base, active == 2u ? 123 : 124, 41, active == 2u ? 4 : 2, 4, active == 2u ? spoke_hi : spoke_idle);
    wheel_fill_rect(base, 81, active == 3u ? 30 : 31, 4, active == 3u ? 4 : 2, active == 3u ? spoke_hi : spoke_idle);
    wheel_fill_rect(base, 165, active == 4u ? 30 : 31, 4, active == 4u ? 4 : 2, active == 4u ? spoke_hi : spoke_idle);
    for (int d = 0; d < 4; ++d) {
        const uint16_t c_ul = active == 5u ? spoke_hi : spoke_idle;
        const uint16_t c_ur = active == 6u ? spoke_hi : spoke_idle;
        const uint16_t c_dl = active == 7u ? spoke_hi : spoke_idle;
        const uint16_t c_dr = active == 8u ? spoke_hi : spoke_idle;
        wheel_plot(base, 84 - d, 22 - d, c_ul);
        wheel_plot(base, 83 - d, 22 - d, c_ul);
        wheel_plot(base, 165 + d, 22 - d, c_ur);
        wheel_plot(base, 166 + d, 22 - d, c_ur);
        wheel_plot(base, 84 - d, 41 + d, c_dl);
        wheel_plot(base, 83 - d, 41 + d, c_dl);
        wheel_plot(base, 165 + d, 41 + d, c_dr);
        wheel_plot(base, 166 + d, 41 + d, c_dr);
    }

    for (unsigned slot = 0; slot < 9u; ++slot) {
        const int cx = col_x[cell_col[slot]];
        const int cy = row_y[cell_row[slot]];
        const bool is_flash = slot != 0u && w->chord_flash == slot;
        const bool is_sel = slot != 0u && !is_flash && w->slot == slot;
        const bool is_center_idle = slot == 0u && active == 0u;
        const uint16_t fill = is_flash ? bg_flash : is_sel ? bg_sel : is_center_idle ? bg_center : bg_idle;
        const uint16_t border = is_flash ? bd_flash : is_sel ? bd_sel : is_center_idle ? bd_center : bd_idle;
        const uint16_t fg = (is_flash || is_sel || is_center_idle) ? fg_hi : (slot == 0u ? fg_muted : fg_idle);
        wheel_fill_rect(base, cx, cy, CELL_W, CELL_H, fill);
        wheel_stroke_rect(base, cx, cy, CELL_W, CELL_H, border);
        if (is_flash || is_sel) {
            wheel_fill_rect(base, cx + 1, cy + 1, CELL_W - 2, 1, border);
            wheel_fill_rect(base, cx + 1, cy + CELL_H - 2, CELL_W - 2, 1, border);
        }
        const char *label = wheel_slot_label(w, slot);
        const int tw = hc_saturn_menu_text_width(plane.wheel_font, label);
        const int lead = plane.wheel_font->leading_width;
        int tx = cx + (CELL_W - tw) / 2 - lead;
        if (tx < cx + 4 - lead) tx = cx + 4 - lead;
        const int ty = cy + 5;
        WheelTextCtx ctx = {
            .target = base,
            .bg = fill,
            .clip_left = cx + 1,
            .clip_right = cx + CELL_W - 2,
            .clip_top = cy + 1,
            .clip_bottom = cy + CELL_H - 2
        };
        hc_saturn_menu_text_pixels(plane.wheel_font, tx, ty, label, fg, wheel_text_pixel, &ctx);
    }
}

/* Timer 0 is reserved by the HUD while a split flash is visible.
   Bank A starts the field. One register write switches to B at the
   lower window, leaving the HUD plane itself unaffected. */
#define HC_FLASH_TIMER_LINE (*(volatile uint32_t *)0x25fe0090u)
#define HC_FLASH_TIMER_MODE (*(volatile uint32_t *)0x25fe0098u)
/* Color only sprites and NBG0 in split screen. Keep the divider and
   borders black even on renderers that latch back color once per field. */
enum { FLASH_SPLIT_PLANES=0x41u, FLASH_FULL_PLANES=0x61u };
static volatile uint8_t split_flash;
volatile uint32_t hc_flash_probe[6];

static void __attribute__((interrupt_handler)) flash_boundary(void)
{
    if (split_flash) {
        JO_VDP2_CLOFSL=FLASH_SPLIT_PLANES;
        ++hc_flash_probe[0];
    }
    __jo_core_restore_scu_mask();
}

static unsigned flash_colors(const HcSaturnPlayerHud *hud, unsigned views,
                             int16_t rgb[HC_HUMANS][3])
{
    unsigned mask=0;
    for (unsigned eye=0;eye<views;++eye) {
        const unsigned ticks=hud->screen_flash_ticks[eye];
        if (!ticks) {
            rgb[eye][0]=rgb[eye][1]=rgb[eye][2]=0;
            continue;
        }
        const unsigned span=hud->screen_flash_max[eye] ? hud->screen_flash_max[eye] : 1u;
        mask|=1u<<eye;
        for (unsigned c=0;c<3;++c) {
            int v=(int)hud->screen_flash_rgb[eye][c]*(int)ticks/(int)span;
            rgb[eye][c]=(int16_t)(views>1 ? v*2/3 : v);
        }
    }
    return mask;
}

static void stop_flash(void)
{
    if (split_flash) {
        split_flash=0;
        HC_FLASH_TIMER_MODE=0;
    }
    if (!plane.flash_hw_on) return;
    JO_VDP2_CLOFEN=0;
    JO_VDP2_CLOFSL=0;
    JO_VDP2_COAR=JO_VDP2_COAG=JO_VDP2_COAB=0;
    JO_VDP2_COBR=JO_VDP2_COBG=JO_VDP2_COBB=0;
    plane.flash_hw_on=false;
}

static void publish_flash(void)
{
    unsigned mask=plane.flash_active;
    hc_flash_probe[1]=mask;
    if (!mask) {
        stop_flash();
        return;
    }
    JO_VDP2_CLOFSL=0;
    JO_VDP2_COAR=(unsigned)plane.flash_rgb[0][0]&511u;
    JO_VDP2_COAG=(unsigned)plane.flash_rgb[0][1]&511u;
    JO_VDP2_COAB=(unsigned)plane.flash_rgb[0][2]&511u;
    if (plane.arm_views==2) {
        JO_VDP2_COBR=(unsigned)plane.flash_rgb[1][0]&511u;
        JO_VDP2_COBG=(unsigned)plane.flash_rgb[1][1]&511u;
        JO_VDP2_COBB=(unsigned)plane.flash_rgb[1][2]&511u;
        hc_flash_probe[2]=__jo_vdp1_windows[1].top;
        hc_flash_probe[3]=__jo_vdp1_windows[0].bottom;
        ++hc_flash_probe[4];
        if (!split_flash) {
            /* Switch inside the divider, leaving time for interrupt latency. */
            HC_FLASH_TIMER_LINE=((unsigned)__jo_vdp1_windows[0].bottom+
                                 (unsigned)__jo_vdp1_windows[1].top+1u)/2u;
            split_flash=1;
            HC_FLASH_TIMER_MODE=0x101u;
        }
    }
    JO_VDP2_CLOFEN=split_flash ? FLASH_SPLIT_PLANES : FLASH_FULL_PLANES;
    plane.flash_hw_on=true;
}

static void draw_damage_quadrant(unsigned eye, unsigned q, uint16_t color) {
    const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
    if (bounds->right < bounds->left || bounds->bottom < bounds->top) return;
    const int half_w = (bounds->right - bounds->left + 1) / 2;
    const int half_h = (bounds->bottom - bounds->top + 1) / 2;
    const int rx = half_w > 56 ? 44 : (half_w > 16 ? half_w - 12 : 4);
    const int ry = half_h > 40 ? 30 : (half_h > 14 ? half_h - 10 : 4);
    const int cx = bounds->center_x;
    const int cy = bounds->center_y;
    volatile uint16_t *vram = (volatile uint16_t *)JO_VDP2_VRAM_A0;
    static const int spans[3] = {8, 6, 4};
    if (q == 0 || q == 2) {
        for (int row = 0; row < 3; ++row) {
            const int y = q == 0 ? (cy - ry + row) : (cy + ry - row);
            if (y < bounds->top || y > bounds->bottom) continue;
            const int half = spans[row];
            int x0 = cx - half, x1 = cx + half;
            if (x0 < bounds->left) x0 = bounds->left;
            if (x1 > bounds->right) x1 = bounds->right;
            volatile uint16_t *dst = vram + (unsigned)y * JO_VDP2_WIDTH;
            for (int x = x0; x <= x1; ++x) dst[x] = color;
        }
    } else {
        for (int col = 0; col < 3; ++col) {
            const int x = q == 1 ? (cx + rx - col) : (cx - rx + col);
            if (x < bounds->left || x > bounds->right) continue;
            const int half = spans[col];
            int y0 = cy - half, y1 = cy + half;
            if (y0 < bounds->top) y0 = bounds->top;
            if (y1 > bounds->bottom) y1 = bounds->bottom;
            for (int y = y0; y <= y1; ++y) vram[(unsigned)y * JO_VDP2_WIDTH + x] = color;
        }
    }
}

static void publish_plane(void) {
    if (!plane.visible) return;
    /* Jo's screen-ratio helper also disables transparent texels. Keep
       color calculation enabled and restore the transparent RGB code. */
#ifdef HC_RENDER_PROBE_SKYBOX
    if (hc_saturn_skybox_active()) hc_saturn_skybox_vblank();
    else JO_VDP2_BGON = JO_NBG1_SCREEN;
#else
    JO_VDP2_BGON = JO_NBG1_SCREEN;
#endif
    publish_flash();
    uint32_t tag = plane.pending_tag;
    if (!tag || hc_render_published_tag < tag) return;
    for (unsigned eye = 0; eye < HC_HUMANS; ++eye) {
        const bool roster = roster_panel(&plane.scores[eye]);
        const bool previous_roster = roster_panel(&plane.visible_scores[eye]);
        const bool transition = roster != previous_roster;
        const bool waypoint_changed = transition || (plane.waypoint_dirty & (1u << eye)) != 0;
        const bool score_changed = (plane.score_dirty & (1u << eye)) != 0;
        const bool damage_changed = transition || (plane.damage_dirty & (1u << eye)) != 0;
        const bool arm_changed = (plane.arm_dirty & (1u << eye)) != 0;
        const bool wheel_changed = (plane.wheel_dirty & (1u << eye)) != 0;
        if (waypoint_changed && plane.visible_waypoints[eye].right >= 0) {
            copy_region(&plane.visible_waypoints[eye], NULL, false);
            restore_hud_overlap(&plane.visible_waypoints[eye], eye);
        }
        if (score_changed && plane.visible_scores[eye].right >= 0) {
            const unsigned rows = roster && previous_roster ? plane.score[eye].dirty_rows : SCORE_ALL;
            clear_score(&plane.visible_scores[eye], rows);
            if (rows == SCORE_ALL) restore_hud_overlap(&plane.visible_scores[eye], eye);
        }
        if (wheel_changed && plane.visible_wheels[eye].right >= 0 && plane.wheels[eye].right < 0) {
            copy_region(&plane.visible_wheels[eye], NULL, false);
            restore_hud_overlap(&plane.visible_wheels[eye], eye);
            plane.visible_wheels[eye].right = -1;
        }
        jo_vdp1_window live_arm_clip = {.right = -1};
        const int16_t latched_dx = plane.arm_dx[eye];
        const int16_t latched_dy = plane.arm_dy[eye];
        if (!roster && plane.arm_mask && plane.arm_mode[eye] != HC_FP_ARM_FX_NONE) {
            if (!hc_saturn_fp_arm_mask_bounds_offset(plane.arm_mask, plane.arm_views, eye,
                                                     (HcWeaponId)plane.arm_weapon[eye],
                                                     (HcFpPose)plane.arm_pose[eye],
                                                     latched_dx, latched_dy, &live_arm_clip)) {
                live_arm_clip.right = -1;
            }
        }
        bool arm_cleared = false;
        if (plane.visible_arm_clips[eye].right >= 0) {
            const jo_vdp1_window *vis = &plane.visible_arm_clips[eye];
            const bool clip_changed = live_arm_clip.right < 0 ||
                live_arm_clip.left != vis->left || live_arm_clip.top != vis->top ||
                live_arm_clip.right != vis->right || live_arm_clip.bottom != vis->bottom;
            const bool offset_changed = latched_dx != plane.visible_arm_dx[eye] ||
                latched_dy != plane.visible_arm_dy[eye];
            if (plane.arm_mode[eye] == HC_FP_ARM_FX_NONE ||
                clip_changed ||
                offset_changed ||
                plane.arm_mask_key[eye] != plane.visible_arm_key[eye]) {
                copy_region(vis, NULL, false);
                restore_hud_overlap(vis, eye);
                plane.visible_arm_clips[eye].right = -1;
                plane.visible_arm_key[eye] = 0xFFu;
                plane.visible_arm_dx[eye] = 0;
                plane.visible_arm_dy[eye] = 0;
                arm_cleared = true;
            }
        }
        /* Hide only instruments touching the roster. Their backing pixels
           stay current, so releasing the panel restores the latest state. */
        if (transition && roster) restore_hud_overlap(&plane.scores[eye], eye);
        const bool region_changed = plane.dirty[eye] != 0;
        bool score_overlap = false;
        for (unsigned i = 0; i < HUD_REGIONS; ++i) {
            if (!(plane.dirty[eye] & (1u << i))) continue;
            const HudRegion *region = &plane.regions[eye][i];
            const jo_vdp1_window *panel = &plane.scores[eye];
            const bool overlaps = region->clip.left <= panel->right && region->clip.right >= panel->left &&
                region->clip.top <= panel->bottom && region->clip.bottom >= panel->top;
            if (overlaps) score_overlap = true;
            if (roster && overlaps) {
                if (transition) copy_region(&region->clip, NULL, false);
                continue;
            }
            copy_region(&region->clip, &plane.pixels[region->offset], false);
            ++hc_player_hud_publish[1];
        }
        plane.dirty[eye] = 0;
        if (plane.arm_mask && plane.arm_mode[eye] != HC_FP_ARM_FX_NONE &&
            live_arm_clip.right >= 0 &&
            (arm_changed || arm_cleared || score_changed || waypoint_changed || wheel_changed)) {
            hc_saturn_fp_arm_mask_paint_offset(plane.arm_mask, (volatile uint16_t *)JO_VDP2_VRAM_A0,
                                               JO_VDP2_WIDTH, &__jo_vdp1_windows[eye], plane.arm_views,
                                               (HcWeaponId)plane.arm_weapon[eye], (HcFpPose)plane.arm_pose[eye],
                                               latched_dx, latched_dy,
                                               (HcSaturnFpArmFxMode)plane.arm_mode[eye],
                                               plane.arm_recharge_q8[eye], plane.arm_tick[eye]);
            plane.visible_arm_clips[eye] = live_arm_clip;
            plane.visible_arm_key[eye] = plane.arm_mask_key[eye];
            plane.visible_arm_dx[eye] = latched_dx;
            plane.visible_arm_dy[eye] = latched_dy;
        }
        if (damage_changed || ((score_changed || waypoint_changed || arm_cleared || wheel_changed) && plane.damage_dir_mask[eye])) {
            const uint8_t prev_mask = plane.visible_damage_dir[eye];
            const uint8_t next_mask = roster ? 0u : plane.damage_dir_mask[eye];
            const bool overlap_redraw = score_changed || waypoint_changed || arm_cleared || wheel_changed;
            const uint16_t red_bar = JO_COLOR_SATURN_RGB(31, 4, 4);
            for (unsigned q = 0; q < 4u; ++q) {
                const bool was = (prev_mask & (1u << q)) != 0u;
                const bool now = (next_mask & (1u << q)) != 0u;
                if (was && !now) draw_damage_quadrant(eye, q, 0u);
                else if (now && (!was || overlap_redraw)) draw_damage_quadrant(eye, q, red_bar);
            }
            plane.visible_damage_dir[eye] = next_mask;
        }
        if (roster) plane.visible_waypoints[eye].right = -1;
        else if (waypoint_changed || ((region_changed || score_changed || arm_changed || arm_cleared || wheel_changed) && plane.waypoints[eye].right >= 0)) {
            copy_region(&plane.waypoints[eye], plane.waypoint_pixels[eye], true);
            plane.visible_waypoints[eye] = plane.waypoints[eye];
        }
        /* A disjoint radar or reticle update leaves the score intact.
           Repainting its outline over live text during scanout can briefly
           cover a digit. Preserve the full repaint for overlapping layers. */
        const bool score_region = score_overlap || (region_changed && plane.waypoints[eye].right >= 0);
        if (score_changed || (!roster && (score_region || waypoint_changed || damage_changed ||
            arm_changed || arm_cleared || wheel_changed) && plane.scores[eye].right >= 0)) {
            copy_score(&plane.scores[eye], eye, roster ? plane.score[eye].dirty_rows : SCORE_ALL);
            plane.score[eye].dirty_rows = 0;
            plane.visible_scores[eye] = plane.scores[eye];
        }
        if ((wheel_changed || region_changed || waypoint_changed || score_changed || arm_changed || arm_cleared) &&
            plane.wheels[eye].right >= 0) {
            draw_wheel(&plane.wheels[eye], eye);
            plane.visible_wheels[eye] = plane.wheels[eye];
        }
    }
    plane.waypoint_dirty = 0;
    plane.score_dirty = 0;
    plane.damage_dirty = 0;
    plane.arm_dirty = 0;
    plane.wheel_dirty = 0;
    hc_player_hud_publish[0] = tag;
    plane.pending_tag = 0;
}

__attribute__((optimize("Os"), noinline))
void hc_saturn_player_hud_hide(void) {
    unsigned saved = __jo_core_disable_interrupts();
    const bool was_visible = plane.visible;
    plane.pending_tag = 0;
    plane.visible = false;
    plane.flash_active = 0u;
    plane.flash_hw_on = true;
    stop_flash();
    __jo_core_restore_interrupts(saved);
    plane.radar_skip = 0u;
    plane.arm_dirty = 0u;
    plane.arm_mask = NULL;
    plane.wheel_dirty = 0u;
    plane.wheel_font = NULL;
    for (unsigned eye = 0; eye < HC_HUMANS; ++eye) {
        plane.arm_clips[eye].right = -1;
        plane.visible_arm_clips[eye].right = -1;
        plane.arm_fx_sig[eye] = 0u;
        plane.arm_dx[eye] = 0;
        plane.arm_dy[eye] = 0;
        plane.visible_arm_dx[eye] = 0;
        plane.visible_arm_dy[eye] = 0;
        plane.arm_mode[eye] = HC_FP_ARM_FX_NONE;
        plane.visible_arm_key[eye] = 0xFFu;
        plane.wheels[eye].right = -1;
        plane.visible_wheels[eye].right = -1;
        plane.wheel_sig[eye] = 0u;
        memset(&plane.wheel[eye], 0, sizeof(plane.wheel[eye]));
    }
    if (!was_visible) return;
    jo_disable_all_screens_transparency();
    __jo_vdp2_set_priority(JO_NBG1_SCREEN, 3);
    __jo_vdp2_set_priority(JO_NBG0_SCREEN, 7);
    jo_set_displayed_screens(JO_NBG0_SCREEN | JO_SPRITE_SCREEN);
}
#endif

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p) << 16 | u16(p + 2); }

static __attribute__((optimize("Os"), noinline)) HcStatus open_bank(HcSaturnPlayerHud *out, const uint8_t *data, size_t bytes, unsigned layout_index) {
    if (bytes < HEADER_BYTES || memcmp(data, "HCPU", 4) ||
        u16(data + 6) != LAYOUT_COUNT || u32(data + 8) != bytes) return HC_INTEGRITY;
    const unsigned version = u16(data + 4);
    if (version < 1 || version > 4) return HC_INTEGRITY;
    const unsigned element_count = version == 1 ? GRENADE_FIRST : version == 2 ? WAYPOINT_FIRST : HC_SATURN_PLAYER_HUD_ELEMENTS;
    const unsigned stride = LAYOUT_BYTES + ELEMENT_BYTES * element_count;
    const unsigned payload = HEADER_BYTES + LAYOUT_COUNT * stride;
    if (bytes < payload) return HC_INTEGRITY;
    HcSaturnPlayerHud next = {0};
    const uint8_t *layout = data + HEADER_BYTES + layout_index * stride;
    next.sensor_range = u32(layout);
    next.sensor_velocity = u16(layout + 4);
    next.sensor_radius = u16(layout + 6);
    next.sensor_x = (int16_t)u16(layout + 12);
    next.sensor_y = (int16_t)u16(layout + 14);
    next.grenade_hud = version >= 2;
    next.objective_hud = version >= 3;
    if (!next.sensor_range || next.sensor_range > 64u << 16 || !next.sensor_velocity ||
        !next.sensor_radius || next.sensor_radius > 32 || next.sensor_x < 0 || next.sensor_x > 64 ||
        next.sensor_y > 0 || next.sensor_y < -64) return HC_INTEGRITY;
    const uint8_t *row = layout + LAYOUT_BYTES;
    for (unsigned i = 0; i < element_count; ++i, row += ELEMENT_BYTES) {
        const uint32_t offset = u32(row + 12);
        HcSaturnHudElement element = {
            .anchor = row[0], .x = (int16_t)u16(row + 4), .y = (int16_t)u16(row + 6),
            .width = u16(row + 8), .height = u16(row + 10),
            .minimum_color = u32(row + 16), .maximum_color = u32(row + 20),
            .flash_color = u32(row + 24), .empty_color = u32(row + 28),
            .value_scale = u16(row + 32), .alpha_multiplier = (int8_t)row[34],
            .alpha_bias = (int8_t)row[35], .minimum_value = row[36], .translucency = row[37],
            .low_cutoff = row[38], .high_cutoff = row[39],
        };
        const bool meter = i == SHIELD_METER || i == HEALTH_METER;
        const bool grenade = i >= GRENADE_FIRST && i < WAYPOINT_FIRST;
        const bool waypoint = i >= WAYPOINT_FIRST;
        const unsigned anchor = waypoint ? ANCHOR_DYNAMIC : i < SENSOR_BACK ? ANCHOR_RIGHT :
            grenade ? ANCHOR_LEFT : ANCHOR_BOTTOM;
        if (element.anchor != anchor || row[1] || row[2] || row[3] ||
            element.x < -128 || element.x > 128 || element.y < -64 || element.y > 64 ||
            !element.width || element.width > 80 || !element.height || element.height > 48 ||
            offset < payload || offset > bytes || 2u * element.width * element.height > bytes - offset ||
            (meter ? (!element.value_scale || element.value_scale > 255 || element.alpha_multiplier <= 0)
                   : (!grenade && element.value_scale)) ||
            (grenade && (!element.value_scale || element.value_scale > 120 ||
                         element.alpha_multiplier < 0 || element.alpha_bias < 0 || element.minimum_value > 16)) ||
            (waypoint && (element.x || element.y || element.width > WAYPOINT_EDGE ||
                          element.height > WAYPOINT_EDGE || !element.minimum_color ||
                          ((version == 4) != (element.maximum_color != 0)))) ||
            (i == HEALTH_METER && element.low_cutoff >= element.high_cutoff)) return HC_INTEGRITY;
        element.samples = data + offset;
        next.elements[i] = element;
    }
    *out = next;
    return HC_OK;
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_player_hud_open(HcSaturnPlayerHud *out, HcEdition edition, unsigned views, HcBuffer storage) {
    if (!out || (unsigned)edition > HC_PC || !views || views > HC_VIEWS || !storage.data)
        return HC_INVALID_ARGUMENT;
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "PLAYER.HUD");
    if (status == HC_OK && file.bytes > HC_SATURN_PLAYER_HUD_BYTES) status = HC_CAPACITY;
    if (status == HC_OK) status = hc_saturn_disc_read(&file, 0, file.bytes, &storage);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    memset((void *)hc_player_hud_probe, 0, sizeof(hc_player_hud_probe));
    status = open_bank(out, storage.data, storage.used, 2u * edition + views - 1u);
    if (status == HC_OK) out->views = (uint8_t)views;
    return status;
}

void hc_saturn_player_hud_bind_fp_arm_mask(HcSaturnPlayerHud *hud, const HcSaturnFpArmMask *mask) {
    if (hud) hud->fp_arm_mask = mask;
}

void hc_saturn_player_hud_set_fp_pose(HcSaturnPlayerHud *hud, unsigned eye,
                                      HcWeaponId weapon, HcFpPose pose, bool hidden) {
    if (!hud || eye >= HC_HUMANS) return;
    hud->fp_weapon[eye] = (uint8_t)weapon;
    hud->fp_pose[eye] = (uint8_t)pose;
    hud->fp_pose_set[eye] = 1u;
    hud->fp_hidden[eye] = hidden ? 1u : 0u;
}

void hc_saturn_player_hud_set_wheel(HcSaturnPlayerHud *hud, unsigned eye,
                                    const HcSaturnHudWheel *wheel) {
    if (!hud || eye >= HC_HUMANS) return;
    if (wheel) hud->wheel[eye] = *wheel;
    else memset(&hud->wheel[eye], 0, sizeof(hud->wheel[eye]));
}

static inline __attribute__((always_inline)) unsigned channel(uint32_t color, unsigned shift) {
    return (color >> shift) & 255u;
}

static uint32_t color_lerp(uint32_t a, uint32_t b, unsigned t) {
    uint32_t color = 0;
    const unsigned inv = 255u - t;
    for (unsigned shift = 0; shift < 32; shift += 8)
        color |= div255(channel(a, shift) * inv + channel(b, shift) * t) << shift;
    return color;
}

static inline __attribute__((always_inline)) unsigned blend(unsigned old, unsigned value, unsigned alpha) {
    const unsigned scaled = (old << 3) | (old >> 2);
    const unsigned weight = value * alpha + scaled * (255u - alpha) + 128u;
    return (weight + (weight >> 8)) >> 11;
}

typedef struct {
    const jo_vdp1_window *bounds;
    jo_vdp1_window clip;
    volatile uint16_t *pixels;
    unsigned stride;
    bool plane;
} HudSurface;

static __attribute__((optimize("O2"))) unsigned paint_sprite_trail(
    const HcSaturnHudElement *element, const HudSurface *surface,
    int x, int y, uint32_t color, unsigned alpha,
    unsigned threshold, unsigned trail_threshold, uint32_t trail_color,
    unsigned gradient, uint8_t meter_mode) {
    const jo_vdp1_window *window = &surface->clip;
    const int left = x > window->left ? x : window->left;
    const int top = y > window->top ? y : window->top;
    const int right = x + element->width < window->right + 1 ? x + element->width : window->right + 1;
    const int bottom = y + element->height < window->bottom + 1 ? y + element->height : window->bottom + 1;
    if (left >= right || top >= bottom) return 0;
    unsigned drawn = 0;
    const unsigned tint_r = channel(color,16), tint_g = channel(color,8), tint_b = channel(color,0);
    const unsigned empty_a = channel(element->empty_color,24);
    const unsigned empty_r = channel(element->empty_color,16);
    const unsigned empty_g = channel(element->empty_color,8);
    const unsigned empty_b = channel(element->empty_color,0);
    const unsigned trail_r = channel(trail_color, 16);
    const unsigned trail_g = channel(trail_color, 8);
    const unsigned trail_b = channel(trail_color, 0);
    const unsigned elem_stride = 2u * (unsigned)element->width;
    const uint8_t *row_sample = element->samples + elem_stride * (unsigned)(top - y) + 2u * (unsigned)(left - x);
#ifdef HC_RENDER_PROBE_COMBINED
    uint16_t *row_pixel = (uint16_t *)(uintptr_t)surface->pixels +
                          surface->stride * (unsigned)(top - window->top) + (unsigned)(left - window->left);
#else
    volatile uint16_t *row_pixel = surface->pixels +
                                   surface->stride * (unsigned)(top - window->top) + (unsigned)(left - window->left);
#endif
    const int span = right - left;
    const bool full_alpha = (alpha == 255u);
    for (int row = top; row < bottom; ++row, row_sample += elem_stride, row_pixel += surface->stride) {
        const uint8_t *sample = row_sample;
#ifdef HC_RENDER_PROBE_COMBINED
        uint16_t *pixel = row_pixel;
#else
        volatile uint16_t *pixel = row_pixel;
#endif
        for (int col = 0; col < span; ++col, sample += 2, ++pixel) {
            const unsigned s1 = sample[1];
            if (!s1) continue;
            unsigned coverage = full_alpha ? s1 : div255(s1 * alpha);
            if (!coverage) continue;
            unsigned r = tint_r, g = tint_g, b = tint_b;
            if (meter_mode != METER_NONE) {
                if (sample[0] > threshold) {
                    if (trail_threshold > threshold && sample[0] <= trail_threshold) {
                        r = trail_r;
                        g = trail_g;
                        b = trail_b;
                        coverage = s1;
                    } else {
                        if (meter_mode == METER_OVERLAY) continue;
                        coverage = div255(coverage * empty_a);
                        if (!coverage) continue;
                        r = empty_r;
                        g = empty_g;
                        b = empty_b;
                    }
                } else if (gradient) {
                    const uint32_t tint = color_lerp(color, element->maximum_color, sample[0]);
                    r = channel(tint,16);
                    g = channel(tint,8);
                    b = channel(tint,0);
                }
            }
            const unsigned old = *pixel;
            if (old && !(old & 0x8000u)) continue;
            /* The bitmap uses one hardware ratio. Resolve the source's
               overlapping coverage against the HUD's own translucent ink. */
            if (surface->plane && !old && coverage < 16u) continue;
            const uint16_t rgb = (uint16_t)(0x8000u |
                blend(old & 31u, r, coverage) |
                (blend((old >> 5) & 31u, g, coverage) << 5) |
                (blend((old >> 10) & 31u, b, coverage) << 10));
            if (rgb != old) {
                *pixel = rgb;
                ++drawn;
            }
        }
    }
    return drawn;
}

static unsigned paint_sprite(const HcSaturnHudElement *element, const HudSurface *surface,
                             int x, int y, uint32_t color, unsigned alpha,
                             unsigned threshold, unsigned gradient, uint8_t meter_mode) {
    return paint_sprite_trail(element, surface, x, y, color, alpha, threshold, threshold, 0u, gradient, meter_mode);
}

static unsigned anchored_trail(const HcSaturnHudElement *element, const HudSurface *surface,
                               uint32_t color, unsigned alpha, unsigned threshold,
                               unsigned trail_threshold, uint32_t trail_color,
                               bool gradient, uint8_t meter_mode) {
    const jo_vdp1_window *window = surface->bounds;
    int x = (element->anchor == ANCHOR_RIGHT ? window->right + 1 : window->left) + element->x;
    int y = (element->anchor == ANCHOR_BOTTOM ? window->bottom + 1 : window->top) + element->y;
    return paint_sprite_trail(element, surface, x, y, color, alpha, threshold,
                              trail_threshold, trail_color, gradient, meter_mode);
}

static unsigned anchored(const HcSaturnHudElement *element, const HudSurface *surface,
                         uint32_t color, unsigned alpha, unsigned threshold, bool gradient, uint8_t meter_mode) {
    return anchored_trail(element, surface, color, alpha, threshold, threshold, 0u, gradient, meter_mode);
}

static unsigned meter_threshold(const HcSaturnHudElement *element, unsigned fraction) {
    const int value = (int)(fraction * element->value_scale / 255u) * element->alpha_multiplier + element->alpha_bias;
    return value < element->minimum_value ? element->minimum_value : value > 255 ? 255u : (unsigned)value;
}

static uint32_t grenade_color(const HcSaturnHudElement *e, unsigned count, unsigned age) {
    if (!count) return e->flash_color;
    if (count > 1) return e->minimum_color;
    const unsigned length = (unsigned)e->alpha_multiplier, delay = (unsigned)e->alpha_bias;
    const unsigned cycle = length + delay;
    const unsigned phase = age % e->value_scale;
    if (!length || phase >= e->minimum_value * cycle || phase % cycle >= length) return e->minimum_color;
    const jo_angle angle = (jo_angle)((phase % cycle) * 32768u / length);
    const unsigned weight = (unsigned)jo_sin_angle(angle) * 255u >> 16;
    return color_lerp(e->minimum_color, e->maximum_color, weight);
}

static unsigned paint_grenades(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    const HcSaturnHudElement *base = &paint->elements[GRENADE_FIRST + paint->grenade * GRENADE_LAYERS];
    const HcSaturnHudElement *icon = &base[paint->grenades > 1 ? 3 : 2];
    const HcSaturnHudElement *digit = &paint->elements[GRENADE_DIGIT_FIRST + paint->grenades];
    const uint32_t back = grenade_color(base, paint->grenades, paint->grenade_flash_age);
    const uint32_t frame = grenade_color(base + 1, paint->grenades, paint->grenade_flash_age);
    const uint32_t text = grenade_color(digit, paint->grenades, paint->grenade_flash_age);
    return anchored(base,surface,back,channel(back,24),0,false,METER_NONE) +
        anchored(base+1,surface,frame,channel(frame,24),0,false,METER_NONE) +
        anchored(digit,surface,text,channel(text,24),0,false,METER_NONE) +
        anchored(icon,surface,icon->minimum_color,channel(icon->minimum_color,24),0,false,METER_NONE);
}

static unsigned paint_battery(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    if (!paint->alive || !paint->battery_weapon) return 0;
    const HcSaturnHudElement *zero = &paint->elements[GRENADE_DIGIT_FIRST];
    if (!zero->samples || !zero->width || !zero->height) return 0;
    const jo_vdp1_window *bounds = surface->bounds;
    const int base_x = bounds->left + BATTERY_LEFT_OFFSET;
    const int base_y = bounds->top + BATTERY_TOP_OFFSET;
    const unsigned pct = paint->battery_pct > 100u ? 100u : paint->battery_pct;
    const bool warn = pct <= 20u || (paint->battery_flags & (BATTERY_FLAG_OVERHEATED | BATTERY_FLAG_HIGH_HEAT)) != 0u;
    const bool use_flash = (paint->battery_flags & BATTERY_FLAG_OVERHEATED)
                           ? ((paint->battery_flags & BATTERY_FLAG_FLASH_ON) != 0u) : warn;
    const uint32_t color = use_flash ? zero->flash_color : zero->minimum_color;
    const unsigned alpha = channel(color, 24) ? channel(color, 24) : 255u;

    uint8_t digits[3];
    unsigned count = 0u;
    if (pct >= 100u) {
        digits[0] = 1u; digits[1] = 0u; digits[2] = 0u; count = 3u;
    } else if (pct >= 10u) {
        digits[0] = (uint8_t)(pct / 10u); digits[1] = (uint8_t)(pct % 10u); count = 2u;
    } else {
        digits[0] = (uint8_t)pct; count = 1u;
    }
    const int start_x = base_x + (int)((3u - count) * zero->width);
    unsigned pixels = 0u;
    for (unsigned i = 0u; i < count; ++i) {
        const HcSaturnHudElement *glyph = &paint->elements[GRENADE_DIGIT_FIRST + digits[i]];
        if (!glyph->samples) continue;
        pixels += paint_sprite(glyph, surface, start_x + (int)(i * zero->width), base_y,
                               color, alpha, 0u, false, METER_NONE);
    }
    return pixels;
}

static unsigned paint_vitals(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    const HcSaturnHudElement *e = paint->elements;
    const HcSaturnHudElement *shield = &e[SHIELD_METER], *health = &e[HEALTH_METER];
    const HcSaturnHudElement *frame = &e[SHIELD_FRAME];
    const bool low_shield = paint->shields < 64u;
    const bool shield_empty = paint->shields == 0u;
    const bool flash_on = paint->flash_phase != 0u;
    const bool low_flash = low_shield && flash_on;
    const bool hit_flash = paint->hit_flash_ticks > 10u;
    const uint32_t red_tint = shield->flash_color ? shield->flash_color : UINT32_C(0xFFFF2424);
    const uint32_t hit_tint = UINT32_C(0xFFFFF4A0);
    const uint32_t trail_tint = UINT32_C(0xFFFFDC38);
    unsigned pixels = 0;
    if (paint->alive) {
        const unsigned base_cur = paint->shields > 255u ? 255u : paint->shields;
        const unsigned base_tr = paint->shield_trail > 255u ? 255u : paint->shield_trail;
        const bool base_empty_pulse = shield_empty && flash_on;
        const unsigned cur_thr = base_empty_pulse ? 255u :
            (base_cur ? meter_threshold(shield, base_cur) : 0u);
        const unsigned trail_thr = (!base_empty_pulse && base_tr > base_cur) ?
            meter_threshold(shield, base_tr) : cur_thr;
        const bool base_hit = hit_flash && paint->shields <= 255u;
        const uint32_t bar_color = base_hit ? hit_tint : (low_flash ? red_tint : shield->minimum_color);
        const unsigned bar_alpha = base_empty_pulse ? (shield->translucency * 3u / 4u) : shield->translucency;
        pixels += anchored_trail(shield, surface, bar_color, bar_alpha,
                                 cur_thr, trail_thr, trail_tint,
                                 !low_flash && !base_hit, METER_BASE);
        /* Stacked Overshield layers matching Halo CE hud_unit.c:
           Layer 1 (256..510): bright green / yellow-gold
           Layer 2 (511..765): vivid magenta / red-gold
           Layers 3-4 (>765): bright gold / violet.
           Overlay mode skips empty pixels so draining overshield uncovers the intact bar below,
           while drawing smooth yellow-white damage trail across the full 0..765 range. */
        static const uint32_t os_tint[] = {
            UINT32_C(0xFF48F048), UINT32_C(0xFFFF3088),
            UINT32_C(0xFFFFD838), UINT32_C(0xFFA840FF)
        };
        const unsigned max_val = paint->shield_trail > paint->shields ? paint->shield_trail : paint->shields;
        for (unsigned layer = 0u; layer < sizeof(os_tint) / sizeof(*os_tint); ++layer) {
            const unsigned layer_min = 255u * (layer + 1u);
            if (max_val <= layer_min) break;
            const unsigned cur_rem = paint->shields > layer_min ? (paint->shields - layer_min) : 0u;
            const unsigned tr_rem = paint->shield_trail > layer_min ? (paint->shield_trail - layer_min) : 0u;
            const unsigned l_cur = cur_rem > 255u ? 255u : cur_rem;
            const unsigned l_tr = tr_rem > 255u ? 255u : tr_rem;
            const unsigned l_cur_thr = l_cur ? meter_threshold(shield, l_cur) : 0u;
            const unsigned l_tr_thr = l_tr > l_cur ? meter_threshold(shield, l_tr) : l_cur_thr;
            if (!l_cur_thr && !l_tr_thr) continue;
            const bool top_hit = hit_flash && paint->shields > layer_min && paint->shields <= layer_min + 255u;
            const uint32_t l_color = top_hit ? hit_tint : os_tint[layer];
            pixels += anchored_trail(shield, surface, l_color, shield->translucency,
                                     l_cur_thr, l_tr_thr, UINT32_C(0xFFFFF478),
                                     false, METER_OVERLAY);
        }
        uint32_t color = paint->health <= health->low_cutoff ? health->minimum_color :
            paint->health >= health->high_cutoff ? health->maximum_color : health->flash_color;
        if (shield_empty && flash_on)
            color = health->minimum_color ? health->minimum_color : red_tint;
        pixels += anchored(health,surface,color,health->translucency,meter_threshold(health,paint->health),false,METER_BASE);
    }
    const uint32_t frame_color = (paint->alive && low_flash) ?
        (frame->flash_color ? frame->flash_color : red_tint) : frame->minimum_color;
    return pixels + anchored(frame, surface, frame_color,
                             channel(frame->minimum_color, 24), 0, false, METER_NONE);
}

static unsigned paint_radar_bg(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    const HcSaturnHudElement *e = paint->elements;
    unsigned pixels = 0;
    for (unsigned i = SENSOR_BACK; i <= SENSOR_FRONT; ++i) {
        uint32_t color = e[i].minimum_color;
        unsigned alpha = channel(color, 24);
        if (surface->plane) {
            /* VDP2 NBG1 already applies hardware translucency (HUD_TINT_RATIO) over the
               3D world. Premultiplying SENSOR_BACK's alpha=40 navy tint against black
               crushes it to RGB555 (0,0,1) black; preserve Halo CE's cobalt/cyan-blue
               motion tracker appearance on the hardware-blended HUD plane. */
            if (i == SENSOR_BACK) {
                color = UINT32_C(0xC8143E78);
                alpha = 200u;
            } else {
                color = UINT32_C(0xEC68B0F0);
                alpha = 236u;
            }
        }
        pixels += anchored(&e[i], surface, color, alpha, 0, false, METER_NONE);
    }
    return pixels;
}

static unsigned paint_radar(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    const HcSaturnHudElement *e = paint->elements;
    const jo_vdp1_window *window = surface->bounds;
    unsigned pixels = paint_radar_bg(paint, surface);
    for (unsigned i = 0; i < paint->blip_count; ++i) {
        const HcSaturnHudBlip *blip = &paint->blips[i];
        pixels += paint_sprite(&e[SENSOR_BLIP],surface,window->left + blip->x,
                               window->bottom + 1 + blip->y,blip->color,255,0,false,METER_NONE);
    }
    return pixels;
}

#ifdef HC_RENDER_PROBE_COMBINED
static __attribute__((optimize("Os"), noinline)) bool paint_radar_incremental(
    const HcSaturnHudPaint *previous, const HcSaturnHudPaint *paint,
    const HudSurface *surface, uint16_t *buffer) {
    const HcSaturnHudElement *e_blip = &paint->elements[SENSOR_BLIP];
    const jo_vdp1_window *bounds = surface->bounds;
    const jo_vdp1_window *clip = &surface->clip;
    const unsigned stride = surface->stride;
    int16_t rects[HC_ACTORS + HC_CTF_TEAMS][4];
    unsigned count = 0u;
    for (unsigned i = 0u; i < previous->blip_count; ++i) {
        const int bx0 = bounds->left + previous->blips[i].x;
        const int by0 = bounds->bottom + 1 + previous->blips[i].y;
        const int l = bx0 > clip->left ? bx0 : clip->left;
        const int t = by0 > clip->top ? by0 : clip->top;
        const int r = bx0 + e_blip->width - 1 < clip->right ? bx0 + e_blip->width - 1 : clip->right;
        const int b = by0 + e_blip->height - 1 < clip->bottom ? by0 + e_blip->height - 1 : clip->bottom;
        if (l <= r && t <= b) {
            rects[count][0] = (int16_t)l;
            rects[count][1] = (int16_t)t;
            rects[count][2] = (int16_t)r;
            rects[count][3] = (int16_t)b;
            ++count;
        }
    }
    for (unsigned a = 0u; a < count; ++a) {
        for (unsigned b = a + 1u; b < count; ++b) {
            if (rects[a][0] <= rects[b][2] && rects[b][0] <= rects[a][2] &&
                rects[a][1] <= rects[b][3] && rects[b][1] <= rects[a][3]) {
                return false;
            }
        }
    }
    for (unsigned i = 0u; i < count; ++i) {
        const jo_vdp1_window rc = {.left = rects[i][0], .top = rects[i][1],
                                   .right = rects[i][2], .bottom = rects[i][3]};
        const unsigned rw = (unsigned)(rc.right - rc.left + 1);
        uint16_t *sub_base = buffer + (unsigned)(rc.top - clip->top) * stride + (unsigned)(rc.left - clip->left);
        uint16_t *row_ptr = sub_base;
        for (int y = rc.top; y <= rc.bottom; ++y, row_ptr += stride) {
            for (unsigned x = 0u; x < rw; ++x)
                row_ptr[x] = 0u;
        }
        HudSurface sub = {bounds, rc, sub_base, stride, true};
        (void)paint_radar_bg(paint, &sub);
    }
    for (unsigned i = 0u; i < paint->blip_count; ++i) {
        const HcSaturnHudBlip *blip = &paint->blips[i];
        (void)paint_sprite(e_blip, surface, bounds->left + blip->x,
                           bounds->bottom + 1 + blip->y, blip->color, 255u, 0u, false, METER_NONE);
    }
    return true;
}
#endif

static unsigned paint_waypoint(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    if (!paint->waypoint) return 0;
    const HcSaturnHudElement *element = &paint->elements[waypoint_element(paint->waypoint)];
    uint32_t tint = (paint->waypoint & WAYPOINT_RED) ? element->maximum_color : element->minimum_color;
    return paint_sprite(element, surface, paint->waypoint_x, paint->waypoint_y,
                        tint, channel(tint,24), 0, false, METER_NONE);
}

static void hud_probe(const HcSaturnHudPaint *paint, unsigned pixels) {
    const unsigned eye = paint->eye;
    hc_player_hud_probe[eye * 4] = paint->shields;
    hc_player_hud_probe[eye * 4 + 1] = paint->health;
    hc_player_hud_probe[eye * 4 + 2] = paint->blip_count;
    hc_player_hud_probe[eye * 4 + 3] = pixels;
}

#ifdef HC_RENDER_PROBE_COMBINED
static void include_sprite(jo_vdp1_window *clip, const jo_vdp1_window *bounds,
                           const HcSaturnHudElement *element) {
    const int x = (element->anchor == ANCHOR_RIGHT ? bounds->right + 1 : bounds->left) + element->x;
    const int y = (element->anchor == ANCHOR_BOTTOM ? bounds->bottom + 1 : bounds->top) + element->y;
    if (x < clip->left) clip->left = x;
    if (y < clip->top) clip->top = y;
    if (x + element->width - 1 > clip->right) clip->right = x + element->width - 1;
    if (y + element->height - 1 > clip->bottom) clip->bottom = y + element->height - 1;
}

static __attribute__((optimize("Os"), noinline)) HcStatus open_plane(const HcSaturnPlayerHud *hud, unsigned views) {
    unsigned pixels = 0;
    for (unsigned eye = 0; eye < views; ++eye) {
        const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
        for (unsigned i = 0; i < HUD_REGIONS; ++i) {
            HudRegion *region = &plane.regions[eye][i];
            jo_vdp1_window clip = {.left = bounds->right, .top = bounds->bottom, .right = -1, .bottom = -1};
            if (i == 3) {
                const HcSaturnHudElement *digit0 = &hud->elements[GRENADE_DIGIT_FIRST];
                if (!hud->grenade_hud || !digit0->samples || !digit0->width || !digit0->height) {
                    region->clip.right = -1;
                    continue;
                }
                clip.left = bounds->left + BATTERY_LEFT_OFFSET;
                clip.top = bounds->top + BATTERY_TOP_OFFSET;
                clip.right = clip.left + (int)(3u * digit0->width) - 1;
                clip.bottom = clip.top + (int)digit0->height - 1;
                if (clip.left < bounds->left) clip.left = bounds->left;
                if (clip.right > bounds->right) clip.right = bounds->right;
                if (clip.top < bounds->top) clip.top = bounds->top;
                if (clip.bottom > bounds->bottom) clip.bottom = bounds->bottom;
                const unsigned area = (clip.left <= clip.right && clip.top <= clip.bottom)
                    ? (unsigned)(clip.right - clip.left + 1) * (unsigned)(clip.bottom - clip.top + 1) : 0u;
                if (!area || pixels + area > HUD_PIXELS) {
                    region->clip.right = -1;
                    continue;
                }
                region->clip = clip;
                region->offset = (uint16_t)pixels;
                pixels += area;
                continue;
            }
            const unsigned first = i == 0 ? SHIELD_METER : i == 1 ? SENSOR_BACK : GRENADE_FIRST;
            const unsigned end = i == 0 ? SENSOR_BACK : i == 1 ? SENSOR_BLIP : WAYPOINT_FIRST;
            if (i == 2 && !hud->grenade_hud) {
                region->clip.right = -1;
                continue;
            }
            for (unsigned element = first; element < end; ++element)
                include_sprite(&clip, bounds, &hud->elements[element]);
            if (i == 1) {
                /* The center can lie on the edge of a blip rectangle. */
                const int size = hud->elements[SENSOR_BLIP].width;
                const int x = bounds->left + hud->sensor_x;
                const int y = bounds->bottom + 1 + hud->sensor_y;
                const int radius = hud->sensor_radius + size / 2 + 1;
                if (clip.left > x - radius) clip.left = x - radius;
                if (clip.right < x + radius) clip.right = x + radius;
                if (clip.top > y - radius) clip.top = y - radius;
                if (clip.bottom < y + radius) clip.bottom = y + radius;
            }
            if (clip.left < bounds->left) clip.left = bounds->left;
            if (clip.right > bounds->right) clip.right = bounds->right;
            if (clip.top < bounds->top) clip.top = bounds->top;
            if (clip.bottom > bounds->bottom) clip.bottom = bounds->bottom;
            if (clip.left > clip.right || clip.top > clip.bottom || clip.left < 0 || clip.top < 0 ||
                clip.right >= JO_TV_WIDTH || clip.bottom >= JO_TV_HEIGHT) return HC_INTEGRITY;
            region->clip = clip;
            region->offset = pixels;
            pixels += (unsigned)(clip.right - clip.left + 1) * (unsigned)(clip.bottom - clip.top + 1);
            if (pixels > HUD_PIXELS) return HC_CAPACITY;
        }
    }
    if (!__jo_vdp2_reserve_nbg1_bitmap()) return HC_CAPACITY;
    jo_dma_fill32((void *)JO_VDP2_VRAM_A0, 0, JO_VDP2_WIDTH * JO_TV_HEIGHT * sizeof(uint16_t));
    if (!plane.callback_added) {
        const int callback = jo_core_add_vblank_callback(publish_plane);
        if (!callback) return HC_CAPACITY;
        plane.callback_added = true;
    }
    memset(plane.painted, 0, sizeof(plane.painted));
    memset(plane.drawn, 0, sizeof(plane.drawn));
    plane.waypoint_dirty = 0;
    plane.score_dirty = 0;
    plane.damage_dirty = 0;
    plane.arm_dirty = 0;
    plane.wheel_dirty = 0;
    plane.wheel_font = NULL;
    plane.arm_mask = hud->fp_arm_mask;
    plane.arm_views = (uint8_t)views;
    if (views==2) {
        __jo_core_set_interrupt_handler(JO_VECTOR_TIMER0,flash_boundary);
        __jo_core_enable_scu_interrupts(JO_SCU_INT_TIMER0);
    }
    plane.flash_active = 0;
    plane.flash_hw_on = true;
    plane.radar_skip = 0;
    stop_flash();
    for (unsigned eye = 0; eye < HC_HUMANS; ++eye) {
        plane.dirty[eye] = 0;
        plane.damage_dir_mask[eye] = 0;
        plane.visible_damage_dir[eye] = 0;
        plane.waypoints[eye].right = -1;
        plane.visible_waypoints[eye].right = -1;
        plane.scores[eye].right = -1;
        plane.visible_scores[eye].right = -1;
        plane.score[eye].dirty_rows = 0;
        plane.arm_clips[eye].right = -1;
        plane.visible_arm_clips[eye].right = -1;
        plane.arm_fx_sig[eye] = 0u;
        plane.arm_dx[eye] = 0;
        plane.arm_dy[eye] = 0;
        plane.visible_arm_dx[eye] = 0;
        plane.visible_arm_dy[eye] = 0;
        plane.arm_mode[eye] = HC_FP_ARM_FX_NONE;
        plane.arm_mask_key[eye] = 0xFFu;
        plane.visible_arm_key[eye] = 0xFFu;
        plane.wheels[eye].right = -1;
        plane.visible_wheels[eye].right = -1;
        plane.wheel_sig[eye] = 0u;
        memset(&plane.wheel[eye], 0, sizeof(plane.wheel[eye]));
    }
    __jo_vdp2_set_priority(JO_NBG1_SCREEN, 7);
    __jo_vdp2_set_priority(JO_NBG0_SCREEN, 0);
    jo_enable_screen_transparency(JO_NBG1_SCREEN, HUD_TINT_RATIO);
    jo_set_displayed_screens(JO_NBG1_SCREEN | JO_SPRITE_SCREEN);
    plane.visible = true;
    ++hc_player_hud_publish[2];
    return HC_OK;
}

static const char *score_number(unsigned number, char buffer[6]) {
    char *cursor = buffer + 5;
    *cursor = 0;
    do {
        *--cursor = (char)('0' + number % 10u);
        number /= 10u;
    } while (number);
    return cursor;
}

static void score_text(ScoreList *list, int x, int y, const char *text, uint16_t color) {
    if ((unsigned)x >= SCORE_WIDTH || (unsigned)y >= SCORE_HEIGHT || list->count == SCORE_TEXT_RUNS) return;
    ScoreRun *run = &list->runs[list->count++];
    run->x = x;
    run->y = y;
    run->color = color;
    size_t size = strlen(text);
    if (size >= sizeof(run->text)) size = sizeof(run->text) - 1;
    memcpy(run->text, text, size);
    run->text[size] = 0;
}

static void score_value(ScoreList *list, int x, int y, unsigned value, uint16_t color) {
    char number[6];
    score_text(list, x, y, score_number(value, number), color);
}

static void score_timer(ScoreList *list, unsigned seconds) {
    if (seconds == UINT32_MAX) return;
    char value[] = "00:00";
    const unsigned minutes = seconds / 60u, rest = seconds % 60u;
    value[0] += (char)(minutes / 10u);
    value[1] += (char)(minutes % 10u);
    value[3] += (char)(rest / 10u);
    value[4] += (char)(rest % 10u);
    score_text(list, SCORE_WIDTH - 5 - hc_saturn_menu_text_width(list->font, value), 0, value, 0xffffu);
}

static const char *hud_mode_title(HcMatchVariant variant) {
    switch (variant) {
    case HC_MODE_TEAM_SLAYER: return "Team Slayer";
    case HC_MODE_CTF: return "Capture the Flag";
    case HC_MODE_KOTH: return "King of the Hill";
    case HC_MODE_ODDBALL: return "Oddball";
    default: return "Slayer";
    }
}

/* Keep the score in the gap between the two original corner instruments.
   Refresh just this line on changes. Opening the roster reuses its layer. */
static void live_score(const HcMatch *match, const HcSaturnMenuAssets *font, unsigned eye) {
    enum { WIDTH = LIVE_WIDTH, HEIGHT = LIVE_HEIGHT };
    const HcMatchVariant mode = hud_resolved_variant(&match->config);
    const bool teams = hud_is_team_variant(&match->config);
    const HcMatchActor *viewer = &match->actors[eye];
    unsigned left_value = viewer->score, right_value = viewer->score;
    if (teams) {
        left_value = match->team_score[0];
        right_value = match->team_score[1];
    } else {
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            const HcMatchActor *actor = &match->actors[i];
            if (actor->kind != HC_EMPTY && actor->score > right_value) right_value = actor->score;
        }
    }
    jo_vdp1_window *clip = &plane.scores[eye];
    const uint32_t revision = ((uint32_t)left_value << 16) | right_value;
    const uint32_t key = UINT32_MAX - 2u - (unsigned)mode;
    if (clip->right >= 0 && plane.score_seconds[eye] == key && plane.score_revision[eye] == revision) return;
    const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
    int left = bounds->left + (bounds->right - bounds->left + 1 - WIDTH) / 2;
    *clip = (jo_vdp1_window){.left = left, .top = bounds->top + 1,
                            .right = left + WIDTH - 1, .bottom = bounds->top + HEIGHT};
    plane.score_seconds[eye] = key;
    plane.score_revision[eye] = revision;
    ScoreList *line = &plane.score[eye];
    line->count = 0;
    line->font = font;
    const char *label = mode == HC_MODE_CTF ? "CTF" : mode == HC_MODE_KOTH ? "Hill" :
                        mode == HC_MODE_TEAM_SLAYER ? "Team" : hud_mode_title(mode);
    const char *first = teams ? "Red" : "You";
    const char *second = teams ? "Blue" : "Best";
    const uint16_t a = teams ? JO_COLOR_SATURN_RGB(31,12,13) : 0xffffu;
    const uint16_t b = JO_COLOR_SATURN_RGB(14,21,31);
    char num[6];
    int end = WIDTH - 5 - hc_saturn_menu_text_width(font, score_number(right_value, num));
    score_text(line, 1, 1, first, a);
    score_value(line, 4 + hc_saturn_menu_text_width(font, first), 1, left_value, a);
    const int room_start = 4 + hc_saturn_menu_text_width(font, first) +
                           hc_saturn_menu_text_width(font, score_number(left_value, num));
    const int room = end - 3 - hc_saturn_menu_text_width(font, second) - room_start;
    int title_width = hc_saturn_menu_text_width(font, label);
    if (title_width + 9 > room && mode == HC_MODE_ODDBALL) {
        label = "Ball";
        title_width = hc_saturn_menu_text_width(font, label);
    }
    if (title_width + 9 <= room)
        score_text(line, room_start + (room - title_width) / 2, 1, label, 0xffffu);
    score_text(line, end - 3 - hc_saturn_menu_text_width(font, second), 1, second, b);
    score_value(line, end, 1, right_value, b);
    plane.score_dirty |= 1u << eye;
    hc_player_hud_score_probe[eye] = 0;
}

static void update_score(const HcMatch *match, const HcSession *session, const HcSaturnMenuAssets *font,
                         unsigned eye, bool held, bool suppress) {
    jo_vdp1_window *clip = &plane.scores[eye];
    const HcMatchActor *viewer = &match->actors[eye];
    if (suppress) {
        if (clip->right >= 0) {
            clip->right = -1;
            plane.score_dirty |= 1u << eye;
        }
        hc_player_hud_score_probe[eye] = 0;
        return;
    }
    if (!held) {
        if (!viewer->alive && match->phase == HC_MATCH_RUNNING && viewer->respawn_at > match->tick) {
            const uint32_t rem_ticks = viewer->respawn_at - match->tick;
            const unsigned rate = match->config.rules->tick_hz ? match->config.rules->tick_hz : 30u;
            unsigned rem_sec = (unsigned)((rem_ticks + rate - 1u) / rate);
            if (rem_sec > 99u) rem_sec = 99u;
            const uint32_t rev = UINT32_C(0x80000000) | rem_sec;
            if (clip->right >= 0 && plane.score_seconds[eye] == UINT32_MAX - 1u &&
                plane.score_revision[eye] == rev) return;
            const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
            const int left = bounds->left + (bounds->right - bounds->left + 1 - LIVE_WIDTH) / 2;
            const int top = bounds->top + (bounds->bottom - bounds->top + 1 - LIVE_HEIGHT) / 2;
            *clip = (jo_vdp1_window){.left = left, .top = top, .right = left + LIVE_WIDTH - 1,
                                     .bottom = top + LIVE_HEIGHT - 1};
            plane.score_seconds[eye] = UINT32_MAX - 1u;
            plane.score_revision[eye] = rev;
            ScoreList *pixels = &plane.score[eye];
            pixels->count = 0;
            pixels->font = font;
            char banner[24] = "RESPAWNING IN ";
            char num[6];
            const char *digits = score_number(rem_sec, num);
            size_t len = strlen(banner);
            size_t dlen = strlen(digits);
            if (len + dlen < sizeof(banner)) {
                memcpy(banner + len, digits, dlen + 1u);
            }
            const int tw = hc_saturn_menu_text_width(font, banner);
            const int tx = tw < LIVE_WIDTH ? (LIVE_WIDTH - tw) / 2 : 0;
            score_text(pixels, tx, 1, banner, JO_COLOR_SATURN_RGB(31, 28, 12));
            plane.score_dirty |= 1u << eye;
            hc_player_hud_score_probe[eye] = 0;
            return;
        }
        if (viewer->alive && match->phase == HC_MATCH_RUNNING && font && font->data) {
            live_score(match, font, eye);
            return;
        }
        if (clip->right >= 0) {
            clip->right = -1;
            plane.score_dirty |= 1u << eye;
        }
        hc_player_hud_score_probe[eye] = 0;
        return;
    }
    const uint32_t ticks = match->tick >= match->config.time_limit_ticks ? 0 : match->config.time_limit_ticks - match->tick;
    const unsigned rate = match->config.rules->tick_hz;
    const unsigned seconds = match->config.time_limit_ticks && rate ? ticks / rate + (ticks % rate != 0) : UINT32_MAX;
    const uint32_t limit_seconds = seconds > 5999u && seconds != UINT32_MAX ? 5999u : seconds;
    const HcMatchVariant variant = hud_resolved_variant(&match->config);
    const bool teams = hud_is_team_variant(&match->config);
    const uint32_t revision = ((uint32_t)match->team_score[0] << 16) | match->team_score[1];
    uint8_t order[HC_ACTORS];
    unsigned count = 0;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *actor = &match->actors[i];
        if (actor->kind == HC_EMPTY) continue;
        unsigned j = count++;
        while (j && match->actors[order[j - 1]].score < actor->score) {
            order[j] = order[j - 1];
            --j;
        }
        order[j] = i;
    }
    ScoreList *pixels = &plane.score[eye];
    unsigned rows = 0;
    if (!roster_panel(clip) || pixels->actors != count) rows = SCORE_ALL;
    if (plane.score_seconds[eye] != limit_seconds) rows |= SCORE_CLOCK;
    if (teams && plane.score_revision[eye] != revision) rows |= SCORE_HEAD;
    for (unsigned rank = 0; rank < count; ++rank) {
        const HcMatchActor *actor = &match->actors[order[rank]];
        const uint32_t value = ((uint32_t)actor->score << 16) | actor->deaths;
        if (pixels->slot[rank] != order[rank] || pixels->standing[rank] != value)
            rows |= SCORE_ROW << rank;
        pixels->slot[rank] = order[rank];
        pixels->standing[rank] = value;
    }
    if (!rows) return;
    /* A newer scene may replace a queued one before VBlank. Accumulate
       every changed band until the final prepared list is published. */
    pixels->dirty_rows |= rows;
    pixels->actors = count;
    const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
    const int left = bounds->left + (bounds->right - bounds->left + 1 - SCORE_WIDTH) / 2;
    const int top = bounds->top + (bounds->bottom - bounds->top + 1 - SCORE_HEIGHT) / 2;
    *clip = (jo_vdp1_window){.left = left, .top = top, .right = left + SCORE_WIDTH - 1,
                            .bottom = top + SCORE_HEIGHT - 1};
    plane.score_seconds[eye] = limit_seconds;
    plane.score_revision[eye] = revision;
    pixels->count = 0;
    pixels->font = font;
    static const char *const bots[] = {"BOT 1", "BOT 2", "BOT 3", "BOT 4"};
    const uint16_t blue = JO_COLOR_SATURN_RGB(14,21,31), red = JO_COLOR_SATURN_RGB(31,12,13);
    score_text(pixels, 3, 0, hud_mode_title(variant), 0xffffu);
    score_timer(pixels, limit_seconds);
    score_text(pixels, 122, 0, "Goal", blue);
    score_value(pixels, 158, 0, match->config.score_limit, 0xffffu);
    if (teams) {
        score_text(pixels, 3, 15, "Red", red);
        score_value(pixels, 33, 15, match->team_score[0], red);
        score_text(pixels, 65, 15, "Blue", blue);
        score_value(pixels, 99, 15, match->team_score[1], blue);
    } else {
        score_text(pixels, 18, 15, "Name", blue);
    }
    const char *stat = variant == HC_MODE_CTF ? "Caps" :
                      (variant == HC_MODE_KOTH || variant == HC_MODE_ODDBALL) ? "Secs" : "Kills";
    score_text(pixels, 143, 15, stat, blue);
    score_text(pixels, 194, 15, "Deaths", blue);
    for (unsigned rank = 0; rank < count; ++rank) {
        const unsigned slot = order[rank];
        const HcMatchActor *actor = &match->actors[slot];
        const unsigned port = slot < session->launch.options.roster.humans ? session->launch.human_port[slot] : HC_HUMANS;
        const char *name = port < HC_HUMANS ? session->menu.profiles[port].name :
            bots[slot >= session->launch.options.roster.humans ? slot - session->launch.options.roster.humans : slot];
        const uint16_t color = teams ? actor->team == 0 ? red : blue : slot == eye ? 0xffffu : blue;
        const int y = SCORE_FIRST_Y + SCORE_STEP * (int)rank;
        score_value(pixels, 3, y, rank + 1u, color);
        char shown[HC_PROFILE_NAME + 1];
        size_t length = strlen(name);
        if (length > HC_PROFILE_NAME) length = HC_PROFILE_NAME;
        memcpy(shown, name, length);
        shown[length] = 0;
        while (length && hc_saturn_menu_text_width(font, shown) > 120) shown[--length] = 0;
        score_text(pixels, 18, y, shown, color);
        score_value(pixels, 147, y, actor->score, color);
        score_value(pixels, 198, y, actor->deaths, color);
    }
    plane.score_dirty |= 1u << eye;
    hc_player_hud_score_probe[eye] = count;
}

static unsigned health_color_band(const HcSaturnHudElement *health, unsigned value) {
    if (value <= health->low_cutoff) return 0u;
    if (value >= health->high_cutoff) return 2u;
    return 1u;
}

static bool vitals_changed(const HcSaturnHudElement *e, const HcSaturnHudPaint *prev,
                           const HcSaturnHudPaint *cur) {
    if (prev->alive != cur->alive) return true;
    if (!cur->alive) return false;
    const bool prev_low = prev->shields < 64u, cur_low = cur->shields < 64u;
    const bool prev_low_flash = prev_low && prev->flash_phase != 0u;
    const bool cur_low_flash = cur_low && cur->flash_phase != 0u;
    if (prev_low_flash != cur_low_flash) return true;
    const bool prev_empty_flash = (prev->shields == 0u) && prev->flash_phase != 0u;
    const bool cur_empty_flash = (cur->shields == 0u) && cur->flash_phase != 0u;
    if (prev_empty_flash != cur_empty_flash) return true;
    const bool prev_hit = prev->hit_flash_ticks > 10u;
    const bool cur_hit = cur->hit_flash_ticks > 10u;
    if (prev_hit != cur_hit) return true;
    if (prev->shields > 255u || cur->shields > 255u ||
        prev->shield_trail > 255u || cur->shield_trail > 255u) {
        if ((prev->shields >> 2) != (cur->shields >> 2) ||
            (prev->shield_trail >> 2) != (cur->shield_trail >> 2))
            return true;
    } else {
        const HcSaturnHudElement *shield = &e[SHIELD_METER];
        const unsigned p_cur = prev->shields ? meter_threshold(shield, prev->shields) : 0u;
        const unsigned c_cur = cur->shields ? meter_threshold(shield, cur->shields) : 0u;
        if (p_cur != c_cur) return true;
        const unsigned p_tr = prev->shield_trail > prev->shields ? meter_threshold(shield, prev->shield_trail) : p_cur;
        const unsigned c_tr = cur->shield_trail > cur->shields ? meter_threshold(shield, cur->shield_trail) : c_cur;
        if (p_tr != c_tr) return true;
    }
    const HcSaturnHudElement *health = &e[HEALTH_METER];
    if (health_color_band(health, prev->health) != health_color_band(health, cur->health)) return true;
    if (meter_threshold(health, prev->health) != meter_threshold(health, cur->health)) return true;
    return false;
}

static bool grenades_changed(const HcSaturnHudElement *e, const HcSaturnHudPaint *prev,
                             const HcSaturnHudPaint *cur) {
    if (prev->alive != cur->alive) return true;
    if (!cur->alive) return false;
    if (prev->grenade != cur->grenade || prev->grenades != cur->grenades) return true;
    if (cur->grenades != 1u || cur->grenade >= HC_GRENADES ||
        prev->grenade_flash_age == cur->grenade_flash_age)
        return false;
    const HcSaturnHudElement *base = &e[GRENADE_FIRST + cur->grenade * GRENADE_LAYERS];
    const HcSaturnHudElement *digit = &e[GRENADE_DIGIT_FIRST + cur->grenades];
    return grenade_color(base, 1u, prev->grenade_flash_age) != grenade_color(base, 1u, cur->grenade_flash_age) ||
           grenade_color(base + 1, 1u, prev->grenade_flash_age) != grenade_color(base + 1, 1u, cur->grenade_flash_age) ||
           grenade_color(digit, 1u, prev->grenade_flash_age) != grenade_color(digit, 1u, cur->grenade_flash_age);
}

HcStatus hc_saturn_player_hud_present(HcSaturnPlayerHud *hud, const HcMatch *match, const HcSession *session,
                                      const HcSaturnMenuAssets *font, uint8_t scoreboard_mask, uint32_t scene_tag) {
    if (!hud || !match || !match->config.rules || !session || !font || !scene_tag) return HC_INVALID_ARGUMENT;
    const unsigned views = match->config.roster.humans;
    if (!views || views > HC_HUMANS) return HC_INVALID_ARGUMENT;
    const bool first = !plane.visible;
    if (first) {
        HcStatus status = open_plane(hud, views);
        if (status != HC_OK) return status;
    }
    /* The VBlank callback touches only prepared rectangles. The scene's
       next tag replaces any queued, now superseded HUD state. */
    unsigned saved = __jo_core_disable_interrupts();
    plane.pending_tag = 0;
    __jo_core_restore_interrupts(saved);
    for (unsigned eye = 0; eye < views; ++eye) {
        const bool wheel_open = hud->wheel[eye].open != 0u;
        update_score(match, session, font, eye, (scoreboard_mask & (1u << eye)) != 0, wheel_open);
        const uint32_t wsig = wheel_signature(&hud->wheel[eye]);
        if (wsig != plane.wheel_sig[eye]) {
            plane.wheel_sig[eye] = wsig;
            plane.wheel[eye] = hud->wheel[eye];
            plane.wheel_font = font;
            jo_vdp1_window wclip = {.right = -1};
            if (wsig != 0u) {
                const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
                const int bw = bounds->right - bounds->left + 1;
                const int bh = bounds->bottom - bounds->top + 1;
                if (bw >= WHEEL_WIDTH && bh >= WHEEL_HEIGHT) {
                    const int left = bounds->left + (bw - WHEEL_WIDTH) / 2;
                    const int top = bounds->top + (bh - WHEEL_HEIGHT) / 2;
                    wclip = (jo_vdp1_window){
                        .left = left, .top = top,
                        .right = left + WHEEL_WIDTH - 1,
                        .bottom = top + WHEEL_HEIGHT - 1
                    };
                }
            }
            plane.wheels[eye] = wclip;
            plane.wheel_dirty |= (uint8_t)(1u << eye);
        }
        const HcSaturnHudPaint *paint = &hud->eyes[eye];
        HcSaturnHudPaint *previous = &plane.painted[eye];
        const bool vitals = first || vitals_changed(hud->elements, previous, paint);
        const bool radar_raw = first || previous->blip_count != paint->blip_count ||
            memcmp(previous->blips, paint->blips, paint->blip_count * sizeof(paint->blips[0])) != 0;
        const uint8_t eye_bit = (uint8_t)(1u << eye);
        bool radar = false;
        if (radar_raw) {
            if (first || previous->blip_count != paint->blip_count || (plane.radar_skip & eye_bit)) {
                radar = true;
                plane.radar_skip &= (uint8_t)~eye_bit;
            } else {
                plane.radar_skip |= eye_bit;
            }
        } else {
            plane.radar_skip &= (uint8_t)~eye_bit;
        }
        const bool grenades = hud->grenade_hud && (first || grenades_changed(hud->elements, previous, paint));
        const bool battery = plane.regions[eye][3].clip.right >= 0 &&
            (first || previous->battery_weapon != paint->battery_weapon ||
             previous->battery_pct != paint->battery_pct ||
             previous->battery_flags != paint->battery_flags ||
             previous->alive != paint->alive);
        const unsigned changed = (vitals ? 1u : 0u) | (radar ? 2u : 0u) | (grenades ? 4u : 0u) | (battery ? 8u : 0u);
        unsigned pixels = 0;
        for (unsigned i = 0; i < HUD_REGIONS; ++i) {
            if (!(changed & hud_bit[i])) {
                pixels += plane.drawn[eye][i];
                continue;
            }
            const HudRegion *region = &plane.regions[eye][i];
            const jo_vdp1_window *clip = &region->clip;
            if (clip->right < clip->left) continue;
            const unsigned width = clip->right - clip->left + 1;
            uint16_t *buffer = &plane.pixels[region->offset];
            HudSurface surface = {&__jo_vdp1_windows[eye], *clip, buffer, width, true};
            if (i == 1 && !first && paint_radar_incremental(previous, paint, &surface, buffer)) {
                pixels += plane.drawn[eye][1];
                continue;
            }
            memset(buffer, 0, width * (clip->bottom - clip->top + 1) * sizeof(*buffer));
            unsigned drawn = 0;
            switch (i) {
            case 0: drawn = paint_vitals(paint, &surface); break;
            case 1: drawn = paint_radar(paint, &surface); break;
            case 2:
                if (paint->alive && paint->grenade < HC_GRENADES) drawn = paint_grenades(paint, &surface);
                break;
            case 3:
                drawn = paint_battery(paint, &surface);
                break;
            }
            plane.drawn[eye][i] = drawn;
            pixels += drawn;
        }
        plane.dirty[eye] |= changed;
        if (first || previous->damage_dir_mask != paint->damage_dir_mask) {
            plane.damage_dir_mask[eye] = paint->damage_dir_mask;
            plane.damage_dirty |= 1u << eye;
        }
        /* Track 1P arm-only Fresnel shield FX on NBG1 with zero-idle fast path. */
        plane.arm_mask = hud->fp_arm_mask;
        plane.arm_views = (uint8_t)views;
        const uint8_t cur_arm_mode = (hud->fp_arm_mask && hud->fp_arm_mask->ready)
            ? paint->arm_fx_mode : (uint8_t)HC_FP_ARM_FX_NONE;
        int16_t arm_dx = 0, arm_dy = 0;
        if (cur_arm_mode != HC_FP_ARM_FX_NONE)
            hc_saturn_viewmodels_get_offset(eye, &arm_dx, &arm_dy);
        const uint32_t arm_sig = (cur_arm_mode == HC_FP_ARM_FX_NONE) ? 0u :
            ((uint32_t)cur_arm_mode |
             ((uint32_t)paint->arm_fx_weapon << 3) |
             ((uint32_t)paint->arm_fx_pose << 7) |
             ((uint32_t)paint->arm_fx_recharge_q8 << 12) |
             (((paint->arm_fx_tick >> 2) & 0xFFu) << 20));
        const bool arm_offset_changed = (cur_arm_mode != HC_FP_ARM_FX_NONE) &&
            (arm_dx != plane.arm_dx[eye] || arm_dy != plane.arm_dy[eye] ||
             arm_dx != plane.visible_arm_dx[eye] || arm_dy != plane.visible_arm_dy[eye]);
        if (arm_sig != plane.arm_fx_sig[eye] || arm_offset_changed ||
            (cur_arm_mode == HC_FP_ARM_FX_NONE && plane.visible_arm_clips[eye].right >= 0)) {
            plane.arm_fx_sig[eye] = arm_sig;
            plane.arm_dx[eye] = arm_dx;
            plane.arm_dy[eye] = arm_dy;
            plane.arm_mode[eye] = cur_arm_mode;
            plane.arm_weapon[eye] = paint->arm_fx_weapon;
            plane.arm_pose[eye] = paint->arm_fx_pose;
            plane.arm_recharge_q8[eye] = paint->arm_fx_recharge_q8;
            plane.arm_tick[eye] = paint->arm_fx_tick;
            plane.arm_mask_key[eye] = (uint8_t)((paint->arm_fx_weapon << 4) | (paint->arm_fx_pose & 0x0Fu));
            jo_vdp1_window arm_clip = {.right = -1};
            if (cur_arm_mode != HC_FP_ARM_FX_NONE) {
                if (!hc_saturn_fp_arm_mask_bounds_offset(hud->fp_arm_mask, views, eye,
                                                         (HcWeaponId)paint->arm_fx_weapon,
                                                         (HcFpPose)paint->arm_fx_pose,
                                                         arm_dx, arm_dy, &arm_clip)) {
                    arm_clip.right = -1;
                }
            }
            plane.arm_clips[eye] = arm_clip;
            plane.arm_dirty |= (uint8_t)(1u << eye);
        }
        if (previous->waypoint != paint->waypoint || previous->waypoint_x != paint->waypoint_x ||
            previous->waypoint_y != paint->waypoint_y) {
            jo_vdp1_window *clip = &plane.waypoints[eye];
            *clip = (jo_vdp1_window){.right = -1};
            if (paint->waypoint) {
                const HcSaturnHudElement *element = &hud->elements[waypoint_element(paint->waypoint)];
                *clip = (jo_vdp1_window){.left = paint->waypoint_x, .top = paint->waypoint_y,
                    .right = paint->waypoint_x + element->width - 1, .bottom = paint->waypoint_y + element->height - 1};
                uint16_t *buffer = plane.waypoint_pixels[eye];
                memset(buffer, 0, element->width * element->height * sizeof(*buffer));
                const HudSurface surface = {&__jo_vdp1_windows[eye], *clip, buffer, element->width, true};
                paint_waypoint(paint, &surface);
            }
            plane.waypoint_dirty |= 1u << eye;
        }
        hc_player_hud_waypoint[eye * 3] = paint->waypoint;
        hc_player_hud_waypoint[eye * 3 + 1] = (uint16_t)paint->waypoint_x;
        hc_player_hud_waypoint[eye * 3 + 2] = (uint16_t)paint->waypoint_y;
        if (radar_raw && !radar) {
            /* Retain last-painted radar blips while deferred so next frame catches up cleanly. */
            const uint8_t saved_count = previous->blip_count;
            HcSaturnHudBlip saved_blips[HC_ACTORS + HC_CTF_TEAMS];
            if (saved_count) memcpy(saved_blips, previous->blips, saved_count * sizeof(saved_blips[0]));
            *previous = *paint;
            previous->blip_count = saved_count;
            if (saved_count) memcpy(previous->blips, saved_blips, saved_count * sizeof(saved_blips[0]));
        } else {
            *previous = *paint;
        }
        hud_probe(paint, pixels);
    }
    int16_t rgb[HC_HUMANS][3];
    const unsigned mask=flash_colors(hud,views,rgb);
    saved = __jo_core_disable_interrupts();
    for (unsigned eye=0;eye<views;++eye)
        for (unsigned c=0;c<3;++c) plane.flash_rgb[eye][c]=rgb[eye][c];
    plane.flash_active=(uint8_t)mask;
    plane.pending_tag = scene_tag;
    __jo_core_restore_interrupts(saved);
    return HC_OK;
}
#else
static HcStatus paint_hud(void *context, const jo_vdp1_window *window) {
    const HcSaturnHudPaint *paint = context;
    HudSurface surface = {window, *window, (volatile uint16_t *)JO_VDP1_FB + 512u * window->top + window->left, 512, false};
    const unsigned grenades = paint->alive && paint->grenade < HC_GRENADES ? paint_grenades(paint,&surface) : 0;
    const unsigned battery = paint_battery(paint, &surface);
    unsigned arm_px = 0u;
    if (paint->arm_mask && paint->arm_fx_mode != HC_FP_ARM_FX_NONE) {
        arm_px = hc_saturn_fp_arm_mask_paint(paint->arm_mask, (volatile uint16_t *)JO_VDP1_FB, 512u,
                                             window, paint->views ? paint->views : 1u,
                                             (HcWeaponId)paint->arm_fx_weapon, (HcFpPose)paint->arm_fx_pose,
                                             (HcSaturnFpArmFxMode)paint->arm_fx_mode,
                                             paint->arm_fx_recharge_q8, paint->arm_fx_tick);
    }
    hud_probe(paint, paint_vitals(paint,&surface) + paint_radar(paint,&surface) + paint_waypoint(paint,&surface) + grenades + battery + arm_px);
    return HC_OK;
}
#endif

static uint32_t magnitude(int32_t value) { return value < 0 ? 0u - (uint32_t)value : (uint32_t)value; }

static int32_t div64_s32(int64_t num, int64_t den) {
    if (den <= 0) return 0;
    uint64_t anum = num < 0 ? (uint64_t)(-num) : (uint64_t)num;
    uint64_t aden = (uint64_t)den;
    while ((anum | aden) > UINT32_MAX) {
        anum >>= 4;
        aden >>= 4;
    }
    if (!aden) return 0;
    const uint32_t q = (uint32_t)anum / (uint32_t)aden;
    return num < 0 ? -(int32_t)q : (int32_t)q;
}

static uint32_t scale_255(int32_t value, int32_t max_value) {
    if (value <= 0 || max_value <= 0) return 0u;
    uint32_t v = (uint32_t)value;
    uint32_t m = (uint32_t)max_value;
    while (v > (UINT32_MAX / 255u) && m > 1u) {
        v >>= 1;
        m >>= 1;
    }
#ifdef __sh__
    const uint32_t num = v * 255u;
    if (num <= (uint32_t)INT32_MAX && m <= (uint32_t)INT32_MAX)
        return (uint32_t)jo_int_div((int)num, (int)m);
#endif
    return (v * 255u) / m;
}

static void set_screen_flash(HcSaturnPlayerHud *hud, unsigned eye, uint8_t ticks,
                             int8_t r, int8_t g, int8_t b) {
    if (eye >= HC_HUMANS) return;
    hud->screen_flash_ticks[eye] = ticks;
    hud->screen_flash_max[eye] = ticks;
    hud->screen_flash_rgb[eye][0] = r;
    hud->screen_flash_rgb[eye][1] = g;
    hud->screen_flash_rgb[eye][2] = b;
}

void hc_saturn_player_hud_observe(HcSaturnPlayerHud *hud, const HcMatch *match, const HcMatchEvents *events) {
    if (!hud || !match) return;
    const bool tick_advanced = match->tick != hud->last_tick;
    hud->last_tick = match->tick;
    if (tick_advanced) {
        for (unsigned eye = 0; eye < HC_HUMANS; ++eye) {
            if (hud->hit_flash_ticks[eye]) --hud->hit_flash_ticks[eye];
            if (hud->screen_flash_ticks[eye]) --hud->screen_flash_ticks[eye];
            if (hud->arm_deplete_ticks[eye]) --hud->arm_deplete_ticks[eye];
            if (hud->arm_recharge_ticks[eye]) --hud->arm_recharge_ticks[eye];
            for (unsigned q = 0; q < 4u; ++q) {
                if (hud->damage_dir_ticks[eye][q]) --hud->damage_dir_ticks[eye][q];
            }
            const HcMatchActor *a = &match->actors[eye];
            if (a->kind == HC_HUMAN && a->alive) {
                const uint8_t zero = a->shields <= 0 ? 1u : 0u;
                if (hud->prev_shields_zero[eye] && !zero) {
                    hud->arm_recharge_ticks[eye] = 14u;
                    hud->arm_deplete_ticks[eye] = 0u;
                    if (hud->screen_flash_ticks[eye] == 0u)
                        set_screen_flash(hud, eye, 10u, 16, 64, 96);
                }
                hud->prev_shields_zero[eye] = zero;
            } else {
                hud->prev_shields_zero[eye] = 0u;
                hud->arm_deplete_ticks[eye] = 0u;
                hud->arm_recharge_ticks[eye] = 0u;
            }
        }
    }
    if (!events || !events->items) return;
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *ev = &events->items[i];
        if (ev->kind == HC_MATCH_DAMAGED && ev->target < HC_HUMANS &&
            match->actors[ev->target].kind == HC_HUMAN) {
            const unsigned eye = ev->target;
            const HcMatchActor *victim = &match->actors[eye];
            hud->hit_flash_ticks[eye] = 18u;
            if (ev->actor < HC_ACTORS && ev->actor != eye) {
                const HcMatchActor *attacker = &match->actors[ev->actor];
                const int64_t dx = (int64_t)attacker->position.x - victim->position.x;
                const int64_t dy = (int64_t)attacker->position.y - victim->position.y;
                const int32_t cy = jo_cos_angle((jo_angle)victim->yaw);
                const int32_t sy = jo_sin_angle((jo_angle)victim->yaw);
                const int64_t front = (dx * cy + dy * sy) / 65536;
                const int64_t right = (dx * sy - dy * cy) / 65536;
                const uint64_t af = front < 0 ? (uint64_t)(-front) : (uint64_t)front;
                const uint64_t ar = right < 0 ? (uint64_t)(-right) : (uint64_t)right;
                const unsigned q = af >= ar ? (front >= 0 ? 0u : 2u) : (right >= 0 ? 1u : 3u);
                hud->damage_dir_ticks[eye][q] = 24u;
            } else {
                for (unsigned q = 0; q < 4u; ++q) hud->damage_dir_ticks[eye][q] = 16u;
            }
            if (ev->damage_flags & HC_MATCH_SHIELD_DEPLETED) {
                hud->arm_deplete_ticks[eye] = 24u;
                hud->arm_recharge_ticks[eye] = 0u;
                set_screen_flash(hud, eye, 14u, 118, -40, -40);
            } else if (ev->damage_flags & HC_MATCH_SHIELD_HIT) {
                hud->arm_recharge_ticks[eye] = 0u;
                set_screen_flash(hud, eye, 10u, 84, 18, -32);
            } else {
                set_screen_flash(hud, eye, 12u, 112, -48, -48);
            }
        } else if (ev->kind == HC_MATCH_TELEPORTED && ev->actor < HC_HUMANS &&
                   match->actors[ev->actor].kind == HC_HUMAN) {
            set_screen_flash(hud, ev->actor, 12u, 48, 88, 112);
        } else if (ev->kind == HC_MATCH_POWERUP_PICKUP && ev->actor < HC_HUMANS &&
                   match->actors[ev->actor].kind == HC_HUMAN) {
            if (ev->pickup_kind == HC_PICKUP_OVERSHIELD)
                set_screen_flash(hud, ev->actor, 14u, 16, 84, 112);
            else if (ev->pickup_kind == HC_PICKUP_HEALTH)
                set_screen_flash(hud, ev->actor, 10u, 20, 72, 36);
            else if (ev->pickup_kind == HC_PICKUP_CAMO)
                set_screen_flash(hud, ev->actor, 12u, 16, 44, 96);
        } else if (ev->kind == HC_MATCH_SPAWNED && ev->actor < HC_HUMANS) {
            const unsigned eye = ev->actor;
            hud->hit_flash_ticks[eye] = 0u;
            hud->screen_flash_ticks[eye] = 0u;
            hud->prev_shields_zero[eye] = 0u;
            hud->arm_deplete_ticks[eye] = 0u;
            hud->arm_recharge_ticks[eye] = 0u;
            hud->shield_trail[eye] = 255u;
            for (unsigned q = 0; q < 4u; ++q) hud->damage_dir_ticks[eye][q] = 0u;
        }
    }
}

static void stage_waypoint(HcSaturnHudPaint *paint, const HcSaturnPlayerHud *hud, const HcMatch *match) {
    enum { ON_SCREEN, OFF_SCREEN, OCCLUDED };
    const HcMatchActor *actor = &match->actors[paint->eye];
    if (!hud->objective_hud) return;
    const HcMatchVariant mode = hud_resolved_variant(&match->config);
    HcCollisionPoint target;
    unsigned shape = WAYPOINT_HOME;
    bool red = false, tracking_carrier = false;
    if (mode == HC_MODE_KOTH) {
        if (hc_match_in_hill(&match->config, actor->position)) return;
        target = match->config.hill_position;
        shape = WAYPOINT_CROWN;
    } else if (mode == HC_MODE_ODDBALL || (mode == HC_MODE_CTF && actor->team < HC_CTF_TEAMS)) {
        const HcMatchFlag *item = &match->flags[mode == HC_MODE_ODDBALL ? 0 : actor->team ^ 1u];
        if (item->state == HC_FLAG_CARRIED && item->carrier == paint->eye) {
            if (mode == HC_MODE_ODDBALL) return;
            target = match->flags[actor->team].base;
            red = actor->team == 0;
        } else {
            target = item->position;
            tracking_carrier = item->state == HC_FLAG_CARRIED;
            shape = mode == HC_MODE_CTF ? WAYPOINT_FLAG : WAYPOINT_BALL;
            red = mode == HC_MODE_CTF ? actor->team != 0 : tracking_carrier;
            if (tracking_carrier && hc_match_camera(match, item->carrier, &target) != HC_OK) return;
        }
    } else return;
    if (!tracking_carrier && target.z <= INT32_MAX - 16384) target.z += 16384;
    /* Match the world billboard's handedness and the current eye's actual
       camera transform, including split-screen and mounted viewpoints. */
    jo_fixed matrix[12];
    jo_3d_get_matrix(matrix);
    int64_t projected[3];
    for (unsigned i = 0; i < 3; ++i)
        projected[i] = ((int64_t)target.x * matrix[i] - (int64_t)target.z * matrix[3+i] +
                        (int64_t)target.y * matrix[6+i] + (int64_t)matrix[9+i] * 4096) >> 16;
    const int64_t front = projected[2];
    const jo_vdp1_window *window = &__jo_vdp1_windows[paint->eye];
    const int h = (window->right - window->left - WAYPOINT_EDGE) / 2;
    const int v = (window->bottom - window->top - WAYPOINT_EDGE) / 2;
    const int focal = jo_3d_get_projection_distance() >> 16;
    if (h <= 0 || v <= 0 || focal <= 0) return;
    int64_t sx = projected[0] * focal, sy_screen = projected[1] * focal;
    unsigned state = OFF_SCREEN;
    if (front > 0 && sx > -h * front && sx < h * front && sy_screen > -v * front && sy_screen < v * front) {
        sx = div64_s32(sx, front);
        sy_screen = div64_s32(sy_screen, front);
        state = ON_SCREEN;
        if (match->config.collision && match->config.collision_scratch) {
            HcCollisionPoint origin;
            if (hc_match_camera(match, paint->eye, &origin) != HC_OK) return;
            HcSweepHit hit;
            HcStatus status = hc_collision_sweep(match->config.collision, origin, target,
                (HcSweepBody){0,0}, match->config.collision_scratch, &hit);
            if (status != HC_OK || (hit.hit && hit.fraction < HC_SWEEP_ONE)) state = OCCLUDED;
        }
    } else {
        if (front <= 0 && !sx) sx = h;
        const uint64_t ax = sx < 0 ? (uint64_t)-sx : (uint64_t)sx;
        const uint64_t ay = sy_screen < 0 ? (uint64_t)-sy_screen : (uint64_t)sy_screen;
        if (!(ax | ay)) return;
        if (ax * v >= ay * h) {
            sy_screen = div64_s32(sy_screen * h, (int64_t)ax);
            sx = sx < 0 ? -h : h;
        } else {
            sx = div64_s32(sx * v, (int64_t)ay);
            sy_screen = sy_screen < 0 ? -v : v;
        }
    }
    /* Keep the on-screen waypoint clear of the objective in the carrier's hand. */
    if (tracking_carrier && state == ON_SCREEN) return;
    if (hud->elements[WAYPOINT_FIRST].maximum_color) {
        /* Version four stores four shapes and shares the two other states.
           The high bit selects the matching red tint from the original HUD. */
        if (state == OFF_SCREEN) shape = WAYPOINT_OFF;
        if (state == OCCLUDED) shape = WAYPOINT_BLOCKED;
        paint->waypoint = (uint8_t)(shape | (red ? WAYPOINT_RED : 0));
    } else {
        paint->waypoint = (shape == WAYPOINT_FLAG ? WAYPOINT_STATES : 0) + state + 1u;
    }
    const HcSaturnHudElement *element = &hud->elements[waypoint_element(paint->waypoint)];
    paint->waypoint_x = (int16_t)(window->center_x + sx - element->width / 2);
    paint->waypoint_y = (int16_t)(window->center_y + sy_screen - element->height / 2);
#ifdef HC_RENDER_PROBE_COMBINED
    /* Reserve the top score strip independently for each viewport. Keep
       the projected bearing and only move icons that cross the strip. */
    const int start = window->left + (window->right - window->left + 1 - LIVE_WIDTH) / 2;
    if (paint->waypoint_x < start + LIVE_WIDTH && paint->waypoint_x + element->width > start &&
        paint->waypoint_y <= window->top + LIVE_HEIGHT)
        paint->waypoint_y = (int16_t)(window->top + LIVE_HEIGHT + 1);
#endif
}

static void add_blip_dir(HcSaturnHudPaint *paint, const HcSaturnPlayerHud *hud, const HcMatchActor *viewer,
                         int32_t forward_x, int32_t forward_y, HcCollisionPoint point, uint32_t color) {
    const int64_t dx = (int64_t)point.x - viewer->position.x;
    const int64_t dy = (int64_t)point.y - viewer->position.y;
    const int64_t range = hud->sensor_range;
    if (dx <= -range || dx >= range || dy <= -range || dy >= range || dx*dx + dy*dy >= range*range) return;
    const int32_t side = (int32_t)((dx*forward_y - dy*forward_x) >> 16);
    const int32_t front = (int32_t)((dx*forward_x + dy*forward_y) >> 16);
    const HcSaturnHudElement *blip = &hud->elements[SENSOR_BLIP];
#ifdef __sh__
    const int32_t sx = jo_int_div(side * hud->sensor_radius, (int32_t)range);
    const int32_t sy = jo_int_div(front * hud->sensor_radius, (int32_t)range);
#else
    const int32_t sx = (side * hud->sensor_radius) / (int32_t)range;
    const int32_t sy = (front * hud->sensor_radius) / (int32_t)range;
#endif
    paint->blips[paint->blip_count++] = (HcSaturnHudBlip){
        (int16_t)(hud->sensor_x + sx - blip->width / 2),
        (int16_t)(hud->sensor_y - sy - blip->height / 2), color
    };
}

HcStatus hc_saturn_player_hud_stage(HcSaturnPlayerHud *hud, const HcMatch *match, unsigned eye) {
    if (!hud || !hud->sensor_range || !match || !match->config.rules || eye >= HC_HUMANS ||
        match->actors[eye].kind != HC_HUMAN || __jo_vdp1_current_window != (int)eye)
        return HC_INVALID_ARGUMENT;
    const HcMatchActor *actor = &match->actors[eye];
    const HcMatchBipedRules *biped = &match->config.rules->biped;
    if (biped->vitality <= 0 || biped->shields <= 0) return HC_INTEGRITY;
    const uint32_t health = scale_255(actor->vitality, biped->vitality);
    uint32_t shields = scale_255(actor->shields, biped->shields);
    if (actor->shields > biped->shields && shields < 256u) shields = 256u;
    const uint16_t cur_shields = shields > 5u * 255u ? (uint16_t)(5u * 255u) : (uint16_t)shields;
    const uint8_t cur_health = health > 255u ? 255u : (uint8_t)health;
    HcSaturnHudPaint *paint = &hud->eyes[eye];
    const uint16_t prev_shields = paint->alive ? paint->shields : cur_shields;
    if (!actor->alive) {
        hud->shield_trail[eye] = 0u;
        hud->hit_flash_ticks[eye] = 0u;
    } else {
        if (cur_shields < prev_shields) {
            if (hud->shield_trail[eye] < prev_shields) hud->shield_trail[eye] = prev_shields;
            if (hud->hit_flash_ticks[eye] < 18u) hud->hit_flash_ticks[eye] = 18u;
        }
        if (hud->shield_trail[eye] < cur_shields) {
            hud->shield_trail[eye] = cur_shields;
        } else if (hud->shield_trail[eye] > cur_shields) {
            const uint16_t diff = (uint16_t)(hud->shield_trail[eye] - cur_shields);
            const uint16_t step = diff > 32u ? (uint16_t)(diff / 6u) : (diff > 4u ? 4u : diff);
            hud->shield_trail[eye] = (uint16_t)(hud->shield_trail[eye] - step);
        }
    }
    uint8_t dir_mask = 0u;
    if (actor->alive) {
        for (unsigned q = 0; q < 4u; ++q) {
            if (hud->damage_dir_ticks[eye][q] > 0u) dir_mask |= hud_bit[q];
        }
    }
    const bool low_shield = actor->alive && cur_shields < 64u;
    uint8_t arm_mode = (uint8_t)HC_FP_ARM_FX_NONE;
    uint8_t arm_wep = 0u, arm_pose = (uint8_t)HC_FP_IDLE, arm_rech_q8 = 0u;
    if (actor->alive && hud->fp_arm_mask && hud->fp_arm_mask->ready &&
        !hud->fp_hidden[eye] && actor->zoom_level == 0u) {
        if (hud->fp_pose_set[eye]) {
            arm_wep = hud->fp_weapon[eye];
            arm_pose = hud->fp_pose[eye];
        } else if (actor->active_weapon < 2u && actor->weapons[actor->active_weapon].id < HC_WEAPONS) {
            arm_wep = actor->weapons[actor->active_weapon].id;
            arm_pose = (uint8_t)HC_FP_IDLE;
        }
        if (hud->arm_deplete_ticks[eye] > 0u || cur_shields == 0u) {
            arm_mode = (uint8_t)HC_FP_ARM_FX_SHIELD_DEPLETED;
        } else if (hud->hit_flash_ticks[eye] > 0u) {
            arm_mode = (uint8_t)HC_FP_ARM_FX_SHIELD_HIT;
        } else if (hud->arm_recharge_ticks[eye] > 0u) {
            arm_mode = (uint8_t)HC_FP_ARM_FX_SHIELD_RECHARGE;
            const unsigned elapsed = 14u - hud->arm_recharge_ticks[eye];
            arm_rech_q8 = (uint8_t)((elapsed * 255u) / 14u);
        } else if (actor->overshield_ticks > 0u || cur_shields > 255u) {
            arm_mode = (uint8_t)HC_FP_ARM_FX_OVERSHIELD;
        }
    }
    *paint = (HcSaturnHudPaint){
        .elements = hud->elements, .arm_mask = hud->fp_arm_mask,
        .arm_fx_tick = match->tick,
        .alive = actor->alive, .eye = (uint8_t)eye,
        .health = cur_health,
        .shields = cur_shields, .shield_trail = hud->shield_trail[eye],
        .grenade = HC_GRENADES,
        .hit_flash_ticks = hud->hit_flash_ticks[eye],
        .flash_phase = low_shield ? (uint8_t)((match->tick >> 2) & 1u) : 0u,
        .damage_dir_mask = dir_mask,
        .arm_fx_mode = arm_mode, .arm_fx_weapon = arm_wep,
        .arm_fx_pose = arm_pose, .arm_fx_recharge_q8 = arm_rech_q8,
        .views = hud->views ? hud->views : 1u,
    };
    const bool carrying = hc_saturn_objective_carrier(match, eye);
    if (actor->alive && !carrying && actor->active_weapon < 2u) {
        const HcMatchWeapon *w = &actor->weapons[actor->active_weapon];
        if (w->id < HC_WEAPONS && match->config.rules->weapons[w->id].ammo_kind == HC_WEAP_AMMO_BATTERY) {
            const uint32_t one = UINT32_C(1) << 24;
            const uint32_t rem = w->age >= one ? 0u : (one - w->age);
            const unsigned pct = (unsigned)(((uint64_t)rem * 100u + (one >> 1)) >> 24);
            const unsigned heat = w->heat >= one ? 255u : (unsigned)(((uint64_t)w->heat * 255u + (one >> 1)) >> 24);
            uint8_t flags = 0u;
            if (w->overheated) {
                flags |= BATTERY_FLAG_OVERHEATED;
                if ((match->tick & 4u) != 0u) flags |= BATTERY_FLAG_FLASH_ON;
            }
            if (heat >= 204u) flags |= BATTERY_FLAG_HIGH_HEAT;
            paint->battery_weapon = 1u;
            paint->battery_pct = pct > 100u ? 100u : (uint8_t)pct;
            paint->weapon_heat = (uint8_t)heat;
            paint->battery_flags = flags;
        }
    }
    if (!actor->alive) {
        hud->grenade_flash_start[eye] = 0;
#ifdef HC_RENDER_PROBE_COMBINED
        return HC_OK;
#else
        return hc_saturn_scene_paint(paint_hud,paint,0);
#endif
    }
    if (!carrying && hud->grenade_hud && actor->selected_grenade < HC_GRENADES && match->config.rules->tick_hz) {
        paint->grenade = actor->selected_grenade;
        const unsigned count = actor->grenades[paint->grenade];
        paint->grenades = count > 9 ? 9 : (uint8_t)count;
        if (count != 1u) {
            hud->grenade_flash_start[eye] = 0;
        } else {
            if (!hud->grenade_flash_start[eye]) hud->grenade_flash_start[eye] = match->tick + 1;
            const uint32_t age = match->tick - (hud->grenade_flash_start[eye] - 1);
            paint->grenade_flash_age = (uint16_t)((age * 30u / match->config.rules->tick_hz) % 90u);
        }
    }
    const HcSaturnHudElement *blip_elem = &hud->elements[SENSOR_BLIP];
    paint->blips[paint->blip_count++] = (HcSaturnHudBlip){
        (int16_t)(hud->sensor_x - blip_elem->width / 2),
        (int16_t)(hud->sensor_y - blip_elem->height / 2),
        0xff8000u
    };
    const int32_t forward_x = jo_cos_angle((jo_angle)actor->yaw);
    const int32_t forward_y = jo_sin_angle((jo_angle)actor->yaw);
    const bool team_mode = hud_is_team_variant(&match->config);
    const bool ctf_mode = hud_resolved_variant(&match->config) == HC_MODE_CTF;
    const int64_t elev_threshold = (int64_t)biped->height[0] * 2;
    for (unsigned slot = 0; slot < HC_ACTORS; ++slot) {
        const HcMatchActor *other = &match->actors[slot];
        if (slot == eye || !other->alive || other->kind == HC_EMPTY || other->stance ||
            (uint64_t)magnitude(other->velocity.x) + magnitude(other->velocity.y) < hud->sensor_velocity)
            continue;
        const bool ally = team_mode && other->team == actor->team;
        int64_t dz = (int64_t)other->position.z - actor->position.z;
        if (dz < 0) dz = -dz;
        const bool diff_level = dz > elev_threshold;
        const uint32_t blip_color = ally
            ? (diff_level ? UINT32_C(0x909000) : UINT32_C(0xffff00))
            : (diff_level ? UINT32_C(0x901818) : UINT32_C(0xff0000));
        add_blip_dir(paint, hud, actor, forward_x, forward_y, other->position, blip_color);
    }
    if (ctf_mode && !hud->objective_hud) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team)
            add_blip_dir(paint, hud, actor, forward_x, forward_y, match->flags[team].position, 0x8080ff);
    }
    stage_waypoint(paint, hud, match);
#ifdef HC_RENDER_PROBE_COMBINED
    return HC_OK;
#else
    return hc_saturn_scene_paint(paint_hud,paint,0);
#endif
}

bool hc_saturn_player_hud_battery(const HcSaturnPlayerHud *hud, unsigned eye,
                                  uint8_t *battery_pct, uint8_t *heat_u8, bool *overheated) {
    if (!hud || eye >= HC_HUMANS || !hud->eyes[eye].battery_weapon) return false;
    const HcSaturnHudPaint *paint = &hud->eyes[eye];
    if (battery_pct) *battery_pct = paint->battery_pct;
    if (heat_u8) *heat_u8 = paint->weapon_heat;
    if (overheated) *overheated = (paint->battery_flags & BATTERY_FLAG_OVERHEATED) != 0u;
    return true;
}

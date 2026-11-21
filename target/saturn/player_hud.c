#include "player_hud.h"
#include "disc_io.h"
#include "scene_transaction.h"

#include <string.h>

enum { HEADER_BYTES = 12, LAYOUT_BYTES = 16, ELEMENT_BYTES = 40, LAYOUT_COUNT = 4,
       ANCHOR_LEFT = 0, ANCHOR_RIGHT = 1, ANCHOR_BOTTOM = 2, ANCHOR_DYNAMIC = 3 };
enum { SHIELD_METER, SHIELD_FRAME, HEALTH_METER, SENSOR_BACK, SENSOR_FRONT, SENSOR_BLIP,
       GRENADE_FIRST, GRENADE_LAYERS = 4, GRENADE_DIGIT_FIRST = GRENADE_FIRST + HC_GRENADES * GRENADE_LAYERS,
       WAYPOINT_FIRST = GRENADE_DIGIT_FIRST + 10, WAYPOINT_STATES = 3, WAYPOINT_EDGE = 17 };

volatile uint32_t hc_player_hud_probe[HC_HUMANS * 4];

#ifdef HC_RENDER_PROBE_COMBINED
enum { HUD_REGIONS = 3, HUD_PIXELS = 5376, HUD_TINT_RATIO = 10,
       SCORE_WIDTH = 214, SCORE_HEIGHT = 56, SCORE_TEXT_RUNS = 6 + 4 * HC_ACTORS };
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
    uint8_t count;
} ScoreList;

typedef struct {
    HudRegion regions[HC_HUMANS][HUD_REGIONS];
    HcSaturnHudPaint painted[HC_HUMANS];
    uint16_t pixels[HUD_PIXELS];
    uint16_t waypoint_pixels[HC_HUMANS][WAYPOINT_EDGE * WAYPOINT_EDGE];
    jo_vdp1_window waypoints[HC_HUMANS], visible_waypoints[HC_HUMANS];
    ScoreList score[HC_HUMANS];
    uint8_t score_coverage[HC_HUMANS][SCORE_HEIGHT][(SCORE_WIDTH + 7) / 8];
    jo_vdp1_window scores[HC_HUMANS], visible_scores[HC_HUMANS];
    uint32_t score_seconds[HC_HUMANS], score_revision[HC_HUMANS];
    uint16_t drawn[HC_HUMANS][HUD_REGIONS];
    volatile uint8_t dirty[HC_HUMANS], waypoint_dirty, score_dirty;
    volatile uint32_t pending_tag;
    bool visible, callback_added;
} HudPlane;

static HudPlane plane;
volatile uint32_t hc_player_hud_publish[3];
volatile uint32_t hc_player_hud_waypoint[HC_HUMANS * 3];
volatile uint32_t hc_player_hud_score_probe[HC_HUMANS];

/* Jo's shadow register path also applies the priority after the VBlank. */
void __jo_vdp2_set_priority(jo_scroll_screen screen, unsigned short priority);

static void copy_region(const jo_vdp1_window *clip, const uint16_t *source, bool transparent) {
    if (clip->right < clip->left || clip->bottom < clip->top) return;
    const unsigned width = clip->right - clip->left + 1;
    volatile uint16_t *target = (volatile uint16_t *)JO_VDP2_VRAM_A0 +
        (unsigned)clip->top * JO_VDP2_WIDTH + clip->left;
    for (int y = clip->top; y <= clip->bottom; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const uint16_t color = source ? source[x] : 0;
            if (color || !transparent) target[x] = color;
        }
        if (source) source += width;
        target += JO_VDP2_WIDTH;
    }
}

typedef struct {
    volatile uint16_t *target;
    unsigned eye;
} ScoreDestination;

static void score_pixel(void *context, int x, int y, uint16_t color, unsigned alpha) {
    ScoreDestination *destination = context;
    if ((unsigned)x >= SCORE_WIDTH || (unsigned)y >= SCORE_HEIGHT) return;
    const unsigned r = ((color & 31u) * alpha + 127u) / 255u;
    const unsigned g = ((color >> 5 & 31u) * alpha + 127u) / 255u;
    const unsigned b = ((color >> 10 & 31u) * alpha + 127u) / 255u;
    destination->target[(unsigned)y * JO_VDP2_WIDTH + x] = JO_COLOR_SATURN_RGB(r,g,b);
    plane.score_coverage[destination->eye][y][(unsigned)x / 8] |= 1u << (x & 7);
}

static void copy_score(const jo_vdp1_window *clip, unsigned eye, bool clear) {
    if (clip->right < clip->left) return;
    volatile uint16_t *target = (volatile uint16_t *)JO_VDP2_VRAM_A0 + (unsigned)clip->top * JO_VDP2_WIDTH + clip->left;
    if (clear) {
        for (unsigned row = 0; row < SCORE_HEIGHT; ++row) {
            uint8_t *coverage = plane.score_coverage[eye][row];
            for (unsigned group = 0; group < (SCORE_WIDTH + 7) / 8; ++group) {
                const unsigned mask = coverage[group];
                if (!mask) continue;
                coverage[group] = 0;
                for (unsigned bit = 0; bit < 8; ++bit)
                    if (mask & (1u << bit)) target[row * JO_VDP2_WIDTH + group * 8 + bit] = 0;
            }
        }
        return;
    }
    const ScoreList *score = &plane.score[eye];
    ScoreDestination destination = {target, eye};
    for (unsigned i = 0; i < score->count; ++i) {
        const ScoreRun *run = &score->runs[i];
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

static void publish_plane(void) {
    if (!plane.visible) return;
    /* Jo's screen-ratio helper also disables transparent texels. Keep
       color calculation enabled and restore the transparent RGB code. */
    JO_VDP2_BGON = JO_NBG1_SCREEN;
    uint32_t tag = plane.pending_tag;
    if (!tag || hc_render_published_tag < tag) return;
    for (unsigned eye = 0; eye < HC_HUMANS; ++eye) {
        const bool waypoint_changed = (plane.waypoint_dirty & (1u << eye)) != 0;
        const bool score_changed = (plane.score_dirty & (1u << eye)) != 0;
        if (waypoint_changed && plane.visible_waypoints[eye].right >= 0) {
            copy_region(&plane.visible_waypoints[eye], NULL, false);
            restore_hud_overlap(&plane.visible_waypoints[eye], eye);
        }
        if (score_changed && plane.visible_scores[eye].right >= 0) {
            copy_score(&plane.visible_scores[eye], eye, true);
            restore_hud_overlap(&plane.visible_scores[eye], eye);
        }
        const bool region_changed = plane.dirty[eye] != 0;
        for (unsigned i = 0; i < HUD_REGIONS; ++i) {
            if (!(plane.dirty[eye] & (1u << i))) continue;
            const HudRegion *region = &plane.regions[eye][i];
            copy_region(&region->clip, &plane.pixels[region->offset], false);
            ++hc_player_hud_publish[1];
        }
        plane.dirty[eye] = 0;
        if (waypoint_changed || ((region_changed || score_changed) && plane.waypoints[eye].right >= 0)) {
            copy_region(&plane.waypoints[eye], plane.waypoint_pixels[eye], true);
            plane.visible_waypoints[eye] = plane.waypoints[eye];
        }
        if (score_changed || ((region_changed || waypoint_changed) && plane.scores[eye].right >= 0)) {
            copy_score(&plane.scores[eye], eye, false);
            plane.visible_scores[eye] = plane.scores[eye];
        }
    }
    plane.waypoint_dirty = 0;
    plane.score_dirty = 0;
    hc_player_hud_publish[0] = tag;
    plane.pending_tag = 0;
}

void hc_saturn_player_hud_hide(void) {
    if (!plane.visible) return;
    unsigned saved = __jo_core_disable_interrupts();
    plane.pending_tag = 0;
    plane.visible = false;
    __jo_core_restore_interrupts(saved);
    jo_disable_all_screens_transparency();
    __jo_vdp2_set_priority(JO_NBG1_SCREEN, 3);
    __jo_vdp2_set_priority(JO_NBG0_SCREEN, 7);
    jo_set_displayed_screens(JO_NBG0_SCREEN | JO_SPRITE_SCREEN);
}
#endif

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p) << 16 | u16(p + 2); }

static HcStatus open_bank(HcSaturnPlayerHud *out, const uint8_t *data, size_t bytes, unsigned layout_index) {
    if (bytes < HEADER_BYTES || memcmp(data, "HCPU", 4) ||
        u16(data + 6) != LAYOUT_COUNT || u32(data + 8) != bytes) return HC_INTEGRITY;
    const unsigned version = u16(data + 4);
    if (version < 1 || version > 3) return HC_INTEGRITY;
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
    next.objective_hud = version == 3;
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
                          element.height > WAYPOINT_EDGE || !element.minimum_color)) ||
            (i == HEALTH_METER && element.low_cutoff >= element.high_cutoff)) return HC_INTEGRITY;
        element.samples = data + offset;
        next.elements[i] = element;
    }
    *out = next;
    return HC_OK;
}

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
    return open_bank(out, storage.data, storage.used, 2u * edition + views - 1u);
}

static unsigned channel(uint32_t color, unsigned shift) { return color >> shift & 255u; }

static uint32_t color_lerp(uint32_t a, uint32_t b, unsigned t) {
    uint32_t color = 0;
    for (unsigned shift = 0; shift < 32; shift += 8)
        color |= ((channel(a, shift) * (255u - t) + channel(b, shift) * t + 127u) / 255u) << shift;
    return color;
}

static unsigned blend(unsigned old, unsigned value, unsigned alpha) {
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

static unsigned paint_sprite(const HcSaturnHudElement *element, const HudSurface *surface,
                             int x, int y, uint32_t color, unsigned alpha,
                             unsigned threshold, unsigned gradient, bool meter) {
    const jo_vdp1_window *window = &surface->clip;
    const int left = x > window->left ? x : window->left;
    const int top = y > window->top ? y : window->top;
    const int right = x + element->width < window->right + 1 ? x + element->width : window->right + 1;
    const int bottom = y + element->height < window->bottom + 1 ? y + element->height : window->bottom + 1;
    if (left >= right || top >= bottom) return 0;
    unsigned drawn = 0;
    const unsigned tint_r = channel(color,16), tint_g = channel(color,8), tint_b = channel(color,0);
    for (int row = top; row < bottom; ++row) {
        const uint8_t *sample = element->samples + (2u * element->width * (row - y) + 2u * (left - x));
        volatile uint16_t *pixel = surface->pixels + surface->stride * (row - window->top) + left - window->left;
        for (int col = left; col < right; ++col, sample += 2, ++pixel) {
            unsigned coverage = ((unsigned)sample[1] * alpha + 127u) / 255u;
            if (!coverage) continue;
            unsigned r = tint_r, g = tint_g, b = tint_b;
            if (meter) {
                if (sample[0] > threshold) {
                    coverage = (coverage * channel(element->empty_color,24) + 127u) / 255u;
                    if (!coverage) continue;
                    r = channel(element->empty_color,16);
                    g = channel(element->empty_color,8);
                    b = channel(element->empty_color,0);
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
            if (surface->plane && !old && coverage < 16) continue;
            const uint16_t rgb = 0x8000u | blend(old & 31u,r,coverage) |
                blend(old >> 5 & 31u,g,coverage) << 5 | blend(old >> 10 & 31u,b,coverage) << 10;
            if (rgb != old) {
                *pixel = rgb;
                ++drawn;
            }
        }
    }
    return drawn;
}

static unsigned anchored(const HcSaturnHudElement *element, const HudSurface *surface,
                         uint32_t color, unsigned alpha, unsigned threshold, bool gradient, bool meter) {
    const jo_vdp1_window *window = surface->bounds;
    int x = (element->anchor == ANCHOR_RIGHT ? window->right + 1 : window->left) + element->x;
    int y = (element->anchor == ANCHOR_BOTTOM ? window->bottom + 1 : window->top) + element->y;
    return paint_sprite(element, surface, x, y, color, alpha, threshold, gradient, meter);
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
    return anchored(base,surface,back,channel(back,24),0,false,false) +
        anchored(base+1,surface,frame,channel(frame,24),0,false,false) +
        anchored(digit,surface,text,channel(text,24),0,false,false) +
        anchored(icon,surface,icon->minimum_color,channel(icon->minimum_color,24),0,false,false);
}

static unsigned paint_vitals(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    const HcSaturnHudElement *e = paint->elements;
    const HcSaturnHudElement *shield = &e[SHIELD_METER], *health = &e[HEALTH_METER];
    unsigned pixels = 0;
    if (paint->alive) {
        unsigned current = paint->shields > 255u ? 255u : paint->shields;
        pixels += anchored(shield, surface, shield->minimum_color, shield->translucency,
                           meter_threshold(shield,current),true,true);
        /* Original stacked overcharge tints: red, green, yellow, violet. */
        static const uint32_t tint[] = {0xff0000, 0x00ff00, 0xffff00, 0x7f00ff};
        for (unsigned layer = 0, remaining = paint->shields - current;
             layer < sizeof(tint)/sizeof(*tint) && remaining; ++layer) {
            current = remaining > 255 ? 255u : remaining;
            pixels += anchored(shield,surface,tint[layer],shield->translucency,meter_threshold(shield,current),false,true);
            remaining -= current;
        }
        const uint32_t color = paint->health <= health->low_cutoff ? health->minimum_color :
            paint->health >= health->high_cutoff ? health->maximum_color : health->flash_color;
        pixels += anchored(health,surface,color,health->translucency,meter_threshold(health,paint->health),false,true);
    }
    return pixels + anchored(&e[SHIELD_FRAME],surface,e[SHIELD_FRAME].minimum_color,
                             channel(e[SHIELD_FRAME].minimum_color,24),0,false,false);
}

static unsigned paint_radar(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    const HcSaturnHudElement *e = paint->elements;
    const jo_vdp1_window *window = surface->bounds;
    unsigned pixels = 0;
    for (unsigned i = SENSOR_BACK; i <= SENSOR_FRONT; ++i)
        pixels += anchored(&e[i],surface,e[i].minimum_color,channel(e[i].minimum_color,24),0,false,false);
    for (unsigned i = 0; i < paint->blip_count; ++i) {
        const HcSaturnHudBlip *blip = &paint->blips[i];
        pixels += paint_sprite(&e[SENSOR_BLIP],surface,window->left + blip->x,
                               window->bottom + 1 + blip->y,blip->color,255,0,false,false);
    }
    return pixels;
}

static unsigned paint_waypoint(const HcSaturnHudPaint *paint, const HudSurface *surface) {
    if (!paint->waypoint) return 0;
    const HcSaturnHudElement *element = &paint->elements[WAYPOINT_FIRST + paint->waypoint - 1u];
    return paint_sprite(element, surface, paint->waypoint_x, paint->waypoint_y,
                        element->minimum_color, channel(element->minimum_color,24), 0, false, false);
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

static HcStatus open_plane(const HcSaturnPlayerHud *hud, unsigned views) {
    unsigned pixels = 0;
    for (unsigned eye = 0; eye < views; ++eye) {
        const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
        for (unsigned i = 0; i < HUD_REGIONS; ++i) {
            HudRegion *region = &plane.regions[eye][i];
            jo_vdp1_window clip = {.left = bounds->right, .top = bounds->bottom, .right = -1, .bottom = -1};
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
    memset(plane.score_coverage, 0, sizeof(plane.score_coverage));
    plane.waypoint_dirty = 0;
    plane.score_dirty = 0;
    for (unsigned eye = 0; eye < HC_HUMANS; ++eye) {
        plane.dirty[eye] = 0;
        plane.waypoints[eye].right = -1;
        plane.visible_waypoints[eye].right = -1;
        plane.scores[eye].right = -1;
        plane.visible_scores[eye].right = -1;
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
    score_text(list, SCORE_WIDTH - hc_saturn_menu_text_width(list->font, value), 2, value, 0xffffu);
}

static void update_score(const HcMatch *match, const HcSession *session, const HcSaturnMenuAssets *font,
                         unsigned eye, bool held) {
    jo_vdp1_window *clip = &plane.scores[eye];
    if (!held) {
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
    const bool teams = match->config.mode == HC_GAME_CTF;
    uint32_t revision = (uint32_t)match->team_score[0] * 65536u + match->team_score[1];
    uint8_t order[HC_ACTORS];
    unsigned count = 0;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *actor = &match->actors[i];
        if (actor->kind == HC_EMPTY) continue;
        revision = revision * 65599u + ((uint32_t)actor->score << 16 | actor->deaths);
        unsigned j = count++;
        while (j && match->actors[order[j - 1]].score < actor->score) {
            order[j] = order[j - 1];
            --j;
        }
        order[j] = i;
    }
    if (clip->right >= 0 && plane.score_seconds[eye] == limit_seconds && plane.score_revision[eye] == revision) return;
    const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
    const int left = bounds->left + (bounds->right - bounds->left + 1 - SCORE_WIDTH) / 2;
    const int top = bounds->top + (bounds->bottom - bounds->top + 1 - SCORE_HEIGHT) / 2;
    *clip = (jo_vdp1_window){.left = left, .top = top, .right = left + SCORE_WIDTH - 1,
                            .bottom = top + SCORE_HEIGHT - 1};
    plane.score_seconds[eye] = limit_seconds;
    plane.score_revision[eye] = revision;
    ScoreList *pixels = &plane.score[eye];
    pixels->count = 0;
    pixels->font = font;
    static const char *const bots[] = {"BOT 1", "BOT 2", "BOT 3", "BOT 4"};
    const uint16_t blue = JO_COLOR_SATURN_RGB(14,21,31), red = JO_COLOR_SATURN_RGB(31,12,13);
    score_text(pixels, 3, 2, teams ? "Capture the Flag" : "Slayer", 0xffffu);
    score_timer(pixels, limit_seconds);
    if (teams) {
        score_text(pixels, 3, 11, "Red Team", red);
        score_value(pixels, 49, 11, match->team_score[0], red);
        score_text(pixels, 87, 11, "Blue Team", blue);
        score_value(pixels, 135, 11, match->team_score[1], blue);
    } else {
        score_text(pixels, 18, 11, "Name", blue);
        score_text(pixels, 129, 11, "Kills", blue);
        score_text(pixels, 164, 11, "Deaths", blue);
    }
    for (unsigned rank = 0; rank < count; ++rank) {
        const unsigned slot = order[rank];
        const HcMatchActor *actor = &match->actors[slot];
        const unsigned port = slot < session->launch.options.roster.humans ? session->launch.human_port[slot] : HC_HUMANS;
        const char *name = port < HC_HUMANS ? session->menu.profiles[port].name : bots[slot];
        const uint16_t color = teams ? actor->team == 0 ? red : blue : slot == eye ? 0xffffu : blue;
        const int y = 20 + 9 * (int)rank;
        score_value(pixels, 3, y, rank + 1u, color);
        score_text(pixels, 18, y, name, color);
        score_value(pixels, 132, y, actor->score, color);
        score_value(pixels, 170, y, actor->deaths, color);
    }
    plane.score_dirty |= 1u << eye;
    hc_player_hud_score_probe[eye] = count;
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
    plane.pending_tag = 0;
    for (unsigned eye = 0; eye < views; ++eye) {
        update_score(match, session, font, eye, (scoreboard_mask & (1u << eye)) != 0);
        const HcSaturnHudPaint *paint = &hud->eyes[eye];
        HcSaturnHudPaint *previous = &plane.painted[eye];
        const bool vitals = first || previous->shields != paint->shields || previous->health != paint->health ||
            previous->alive != paint->alive;
        const bool radar = first || previous->blip_count != paint->blip_count ||
            memcmp(previous->blips, paint->blips, paint->blip_count * sizeof(paint->blips[0]));
        const bool grenades = hud->grenade_hud && (first || previous->grenade != paint->grenade ||
            previous->grenades != paint->grenades || previous->grenade_flash_age != paint->grenade_flash_age ||
            previous->alive != paint->alive);
        const unsigned changed = (vitals ? 1u : 0u) | (radar ? 2u : 0u) | (grenades ? 4u : 0u);
        unsigned pixels = 0;
        for (unsigned i = 0; i < HUD_REGIONS; ++i) {
            if (!(changed & (1u << i))) {
                pixels += plane.drawn[eye][i];
                continue;
            }
            const HudRegion *region = &plane.regions[eye][i];
            const jo_vdp1_window *clip = &region->clip;
            const unsigned width = clip->right - clip->left + 1;
            uint16_t *buffer = &plane.pixels[region->offset];
            memset(buffer, 0, width * (clip->bottom - clip->top + 1) * sizeof(*buffer));
            HudSurface surface = {&__jo_vdp1_windows[eye], *clip, buffer, width, true};
            unsigned drawn = 0;
            switch (i) {
            case 0: drawn = paint_vitals(paint, &surface); break;
            case 1: drawn = paint_radar(paint, &surface); break;
            case 2:
                if (paint->alive && paint->grenade < HC_GRENADES) drawn = paint_grenades(paint, &surface);
                break;
            }
            plane.drawn[eye][i] = drawn;
            pixels += drawn;
        }
        plane.dirty[eye] |= changed;
        if (previous->waypoint != paint->waypoint || previous->waypoint_x != paint->waypoint_x ||
            previous->waypoint_y != paint->waypoint_y) {
            jo_vdp1_window *clip = &plane.waypoints[eye];
            *clip = (jo_vdp1_window){.right = -1};
            if (paint->waypoint) {
                const HcSaturnHudElement *element = &hud->elements[WAYPOINT_FIRST + paint->waypoint - 1u];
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
        *previous = *paint;
        hud_probe(paint, pixels);
    }
    plane.pending_tag = scene_tag;
    return HC_OK;
}
#else
static HcStatus paint_hud(void *context, const jo_vdp1_window *window) {
    const HcSaturnHudPaint *paint = context;
    HudSurface surface = {window, *window, (volatile uint16_t *)JO_VDP1_FB + 512u * window->top + window->left, 512, false};
    const unsigned grenades = paint->alive && paint->grenade < HC_GRENADES ? paint_grenades(paint,&surface) : 0;
    hud_probe(paint, paint_vitals(paint,&surface) + paint_radar(paint,&surface) + paint_waypoint(paint,&surface) + grenades);
    return HC_OK;
}
#endif

static uint32_t magnitude(int32_t value) { return value < 0 ? 0u - (uint32_t)value : (uint32_t)value; }

static void stage_waypoint(HcSaturnHudPaint *paint, const HcSaturnPlayerHud *hud, const HcMatch *match) {
    enum { ON_SCREEN, OFF_SCREEN, OCCLUDED };
    const HcMatchActor *actor = &match->actors[paint->eye];
    if (!hud->objective_hud || match->config.mode != HC_GAME_CTF || actor->team >= HC_CTF_TEAMS) return;
    const HcMatchFlag *enemy = &match->flags[actor->team ^ 1u];
    const bool home = enemy->state == HC_FLAG_CARRIED && enemy->carrier == paint->eye;
    HcCollisionPoint target = home ? match->flags[actor->team].base : enemy->position;
    HcCollisionPoint origin, forward;
    if (hc_match_camera(match, paint->eye, &origin) != HC_OK ||
        hc_match_view_direction(match, paint->eye, &forward) != HC_OK) return;
    if (home && target.y <= INT32_MAX - 32768) target.y += 32768;
    if (target.z <= INT32_MAX - 16384) target.z += 16384;
    const int64_t x = (int64_t)target.x - origin.x, y = (int64_t)target.y - origin.y;
    const int64_t z = (int64_t)target.z - origin.z;
    const int32_t cy = jo_cos_angle((jo_angle)actor->yaw), sy = jo_sin_angle((jo_angle)actor->yaw);
    const int32_t cp = jo_cos_angle((jo_angle)actor->pitch);
    const int64_t front = (x * forward.x + y * forward.y + z * forward.z) / 65536;
    const int64_t side = (-x * sy + y * cy) / 65536;
    const int64_t up = (-x * jo_fixed_mult(cy, forward.z) - y * jo_fixed_mult(sy, forward.z) + z * cp) / 65536;
    const jo_vdp1_window *window = &__jo_vdp1_windows[paint->eye];
    const int h = (window->right - window->left - WAYPOINT_EDGE) / 2;
    const int v = (window->bottom - window->top - WAYPOINT_EDGE) / 2;
    const int focal = jo_3d_get_projection_distance() >> 16;
    if (h <= 0 || v <= 0 || focal <= 0) return;
    int64_t sx = side * focal, sy_screen = -up * focal;
    unsigned state = OFF_SCREEN;
    if (front > 0 && sx > -h * front && sx < h * front && sy_screen > -v * front && sy_screen < v * front) {
        sx /= front;
        sy_screen /= front;
        state = ON_SCREEN;
        if (match->config.collision && match->config.collision_scratch) {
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
            sy_screen = sy_screen * h / (int64_t)ax;
            sx = sx < 0 ? -h : h;
        } else {
            sx = sx * v / (int64_t)ay;
            sy_screen = sy_screen < 0 ? -v : v;
        }
    }
    paint->waypoint = (home ? 0 : WAYPOINT_STATES) + state + 1u;
    const HcSaturnHudElement *element = &hud->elements[WAYPOINT_FIRST + paint->waypoint - 1u];
    paint->waypoint_x = (int16_t)(window->center_x + sx - element->width / 2);
    paint->waypoint_y = (int16_t)(window->center_y + sy_screen - element->height / 2);
}

static void add_blip(HcSaturnHudPaint *paint, const HcSaturnPlayerHud *hud, const HcMatchActor *viewer,
                     HcCollisionPoint point, uint32_t color) {
    const int64_t dx = (int64_t)point.x - viewer->position.x;
    const int64_t dy = (int64_t)point.y - viewer->position.y;
    const int64_t range = hud->sensor_range;
    if (dx <= -range || dx >= range || dy <= -range || dy >= range || dx*dx + dy*dy >= range*range) return;
    const int32_t forward_x = jo_cos_angle((jo_angle)viewer->yaw), forward_y = jo_sin_angle((jo_angle)viewer->yaw);
    const int32_t side = (int32_t)((dx*forward_y - dy*forward_x) / 65536);
    const int32_t front = (int32_t)((dx*forward_x + dy*forward_y) / 65536);
    const HcSaturnHudElement *blip = &hud->elements[SENSOR_BLIP];
    paint->blips[paint->blip_count++] = (HcSaturnHudBlip){
        (int16_t)(hud->sensor_x + side * hud->sensor_radius / (int32_t)range - blip->width / 2),
        (int16_t)(hud->sensor_y - front * hud->sensor_radius / (int32_t)range - blip->height / 2), color
    };
}

HcStatus hc_saturn_player_hud_stage(HcSaturnPlayerHud *hud, const HcMatch *match, unsigned eye) {
    if (!hud || !hud->sensor_range || !match || !match->config.rules || eye >= HC_HUMANS ||
        match->actors[eye].kind != HC_HUMAN || __jo_vdp1_current_window != (int)eye)
        return HC_INVALID_ARGUMENT;
    const HcMatchActor *actor = &match->actors[eye];
    const HcMatchBipedRules *biped = &match->config.rules->biped;
    if (biped->vitality <= 0 || biped->shields <= 0) return HC_INTEGRITY;
    const int64_t health = actor->vitality > 0 ? (int64_t)actor->vitality * 255 / biped->vitality : 0;
    const int64_t shields = actor->shields > 0 ? (int64_t)actor->shields * 255 / biped->shields : 0;
    HcSaturnHudPaint *paint = &hud->eyes[eye];
    *paint = (HcSaturnHudPaint){
        .elements = hud->elements, .alive = actor->alive, .eye = (uint8_t)eye,
        .health = health > 255 ? 255 : (uint8_t)health,
        .shields = shields > 5 * 255 ? 5 * 255 : (uint16_t)shields, .grenade = HC_GRENADES,
    };
    if (!actor->alive) {
        hud->grenade_flash_start[eye] = 0;
#ifdef HC_RENDER_PROBE_COMBINED
        return HC_OK;
#else
        return hc_saturn_scene_paint(paint_hud,paint,0);
#endif
    }
    if (hud->grenade_hud && actor->selected_grenade < HC_GRENADES && match->config.rules->tick_hz) {
        paint->grenade = actor->selected_grenade;
        const unsigned count = actor->grenades[paint->grenade];
        paint->grenades = count > 9 ? 9 : (uint8_t)count;
        if (count > 1) hud->grenade_flash_start[eye] = 0;
        else if (!hud->grenade_flash_start[eye]) hud->grenade_flash_start[eye] = match->tick + 1;
        if (hud->grenade_flash_start[eye]) {
            const uint32_t age = match->tick - (hud->grenade_flash_start[eye] - 1);
            paint->grenade_flash_age = (uint16_t)((age * 30u / match->config.rules->tick_hz) % 90u);
        }
    }
    add_blip(paint,hud,actor,actor->position,0xff8000);
    for (unsigned slot = 0; slot < HC_ACTORS; ++slot) {
        const HcMatchActor *other = &match->actors[slot];
        if (slot == eye || !other->alive || other->kind == HC_EMPTY || other->stance ||
            (uint64_t)magnitude(other->velocity.x) + magnitude(other->velocity.y) < hud->sensor_velocity)
            continue;
        const bool ally = match->config.mode == HC_GAME_CTF && other->team == actor->team;
        add_blip(paint,hud,actor,other->position,ally ? 0xffff00 : 0xff0000);
    }
    if (match->config.mode == HC_GAME_CTF && !hud->objective_hud) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team)
            add_blip(paint,hud,actor,match->flags[team].position,0x8080ff);
    }
    stage_waypoint(paint, hud, match);
#ifdef HC_RENDER_PROBE_COMBINED
    return HC_OK;
#else
    return hc_saturn_scene_paint(paint_hud,paint,0);
#endif
}

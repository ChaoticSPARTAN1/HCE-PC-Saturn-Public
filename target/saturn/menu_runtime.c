#include "menu_runtime.h"
#include "disc_io.h"
#include "hc/audio_pcm.h"
#include "sound_layout.h"
#include <string.h>

enum { ART_OFFSET = 32, ART_COUNT = 9, ART_RECORD_BYTES = 20, GLYPH_COUNT = 95, GLYPH_RECORD_BYTES = 12,
       GLYPH_OFFSET = ART_OFFSET + ART_COUNT * ART_RECORD_BYTES,
       SOUND_OFFSET = GLYPH_OFFSET + GLYPH_COUNT * GLYPH_RECORD_BYTES,
       COVERAGE_OFFSET = SOUND_OFFSET + HC_SATURN_MENU_SOUNDS * 8 };

enum { MENU_ROW_X = 16, MENU_VALUE_X = 170, MENU_ROW_Y = 27, MENU_ROW_STEP = 13 };
enum { MENU_MUSIC_OFF, MENU_MUSIC_INTRO_WAIT, MENU_MUSIC_INTRO, MENU_MUSIC_LOOP_WAIT, MENU_MUSIC_LOOP,
       MENU_MUSIC_SUSPENDED, MENU_MUSIC_RESUME_WAIT };

static const uint16_t black = UINT16_C(0x8000);
static const uint16_t white = UINT16_C(0xffff);
static const uint16_t blue = UINT16_C(0xfe44);
static const uint16_t muted = UINT16_C(0xbdef);
static const uint16_t highlight = UINT16_C(0xad43);
static const uint16_t gold = UINT16_C(0xab7f);

typedef struct {
    volatile uint16_t *pixels;
    unsigned stride;
} MenuSurface;

static unsigned u16(const unsigned char *p) {
    return ((unsigned)p[0] << 8) | p[1];
}

static uint32_t u32(const unsigned char *p) {
    return ((uint32_t)u16(p) << 16) | u16(p+2);
}

static int signed16(const unsigned char *p) {
    unsigned value = u16(p);
    return (int)value - (value >= 32768u ? 65536 : 0);
}

static int signed32(const unsigned char *p) {
    uint32_t value = u32(p);
    return value <= INT32_MAX ? (int)value : -(int)(UINT32_MAX - value) - 1;
}

static bool span_valid(size_t offset, size_t length, size_t total) {
    return offset <= total && length <= total - offset;
}

static HcStatus validate_artwork(const unsigned char *data, const unsigned char *record,
                                  size_t size, size_t *next) {
    size_t cursor = *next;
    size_t bytes = u32(record+4), at, end;
    unsigned span, span_count = u32(record+16), previous_x = 0, previous_y = 0;
    int x = signed16(record+8), y = signed16(record+10);
    int width = signed16(record+12), height = signed16(record+14);
    if (u32(record) != cursor || !span_valid(cursor, bytes, size) || x < 0 || y < 0 || width <= 0 || height <= 0 ||
        x + width > HC_SATURN_MENU_WIDTH || y + height > HC_SATURN_MENU_HEIGHT ||
        !span_count || span_count > bytes / 9u) return HC_INTEGRITY;
    at = cursor;
    end = cursor + bytes;
    for (span = 0; span < span_count; ++span) {
        unsigned sx, sy, pixels, pixel;
        if (!span_valid(at, 6, end)) return HC_INTEGRITY;
        sx = u16(data+at);
        sy = u16(data+at+2);
        pixels = u16(data+at+4);
        at += 6;
        if (!pixels || sy >= (unsigned)height || sx + pixels > (unsigned)width ||
            sy < previous_y || (sy == previous_y && sx < previous_x) ||
            !span_valid(at, pixels * 3u, end)) return HC_INTEGRITY;
        for (pixel = 0; pixel < pixels; ++pixel, at += 3)
            if (data[at] & 0x80u || !data[at+2]) return HC_INTEGRITY;
        previous_x = sx + pixels;
        previous_y = sy;
    }
    if (at != end) return HC_INTEGRITY;
    *next = end;
    return HC_OK;
}

HcStatus hc_saturn_menu_assets_open(HcSaturnMenuAssets *out, const void *source, size_t size) {
    const unsigned char *data = source;
    size_t cursor, coverage_bytes, previous = 0;
    unsigned index;
    int leading, baseline;
    if (!out || !data || ((uintptr_t)data & 31u)) return HC_INVALID_ARGUMENT;
    if (size < COVERAGE_OFFSET || size > HC_SATURN_MENU_MAX_ASSET_BYTES) return HC_CAPACITY;
    if (memcmp(data, "HCMNUI01", 8) || u32(data+8) != size || u32(data+28))
        return HC_INTEGRITY;
    leading = signed32(data+12);
    baseline = signed32(data+16);
    coverage_bytes = u32(data+20);
    if (leading < -32 || leading > 32 || baseline < -32 || baseline > 32 || coverage_bytes > 65535u ||
        !span_valid(COVERAGE_OFFSET, coverage_bytes, size)) return HC_INTEGRITY;
    for (index = 0; index < GLYPH_COUNT; ++index) {
        const unsigned char *glyph = data + GLYPH_OFFSET + index * GLYPH_RECORD_BYTES;
        int advance = signed16(glyph+2), width = signed16(glyph+4), height = signed16(glyph+6);
        int x = signed16(glyph+8), y = signed16(glyph+10);
        if (advance < -32 || advance > 32 || width < 0 || width > 32 || height < 0 || height > 32 ||
            x < -32 || x > 32 || y < -32 || y > 32 || u16(glyph) != previous ||
            !span_valid(previous, (size_t)width * height, coverage_bytes)) return HC_INTEGRITY;
        previous += (size_t)width * height;
    }
    if (previous != coverage_bytes) return HC_INTEGRITY;
    cursor = COVERAGE_OFFSET + coverage_bytes;
    for (index = 0; index < ART_COUNT; ++index) {
        const unsigned char *record = data + ART_OFFSET + index * ART_RECORD_BYTES;
        HcStatus status = validate_artwork(data, record, size, &cursor);
        if (status != HC_OK) return status;
    }
    for (index = 0; index < HC_SATURN_MENU_SOUNDS; ++index) {
        const unsigned char *record = data + SOUND_OFFSET + index * 8;
        size_t offset = u32(record), bytes = u32(record+4);
        HcAudioPcmView view;
        if (offset != ((cursor + 31u) & ~(size_t)31u) || !span_valid(offset, bytes, size)) return HC_INTEGRITY;
        while (cursor < offset) if (data[cursor++]) return HC_INTEGRITY;
        if (hc_audio_pcm_open(data+offset, bytes, &view) != HC_OK || ((view.frames * view.channels * 2u) & 31u))
            return HC_INTEGRITY;
        cursor = offset + bytes;
    }
    if (u32(data+24)) {
        const unsigned char *record;
        if (u32(data+24) != cursor || !span_valid(cursor, ART_RECORD_BYTES, size)) return HC_INTEGRITY;
        record = data + cursor;
        cursor += ART_RECORD_BYTES;
        HcStatus status = validate_artwork(data, record, size, &cursor);
        if (status != HC_OK) return status;
    }
    if (cursor != size) return HC_INTEGRITY;
    *out = (HcSaturnMenuAssets){data, size, leading, baseline};
    return HC_OK;
}

HcStatus hc_saturn_menu_assets_load(HcSaturnMenuAssets *out, void *buffer, size_t capacity) {
    if (!out || !buffer || ((uintptr_t)buffer & 31u) || capacity > HC_SATURN_MENU_MAX_ASSET_BYTES)
        return HC_INVALID_ARGUMENT;
#ifdef JO_COMPILE_WITH_FS_SUPPORT
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "MENUDATA.BIN");
    if (status != HC_OK) return status;
    if (file.bytes > capacity) {
        hc_saturn_disc_close(&file);
        return HC_CAPACITY;
    }
    HcBuffer storage = {buffer, capacity, 0};
    status = hc_saturn_disc_read(&file, 0u, file.bytes, &storage);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    return hc_saturn_menu_assets_open(out, buffer, storage.used);
#else
    return HC_NOT_IMPLEMENTED;
#endif
}

enum { TITLE_WIDTH = 160, TITLE_HEIGHT = 112, TITLE_COLORS = 64, TITLE_HEADER = 16 };

HcStatus hc_saturn_title_scene_open_split(HcSaturnTitleScene *out, const void *source, size_t resident_bytes,
                                         const volatile uint32_t *spill, size_t spill_bytes, HcBuffer scratch) {
    const unsigned char *data = source;
    size_t bytes;
    unsigned frames, fields, index;
    uint32_t previous;
    if (!out || !data) return HC_INVALID_ARGUMENT;
    if (spill_bytes && (!spill || !scratch.data || ((uintptr_t)spill | (uintptr_t)scratch.data | resident_bytes) & 3u))
        return HC_INVALID_ARGUMENT;
    if (resident_bytes < TITLE_HEADER || resident_bytes > 1024u * 1024u ||
        spill_bytes > 1024u * 1024u - resident_bytes) return HC_CAPACITY;
    bytes = resident_bytes + spill_bytes;
    frames = u16(data+10);
    fields = u16(data+12);
    if (memcmp(data, "HCRG", 4) || u16(data+4) != 1 || u16(data+6) != TITLE_WIDTH ||
        u16(data+8) != TITLE_HEIGHT || u16(data+14) != TITLE_COLORS ||
        !frames || frames > 256 || !fields || fields > 60 ||
        !span_valid(TITLE_HEADER, 4u * (frames + 1u), resident_bytes)) return HC_INTEGRITY;
    previous = u32(data+TITLE_HEADER);
    if (previous != TITLE_HEADER + 4u * (frames + 1u)) return HC_INTEGRITY;
    for (index = 1; index <= frames; ++index) {
        uint32_t end = u32(data+TITLE_HEADER+4u*index);
        if (end > bytes || end <= previous || end - previous <= 2u * TITLE_COLORS) return HC_INTEGRITY;
        if (end > resident_bytes && ((end + 3u) & ~3u) - (previous & ~3u) > scratch.capacity)
            return HC_CAPACITY;
        previous = end;
    }
    if (previous != bytes) return HC_INTEGRITY;
    *out = (HcSaturnTitleScene){
        .data = data, .bytes = bytes, .frames = frames, .fields_per_frame = fields,
        .spill = spill, .resident_bytes = resident_bytes, .scratch = scratch.data, .scratch_bytes = scratch.capacity
    };
    return HC_OK;
}

HcStatus hc_saturn_title_scene_open(HcSaturnTitleScene *out, const void *source, size_t bytes) {
    return hc_saturn_title_scene_open_split(out, source, bytes, NULL, 0, (HcBuffer){0});
}

static HcStatus draw_title_frame(const HcSaturnTitleScene *scene, unsigned frame, uint16_t *pixels) {
    uint16_t palette[TITLE_COLORS];
    const unsigned char *record, *source, *end;
    unsigned index, x = 0, row = 0;
    uint16_t *line = pixels;
    if (frame >= scene->frames) return HC_INVALID_ARGUMENT;
    record = scene->data + TITLE_HEADER + frame * 4u;
    uint32_t start_offset = u32(record), end_offset = u32(record+4);
    if (end_offset <= scene->resident_bytes) {
        source = scene->data + start_offset;
    } else {
        const uint32_t first = start_offset & ~3u, last = (end_offset + 3u) & ~3u;
        uint32_t at = first;
        uint32_t *scratch = scene->scratch;
        if (last - first > scene->scratch_bytes) return HC_CAPACITY;
        if (at < scene->resident_bytes) {
            size_t prefix = scene->resident_bytes - at;
            memcpy(scratch, scene->data + at, prefix);
            scratch += prefix / 4u;
            at += prefix;
        }
        /* SCSP RAM is on the B-bus and must not be accessed bytewise by SH-2.
           The loader zero pads the last word of the suffix. */
        const volatile uint32_t *spill = scene->spill + (at - scene->resident_bytes) / 4u;
        for (; at < last; at += 4u) *scratch++ = *spill++;
        source = (const unsigned char *)scene->scratch + (start_offset - first);
    }
    end = source + (end_offset - start_offset);
    for (index = 0; index < TITLE_COLORS; ++index) palette[index] = (uint16_t)u16(source+2u*index);
    source += 2u * TITLE_COLORS;
    while (source < end) {
        unsigned op = *source++, length = (op & 127u) + 1u;
        bool repeat = (op & 128u) != 0;
        if ((unsigned)(end - source) < (repeat ? 1u : length) ||
            length > (TITLE_HEIGHT-row)*TITLE_WIDTH-x) return HC_INTEGRITY;
        do {
            unsigned color = *source;
            if (color >= TITLE_COLORS) return HC_INTEGRITY;
            line[x*2u] = line[x*2u+1u] = palette[color];
            line[HC_SATURN_MENU_WIDTH+x*2u] = line[HC_SATURN_MENU_WIDTH+x*2u+1u] = palette[color];
            source += !repeat;
            if (++x == TITLE_WIDTH) {
                line += 2u * HC_SATURN_MENU_WIDTH;
                x = 0;
                ++row;
            }
        } while (--length);
        source += repeat;
    }
    return row == TITLE_HEIGHT && x == 0 ? HC_OK : HC_INTEGRITY;
}

static bool surface_valid(const uint16_t *pixels, size_t count) {
    return pixels != NULL && count >= HC_SATURN_MENU_PIXELS && ((uintptr_t)pixels & 1u) == 0;
}

static void fill(MenuSurface surface, int x, int y, int width, int height, uint16_t color) {
    int ix, iy;
    for (iy = y; iy < y + height; ++iy) {
        volatile uint16_t *row = surface.pixels + iy * surface.stride;
        for (ix = x; ix < x + width; ++ix) row[ix] = color;
    }
}

static void blend(MenuSurface surface, int x, int y, unsigned r, unsigned g, unsigned b, unsigned alpha) {
    volatile uint16_t *pixel;
    unsigned old, inverse;
    if (!alpha || (unsigned)x >= HC_SATURN_MENU_WIDTH || (unsigned)y >= HC_SATURN_MENU_HEIGHT) return;
    pixel = surface.pixels + y * surface.stride + x;
    old = *pixel;
    inverse = 255u - alpha;
    r = (r * alpha + (old & 31u) * inverse + 127u) / 255u;
    g = (g * alpha + ((old >> 5) & 31u) * inverse + 127u) / 255u;
    b = (b * alpha + ((old >> 10) & 31u) * inverse + 127u) / 255u;
    *pixel = (uint16_t)(0x8000u | (b << 10) | (g << 5) | r);
}

static const unsigned char *art_record(const HcSaturnMenuAssets *assets, unsigned index) {
    return assets->data + ART_OFFSET + index * ART_RECORD_BYTES;
}

static void draw_artwork(MenuSurface surface, const HcSaturnMenuAssets *assets,
                         const unsigned char *record, int x, int y) {
    const unsigned char *span = assets->data + u32(record);
    unsigned row, count = u32(record+16);
    for (row = 0; row < count; ++row) {
        int sx = x + (int)u16(span), sy = y + (int)u16(span+2);
        unsigned columns = u16(span+4), column;
        span += 6;
        for (column = 0; column < columns; ++column, span += 3) {
            unsigned color = u16(span);
            blend(surface, sx+(int)column, sy, color & 31u, (color>>5)&31u, (color>>10)&31u, span[2]);
        }
    }
}

static void artwork(MenuSurface surface, const HcSaturnMenuAssets *assets, unsigned index, int x, int y) {
    draw_artwork(surface, assets, art_record(assets, index), x, y);
}

static const unsigned char *glyph_record(const HcSaturnMenuAssets *assets, unsigned ch) {
    return assets->data + GLYPH_OFFSET + (ch - 32u) * GLYPH_RECORD_BYTES;
}

static int text_width(const HcSaturnMenuAssets *assets, const char *text) {
    int width = 0;
    unsigned count = 0;
    while (*text && count++ < 80) {
        unsigned ch = (unsigned char)*text++;
        if (ch >= 32 && ch < 127) width += signed16(glyph_record(assets, ch)+2);
    }
    return width;
}

void hc_saturn_menu_text_pixels(const HcSaturnMenuAssets *assets, int x, int y, const char *text,
                                uint16_t color, HcSaturnTextPixel put, void *context) {
    if (!assets || !assets->data || !text || !put) return;
    unsigned count = 0;
    while (*text && count++ < 80) {
        const unsigned char *glyph, *coverage;
        int gx, gy, ix, iy, width, height;
        unsigned ch = (unsigned char)*text++;
        if (ch < 32 || ch >= 127) continue;
        glyph = glyph_record(assets, ch);
        gx = x - signed16(glyph+8) + assets->leading_width;
        gy = y + assets->baseline - signed16(glyph+10);
        width = signed16(glyph+4);
        height = signed16(glyph+6);
        coverage = assets->data + COVERAGE_OFFSET + u16(glyph);
        for (iy = 0; iy < height; ++iy) {
            for (ix = 0; ix < width; ++ix) {
                unsigned alpha = *coverage++;
                if (alpha) put(context, gx + ix, gy + iy, color, alpha);
            }
        }
        x += signed16(glyph+2);
    }
}

static void text_pixel(void *context, int x, int y, uint16_t color, unsigned alpha) {
    const MenuSurface *surface = context;
    blend(*surface, x, y, color & 31u, (color >> 5) & 31u, (color >> 10) & 31u, alpha);
}

static void draw_text(const HcSaturnMenuAssets *assets, MenuSurface surface, int x, int y, const char *text, uint16_t color) {
    hc_saturn_menu_text_pixels(assets, x, y, text, color, text_pixel, &surface);
}

int hc_saturn_menu_text_width(const HcSaturnMenuAssets *assets, const char *text) {
    return assets && assets->data && text ? text_width(assets, text) : 0;
}

static void centered(const HcSaturnMenuAssets *assets, MenuSurface surface, int y, const char *text, uint16_t color) {
    draw_text(assets, surface, (HC_SATURN_MENU_WIDTH - text_width(assets, text)) / 2, y, text, color);
}

static const char *const screen_titles[HC_MENU_SCREEN_COUNT] = {
    "TITLE", "MAIN MENU", "QUICK BATTLE", "VEHICLE OPTIONS", "CUSTOM VEHICLES",
    "SETTINGS", "PLAYER PROFILE", "CONTROLS", "PERFORMANCE", "SANDBOX",
    "SYSTEM LINK", "CREDITS", "LOADING", "PAUSED", "CARNAGE REPORT", "EDIT NAME", "BUTTON GUIDE", "MULTIPLAYER"
};
static const char *const weapon_names[HC_WEAPONS] = {
    "Pistol", "Assault Rifle", "Sniper Rifle", "Rocket Launcher", "Needler",
    "Plasma Rifle", "Shotgun", "Plasma Pistol", "Fuel Rod Gun", "Flamethrower"
};
static const char *const qualities[] = {"SUPER LOW", "LOW", "MEDIUM", "HIGH", "EPIC", "CINEMATIC", "CUSTOM"};
static const char *const preset_names[] = {"3D MOVE", "3D PRECISION", "DIGITAL CLASSIC"};

static const char *on_off(unsigned value) {
    return value ? "ON" : "OFF";
}

static const char *number(uint16_t value, char buffer[6]) {
    unsigned cursor = 5;
    buffer[5] = 0;
    do {
        buffer[--cursor] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    return buffer + cursor;
}

static const char *paired_value(char buffer[16], const char *left, const char *right) {
    size_t length = strlen(left);
    memcpy(buffer, left, length);
    buffer[length] = '/';
    memcpy(buffer + length + 1, right, strlen(right) + 1);
    return buffer;
}

static const char *row_value(const HcMenuState *menu, unsigned row, char buffer[16]) {
    static const char *const difficulty[] = {"EASY", "NORMAL", "HEROIC", "LEGENDARY"};
    static const char *const assist[] = {"OFF", "LOW", "NORMAL", "HIGH", "MAX"};
    static const char *const distance[] = {"OFF", "NEAR", "FAR"};
    static const char *const resolution[] = {"240x160", "120x80", "96x64"};
    static const char *const vehicle_sets[] = {"DEF", "NONE", "HOG", "GHOST", "TANK", "RHOG", "BANSH", "TURR", "CUST"};
    const HcMatchOptions *o = &menu->options;
    const HcMenuPresentation *p = &menu->presentation;
    const HcInputProfile *controls = &menu->profiles[menu->player].controls;
    switch (menu->screen) {
    case HC_QUICK_BATTLE:
        switch (row) {
        case 0: return o->map < HC_MAPS ? hc_maps[o->map].name : NULL;
        case 1:
            if (o->mode == HC_GAME_CTF) return "CAPTURE THE FLAG";
            if (menu->game_variant == HC_MENU_GAME_KOTH) return "KING OF THE HILL";
            return hc_menu_game_label((HcMenuGameVariant)menu->game_variant);
        case 2: return number(o->roster.bots, buffer);
        case 3: return o->difficulty < 4 ? difficulty[o->difficulty] : NULL;
        case 4: return number(o->score_limit, buffer);
        case 5: return (unsigned)o->gun1 < HC_WEAPONS ? weapon_names[o->gun1] : NULL;
        case 6: return o->gun2 < 0 ? "NONE" : o->gun2 < HC_WEAPONS ? weapon_names[o->gun2] : NULL;
        case 7:
            if (o->vehicle_set[0] >= HC_VEHICLE_SET_COUNT || o->vehicle_set[1] >= HC_VEHICLE_SET_COUNT) return NULL;
            return paired_value(buffer, vehicle_sets[o->vehicle_set[0]], vehicle_sets[o->vehicle_set[1]]);
        case 8: return on_off(o->suicide);
        case 9: return o->ladders ? "CLASSIC" : "LIFT";
        case 10: return o->pistol_mode ? "SEMI" : "AUTO";
        case 12: return number(o->roster.humans, buffer);
        default: return NULL;
        }
    case HC_VEHICLE_OPTIONS: case HC_CUSTOM_VEHICLES:
        if (row == 0) return menu->vehicle_side ? "BLUE TEAM" : "RED TEAM";
        if (row == 1) return menu->vehicle_side < 2 ? hc_menu_vehicle_set_label((HcVehicleSet)o->vehicle_set[menu->vehicle_side]) : NULL;
        if (row + 1 == hc_menu_row_count(menu->screen)) return hc_menu_vehicle_respawn_label(o->respawn_seconds);
        {
            char count[6], capacity[6];
            return paired_value(buffer, number(hc_menu_vehicle_custom_count(menu, row), count),
                                number(hc_menu_vehicle_custom_capacity(menu, row), capacity));
        }
    case HC_SETTINGS:
        if (row == 0) return qualities[hc_menu_quality(p)];
        if (row == 5) return menu->player ? "P2" : "P1";
        return NULL;
    case HC_PLAYER_PROFILE:
        if (row == 0) return menu->draft.name;
        if (row == 1) return number((unsigned)menu->draft.color + 1u, buffer);
        return NULL;
    case HC_CONTROLS:
        switch (row) {
        case 0: case 11: return (unsigned)controls->preset < 3 ? preset_names[controls->preset] : NULL;
        case 1: case 2: case 8: return "UNAVAILABLE";
        case 3: return number(controls->sensitivity, buffer);
        case 4: return on_off(controls->invert_look);
        case 5: return controls->aim_assist < 5 ? assist[controls->aim_assist] : NULL;
        case 6: return on_off(menu->control_options[menu->player].aim_slowdown);
        case 7: return on_off(menu->control_options[menu->player].auto_vertical);
        default: return NULL;
        }
    case HC_PERFORMANCE:
        switch (row) {
        case 0: return qualities[hc_menu_quality(p)];
        case 1: return p->vehicle_detail < 5 ? qualities[4 - p->vehicle_detail] : NULL;
        case 2: return p->reference_view_scale < 3 ? resolution[p->reference_view_scale] : NULL;
        case 3: return on_off(p->surface_detail);
        case 4: return p->effects < 3 ? distance[p->effects] : NULL;
        case 5: return p->decals < 3 ? distance[p->decals] : NULL;
        default: return NULL;
        }
    case HC_SANDBOX: return on_off(o->radial_weapon_cycle);
    default: return NULL;
    }
}

static void draw_main(const HcSaturnMenuAssets *assets, MenuSurface surface, const HcMenuState *menu) {
    unsigned row;
    for (row = 0; row < (ART_COUNT - 1u) / 2u; ++row) {
        unsigned index = 1 + 2 * row + (row == menu->row[HC_MAIN]);
        const unsigned char *record = art_record(assets, index);
        artwork(surface, assets, index, signed16(record+8), signed16(record+10));
    }
}

static void draw_multiplayer(const HcSaturnMenuAssets *assets, MenuSurface surface, const HcMenuState *menu) {
    static const uint8_t row_y[] = {36, 52, 67, 93};
    unsigned row;
    draw_text(assets, surface, 18, 14, screen_titles[HC_MULTIPLAYER], white);
    for (row = 0; row < hc_menu_row_count(HC_MULTIPLAYER); ++row) {
        bool selected = row == menu->row[HC_MULTIPLAYER];
        if (selected) fill(surface, 26, row_y[row], 116, 15, highlight);
        draw_text(assets, surface, 30, row_y[row]+2, hc_menu_row_label(HC_MULTIPLAYER, row),
                  selected ? white : blue);
    }
}

static void draw_keyboard(const HcSaturnMenuAssets *assets, MenuSurface surface, const HcMenuState *menu) {
    static const char keys[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-. ";
    unsigned key;
    centered(assets, surface, 38, menu->draft.name, white);
    for (key = 0; key < HC_MENU_KEYS; ++key) {
        int x = 27 + (int)(key % 10u) * 27;
        int y = 68 + (int)(key / 10u) * 23;
        char label[2] = {0, 0};
        const char *word = label;
        if (key < sizeof(keys) - 1) label[0] = keys[key];
        else word = key == 39 ? "DEL" : "DONE";
        if (key == menu->keyboard_key) fill(surface, x-3, y-3, 25, 18, highlight);
        draw_text(assets, surface, x, y, word, key == menu->keyboard_key ? white : blue);
    }
}

static void draw_button_guide(const HcSaturnMenuAssets *assets, MenuSurface surface, const HcMenuState *menu) {
    static const char *const axes[] = {
        "STICK: MOVE    Y/B/X/Z: AIM",
        "STICK: AIM    Y/B/X/Z: MOVE",
        "D-PAD: MOVE    Y/B/X/Z: AIM"
    };
    unsigned preset = menu->profiles[menu->player].controls.preset;
    if (preset >= sizeof(axes) / sizeof(axes[0])) return;
    centered(assets, surface, 24, preset_names[preset], gold);
    centered(assets, surface, 39, axes[preset], white);
    centered(assets, surface, 54, "R: FIRE  L: GRENADE  A: JUMP  C: MELEE", blue);
    centered(assets, surface, 69, "START TAP: PAUSE  HOLD START: ACTION WHEEL", gold);
    centered(assets, surface, 84, "WHEEL: FLICK STICK/D-PAD OR TAP BUTTON", white);
    centered(assets, surface, 99, "START+A: RELOAD/USE    START+C: WEAPON", blue);
    centered(assets, surface, 114, "START+X: GRENADE TYPE    START+Y: ZOOM", blue);
    centered(assets, surface, 129, "START+Z: CROUCH  START+B: LIGHT  START+L: SCORE", blue);
    if (preset != HC_PRESET_DIGITAL_CLASSIC) {
        centered(assets, surface, 144, "D-PAD: UP USE/RLD  DN WEP  L GREN  R ZOOM", gold);
        centered(assets, surface, 164, "3D PAD O MODE: ANALOG STICK", white);
        centered(assets, surface, 179, "STANDARD PAD OR + MODE: DIGITAL CLASSIC", muted);
        if (!menu->profiles[menu->player].controls.calibrated)
            centered(assets, surface, 194, "CALIBRATE PAD TO ADJUST STICK RESPONSE", white);
    }
}

static HcStatus draw_menu_frame(const HcSaturnMenuAssets *assets, const HcMenuState *menu,
                                const HcSaturnTitleScene *scene, unsigned frame, MenuSurface surface) {
    unsigned row;
    bool vehicle;
    if (!assets || !assets->data || !menu ||
        (unsigned)menu->screen >= HC_MENU_SCREEN_COUNT || menu->player >= HC_HUMANS)
        return HC_INVALID_ARGUMENT;
    vehicle = menu->screen == HC_VEHICLE_OPTIONS || menu->screen == HC_CUSTOM_VEHICLES;
    if (scene && (menu->screen == HC_TITLE || menu->screen == HC_MAIN)) {
        HcStatus status = draw_title_frame(scene, frame, (uint16_t *)surface.pixels);
        if (status != HC_OK) return status;
    } else {
        fill(surface, 0, 0, HC_SATURN_MENU_WIDTH, HC_SATURN_MENU_HEIGHT, black);
    }
    if (menu->screen == HC_TITLE || menu->screen == HC_MAIN) {
        const unsigned char *logo = art_record(assets, 0);
        artwork(surface, assets, 0, signed16(logo+8), signed16(logo+10));
        if (menu->screen == HC_TITLE) centered(assets, surface, 164, "PRESS START", white);
        else draw_main(assets, surface, menu);
        if (u32(assets->data+24)) {
            const unsigned char *badge = assets->data + u32(assets->data+24);
            draw_artwork(surface, assets, badge, signed16(badge+8), signed16(badge+10));
        }
        if (menu->screen == HC_MAIN)
            centered(assets, surface, 194, hc_menu_row_label(HC_MAIN, 4), menu->row[HC_MAIN] == 4 ? white : blue);
    } else if (menu->screen == HC_MULTIPLAYER) {
        draw_multiplayer(assets, surface, menu);
    } else if (menu->screen == HC_CREDITS) {
        centered(assets, surface, 38, screen_titles[HC_CREDITS], white);
        fill(surface, 78, 57, 164, 1, blue);
        centered(assets, surface, 99, "ChaoticSPARTAN1", white);
        centered(assets, surface, 191, "B BACK", muted);
    } else if (vehicle && !hc_menu_vehicle_available(menu)) {
        centered(assets, surface, 7, screen_titles[menu->screen], white);
        centered(assets, surface, 64, menu->vehicle_policy.qualified ?
            "NO VEHICLES ON THIS MAP" : "SOURCE VEHICLE POLICY PENDING", muted);
        centered(assets, surface, 94, "OUTDOOR SETTINGS RETAINED", blue);
        centered(assets, surface, 206, "A / B BACK", muted);
        return HC_OK;
    } else {
        centered(assets, surface, 7, screen_titles[menu->screen], white);
        for (row = 0; row < hc_menu_row_count(menu->screen); ++row) {
            const char *label = hc_menu_row_label(menu->screen, row);
            if (menu->screen == HC_QUICK_BATTLE && row == 4 && menu->options.mode == HC_GAME_CTF)
                label = "CAPTURES";
            else if (menu->screen == HC_QUICK_BATTLE && row == 4 &&
                     (menu->game_variant == HC_MENU_GAME_KOTH || menu->game_variant == HC_MENU_GAME_ODDBALL))
                label = "SECONDS TO WIN";
            const char *value;
            char buffer[16];
            int y = MENU_ROW_Y + (int)row * MENU_ROW_STEP;
            bool selected = row == menu->row[menu->screen];
            bool disabled = menu->screen == HC_CUSTOM_VEHICLES && row >= 2 &&
                row + 1 < hc_menu_row_count(menu->screen) && !hc_menu_vehicle_custom_capacity(menu, row);
            uint16_t color = disabled ? muted : selected ? white : blue;
            if (selected) fill(surface, 10, y-1, 300, MENU_ROW_STEP, highlight);
            draw_text(assets, surface, MENU_ROW_X, y, label, color);
            value = row_value(menu, row, buffer);
            if (value) draw_text(assets, surface, menu->screen == HC_QUICK_BATTLE ? 123 : MENU_VALUE_X,
                                 y, value, color);
        }
        if (menu->screen == HC_QUICK_BATTLE && menu->options.map < HC_MAPS && hc_maps[menu->options.map].edition == HC_PC) {
            draw_text(assets, surface, 240, 40, "MAP ART", muted);
            draw_text(assets, surface, 240, 53, "PENDING", muted);
        }
        if (menu->screen == HC_NAME_KEYBOARD) draw_keyboard(assets, surface, menu);
        if (menu->screen == HC_BUTTON_GUIDE) draw_button_guide(assets, surface, menu);
    }
    switch (menu->note) {
    case HC_MENU_NOTE_UNAVAILABLE: centered(assets, surface, 206, "UNAVAILABLE", muted); break;
    case HC_MENU_NOTE_SOURCE_PENDING:
        centered(assets, surface, 206, vehicle || menu->screen == HC_QUICK_BATTLE ?
            "SOURCE VEHICLE POLICY PENDING" : "SOURCE PRESENTATION PENDING", muted); break;
    case HC_MENU_NOTE_SOLO_ONLY: centered(assets, surface, 206, "SOLO ONLY", muted); break;
    case HC_MENU_NOTE_SAVE_PENDING: centered(assets, surface, 206, "SAVING PROFILE", muted); break;
    case HC_MENU_NOTE_VEHICLE_CAPACITY: centered(assets, surface, 206, "32 VEHICLE LIMIT", muted); break;
    default:
        if (menu->screen == HC_CUSTOM_VEHICLES) centered(assets, surface, 206, menu->vehicle_policy.custom_qualified ?
            "COUNT / MAP LIMIT - 32 TOTAL" : "CUSTOM SITES UNQUALIFIED", muted);
        break;
    }
    return HC_OK;
}

HcStatus hc_saturn_menu_draw_frame(const HcSaturnMenuAssets *assets, const HcMenuState *menu,
                                  const HcSaturnTitleScene *scene, unsigned frame, uint16_t *pixels, size_t count) {
    if (!surface_valid(pixels, count)) return HC_INVALID_ARGUMENT;
    return draw_menu_frame(assets, menu, scene, frame, (MenuSurface){.pixels = pixels, .stride = HC_SATURN_MENU_WIDTH});
}

HcStatus hc_saturn_menu_draw(const HcSaturnMenuAssets *assets, const HcMenuState *menu, uint16_t *pixels, size_t count) {
    return hc_saturn_menu_draw_frame(assets, menu, NULL, 0, pixels, count);
}

static HcStatus draw_panel(const HcSaturnMenuAssets *assets, const char *title, const char *const *rows,
                           unsigned count, int selected, MenuSurface surface) {
    unsigned row;
    if (!assets || !assets->data || !title || (count && !rows) || count > 12 ||
        selected < -1 || selected >= (int)count) return HC_INVALID_ARGUMENT;
    for (row = 0; row < count; ++row) if (!rows[row]) return HC_INVALID_ARGUMENT;
    fill(surface, 0, 0, HC_SATURN_MENU_WIDTH, HC_SATURN_MENU_HEIGHT, black);
    centered(assets, surface, 22, title, white);
    for (row = 0; row < count; ++row) {
        int y = 47 + (int)row * MENU_ROW_STEP;
        bool active = (int)row == selected;
        if (active) fill(surface, 56, y-1, 208, MENU_ROW_STEP, highlight);
        centered(assets, surface, y, rows[row], active ? white : blue);
    }
    return HC_OK;
}

HcStatus hc_saturn_menu_panel(const HcSaturnMenuAssets *assets, const char *title, const char *const *rows,
                             unsigned count, int selected, uint16_t *pixels, size_t pixel_count) {
    if (!surface_valid(pixels, pixel_count)) return HC_INVALID_ARGUMENT;
    return draw_panel(assets, title, rows, count, selected, (MenuSurface){.pixels = pixels, .stride = HC_SATURN_MENU_WIDTH});
}

static HcStatus draw_calibration(const HcSaturnMenuAssets *assets, const HcInputCalibration *calibration,
                                 MenuSurface surface) {
    const char *rows[] = {NULL, NULL, NULL, "B: CANCEL"};
    if (!calibration || !calibration->initialized || calibration->physical_port >= HC_HUMANS)
        return HC_INVALID_ARGUMENT;
    rows[0] = calibration->physical_port ? "PLAYER 2  /  3D PAD O MODE" : "PLAYER 1  /  3D PAD O MODE";
    switch (calibration->phase) {
    case HC_CAL_WAIT_NEUTRAL:
        rows[1] = "CENTER STICK AND RELEASE TRIGGERS"; rows[2] = "PRESS A TO BEGIN"; break;
    case HC_CAL_NEUTRAL: case HC_CAL_FINAL:
        rows[1] = "LEAVE STICK AND TRIGGERS AT REST"; rows[2] = "SAMPLING..."; break;
    case HC_CAL_STICK:
        rows[1] = "MOVE STICK FULLY IN ALL DIRECTIONS"; rows[2] = "CENTER STICK, THEN PRESS A"; break;
    case HC_CAL_LEFT_TRIGGER: case HC_CAL_RIGHT_TRIGGER:
        rows[1] = calibration->phase == HC_CAL_LEFT_TRIGGER ?
            "SQUEEZE LEFT TRIGGER ALL THE WAY" : "SQUEEZE RIGHT TRIGGER ALL THE WAY";
        rows[2] = "RELEASE TRIGGER, THEN PRESS A"; break;
    case HC_CAL_WAIT_FINAL:
        rows[1] = "CENTER STICK AND RELEASE TRIGGERS"; rows[2] = "PRESS A TO APPLY"; break;
    default:
        return HC_NOT_READY;
    }
    return draw_panel(assets, "3D PAD CALIBRATION", rows, sizeof(rows)/sizeof(rows[0]), -1, surface);
}

HcStatus hc_saturn_menu_draw_calibration(const HcSaturnMenuAssets *assets, const HcInputCalibration *calibration,
                                        uint16_t *pixels, size_t count) {
    if (!surface_valid(pixels, count)) return HC_INVALID_ARGUMENT;
    return draw_calibration(assets, calibration, (MenuSurface){.pixels = pixels, .stride = HC_SATURN_MENU_WIDTH});
}

static HcStatus draw_results(const HcSaturnMenuAssets *assets, const HcSession *session,
                             const HcMatch *match, MenuSurface surface) {
    uint8_t order[HC_ACTORS], ports[HC_ACTORS];
    const char *names[HC_ACTORS];
    unsigned row, slot, count = 0, human = 0, bots = 0;
    static const char *const bot_names[] = {"BOT 1", "BOT 2", "BOT 3", "BOT 4"};
    const char *result;
    if (!assets || !assets->data || !match || match->phase != HC_MATCH_FINISHED)
        return HC_NOT_READY;
    for (slot = 0; slot < HC_ACTORS; ++slot) {
        ports[slot] = UINT8_MAX;
        if (match->actors[slot].kind == HC_EMPTY) continue;
        if (match->actors[slot].kind == HC_HUMAN) {
            if (human >= HC_HUMANS || session->launch.human_port[human] >= HC_HUMANS) return HC_INTEGRITY;
            ports[slot] = session->launch.human_port[human++];
            names[slot] = session->menu.profiles[ports[slot]].name;
        } else if (match->actors[slot].kind == HC_BOT) {
            names[slot] = bot_names[bots++];
        } else return HC_INTEGRITY;
        order[count++] = (uint8_t)slot;
    }
    if (!human || human != session->launch.options.roster.humans || bots != session->launch.options.roster.bots ||
        (match->winner != HC_MATCH_NO_SLOT && (match->winner >= HC_ACTORS || match->actors[match->winner].kind == HC_EMPTY)))
        return HC_INTEGRITY;
    for (row = 0; row < count; ++row) {
        unsigned other;
        for (other = row+1; other < count; ++other) {
            if (match->actors[order[other]].score > match->actors[order[row]].score) {
                uint8_t temporary = order[row];
                order[row] = order[other];
                order[other] = temporary;
            }
        }
    }
    const bool ctf = match->config.variant == HC_MODE_CTF || match->config.mode == HC_GAME_CTF;
    const bool teams = ctf || match->config.variant == HC_MODE_TEAM_SLAYER;
    const bool timed = match->config.variant == HC_MODE_ODDBALL || match->config.variant == HC_MODE_KOTH;
    if (teams) {
        if (match->winning_team > 1 && match->winning_team != HC_MATCH_NO_SLOT) return HC_INTEGRITY;
        result = match->winning_team == HC_MATCH_NO_SLOT ? "DRAW" :
            match->winning_team == 0 ? "RED TEAM WINS" : "BLUE TEAM WINS";
    } else if (match->winner == HC_MATCH_NO_SLOT) result = "DRAW";
    else if (human == 1) result = ports[match->winner] == UINT8_MAX ? "YOU LOSE" : "YOU WIN";
    else if (ports[match->winner] == UINT8_MAX) result = "BOT WINS";
    else result = ports[match->winner] == 0 ? "PLAYER 1 WINS" : "PLAYER 2 WINS";
    fill(surface,0,0,HC_SATURN_MENU_WIDTH,HC_SATURN_MENU_HEIGHT,black);
    centered(assets,surface,22,"CARNAGE REPORT",gold);
    const char *mode = ctf ? "CAPTURE THE FLAG" : teams ? "TEAM SLAYER" :
                       match->config.variant == HC_MODE_ODDBALL ? "ODDBALL" :
                       match->config.variant == HC_MODE_KOTH ? "KING OF THE HILL" : "SLAYER";
    centered(assets,surface,36,mode,blue);
    centered(assets,surface,50,result,white);
    if (teams) {
        char red[6], blue_score[6];
        draw_text(assets,surface,50,65,"RED",blue);
        draw_text(assets,surface,86,65,number(match->team_score[0],red),white);
        draw_text(assets,surface,207,65,"BLUE",blue);
        draw_text(assets,surface,254,65,number(match->team_score[1],blue_score),white);
    }
    draw_text(assets,surface,50,80,"PLAYER",blue);
    draw_text(assets,surface,166,80,ctf ? "CAPS" : timed ? "SECS" : "KILLS",blue);
    draw_text(assets,surface,230,80,"DEATHS",blue);
    for (row = 0; row < count; ++row) {
        const HcMatchActor *actor = &match->actors[order[row]];
        uint16_t color = ports[order[row]] == session->menu.owner ? gold : white;
        int y = 103 + (int)row * 20;
        char value[6];
        draw_text(assets,surface,50,y,names[order[row]],color);
        draw_text(assets,surface,185,y,number(actor->score,value),color);
        draw_text(assets,surface,254,y,number(actor->deaths,value),color);
    }
    centered(assets,surface,199,"PRESS A",muted);
    return HC_OK;
}

static HcStatus draw_radial(const HcSaturnMenuAssets *assets, const HcSession *session,
                            MenuSurface surface) {
    HcStatus status = draw_panel(assets,"SANDBOX",NULL,0,-1,surface);
    if (status != HC_OK) return status;
    if (session->radial_choice > HC_RADIAL_RESUME) return HC_INTEGRITY;
    const int x[] = {40,60,208}, y[] = {151,65,65};
    for (unsigned choice = 0; choice <= HC_RADIAL_RESUME; ++choice) {
        const char *label = hc_session_radial_label(choice);
        const int active = choice == session->radial_choice;
        if (active) fill(surface,x[choice]-4,y[choice]-1,text_width(assets,label)+8,MENU_ROW_STEP,highlight);
        draw_text(assets,surface,x[choice],y[choice],label,active ? white : blue);
    }
    centered(assets,surface,199,"A SELECT    B CANCEL",muted);
    return HC_OK;
}

static uint8_t menu_diag_stage, menu_diag_phase, menu_diag_subcode;

void hc_saturn_menu_set_diag(uint8_t boot_stage, uint8_t frame_phase, uint8_t subcode);
void hc_saturn_menu_set_diag(uint8_t boot_stage, uint8_t frame_phase, uint8_t subcode) {
    menu_diag_stage = boot_stage;
    menu_diag_phase = frame_phase;
    menu_diag_subcode = subcode;
}

static HcStatus draw_session(const HcSaturnMenuAssets *assets, const HcSession *session,
                              const HcMatch *match, const HcSaturnTitleScene *scene,
                              unsigned frame, MenuSurface surface) {
    const char *rows[4];
    HcStatus status;
    unsigned row;
    if (!session) return HC_INVALID_ARGUMENT;
    switch (session->phase) {
    case HC_SESSION_MENU: case HC_SESSION_CONTROLS:
        status = draw_menu_frame(assets,&session->menu,scene,frame,surface);
        if (status == HC_OK && session->backend_status != HC_OK && session->backend_status != HC_NOT_READY) {
            const char *label = hc_status_name(session->backend_status);
            char line[40];
            if (menu_diag_stage || menu_diag_phase || menu_diag_subcode) {
                static const char hex[] = "0123456789ABCDEF";
                size_t len = strlen(label);
                if (len > 24u) len = 24u;
                memcpy(line, label, len);
                line[len++] = ' '; line[len++] = 'S';
                line[len++] = hex[(menu_diag_stage >> 4) & 15u];
                line[len++] = hex[menu_diag_stage & 15u];
                line[len++] = ' '; line[len++] = 'P';
                line[len++] = hex[(menu_diag_phase >> 4) & 15u];
                line[len++] = hex[menu_diag_phase & 15u];
                line[len++] = ' '; line[len++] = 'X';
                line[len++] = hex[(menu_diag_subcode >> 4) & 15u];
                line[len++] = hex[menu_diag_subcode & 15u];
                line[len] = '\0';
                label = line;
            }
            centered(assets,surface,207,label,gold);
        }
        return status;
    case HC_SESSION_LOADING:
        if (session->launch.options.map >= HC_MAPS) return HC_INTEGRITY;
        rows[0] = hc_maps[session->launch.options.map].name;
        return draw_panel(assets,"LOADING",rows,1,-1,surface);
    case HC_SESSION_RADIAL:
        return draw_radial(assets,session,surface);
    case HC_SESSION_PAUSED:
        for (row = 0; row < 4; ++row) rows[row] = hc_session_pause_label(row);
        return draw_panel(assets,"PAUSED",rows,4,session->pause_row,surface);
    case HC_SESSION_RESULTS:
        return draw_results(assets,session,match,surface);
    case HC_SESSION_PLAYING:
        return HC_NOT_READY;
    default:
        return HC_INVALID_ARGUMENT;
    }
}

HcStatus hc_saturn_menu_draw_session(const HcSaturnMenuAssets *assets, const HcSession *session,
                                    const HcMatch *match, uint16_t *pixels, size_t count) {
    return hc_saturn_menu_draw_session_frame(assets, session, match, NULL, 0, pixels, count);
}

HcStatus hc_saturn_menu_draw_session_frame(const HcSaturnMenuAssets *assets, const HcSession *session, const HcMatch *match,
                                          const HcSaturnTitleScene *scene, unsigned frame, uint16_t *pixels, size_t count) {
    if (!surface_valid(pixels, count)) return HC_INVALID_ARGUMENT;
    return draw_session(assets, session, match, scene, frame,
                        (MenuSurface){.pixels = pixels, .stride = HC_SATURN_MENU_WIDTH});
}

HcStatus hc_saturn_match_menu_font(HcSaturnMenuAssets *out, const HcSaturnMenuAssets *assets, HcBuffer buffer) {
    if (!out || !assets || !assets->data || !buffer.data) return HC_INVALID_ARGUMENT;
    const size_t bytes = COVERAGE_OFFSET + u32(assets->data + 20);
    if (bytes > assets->bytes) return HC_INTEGRITY;
    if (bytes > buffer.capacity) return HC_CAPACITY;
    memcpy(buffer.data, assets->data, bytes);
    *out = (HcSaturnMenuAssets){buffer.data, bytes, assets->leading_width, assets->baseline};
    return HC_OK;
}

HcStatus hc_saturn_match_menu_present(const HcSaturnMenuAssets *font, const HcSession *session,
                                      const HcMatch *match, const HcInputCalibration *calibration) {
    if (!font || !font->data || !session || (session->phase != HC_SESSION_PAUSED &&
        session->phase != HC_SESSION_RESULTS && session->phase != HC_SESSION_RADIAL &&
        session->phase != HC_SESSION_CONTROLS)) return HC_INVALID_ARGUMENT;
    if (!__jo_vdp2_reserve_nbg1_bitmap()) return HC_CAPACITY;
    MenuSurface surface = {.pixels = (volatile uint16_t *)JO_VDP2_VRAM_A0, .stride = JO_VDP2_WIDTH};
    return calibration ? draw_calibration(font, calibration, surface)
                       : draw_session(font, session, match, NULL, 0, surface);
}

HcStatus hc_saturn_menu_draw_map_card(const HcSaturnMenuCard *card, const HcSession *session,
                                      uint16_t *pixels, size_t count) {
    unsigned map, x, y, row;
    if (!card || !card->pixels || !session || !surface_valid(pixels, count)) return HC_INVALID_ARGUMENT;
    if (session->phase == HC_SESSION_MENU && session->menu.screen == HC_QUICK_BATTLE) {
        map = session->menu.options.map;
        x = 240; y = MENU_ROW_Y;
    } else if (session->phase == HC_SESSION_LOADING) {
        map = session->launch.options.map;
        x = (HC_SATURN_MENU_WIDTH - HC_SATURN_CARD_WIDTH) / 2u; y = 70;
    } else return HC_NOT_READY;
    if (card->map != map) return HC_NOT_READY;
    for (row = 0; row < HC_SATURN_CARD_HEIGHT; ++row) {
        memcpy(pixels + (y + row) * HC_SATURN_MENU_WIDTH + x,
               card->pixels + row * HC_SATURN_CARD_WIDTH, HC_SATURN_CARD_WIDTH * sizeof(*pixels));
    }
    return HC_OK;
}

HcStatus hc_saturn_menu_present(uint16_t *pixels, size_t count) {
    jo_img image;
    if (!surface_valid(pixels, count)) return HC_INVALID_ARGUMENT;
    if (!__jo_vdp2_reserve_nbg1_bitmap()) return HC_CAPACITY;
    image.width = HC_SATURN_MENU_WIDTH;
    image.height = HC_SATURN_MENU_HEIGHT;
    image.data = pixels;
    jo_vdp2_set_nbg1_image(&image, 0, 0);
    return HC_OK;
}

HcStatus hc_saturn_menu_audio_init(HcSaturnMenuAudio *out, const HcSaturnMenuAssets *assets, unsigned first, unsigned count) {
    HcSaturnMenuAudio next;
    const void *samples[HC_SATURN_MENU_SOUNDS];
    unsigned destination = HC_SATURN_MENU_PCM_BEGIN;
    unsigned index;
    if (!out || !assets || !assets->data || first >= JO_SOUND_MAX_CHANNEL || !count || count > JO_SOUND_MAX_CHANNEL - first)
        return HC_INVALID_ARGUMENT;
#if defined(JO_COMPILE_WITH_AUDIO_DRIVER_SUPPORT) || defined(JO_COMPILE_WITH_AUDIO_DSP_SUPPORT)
    return HC_UNSUPPORTED_VERSION;
#endif
    for (index = first; index < first + count; ++index) {
        if (jo_audio_is_channel_playing((unsigned char)index)) return HC_NOT_READY;
    }
    memset(&next, 0, sizeof(next));
    next.first_channel = (uint8_t)first;
    next.channel_count = (uint8_t)count;
    for (index = 0; index < HC_SATURN_MENU_SOUNDS; ++index) {
        HcAudioPcmView view;
        unsigned bytes;
        const unsigned char *record = assets->data + SOUND_OFFSET + index * 8;
        HcStatus status = hc_audio_pcm_open(assets->data + u32(record), u32(record+4), &view);
        if (status != HC_OK) return status;
        bytes = view.frames * view.channels * 2u;
        if ((bytes & 31u) || bytes > HC_SATURN_THERMAL_PCM_BEGIN - destination) return HC_CAPACITY;
        samples[index] = view.samples;
        next.sounds[index].resident = destination + 1u;
        next.sounds[index].data_length = bytes;
        next.sounds[index].sample_rate = (unsigned short)view.sample_rate;
        next.sounds[index].mode = view.channels == 1 ? JoSoundMono16Bit : JoSoundStereo16Bit;
        next.sounds[index].volume = JO_MAX_AUDIO_VOLUME;
        destination += bytes;
    }
    /* Bypass Jo's pointer cache so gameplay uploads cannot invalidate menu PCM. */
    for (index = 0; index < HC_SATURN_MENU_SOUNDS; ++index) {
        jo_sound *sound = &next.sounds[index];
        jo_dma_copy(samples[index], (void *)(JO_SOUND_RAM + sound->resident - 1u), sound->data_length);
    }
    next.initialized = 1;
    *out = next;
    return HC_OK;
}

HcStatus hc_saturn_menu_audio_event(HcSaturnMenuAudio *audio, HcMenuAction action,
                                    const HcMenuResult *result, HcMenuNote note) {
    unsigned event, channel;
    if (!audio || !audio->initialized || !result || (unsigned)action > HC_MENU_START) return HC_INVALID_ARGUMENT;
    if (note == HC_MENU_NOTE_UNAVAILABLE || note == HC_MENU_NOTE_SOLO_ONLY ||
        note == HC_MENU_NOTE_SOURCE_PENDING || note == HC_MENU_NOTE_VEHICLE_CAPACITY) event = 3;
    else if (action == HC_MENU_BACK && result->screen_changed) event = 2;
    else if ((action == HC_MENU_CONFIRM || action == HC_MENU_START) &&
             (result->screen_changed || result->request != HC_MENU_NO_REQUEST ||
              result->options_changed || result->controls_changed)) event = 1;
    else if (result->row_changed || result->options_changed || result->controls_changed) event = 0;
    else return HC_OK;
    for (channel = audio->first_channel; channel < (unsigned)audio->first_channel + audio->channel_count; ++channel) {
        if (!jo_audio_is_channel_playing((unsigned char)channel)) {
            jo_audio_play_sound_on_channel(&audio->sounds[event], (unsigned char)channel);
            ++audio->events_started[event];
            return HC_OK;
        }
    }
    return HC_CAPACITY;
}

HcStatus hc_saturn_menu_music_start(HcSaturnMenuAudio *audio) {
    if (!audio || !audio->initialized) return HC_INVALID_ARGUMENT;
    if (audio->music_phase != MENU_MUSIC_OFF) return HC_OK;
#ifdef JO_COMPILE_WITH_FS_SUPPORT
    jo_audio_play_cd_track(2, 2, false);
    audio->music_wait_started = jo_core_get_vblank_count();
    audio->music_phase = MENU_MUSIC_INTRO_WAIT;
    return HC_OK;
#else
    return HC_NOT_IMPLEMENTED;
#endif
}

HcStatus hc_saturn_menu_music_step(HcSaturnMenuAudio *audio) {
    if (!audio || !audio->initialized) return HC_INVALID_ARGUMENT;
#ifdef JO_COMPILE_WITH_FS_SUPPORT
    bool playing;
    if (audio->music_phase == MENU_MUSIC_OFF || audio->music_phase == MENU_MUSIC_SUSPENDED) return HC_OK;
    playing = jo_audio_is_cd_playing();
    if (audio->music_phase == MENU_MUSIC_INTRO_WAIT || audio->music_phase == MENU_MUSIC_LOOP_WAIT ||
        audio->music_phase == MENU_MUSIC_RESUME_WAIT) {
        if (playing) {
            if (audio->music_phase == MENU_MUSIC_INTRO_WAIT) {
                audio->music_phase = MENU_MUSIC_INTRO;
                ++audio->intro_starts;
            } else if (audio->music_phase == MENU_MUSIC_LOOP_WAIT) {
                audio->music_phase = MENU_MUSIC_LOOP;
                ++audio->loop_starts;
            } else {
                audio->music_phase = audio->music_resume_phase;
                audio->music_resume_phase = MENU_MUSIC_OFF;
            }
        } else if (jo_core_get_vblank_count() - audio->music_wait_started > 240u) {
            hc_saturn_menu_music_stop(audio);
            return HC_IO_ERROR;
        }
    } else if (audio->music_phase == MENU_MUSIC_INTRO && !playing) {
        /* Preserve every original loop variation in a deterministic disc order.
           The retail random-choice policy and fade envelope are separate work. */
        jo_audio_play_cd_track(3, 5, true);
        audio->music_wait_started = jo_core_get_vblank_count();
        audio->music_phase = MENU_MUSIC_LOOP_WAIT;
    } else if (audio->music_phase == MENU_MUSIC_LOOP && !playing) {
        audio->music_phase = MENU_MUSIC_OFF;
        return HC_IO_ERROR;
    }
    return HC_OK;
#else
    return HC_NOT_IMPLEMENTED;
#endif
}

HcStatus hc_saturn_menu_music_suspend(HcSaturnMenuAudio *audio) {
    if (!audio || !audio->initialized) return HC_INVALID_ARGUMENT;
    if (audio->music_phase == MENU_MUSIC_OFF) return HC_OK;
#ifdef JO_COMPILE_WITH_FS_SUPPORT
    if (audio->music_phase != MENU_MUSIC_INTRO && audio->music_phase != MENU_MUSIC_LOOP)
        return HC_NOT_READY;
    jo_audio_pause_cd();
    if (!jo_audio_is_cd_paused()) return HC_NOT_READY;
    audio->music_resume_phase = audio->music_phase;
    audio->music_phase = MENU_MUSIC_SUSPENDED;
    return HC_OK;
#else
    return HC_NOT_IMPLEMENTED;
#endif
}

HcStatus hc_saturn_menu_music_resume(HcSaturnMenuAudio *audio) {
    if (!audio || !audio->initialized) return HC_INVALID_ARGUMENT;
    if (audio->music_phase == MENU_MUSIC_OFF) return HC_OK;
#ifdef JO_COMPILE_WITH_FS_SUPPORT
    if (audio->music_phase != MENU_MUSIC_SUSPENDED || !jo_audio_is_cd_paused())
        return HC_NOT_READY;
    jo_audio_resume_cd();
    audio->music_wait_started = jo_core_get_vblank_count();
    audio->music_phase = MENU_MUSIC_RESUME_WAIT;
    return HC_OK;
#else
    return HC_NOT_IMPLEMENTED;
#endif
}

void hc_saturn_menu_music_stop(HcSaturnMenuAudio *audio) {
    if (!audio || !audio->initialized) return;
#ifdef JO_COMPILE_WITH_FS_SUPPORT
    if (audio->music_phase != MENU_MUSIC_OFF) jo_audio_stop_cd();
#endif
    audio->music_phase = MENU_MUSIC_OFF;
    audio->music_resume_phase = MENU_MUSIC_OFF;
}

void hc_saturn_menu_audio_stop(HcSaturnMenuAudio *audio) {
    unsigned channel;
    if (!audio || !audio->initialized) return;
    hc_saturn_menu_music_stop(audio);
    for (channel = audio->first_channel; channel < (unsigned)audio->first_channel + audio->channel_count; ++channel)
        jo_audio_stop_channel((unsigned char)channel);
}

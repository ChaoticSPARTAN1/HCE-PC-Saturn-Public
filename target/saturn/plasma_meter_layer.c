#include <jo/jo.h>

#include "plasma_meter_layer.h"
#include "scene_transaction.h"
#include "viewmodel_layer.h"

typedef struct { uint32_t offset; uint16_t count; } MeterRow;
#ifdef HC_SATURN_PLASMA_METER_DISC
#include "disc_io.h"
#include "hc/map_bank.h"

typedef struct { const char *name; uint32_t bytes, crc; } MeterMember;
enum { METER_POSES = 28, METER_ROW_BYTES = 6, METER_TABLE_BYTES = 2 * METER_POSES * METER_ROW_BYTES };
static const uint8_t *meter_pixels, *meter_palette, *meter_table;
static uint32_t meter_pixel_bytes;
static uint16_t meter_palette_count;

static uint16_t meter_u16(const uint8_t *data)
{
    return (uint16_t)(data[0] << 8 | data[1]);
}

static uint32_t meter_u32(const uint8_t *data)
{
    return (uint32_t)meter_u16(data) << 16 | meter_u16(data + 2);
}
#endif
#include "plasma_meter_source.h"

#ifdef HC_SATURN_PLASMA_METER_DISC
size_t hc_saturn_plasma_meter_bytes(HcEdition edition, unsigned views)
{
    return (unsigned)edition <= HC_PC && views && views <= HC_VIEWS ?
        meter_members[2u * edition + views - 1u].bytes : 0;
}

void hc_saturn_plasma_meter_close(void)
{
    meter_pixels = meter_palette = meter_table = NULL;
    meter_pixel_bytes = 0u;
    meter_palette_count = 0u;
}

HcStatus hc_saturn_plasma_meter_open(HcEdition edition, unsigned views, HcBuffer work)
{
    const size_t bytes = hc_saturn_plasma_meter_bytes(edition, views);
    if (!bytes || !work.data) return HC_INVALID_ARGUMENT;
    if (bytes > work.capacity) return HC_CAPACITY;
    const MeterMember *member = &meter_members[2u * edition + views - 1u];
    HcSaturnDiscFile file = {0};
    hc_saturn_plasma_meter_close();
    HcStatus status = hc_saturn_disc_open(&file, member->name);
    if (status == HC_OK && file.bytes != bytes) status = HC_INTEGRITY;
    if (status == HC_OK) status = hc_saturn_disc_read(&file, 0, bytes, &work);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    const uint8_t *data = work.data;
    if (work.used != bytes || bytes < 2u + METER_TABLE_BYTES ||
        hc_map_crc32(data, bytes) != member->crc) return HC_INTEGRITY;
    const uint16_t palette_count = meter_u16(data);
    const size_t palette_end = 2u + METER_TABLE_BYTES + 7u * palette_count;
    if (palette_end > bytes) return HC_INTEGRITY;
    const size_t pixel_bytes = bytes - palette_end;
    const uint8_t *table = data + 2u;
    for (unsigned slot = 0u; slot < 2u * METER_POSES; ++slot) {
        const uint8_t *entry = table + METER_ROW_BYTES * slot;
        const uint32_t off = meter_u32(entry);
        const uint16_t cnt = meter_u16(entry + 4);
        if (cnt && (off > pixel_bytes || (size_t)cnt * 5u > pixel_bytes - off))
            return HC_INTEGRITY;
    }
    meter_table = table;
    meter_palette = table + METER_TABLE_BYTES;
    meter_pixels = data + palette_end;
    meter_pixel_bytes = (uint32_t)pixel_bytes;
    meter_palette_count = palette_count;
    return HC_OK;
}
#endif

bool hc_saturn_plasma_meter_ready(void)
{
#ifdef HC_SATURN_PLASMA_METER_DISC
    return meter_table != NULL;
#else
    return true;
#endif
}

typedef struct {
    MeterRow row;
    const uint8_t *tint;
    int16_t dx, dy;
    uint8_t view, layout, value;
} MeterPaint;

static MeterPaint paints[HC_VIEWS];
static uint32_t meter_state[HC_VIEWS][4];
volatile uint32_t hc_live_plasma_meter[4][1 + HC_VIEWS * 4];

static unsigned component(unsigned prior, const uint8_t *tint, unsigned channel, unsigned light)
{
    prior = (prior << 3) | (prior >> 2);
    if (tint) prior = (prior * tint[channel] + 127u) / 255u;
    unsigned value = (prior + light) >> 3;
    return value > 31 ? 31 : value;
}

static HcStatus paint_meter(void *context, const jo_vdp1_window *window)
{
    const MeterPaint *paint = context;
    const unsigned baked_height = paint->layout ? 112 : 224;
    const int x0 = window->left - (320 - (window->right - window->left + 1)) / 2 + (int)paint->dx;
    const int y0 = window->bottom + 1 - (int)baked_height + (int)paint->dy;
    const uint8_t *row = meter_pixels + paint->row.offset;
    unsigned painted = 0, lit = 0;
    for (unsigned i = 0; i < paint->row.count; ++i, row += 5) {
        const int y = y0 + row[0], x = x0 + (row[1] << 8 | row[2]);
        if (y < window->top || y > window->bottom || x < window->left || x > window->right) continue;
        const unsigned palette_index = row[3] << 8 | row[4];
#ifdef HC_SATURN_PLASMA_METER_DISC
        if (palette_index >= meter_palette_count) continue;
        const uint8_t *color = meter_palette + 7u * palette_index;
#else
        const uint8_t *color = meter_palette[palette_index];
#endif
        const int filled = paint->tint ? color[0] < paint->value : color[0] <= paint->value;
        const uint8_t *light = color + (filled ? 4 : 1);
        volatile uint16_t *pixel = (volatile uint16_t *)JO_VDP1_FB + y * 512 + x;
        const unsigned prior = *pixel;
        if (!(prior & 0x8000u) && prior) continue;
        const unsigned red = component(prior & 31u, paint->tint, 0, light[0]);
        const unsigned green = component((prior >> 5) & 31u, paint->tint, 1, light[1]);
        const unsigned blue = component((prior >> 10) & 31u, paint->tint, 2, light[2]);
        const unsigned result = 0x8000u | red | (green << 5) | (blue << 10);
        if (result != prior && (prior || result != 0x8000u)) {
#ifndef HC_RENDER_PROBE_PLASMA_METER_CONTROL
            *pixel = (uint16_t)result;
            ++painted;
#endif
        }
        lit += filled;
    }
    meter_state[paint->view][2] = painted;
    meter_state[paint->view][3] = lit;
    return HC_OK;
}

static unsigned heat_to_u8(uint32_t heat)
{
    const uint32_t one = UINT32_C(1) << 24;
    if (heat >= one) return 255u;
    return (unsigned)(((uint64_t)heat * 255u + (one >> 1)) >> 24);
}

unsigned hc_saturn_plasma_meter_value(const HcMatch *match, const HcMatchWeapon *weapon)
{
    if (!weapon) return 0u;
    if (weapon->id == HC_PLASMA_RIFLE)
        return heat_to_u8(weapon->heat);
    if (weapon->id == HC_PLASMA_PISTOL) {
        if (weapon->charge_ticks) {
            if (!match || !match->config.rules || !match->config.rules->plasma_trigger) return 0u;
            const unsigned warmup = match->config.rules->plasma_trigger->charge_ticks;
            if (!warmup) return 255u;
            const unsigned held = weapon->charge_ticks - 1u;
            return held >= warmup ? 255u : (held * 255u + warmup / 2u) / warmup;
        }
        if (weapon->overheated)
            return heat_to_u8(weapon->heat);
    }
    return 0u;
}

uint8_t hc_saturn_plasma_meter_battery(const HcMatchWeapon *weapon)
{
    const uint32_t one = UINT32_C(1) << 24;
    if (!weapon || weapon->age >= one) return 0u;
    const uint32_t remaining = one - weapon->age;
    const unsigned pct = (unsigned)(((uint64_t)remaining * 100u + (one >> 1)) >> 24);
    return pct > 100u ? 100u : (uint8_t)pct;
}

HcStatus hc_saturn_plasma_meter_stage(const HcMatch *match, HcEdition edition,
                                      unsigned views, unsigned view, HcFpPose pose)
{
    if (!match || !views || views > HC_VIEWS || view >= views || (unsigned)edition > HC_PC ||
        __jo_vdp1_current_window != (int)view) return HC_INVALID_ARGUMENT;
    meter_state[view][0] = UINT32_MAX;
    meter_state[view][1] = meter_state[view][2] = meter_state[view][3] = 0;
    if ((unsigned)pose >= 28) return HC_OK;
    const HcMatchActor *actor = &match->actors[view];
    if (!actor->alive || actor->zoom_level > 0u || actor->active_weapon >= 2u) return HC_OK;
    const HcMatchWeapon *weapon = &actor->weapons[actor->active_weapon];
    if (weapon->id != HC_PLASMA_RIFLE && weapon->id != HC_PLASMA_PISTOL) return HC_OK;
    if (hc_saturn_viewmodels_get_subframe(view) > 0u &&
        (pose == HC_FP_OVERHEATED || pose == HC_FP_OVERHEATING))
        return HC_OK;
    const unsigned layout = views - 1;
#ifdef HC_SATURN_PLASMA_METER_DISC
    if (!meter_table) return HC_NOT_READY;
    const unsigned slot = (weapon->id == HC_PLASMA_PISTOL ? METER_POSES : 0u) + pose;
    const uint8_t *entry = meter_table + METER_ROW_BYTES * slot;
    const MeterRow row = {meter_u32(entry), meter_u16(entry + 4)};
    if (row.count && (row.offset > meter_pixel_bytes || (size_t)row.count * 5u > meter_pixel_bytes - row.offset))
        return HC_INTEGRITY;
#else
    const MeterRow row = meter_rows[edition][layout][weapon->id][pose];
#endif
    const unsigned value = hc_saturn_plasma_meter_value(match, weapon);
    meter_state[view][0] = ((uint32_t)weapon->id << 8) | pose;
    meter_state[view][1] = value;
    if (!row.count) return HC_OK;
    int16_t vm_dx = 0, vm_dy = 0;
    hc_saturn_viewmodels_get_offset(view, &vm_dx, &vm_dy);
    MeterPaint *paint = &paints[view];
    *paint = (MeterPaint){row, edition == HC_XBOX ? meter_tint[weapon->id] : NULL, vm_dx, vm_dy, view, layout, value};
    return hc_saturn_scene_paint(paint_meter, paint, 0);
}

void hc_saturn_plasma_meter_publish(uint32_t tag)
{
    volatile uint32_t *out = hc_live_plasma_meter[tag % 4u];
    for (unsigned eye = 0; eye < HC_VIEWS; ++eye)
        for (unsigned field = 0; field < 4; ++field)
            out[1 + 4 * eye + field] = meter_state[eye][field];
    out[0] = tag;
}

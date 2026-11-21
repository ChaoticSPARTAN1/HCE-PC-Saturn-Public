#include <jo/jo.h>

#include "plasma_meter_layer.h"
#include "scene_transaction.h"

typedef struct { uint32_t offset; uint16_t count; } MeterRow;
#include "plasma_meter_source.h"

typedef struct {
    const MeterRow *row;
    const uint8_t *tint;
    uint8_t view, layout, value;
} MeterPaint;

static MeterPaint paints[HC_VIEWS];
static uint32_t meter_state[HC_VIEWS][4];
volatile uint32_t hc_live_plasma_meter[4][1+HC_VIEWS*4];

static unsigned component(unsigned prior, const uint8_t *tint, unsigned channel, unsigned light)
{
    prior = (prior << 3) | (prior >> 2);
    if (tint) prior = (prior*tint[channel]+127u)/255u;
    unsigned value = (prior + light) >> 3;
    return value > 31 ? 31 : value;
}

static HcStatus paint_meter(void *context, const jo_vdp1_window *window)
{
    const MeterPaint *paint = context;
    const unsigned baked_height = paint->layout ? 112 : 224;
    const int x0 = window->left-(320-(window->right-window->left+1))/2;
    const int y0 = window->bottom+1-(int)baked_height;
    const uint8_t *row = meter_pixels + paint->row->offset;
    unsigned painted = 0, lit = 0;
    for (unsigned i = 0; i < paint->row->count; ++i, row += 5) {
        const int y = y0 + row[0], x = x0 + (row[1] << 8 | row[2]);
        if (y < window->top || y > window->bottom || x < window->left || x > window->right) continue;
        const unsigned palette_index = row[3] << 8 | row[4];
        const uint8_t *color = meter_palette[palette_index];
        const int filled = paint->tint ? color[0] < paint->value : color[0] <= paint->value;
        const uint8_t *light = color + (filled ? 4 : 1);
        volatile uint16_t *pixel = (volatile uint16_t *)JO_VDP1_FB + y*512 + x;
        const unsigned prior = *pixel;
        if (!(prior & 0x8000u) && prior) continue;
        const unsigned red = component(prior & 31u,paint->tint,0,light[0]);
        const unsigned green = component((prior >> 5) & 31u,paint->tint,1,light[1]);
        const unsigned blue = component((prior >> 10) & 31u,paint->tint,2,light[2]);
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

static unsigned meter_value(const HcMatch *match, const HcMatchWeapon *weapon)
{
    const uint32_t one = UINT32_C(1) << 24;
    if (weapon->id == HC_PLASMA_RIFLE)
        return weapon->heat >= one ? 255u : (unsigned)((weapon->heat*255u + (one >> 1)) >> 24);
    if (!match->config.rules->plasma_trigger) return 0;
    const unsigned warmup = match->config.rules->plasma_trigger->charge_ticks;
    if (!weapon->charge_ticks) return 0;
    const unsigned held = weapon->charge_ticks - 1u;
    return held >= warmup ? 255u : (held*255u + warmup/2u)/warmup;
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
    if (!actor->alive) return HC_OK;
    const HcMatchWeapon *weapon = &actor->weapons[actor->active_weapon];
    if (weapon->id != HC_PLASMA_RIFLE && weapon->id != HC_PLASMA_PISTOL) return HC_OK;
    const unsigned layout = views-1;
    const MeterRow *row = &meter_rows[edition][layout][weapon->id][pose];
    const unsigned value = meter_value(match,weapon);
    meter_state[view][0] = ((uint32_t)weapon->id << 8) | pose;
    meter_state[view][1] = value;
    if (!row->count) return HC_OK;
    MeterPaint *paint = &paints[view];
    *paint = (MeterPaint){row,edition == HC_XBOX ? meter_tint[weapon->id] : NULL,view,layout,value};
    return hc_saturn_scene_paint(paint_meter,paint,0);
}

void hc_saturn_plasma_meter_publish(uint32_t tag)
{
    volatile uint32_t *out = hc_live_plasma_meter[tag % 4u];
    for (unsigned eye = 0; eye < HC_VIEWS; ++eye)
        for (unsigned field = 0; field < 4; ++field)
            out[1+4*eye+field] = meter_state[eye][field];
    out[0] = tag;
}

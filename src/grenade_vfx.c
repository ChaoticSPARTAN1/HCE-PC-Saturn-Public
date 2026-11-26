#include "hc/grenade_vfx.h"

HcStatus hc_grenade_vfx_init(HcGrenadeVfx *state, const uint16_t lifetime[HC_GRENADES]) {
    if (!state || !lifetime || !lifetime[HC_FRAG] || !lifetime[HC_PLASMA_GRENADE])
        return HC_INVALID_ARGUMENT;
    *state = (HcGrenadeVfx){.lifetime = {lifetime[HC_FRAG],lifetime[HC_PLASMA_GRENADE]}};
    return HC_OK;
}

static unsigned int interpolate(unsigned int a, unsigned int b, unsigned int weight) {
    return (a * (255u-weight) + b * weight + 127u) / 255u;
}

HcStatus hc_grenade_vfx_sample(const HcGrenadeVisualStage *stages, size_t count,
                              uint32_t age, HcGrenadeVisualSample *out) {
    if (!stages || !count || count > 16 || !out) return HC_INVALID_ARGUMENT;
    for (size_t i = 0; i < count; ++i) {
        const HcGrenadeVisualStage *a = stages + i;
        HcGrenadeVisualSample sample = {.scale_q16 = a->scale_q16,
            .frames = {a->frame, a->frame}, .weights = {255,0},
            .rgba = {a->rgba[0],a->rgba[1],a->rgba[2],a->rgba[3]}};
        if (age < a->hold) {
            *out = sample;
            return HC_OK;
        }
        age -= a->hold;
        if (age < a->transition && i+1 < count) {
            const HcGrenadeVisualStage *b = a+1;
            unsigned int weight = (age * 255u + a->transition/2u) / a->transition;
            sample.scale_q16 = (uint16_t)interpolate(a->scale_q16,b->scale_q16,weight);
            for (unsigned int c = 0; c < 4; ++c)
                sample.rgba[c] = (uint8_t)interpolate(a->rgba[c],b->rgba[c],weight);
            if (a->frame != b->frame) {
                sample.frames[1] = b->frame;
                sample.weights[0] = (uint8_t)(255u-weight);
                sample.weights[1] = (uint8_t)weight;
            }
            *out = sample;
            return HC_OK;
        }
        if (i+1 < count) age -= a->transition;
    }
    return HC_NOT_READY;
}

void hc_grenade_vfx_reset(HcGrenadeVfx *state) {
    state->count = 0;
    state->tick = 0;
    state->dropped = 0;
}

HcStatus hc_grenade_vfx_commit(HcGrenadeVfx *state, uint32_t tick, const HcMatchEvents *events) {
    if (!state || !events || events->count > events->capacity || (events->count && !events->items) ||
        !state->lifetime[HC_FRAG] || !state->lifetime[HC_PLASMA_GRENADE])
        return HC_INVALID_ARGUMENT;
    if (!tick || tick - 1 != state->tick) return HC_NOT_READY;
    for (size_t i = 0; i < events->count; ++i)
        if (events->items[i].kind == HC_MATCH_GRENADE_DETONATED && events->items[i].grenade >= HC_GRENADES)
            return HC_INTEGRITY;
    uint8_t count = 0;
    for (unsigned int i = 0; i < state->count; ++i) {
        HcGrenadeFlash flash = state->flashes[i];
        if (tick - flash.born < state->lifetime[flash.grenade]) state->flashes[count++] = flash;
    }
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        uint8_t flash_kind;
        if (event->kind == HC_MATCH_GRENADE_DETONATED) {
            flash_kind = event->grenade;
        } else if (event->kind == HC_MATCH_DETONATED) {
            flash_kind = (event->weapon == HC_FUEL_ROD || event->weapon == HC_NEEDLER)
                         ? HC_PLASMA_GRENADE : HC_FRAG;
        } else {
            continue;
        }
        if (count < HC_MATCH_GRENADE_PROJECTILES)
            state->flashes[count++] = (HcGrenadeFlash){event->position,tick,flash_kind};
        else if (state->dropped < UINT32_MAX) ++state->dropped;
    }
    state->count = count;
    state->tick = tick;
    return HC_OK;
}

static int64_t floor_fixed(int64_t n) {
    return n / 65536 - (n < 0 && n % 65536 != 0);
}

HcStatus hc_grenade_billboard(const int32_t matrix[12], int32_t focal, int32_t near_z,
                              int16_t center_x, int16_t center_y, HcCollisionPoint position,
                              HcBillboardExtent extent, HcEffectRect *rect, uint16_t *depth) {
    if (!matrix || !rect || !depth || focal <= 0 || focal > 4096 * 65536 || near_z < 0 ||
        extent.width <= 0 || extent.height <= 0 || extent.width > INT32_MAX / 16 ||
        extent.height > INT32_MAX / 16 || extent.anchor_x < 0 || extent.anchor_x > extent.width ||
        extent.anchor_y < 0 || extent.anchor_y > extent.height) return HC_INVALID_ARGUMENT;
    int64_t point[3] = {(int64_t)position.x*16, -(int64_t)position.z*16, (int64_t)position.y*16};
    int64_t view[3];
    for (unsigned int axis = 0; axis < 3; ++axis) {
        if (point[axis] < INT32_MIN || point[axis] > INT32_MAX) return HC_NOT_READY;
    }
    for (unsigned int axis = 0; axis < 3; ++axis) {
        int64_t product = 0;
        for (unsigned int i = 0; i < 3; ++i) {
            int32_t coefficient = matrix[i*3+axis];
            if (coefficient < -131072 || coefficient > 131072) return HC_NOT_READY;
            product += coefficient * point[i];
        }
        view[axis] = floor_fixed(product) + matrix[9+axis];
        if (view[axis] < INT32_MIN || view[axis] > INT32_MAX) return HC_NOT_READY;
    }
    if (view[2] <= near_z) return HC_NOT_READY;
    int64_t factor = (int64_t)focal * 65536 / view[2];
    if (factor > INT32_MAX) return HC_NOT_READY;
    int64_t left = center_x + floor_fixed(floor_fixed((view[0] - (int64_t)extent.anchor_x*16)*factor));
    int64_t top = center_y + floor_fixed(floor_fixed((view[1] - (int64_t)extent.anchor_y*16)*factor));
    int64_t right = center_x + floor_fixed(floor_fixed((view[0] + (int64_t)(extent.width-extent.anchor_x)*16)*factor));
    int64_t bottom = center_y + floor_fixed(floor_fixed((view[1] + (int64_t)(extent.height-extent.anchor_y)*16)*factor));
    int64_t width = right - left, height = bottom - top;
    if (width <= 0 || width > 512 || height <= 0 || height > 256 ||
        left < INT16_MIN || left > INT16_MAX || top < INT16_MIN || top > INT16_MAX)
        return HC_NOT_READY;
    *rect = (HcEffectRect){(int16_t)left,(int16_t)top,(uint16_t)width,(uint16_t)height};
    *depth = (uint16_t)floor_fixed(view[2]);
    return HC_OK;
}

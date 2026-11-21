#ifndef HC_GRENADE_VFX_H
#define HC_GRENADE_VFX_H

#include "hc/sim.h"
#include "hc/effect_blend.h"

typedef struct {
    HcCollisionPoint position;
    uint32_t born;
    uint8_t grenade;
} HcGrenadeFlash;

typedef struct {
    HcGrenadeFlash flashes[HC_MATCH_GRENADE_PROJECTILES];
    uint16_t lifetime[HC_GRENADES];
    uint32_t tick, dropped;
    uint8_t count;
} HcGrenadeVfx;

/* Lifetimes are supplied by the source effect data in match ticks. */
HcStatus hc_grenade_vfx_init(HcGrenadeVfx *state, const uint16_t lifetime[HC_GRENADES]);
void hc_grenade_vfx_reset(HcGrenadeVfx *state);
/* Call for every committed tick. Pause by withholding ticks. */
HcStatus hc_grenade_vfx_commit(HcGrenadeVfx *state, uint32_t tick, const HcMatchEvents *events);

typedef struct {
    uint16_t hold, transition, scale_q16;
    uint8_t frame, rgba[4];
} HcGrenadeVisualStage;

typedef struct {
    uint16_t scale_q16;
    uint8_t frames[2], weights[2], rgba[4];
} HcGrenadeVisualSample;

/* Sample one authored state chain at integer match age. */
HcStatus hc_grenade_vfx_sample(const HcGrenadeVisualStage *stages, size_t count,
                              uint32_t age, HcGrenadeVisualSample *out);

typedef struct { int32_t width, height, anchor_x, anchor_y; } HcBillboardExtent;

/* Matrix, focal distance and near plane use the Saturn world renderer's
   native coordinates. Position and sprite extents use source Q16.16 units. */
HcStatus hc_grenade_billboard(const int32_t matrix[12], int32_t focal, int32_t near_z,
                              int16_t center_x, int16_t center_y, HcCollisionPoint position,
                              HcBillboardExtent extent, HcEffectRect *rect, uint16_t *depth);
#endif

#ifndef HC_SATURN_RETICLE_LAYER_H
#define HC_SATURN_RETICLE_LAYER_H

#include "hc/effect_blend.h"

enum { HC_SATURN_RETICLE_BYTES = 64*1024 };
typedef enum {
    HC_RETICLE_NEUTRAL = 0,
    HC_RETICLE_ENEMY = 1,
    HC_RETICLE_ALLY = 2
} HcSaturnReticleState;
typedef struct { HcEffectFrame frame; int16_t x,y; } HcSaturnReticle;
typedef struct { HcSaturnReticle weapon[HC_WEAPONS]; } HcSaturnReticleLayer;

/* Storage remains immutable while staging reticles. */
HcStatus hc_saturn_reticles_open(HcSaturnReticleLayer *, HcEdition, unsigned views, HcBuffer storage);
HcStatus hc_saturn_reticle_stage(HcSaturnReticleLayer *, HcWeaponId);
HcStatus hc_saturn_reticle_stage_colored(const HcSaturnReticleLayer *, HcWeaponId, uint8_t target_state);
HcStatus hc_saturn_reticle_scope_stage(HcWeaponId weapon, uint8_t zoom_level,
                                       uint16_t zoom_factor_q8, uint8_t view,
                                       uint8_t active_views, unsigned *staged_count);
#endif

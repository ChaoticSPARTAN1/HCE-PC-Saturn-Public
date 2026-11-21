#ifndef HC_SATURN_RETICLE_LAYER_H
#define HC_SATURN_RETICLE_LAYER_H

#include "hc/effect_blend.h"

enum { HC_SATURN_RETICLE_BYTES = 64*1024 };
typedef struct { HcEffectFrame frame; int16_t x,y; } HcSaturnReticle;
typedef struct { HcSaturnReticle weapon[HC_WEAPONS]; } HcSaturnReticleLayer;

/* Storage remains immutable while staging reticles. */
HcStatus hc_saturn_reticles_open(HcSaturnReticleLayer *, HcEdition, unsigned views, HcBuffer storage);
HcStatus hc_saturn_reticle_stage(HcSaturnReticleLayer *, HcWeaponId);
#endif

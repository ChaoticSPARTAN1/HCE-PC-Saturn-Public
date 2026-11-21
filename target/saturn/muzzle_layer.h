#ifndef HC_SATURN_MUZZLE_LAYER_H
#define HC_SATURN_MUZZLE_LAYER_H

#include "hc/fp_sprite.h"

HcStatus hc_saturn_muzzle_open(unsigned views);
void hc_saturn_muzzle_close(void);
void hc_saturn_muzzle_record(unsigned view, unsigned weapon, uint32_t tick, uint32_t generation);
void hc_saturn_muzzle_reset(unsigned view);
unsigned hc_saturn_muzzle_firing(unsigned view, unsigned weapon, uint32_t tick, uint32_t generation);
HcStatus hc_saturn_muzzle_stage(unsigned view, unsigned weapon, HcFpPose pose, uint32_t tick,
                               uint32_t generation);
unsigned hc_saturn_muzzle_pixels(unsigned view);

#endif

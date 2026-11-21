#ifndef HC_SATURN_PLASMA_METER_LAYER_H
#define HC_SATURN_PLASMA_METER_LAYER_H

#include "hc/fp_sprite.h"
#include "hc/sim.h"

HcStatus hc_saturn_plasma_meter_stage(const HcMatch *match, HcEdition edition,
                                      unsigned views, unsigned view, HcFpPose pose);
void hc_saturn_plasma_meter_publish(uint32_t tag);

#endif

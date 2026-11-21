#ifndef HC_SATURN_PLASMA_VENT_LAYER_H
#define HC_SATURN_PLASMA_VENT_LAYER_H

#include "hc/weapon_vent.h"

HcStatus hc_saturn_plasma_vent_bind(const void *, size_t);
void hc_saturn_plasma_vent_record(const HcMatch *, const HcVentPulse *);
HcStatus hc_saturn_plasma_vent_stage(const HcMatch *, unsigned view);
void hc_saturn_plasma_vent_stats(unsigned view, uint32_t out[3]);

#endif

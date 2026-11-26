#ifndef HC_SATURN_PLASMA_METER_LAYER_H
#define HC_SATURN_PLASMA_METER_LAYER_H

#include <stdbool.h>
#include "hc/fp_sprite.h"
#include "hc/sim.h"

#ifdef HC_SATURN_PLASMA_METER_DISC
size_t hc_saturn_plasma_meter_bytes(HcEdition edition, unsigned views);
HcStatus hc_saturn_plasma_meter_open(HcEdition edition, unsigned views, HcBuffer work);
void hc_saturn_plasma_meter_close(void);
#endif

bool hc_saturn_plasma_meter_ready(void);
/* Compute 0..255 gauge fill for Plasma Rifle (weapon heat) and Plasma Pistol (charge / overheat). */
unsigned hc_saturn_plasma_meter_value(const HcMatch *match, const HcMatchWeapon *weapon);
/* Compute 0..100 remaining battery percentage from Q8.24 weapon->age. */
uint8_t hc_saturn_plasma_meter_battery(const HcMatchWeapon *weapon);

HcStatus hc_saturn_plasma_meter_stage(const HcMatch *match, HcEdition edition,
                                      unsigned views, unsigned view, HcFpPose pose);
void hc_saturn_plasma_meter_publish(uint32_t tag);

#endif

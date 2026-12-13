#ifndef HC_SATURN_WEAPON_IMPACT_LAYER_H
#define HC_SATURN_WEAPON_IMPACT_LAYER_H

#include "hc/sim.h"

void hc_saturn_weapon_impacts_reset(void);
void hc_saturn_weapon_flame_contact(unsigned owner, uint32_t tick, HcCollisionPoint point, uint8_t material);
void hc_saturn_weapon_impacts_record(unsigned map, uint32_t tick, const HcMatchEvents *);
HcStatus hc_saturn_weapon_impacts_stage(unsigned view, uint32_t tick);

#endif

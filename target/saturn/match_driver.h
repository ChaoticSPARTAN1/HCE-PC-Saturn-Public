#ifndef HC_SATURN_MATCH_DRIVER_H
#define HC_SATURN_MATCH_DRIVER_H

#include <jo/jo.h>
#include "game_runtime.h"

typedef struct {
    HcSaturnGame game;
    HcGrenadeVfx effects;
    const HcSaturnRuntimeMap *map;
    const HcMatchRules *rules;
    HcSweepScratch *scratch;
    uint32_t first_field;
    uint32_t intent_tick;
    uint8_t field_ready;
    uint8_t intent_valid;
    uint8_t cached_intents[HC_HUMANS];
} HcSaturnMatchDriver;

HcStatus hc_saturn_match_driver_open(HcSaturnMatchDriver *, const HcSaturnRuntimeMap *,
                                    const HcMatchRules [HC_MAPS], HcSweepScratch *,
                                    const HcProfile [HC_HUMANS], const HcCalibrationPolicy *,
                                    HcRoster, const uint16_t [HC_GRENADES], bool plasma_preview, uint16_t test_weapons,
                                    HcWeaponId primary, int8_t secondary);
/* Accept resources for a pending launch in the existing game session. The
   resource owner keeps the old map live until replacement succeeds. */
HcStatus hc_saturn_match_driver_load(HcSaturnMatchDriver *, const HcSaturnRuntimeMap *,
                                    const HcMatchRules [HC_MAPS], HcSweepScratch *,
                                    const uint16_t [HC_GRENADES], uint32_t generation, uint32_t seed, uint64_t now_us);
HcStatus hc_saturn_match_driver_observe(HcSaturnMatchDriver *, const HcCapturedPads *, HcMatchEvents *);
HcStatus hc_saturn_match_driver_camera(const HcSaturnMatchDriver *, uint8_t actor, jo_camera *);

#endif

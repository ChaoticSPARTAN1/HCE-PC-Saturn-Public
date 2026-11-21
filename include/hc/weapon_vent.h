#ifndef HC_WEAPON_VENT_H
#define HC_WEAPON_VENT_H

#include "hc/sim.h"

typedef struct {
    uint32_t generation;
    uint8_t weapon, period, until_next;
} HcVentSlot;

typedef struct {
    HcVentSlot slots[HC_ACTORS][2];
} HcVentSchedule;

typedef struct {
    uint8_t actor, slot, weapon, half_tick;
} HcVentPulse;

typedef struct {
    HcVentPulse pulses[HC_ACTORS * 2];
    uint8_t count;
} HcVentBatch;

/* Advance once per committed 30 Hz match tick. Periods are in 1/60 seconds.
   Zero means the source has no bound vent. Each pulse starts one authored
   emission event. Previously emitted particles retain their own lifetimes. */
void hc_weapon_vent_tick(HcVentSchedule *, const HcMatch *,
                         const uint8_t periods[HC_WEAPONS], HcVentBatch *);

#endif

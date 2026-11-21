#include "hc/weapon_vent.h"

void hc_weapon_vent_tick(HcVentSchedule *schedule, const HcMatch *match,
                         const uint8_t periods[HC_WEAPONS], HcVentBatch *batch)
{
    batch->count = 0;
    for (uint8_t i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *actor = &match->actors[i];
        for (uint8_t j = 0; j < 2; ++j) {
            const HcMatchWeapon *weapon = &actor->weapons[j];
            HcVentSlot *slot = &schedule->slots[i][j];
            const uint8_t period = actor->alive && weapon->overheated && weapon->id < HC_WEAPONS
                ? periods[weapon->id] : 0;
            if (period < 2) {
                slot->period = 0;
                continue;
            }
            if (slot->period != period || slot->weapon != weapon->id || slot->generation != actor->generation)
                *slot = (HcVentSlot){actor->generation, weapon->id, period, 0};
            unsigned until_next = slot->until_next;
            if (until_next < 2) {
                batch->pulses[batch->count++] = (HcVentPulse){i, j, weapon->id, slot->until_next};
                until_next += period;
            }
            slot->until_next = (uint8_t)(until_next - 2);
        }
    }
}

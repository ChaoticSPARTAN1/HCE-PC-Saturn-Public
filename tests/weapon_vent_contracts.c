#include "hc/weapon_vent.h"

#include <assert.h>

int main(void)
{
    HcVentSchedule schedule = {0};
    HcMatch match = {0};
    HcVentBatch batch;
    const uint8_t periods[HC_WEAPONS] = {[HC_PLASMA_PISTOL] = 3, [HC_PLASMA_RIFLE] = 255};
    HcMatchActor *actor = &match.actors[0];
    HcMatchActor *other = &match.actors[1];
    actor->alive = other->alive = 1;
    actor->weapons[0] = (HcMatchWeapon){.id = HC_PLASMA_PISTOL, .overheated = 1};
    other->weapons[1] = (HcMatchWeapon){.id = HC_PLASMA_PISTOL, .overheated = 0};

    hc_weapon_vent_tick(&schedule, &match, periods, &batch);
    assert(batch.count == 1 && batch.pulses[0].half_tick == 0);
    actor->active_weapon = 1;
    other->weapons[1].overheated = 1;
    hc_weapon_vent_tick(&schedule, &match, periods, &batch);
    assert(batch.count == 2);
    assert(batch.pulses[0].actor == 0 && batch.pulses[0].slot == 0 && batch.pulses[0].half_tick == 1);
    assert(batch.pulses[1].actor == 1 && batch.pulses[1].slot == 1 && batch.pulses[1].half_tick == 0);
    actor->weapons[0].overheated = 0;
    hc_weapon_vent_tick(&schedule, &match, periods, &batch);
    assert(batch.count == 1 && batch.pulses[0].actor == 1 && batch.pulses[0].half_tick == 1);
    ++other->generation;
    hc_weapon_vent_tick(&schedule, &match, periods, &batch);
    assert(batch.count == 1 && batch.pulses[0].half_tick == 0);
    other->alive = 0;
    hc_weapon_vent_tick(&schedule, &match, periods, &batch);
    assert(batch.count == 0);

    actor->weapons[0] = (HcMatchWeapon){.id = HC_PLASMA_RIFLE, .overheated = 1};
    hc_weapon_vent_tick(&schedule, &match, periods, &batch);
    assert(batch.count == 1 && batch.pulses[0].half_tick == 0);
    for (unsigned i = 1; i < 127; ++i) {
        hc_weapon_vent_tick(&schedule, &match, periods, &batch);
        assert(batch.count == 0);
    }
    hc_weapon_vent_tick(&schedule, &match, periods, &batch);
    assert(batch.count == 1 && batch.pulses[0].half_tick == 1);
    assert(schedule.slots[0][0].until_next == 254);
    return 0;
}

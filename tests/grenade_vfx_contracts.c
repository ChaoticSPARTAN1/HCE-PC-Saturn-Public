#include "hc/grenade_vfx.h"
#include <assert.h>

int main(void) {
    const uint16_t duration[HC_GRENADES] = {2,4};
    HcGrenadeVfx state;
    HcMatchEvent items[HC_MATCH_GRENADE_PROJECTILES+1] = {{0}};
    HcMatchEvents events = {items,sizeof(items)/sizeof(*items),2};
    items[0].kind = HC_MATCH_GRENADE_CONTACT;
    items[1] = (HcMatchEvent){.kind=HC_MATCH_GRENADE_DETONATED,.position={17,-91,42},.grenade=HC_FRAG};
    assert(hc_grenade_vfx_init(&state,duration) == HC_OK);
    assert(hc_grenade_vfx_commit(&state,1,&events) == HC_OK && state.count == 1);
    assert(state.flashes[0].position.y == -91 && state.flashes[0].born == 1);
    assert(hc_grenade_vfx_commit(&state,1,&events) == HC_NOT_READY && state.count == 1);
    items[1].grenade = HC_GRENADES;
    assert(hc_grenade_vfx_commit(&state,2,&events) == HC_INTEGRITY && state.tick == 1);
    items[1].grenade = HC_PLASMA_GRENADE;
    assert(hc_grenade_vfx_commit(&state,2,&events) == HC_OK && state.count == 2);
    events.count = 0;
    assert(hc_grenade_vfx_commit(&state,3,&events) == HC_OK && state.count == 1 &&
           state.flashes[0].grenade == HC_PLASMA_GRENADE);
    hc_grenade_vfx_reset(&state);
    events.count = events.capacity;
    for (size_t i = 0; i < events.count; ++i) items[i] = items[1];
    assert(hc_grenade_vfx_commit(&state,1,&events) == HC_OK &&
           state.count == HC_MATCH_GRENADE_PROJECTILES && state.dropped == 1);

    /* Explosive weapon detonations (Rocket/Scorpion -> Frag, Fuel Rod/Needler -> Plasma). */
    hc_grenade_vfx_reset(&state);
    items[0] = (HcMatchEvent){.kind=HC_MATCH_DETONATED,.position={10,20,30},.weapon=HC_ROCKET_LAUNCHER};
    items[1] = (HcMatchEvent){.kind=HC_MATCH_DETONATED,.position={40,50,60},.weapon=HC_FUEL_ROD};
    events.count = 2;
    assert(hc_grenade_vfx_commit(&state,1,&events) == HC_OK && state.count == 2);
    assert(state.flashes[0].grenade == HC_FRAG && state.flashes[0].position.x == 10);
    assert(state.flashes[1].grenade == HC_PLASMA_GRENADE && state.flashes[1].position.x == 40);

    const HcGrenadeVisualStage stages[] = {
        {2,4,100,0,{255,128,0,255}}, {3,2,200,1,{0,128,255,128}}, {0,0,300,1,{0,128,255,0}}
    };
    HcGrenadeVisualSample sample;
    assert(hc_grenade_vfx_sample(stages,3,1,&sample) == HC_OK &&
           sample.frames[0] == 0 && sample.weights[0] == 255 && sample.scale_q16 == 100);
    assert(hc_grenade_vfx_sample(stages,3,4,&sample) == HC_OK &&
           sample.frames[0] == 0 && sample.frames[1] == 1 && sample.weights[0] == 127 &&
           sample.weights[1] == 128 && sample.rgba[0] == 127 && sample.scale_q16 == 150);
    assert(hc_grenade_vfx_sample(stages,3,6,&sample) == HC_OK &&
           sample.frames[0] == 1 && sample.weights[0] == 255 && sample.weights[1] == 0);
    assert(hc_grenade_vfx_sample(stages,3,10,&sample) == HC_OK &&
           sample.frames[0] == 1 && sample.weights[0] == 255 && sample.weights[1] == 0 &&
           sample.rgba[3] == 64 && sample.scale_q16 == 250);
    assert(hc_grenade_vfx_sample(stages,3,11,&sample) == HC_NOT_READY);

    enum { ONE = 65536 };
    int32_t matrix[12] = {ONE,0,0, 0,ONE,0, 0,0,ONE, 0,0,0};
    HcEffectRect rect;
    uint16_t depth;
    HcCollisionPoint point = {ONE,4*ONE,ONE};
    HcBillboardExtent extent = {ONE,ONE,ONE/4,ONE/2};
    assert(hc_grenade_billboard(matrix,128*ONE,ONE,160,72,point,extent,&rect,&depth) == HC_OK);
    assert(rect.x == 184 && rect.y == 24 && rect.width == 32 && rect.height == 32 && depth == 64);
    matrix[9] = -16*ONE;
    assert(hc_grenade_billboard(matrix,128*ONE,ONE,160,184,point,extent,&rect,&depth) == HC_OK);
    assert(rect.x == 152 && rect.y == 136 && rect.width == 32 && rect.height == 32 && depth == 64);
    point.y = -4*ONE;
    assert(hc_grenade_billboard(matrix,128*ONE,ONE,160,184,point,extent,&rect,&depth) == HC_NOT_READY);
    return 0;
}

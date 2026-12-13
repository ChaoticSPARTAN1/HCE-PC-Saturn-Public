#include "hc/sim.h"
#include <assert.h>
#include <string.h>

enum { ONE = 65536 };

static void put_u32(uint8_t *dst, uint32_t value) {
    dst[0] = (uint8_t)(value >> 24);
    dst[1] = (uint8_t)(value >> 16);
    dst[2] = (uint8_t)(value >> 8);
    dst[3] = (uint8_t)value;
}

static void fixture(uint8_t data[140], HcCollisionWireView *view) {
    const uint32_t header[] = {1, 3, 3, 1, 32, 104, 140};
    const uint32_t nodes[] = {0, UINT32_MAX, 1, 1, UINT32_C(0x80000000), 2,
                              2, UINT32_MAX, UINT32_C(0x80000000)};
    const HcCollisionWireLimits limits = {140, 3, 3, 1};
    memset(data, 0, 140);
    memcpy(data, "HCCL", 4);
    for (unsigned i = 0; i < 7; ++i) put_u32(data + 4 + 4 * i, header[i]);
    put_u32(data + 40, UINT32_C(0x40000000));
    put_u32(data + 56, UINT32_C(0x40000000));
    put_u32(data + 68, 5 * ONE);
    put_u32(data + 80, UINT32_C(0x40000000));
    put_u32(data + 92, 11 * ONE / 2);
    for (unsigned i = 0; i < 9; ++i) put_u32(data + 104 + 4 * i, nodes[i]);
    assert(hc_collision_wire_open(data, 140, &limits, view) == HC_OK);
}

static HcMatchRules fixture_rules(void) {
    static const HcMatchObjectiveMelee objective_melee[2] = {
        {5, 2, {47 * ONE, 47 * ONE, ONE, ONE, 47 * ONE}},
        {4, 1, {43 * ONE, 43 * ONE, ONE, ONE, 43 * ONE}}
    };
    HcMatchRules rules = {0};
    rules.objective_melee = objective_melee;
    rules.biped = (HcMatchBipedRules){
        .forward_speed={ONE/8, ONE/16}, .backward_speed={ONE/8, ONE/16},
        .strafe_speed={ONE/8, ONE/16}, .acceleration={ONE/8, ONE/16},
        .air_acceleration=ONE/16, .gravity=ONE/64, .jump_velocity=ONE/8,
        .radius=ONE/5, .height={3*ONE/4, ONE/2}, .eye_height={3*ONE/5, ONE/3},
        .slope_normal=1 << 29, .vitality=100*ONE, .shields=25*ONE,
        .shield_recharge=ONE, .turn_yaw=1024, .turn_pitch=1024, .shield_delay=30,
        .crouch_ticks=3, .swap_ticks=2
    };
    rules.weapons[0] = (HcMatchWeaponRules){
        .magazine=2, .initial_ammo=8, .reserve_maximum=8, .rounds_per_shot=1,
        .rounds_reloaded=2, .reload_ticks=3, .pellets=1, .interval_q16=2*ONE,
        .velocity=ONE, .range=10*ONE, .damage_min=80*ONE, .damage_max=80*ONE,
        .flesh_modifier=ONE, .shield_modifier=ONE, .direct_ready=1
    };
    rules.weapons[1] = rules.weapons[0];
    rules.tick_hz = 30;
    rules.respawn_ticks = 3;
    return rules;
}

static void sweep_contract(const HcCollisionWireView *view, HcSweepScratch *scratch) {
    HcCollisionPoint start = {0, 0, ONE}, end = {10 * ONE, 0, ONE};
    HcSweepHit hit, unchanged;
    assert(hc_collision_sweep(view, start, end, (HcSweepBody){0,0}, scratch, &hit) == HC_OK);
    assert(hit.hit && hit.normal_valid && hit.normal[0] < 0 && hit.fraction < ONE/2);
    assert(hit.fraction >= ONE/2 - 2);
    assert(hc_collision_sweep(view, end, start, (HcSweepBody){0,0}, scratch, &hit) == HC_OK);
    assert(hit.hit && hit.normal_valid && hit.normal[0] > 0 && hit.fraction <= 45*ONE/100);
    assert(hc_collision_sweep(view, start, end, (HcSweepBody){ONE/5, ONE/2}, scratch, &hit) == HC_OK);
    assert(hit.hit && hit.normal_valid && hit.fraction <= 48*ONE/100);
    unchanged = hit;
    scratch->visit_limit = 1;
    assert(hc_collision_sweep(view, start, end, (HcSweepBody){0,0}, scratch, &hit) == HC_CAPACITY);
    assert(memcmp(&hit, &unchanged, sizeof(hit)) == 0);
    scratch->visit_limit = 1000;
    {
        HcCollisionPoint near = {5*ONE - ONE/10, 0, ONE}, landing = end;
        HcSweepBody body = {ONE/5, ONE/2};
        assert(hc_collision_recover(view, near, body, ONE/3, scratch, &landing) == HC_OK);
        assert(landing.x < near.x && near.x - landing.x < ONE/3 && landing.y == near.y && landing.z == near.z);
        assert(hc_collision_sweep(view, landing, landing, body, scratch, &hit) == HC_OK && !hit.hit);
        near.x = 21*ONE/4;
        HcCollisionPoint unchanged_landing = landing;
        assert(hc_collision_recover(view, near, body, ONE/3, scratch, &landing) == HC_NOT_READY);
        assert(!memcmp(&landing, &unchanged_landing, sizeof(landing)));
    }
}

static void decoded_node_contract(void) {
    uint8_t data[66]={0};
    const uint32_t header[]={3,1,1,1,40,62,66,1,0};
    HcCollisionWireView view;
    const HcCollisionWireLimits limits={sizeof(data),1,1,1};
    HcSweepInterval stack[4];
    HcSweepScratch base={.intervals=stack,.interval_capacity=4,.visit_limit=8};
    HcSweepScratch cached=base;
    HcSweepRayNode nodes[HC_SWEEP_RAY_COUNT];
    HcSweepPlaneLength lengths[2];
    const HcCollisionPoint from={12*ONE,0,0}, to={-12*ONE,0,0};
    memcpy(data,"HCCL",4);
    for (unsigned j=0;j<9;++j) put_u32(data+4+j*4,header[j]);
    put_u32(data+40,UINT32_C(0x40000000));
    put_u32(data+44,UINT32_C(0x40000000));
    put_u32(data+58,UINT32_MAX);
    put_u32(data+62,UINT32_C(0x80000001)); /* solid back and open front */
    assert(hc_collision_sweep_cache_rays(&cached,nodes)==HC_INVALID_ARGUMENT);
    for (int k=-1;k<=1;++k) {
        /* New map in the same allocation. Rebinding must invalidate all keys. */
        put_u32(data+52,(uint32_t)(k*ONE));
        assert(hc_collision_wire_open(data,sizeof(data),&limits,&view)==HC_OK);
        assert(hc_collision_sweep_cache_lengths(&cached,&view,lengths,2)==HC_OK);
        assert(!cached.ray_nodes);
        assert(hc_collision_sweep_cache_rays(&cached,NULL)==HC_INVALID_ARGUMENT);
        assert(hc_collision_sweep_cache_rays(&cached,nodes)==HC_OK);
        for (unsigned j=0;j<HC_SWEEP_RAY_COUNT;++j) assert(!nodes[j].key);
        nodes[0].key=HC_SWEEP_RAY_COUNT+1u;
        nodes[0].distance=10*ONE;
        for (unsigned j=0;j<4;++j) {
            const HcSweepBody body=j==2 ? (HcSweepBody){ONE/4,ONE/2} : (HcSweepBody){0,0};
            HcSweepHit ref,hit;
            assert(hc_collision_sweep(&view,from,to,body,&base,&ref)==HC_OK);
            assert(hc_collision_sweep(&view,from,to,body,&cached,&hit)==HC_OK);
            assert(ref.hit && ref.hit==hit.hit && ref.fraction==hit.fraction &&
                   ref.visits==hit.visits && ref.plane==hit.plane &&
                   ref.normal_valid==hit.normal_valid && !memcmp(ref.normal,hit.normal,sizeof(hit.normal)));
            assert(nodes[0].key==1 && nodes[0].distance==k*ONE && nodes[0].margin==6145);
        }
        const HcCollisionPoint edge={k*ONE,0,0};
        const HcCollisionPoint clear={k*ONE+8,0,0};
        assert(hc_collision_box_empty(&view,&cached,clear,from));
        assert(hc_collision_box_empty(&view,&base,clear,from));
        assert(!hc_collision_box_empty(&view,&cached,edge,from));
        assert(!hc_collision_box_empty(&view,&cached,to,edge));
        assert(!hc_collision_box_empty(&view,&cached,to,from));
        assert(!hc_collision_box_empty(&view,&cached,from,to));
        assert(cached.sphere_scale_q10==1449u);
        assert(!hc_collision_sphere_empty(&view,&cached,from,from,ONE));
        cached.visit_limit=32768;
        assert(hc_collision_sphere_empty(&view,&cached,from,from,ONE));
        assert(!hc_collision_sphere_empty(&view,&cached,from,to,ONE));
        assert(!hc_collision_sphere_empty(&view,&cached,from,edge,ONE));
        assert(!hc_collision_sphere_empty(&view,&cached,clear,from,ONE));
        assert(!hc_collision_sphere_empty(&view,&cached,from,from,0));
        assert(!hc_collision_sphere_empty(&view,&cached,from,from,ONE+1));
        for (int x=-128;x<=128;++x) {
            HcCollisionPoint last={edge.x+x*(ONE/32),0,0};
            HcSweepHit ref;
            assert(hc_collision_sweep(&view,from,last,(HcSweepBody){ONE,2*ONE},&base,&ref)==HC_OK);
            if (hc_collision_sphere_empty(&view,&cached,from,last,ONE)) assert(!ref.hit);
        }
        cached.visit_limit=0;
        assert(!hc_collision_box_empty(&view,&cached,clear,from));
        cached.visit_limit=8;
    }
}

static void sweep_cache_contract(const HcCollisionWireView *view, HcSweepScratch scratch) {
    HcSweepPlaneLength entries[2];
    HcSweepScratch cached = scratch;
    HcSweepBranch cache[8];
    HcSweepPrefix prefixes[HC_SWEEP_PREFIX_COUNT];
    assert(hc_collision_sweep_cache_lengths(&cached,view,entries,2)==HC_OK);
    assert(hc_collision_sweep_cache_branches(&cached,cache,0)==HC_INVALID_ARGUMENT);
    assert(hc_collision_sweep_cache_branches(&cached,cache,3)==HC_INVALID_ARGUMENT);
    assert(hc_collision_sweep_cache_branches(&cached,cache,8)==HC_OK);
    for (unsigned i=0; i<8; ++i) assert(cache[i].reach==0);
    const HcSweepBody body = {ONE/5,ONE/2};
    for (unsigned i = 0; i < 5; ++i) {
        const HcCollisionPoint from = {ONE,0,ONE};
        const HcCollisionPoint to = {9*ONE,(int32_t)i*ONE,-ONE};
        HcSweepHit expected, actual;
        assert(hc_collision_sweep(view,from,to,body,&scratch,&expected)==HC_OK);
        assert(hc_collision_sweep(view,from,to,body,&cached,&actual)==HC_OK);
        assert(actual.fraction==expected.fraction && actual.visits==expected.visits &&
            actual.plane==expected.plane && actual.hit==expected.hit && actual.normal_valid==expected.normal_valid &&
            !memcmp(actual.normal,expected.normal,sizeof(actual.normal)));
    }
    assert(entries[0].ceiling || entries[1].ceiling);
    /* Cross a split in each direction, then revisit it from close to
       both sides. Include endpoints far enough apart to wrap a signed
       subtraction, and a visit budget too small for a full traversal. */
    const int32_t positions[] = {8*ONE,8*ONE+1,-8*ONE,-8*ONE+1,0,ONE,-ONE,
                                 INT32_MAX-ONE,INT32_MIN+ONE,0};
    for (unsigned j=0;j<sizeof(positions)/sizeof(*positions);++j) {
        HcCollisionPoint a = {positions[j],0,2*ONE};
        HcCollisionPoint b = {positions[j],0,2*ONE+7};
        for (unsigned k=0;k<3;++k) {
            HcSweepHit actual, expected;
            scratch.visit_limit=cached.visit_limit=k==2 ? 1u : 1000u;
            HcStatus ref=hc_collision_sweep(view,a,k ? b : a,body,&scratch,&expected);
            assert(hc_collision_sweep(view,a,k ? b : a,body,&cached,&actual)==ref);
            if (ref==HC_OK) {
                assert(actual.fraction==expected.fraction && actual.visits==expected.visits &&
                    actual.plane==expected.plane && actual.hit==expected.hit &&
                    actual.normal_valid==expected.normal_valid &&
                    !memcmp(actual.normal,expected.normal,sizeof(actual.normal)));
            }
        }
    }
    assert(hc_collision_sweep_cache_lengths(&cached,view,entries,2)==HC_OK);
    assert(!entries[0].ceiling && !entries[1].ceiling);
    assert(!cached.branches && !cached.branch_count);

    assert(hc_collision_sweep_cache_prefixes(NULL,prefixes)==HC_INVALID_ARGUMENT);
    assert(hc_collision_sweep_cache_prefixes(&cached,NULL)==HC_INVALID_ARGUMENT);
    assert(hc_collision_sweep_cache_branches(&cached,cache,8)==HC_OK);
    assert(hc_collision_sweep_cache_prefixes(&cached,prefixes)==HC_OK);
    /* Cross cell edges, revisit the same cell after a hash collision,
       and exercise both the solid and open ends of a cached path. */
    const HcCollisionPoint probes[] = {
        {0,0,10*ONE},{1,0,10*ONE},{0,0,-10*ONE},{10*ONE,0,10*ONE},
        {11*ONE,0,10*ONE},{10*ONE,0,266*ONE},{10*ONE,0,10*ONE},
        {5*ONE,0,10*ONE},{6*ONE-1,0,10*ONE},{6*ONE,0,10*ONE},
        {INT32_MIN+ONE,0,10*ONE},{INT32_MAX-ONE,0,10*ONE}
    };
    for (unsigned j=0;j<sizeof(probes)/sizeof(*probes);++j) {
        const HcCollisionPoint start=probes[j];
        for (unsigned k=0;k<4;++k) {
            HcCollisionPoint end=start;
            if (k==1) end.z-=ONE;
            if (k==2) end.z-=20*ONE;
            if (k==3) end.x=(start.x<0 ? INT32_MAX-ONE : INT32_MIN+ONE);
            for (unsigned cap=1;cap<=5;++cap) {
                scratch.visit_limit=cached.visit_limit=cap;
                HcSweepHit actual, expected, untouched;
                memset(&untouched,0x6a,sizeof(untouched));
                memcpy(&actual,&untouched,sizeof(actual));
                HcStatus ref=hc_collision_sweep(view,start,end,body,&scratch,&expected);
                assert(hc_collision_sweep(view,start,end,body,&cached,&actual)==ref);
                if (ref!=HC_OK) {
                    assert(!memcmp(&actual,&untouched,sizeof(actual)));
                } else {
                    assert(actual.fraction==expected.fraction && actual.visits==expected.visits &&
                        actual.plane==expected.plane && actual.hit==expected.hit &&
                        actual.normal_valid==expected.normal_valid &&
                        !memcmp(actual.normal,expected.normal,sizeof(actual.normal)));
                }
            }
        }
    }
    unsigned used=0;
    for (unsigned j=0;j<HC_SWEEP_PREFIX_COUNT;++j) used+=prefixes[j].steps>1;
    assert(used!=0);
    assert(hc_collision_sweep_cache_lengths(&cached,view,entries,2)==HC_OK);
    assert(!cached.prefixes);
    assert(hc_collision_sweep_cache_prefixes(&cached,prefixes)==HC_OK);
    for (unsigned j=0;j<HC_SWEEP_PREFIX_COUNT;++j) assert(!prefixes[j].steps);
}

static void shallow_floor_contract(HcMatchConfig config) {
    uint8_t data[140];
    HcCollisionWireView view;
    fixture(data,&view);
    put_u32(data+32,1u<<16);
    put_u32(data+36,1u<<17);
    const HcCollisionWireLimits limits = {sizeof(data),3,3,1};
    assert(hc_collision_wire_open(data,sizeof(data),&limits,&view)==HC_OK);
    const HcMatchSpawn spawn = {.position={7,119,6},.yaw=40000};
    HcMatchRules rules = *config.rules;
    rules.biped.gravity = 134;
    config.rules = &rules;
    config.collision = &view;
    config.spawns = &spawn;
    config.spawn_count = 1;
    config.roster = (HcRoster){1,0,HC_GAMEPLAY};
    HcMatch match;
    const HcActions controls[HC_ACTORS] = {{.move_y=HC_AXIS_ONE}};
    assert(hc_match_begin(&match,&config)==HC_OK);
    const HcSweepBody body = {config.rules->biped.radius,config.rules->biped.height[0]};
    for (unsigned i = 0; i < 35; ++i) {
        assert(hc_match_tick(&match,controls,NULL)==HC_OK);
        const HcCollisionPoint feet = match.actors[0].position;
        HcSweepHit hit;
        assert(hc_collision_sweep(&view,feet,feet,body,config.collision_scratch,&hit)==HC_OK && !hit.hit);
    }
    assert(match.actors[0].position.x < -3*ONE && match.actors[0].position.z > spawn.position.z);
    const HcActions idle[HC_ACTORS] = {{0}};
    assert(hc_match_begin(&match,&config)==HC_OK);
    for (unsigned i = 0; i < 50; ++i) assert(hc_match_tick(&match,idle,NULL)==HC_OK);
    assert(match.actors[0].grounded && match.actors[0].position.x==spawn.position.x &&
           match.actors[0].position.y==spawn.position.y);

    /* Standing jump peak (0.6517 wu) vs mid-air crouch-jump peak (0.8517 wu) & flat distance (~2.85 wu). */
    {
        uint8_t flat_data[140];
        HcCollisionWireView flat_view;
        fixture(flat_data, &flat_view);
        const HcMatchSpawn flat_spawn = {.position = {0, 0, ONE / 8}, .yaw = 0};
        HcMatchRules ce = *config.rules;
        ce.biped.gravity = 234;
        ce.biped.jump_velocity = 4588;
        ce.biped.forward_speed[0] = 4915;
        ce.biped.forward_speed[1] = 1966;
        ce.biped.backward_speed[0] = 4369;
        ce.biped.backward_speed[1] = 1420;
        ce.biped.strafe_speed[0] = 4369;
        ce.biped.strafe_speed[1] = 1311;
        ce.biped.acceleration[0] = 699;
        ce.biped.acceleration[1] = 350;
        ce.biped.air_acceleration = 76;
        ce.biped.height[0] = 45875; /* 0.70 wu */
        ce.biped.height[1] = 32768; /* 0.50 wu */
        ce.biped.eye_height[0] = 40632; /* 0.62 wu */
        ce.biped.eye_height[1] = 22938; /* 0.35 wu */
        ce.biped.crouch_ticks = 6;
        HcMatchConfig jc = config;
        jc.rules = &ce;
        jc.collision = &flat_view;
        jc.spawns = &flat_spawn;
        jc.spawn_count = 1;
        jc.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        assert(hc_match_begin(&match, &jc) == HC_OK);
        HcActions jact[HC_ACTORS] = {{0}};
        for (unsigned t = 0; t < 20; ++t) assert(hc_match_tick(&match, jact, NULL) == HC_OK);
        assert(match.actors[0].grounded);
        const int32_t floor_z = match.actors[0].position.z;
        int32_t stand_peak = floor_z;
        for (unsigned t = 0; t < 45; ++t) {
            jact[0].pressed = (t == 0) ? HC_ACTION_BIT(HC_JUMP) : 0;
            assert(hc_match_tick(&match, jact, NULL) == HC_OK);
            if (match.actors[0].position.z > stand_peak) stand_peak = match.actors[0].position.z;
        }
        assert(stand_peak - floor_z >= 42500 && stand_peak - floor_z <= 42900); /* 0.6517 wu */

        assert(hc_match_begin(&match, &jc) == HC_OK);
        jact[0] = (HcActions){0};
        for (unsigned t = 0; t < 20; ++t) assert(hc_match_tick(&match, jact, NULL) == HC_OK);
        assert(match.actors[0].grounded);
        int32_t crouch_peak = floor_z;
        for (unsigned t = 0; t < 45; ++t) {
            jact[0].pressed = (t == 0) ? HC_ACTION_BIT(HC_JUMP) : 0;
            jact[0].held = (t <= 25) ? HC_ACTION_BIT(HC_CROUCH) : 0;
            assert(hc_match_tick(&match, jact, NULL) == HC_OK);
            if (match.actors[0].position.z > crouch_peak) crouch_peak = match.actors[0].position.z;
        }
        assert(crouch_peak - floor_z >= 55500 && crouch_peak - floor_z <= 56200); /* 0.8517 wu */
    }
}

static void impact_contract(HcMatchConfig config) {
    HcCollisionMaterials materials;
    uint8_t bank[47] = {0};
    const uint32_t header[] = {1,3,1,2,0,47,0};
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    unsigned count = 0;
    memcpy(bank,"HCCM",4);
    for (unsigned i = 0; i < 7; ++i) put_u32(bank+4+i*4,header[i]);
    bank[32] = 6;
    bank[33] = bank[34] = 4;
    bank[38] = 2;
    put_u32(bank+39, UINT32_C(0x00018007));
    put_u32(bank+43, UINT32_C(0x00008007));
    assert(hc_collision_materials_open(bank,sizeof(bank),&materials)==HC_OK);
    {
        uint8_t packed[38] = {0};
        const uint32_t compact_header[] = {3,3,1,2,0,sizeof(packed),UINT32_C(0x20001)};
        memcpy(packed,"HCCM",4);
        for (unsigned i = 0; i < 7; ++i) put_u32(packed+4+i*4,compact_header[i]);
        packed[32] = 0x26;
        packed[33] = 1;
        packed[34] = 8;
        packed[35] = 0x41;
        packed[36] = 0x80;
        packed[37] = 7;
        assert(hc_collision_materials_open(packed,sizeof(packed),&materials)==HC_OK);
        uint8_t material = 0;
        assert(hc_collision_material_at(&materials,0,0,(HcCollisionPoint){0},&material)==HC_OK && material==7);
        assert(hc_collision_materials_mask(&materials)==(UINT64_C(1)<<7));
        packed[35] |= 8;
        assert(hc_collision_materials_open(packed,sizeof(packed),&materials)==HC_INTEGRITY);
        packed[35] &= (uint8_t)~8u;
        packed[34] |= 0x10;
        assert(hc_collision_materials_open(packed,sizeof(packed),&materials)==HC_INTEGRITY);
        assert(hc_collision_materials_open(bank,sizeof(bank),&materials)==HC_OK);
    }
    config.roster.humans = 1;
    config.contact_materials = &materials;
    assert(hc_match_begin(&match,&config)==HC_OK);
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    for (unsigned i = 0; i < 8; ++i) {
        assert(hc_match_tick(&match,controls,&events)==HC_OK);
        controls[0].pressed = controls[0].held = 0;
        for (unsigned j = 0; j < events.count; ++j) {
            const HcMatchEvent *event = &items[j];
            if (event->kind != HC_MATCH_WORLD_IMPACT) continue;
            assert(event->actor==0 && event->weapon==HC_PISTOL && event->material==7);
            assert(event->position.x==5*ONE && event->impact_normal[0]==-32767 &&
                   !event->impact_normal[1] && !event->impact_normal[2]);
            ++count;
        }
    }
    assert(count==1);

    HcMatchRules rules = *config.rules;
    HcMatchBoltRules bolts[HC_BOLT_COUNT] = {0};
    bolts[HC_BOLT_PLASMA_TAP] = bolts[HC_BOLT_PLASMA_CHARGED] = (HcMatchBoltRules){
        .speed=ONE,.final_speed=ONE/2,.range=4*ONE,.drag_start=2*ONE,.deceleration_q24=1 << 22
    };
    bolts[HC_BOLT_PLASMA_CHARGED].radius = ONE/10;
    rules.plasma_bolts = bolts;
    config.rules = &rules;
    assert(hc_match_begin(&match,&config)==HC_OK);
    match.projectiles[0] = (HcMatchProjectile){.position={9*ONE/2,0,ONE},.velocity={ONE,0,0},
        .range_left=4*ONE,.owner_generation=match.actors[0].generation,.active=1,
        .weapon=HC_PLASMA_PISTOL,.bolt=HC_BOLT_PLASMA_CHARGED};
    assert(hc_match_tick(&match,controls,&events)==HC_OK);
    assert(events.count==1 && items[0].kind==HC_MATCH_WORLD_IMPACT &&
           items[0].effect_variant==1 && items[0].material==7 &&
           items[0].position.x==5*ONE && items[0].impact_normal[0]==-32767);
    HcGrenadePhysics physics = {.velocity=21845,.origin={0,3277,0},.release_frame=8,.duration=38,
                                 .body_material=21,.shield_material=22};
    for (unsigned type = 0; type < HC_GRENADES; ++type) {
        HcGrenadeProjectileRule *g = &physics.projectiles[type];
        g->gravity = 234;
        g->arm_ticks = type == HC_FRAG ? 45 : 0;
        g->fuse_ticks = type == HC_FRAG ? 15 : 60;
        g->timer_mode = type == HC_FRAG ? 1 : 2;
        g->materials[7] = (HcGrenadeMaterialRule){.normal_keep=13107,.tangent_keep=6554,.response=2};
        g->materials[22] = (HcGrenadeMaterialRule){.response=2,.alternative=4,.units_only=1};
        g->blast = (HcMatchBlast){{120*ONE,120*ONE,ONE,ONE,80*ONE},ONE,2*ONE,ONE/4,ONE/10};
        rules.grenades[type].maximum = 4;
    }
    rules.grenade_physics = &physics;
    config.rules = &rules;
    assert(hc_match_begin(&match,&config)==HC_OK);
    match.actors[0].pitch = -14000;
    match.actors[0].grenades[HC_FRAG] = 1;
    unsigned thrown = 0, bounced = 0, detonated = 0;
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_THROW_GRENADE);
    for (unsigned i = 0; i < 100 && !detonated; ++i) {
        assert(hc_match_tick(&match,controls,&events)==HC_OK);
        controls[0].pressed = controls[0].held = 0;
        for (unsigned j = 0; j < events.count; ++j) {
            const HcMatchEvent *event = &items[j];
            if (event->kind == HC_MATCH_GRENADE_THROWN) {
                assert(i+1 == physics.release_frame && event->grenade == HC_FRAG);
                ++thrown;
            } else if (event->kind == HC_MATCH_GRENADE_CONTACT && event->material == 7) {
                assert(event->effect_variant == 0);
                ++bounced;
            } else if (event->kind == HC_MATCH_GRENADE_DETONATED) {
                assert(i+2 >= (unsigned)physics.release_frame + physics.projectiles[HC_FRAG].arm_ticks);
                assert(event->material == 7);
                ++detonated;
            }
        }
    }
    assert(thrown == 1 && bounced && detonated == 1 && !match.actors[0].grenades[HC_FRAG]);

    config.roster.humans = 2;
    assert(hc_match_begin(&match,&config)==HC_OK);
    match.actors[0].selected_grenade = HC_PLASMA_GRENADE;
    match.actors[0].grenades[HC_PLASMA_GRENADE] = 1;
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_THROW_GRENADE);
    uint32_t stuck_at = 0;
    detonated = bounced = 0;
    HcCollisionPoint stuck_position = {0};
    for (unsigned i = 0; i < 100 && !detonated; ++i) {
        assert(hc_match_tick(&match,controls,&events)==HC_OK);
        controls[0].pressed = controls[0].held = 0;
        for (unsigned j = 0; j < events.count; ++j) {
            const HcMatchEvent *event = &items[j];
            if (event->kind == HC_MATCH_GRENADE_CONTACT && event->material == 22) {
                assert(event->effect_variant == 1);
                ++bounced;
            } else if (event->kind == HC_MATCH_GRENADE_STUCK) {
                assert(!stuck_at && event->target == 1 && event->material == 22);
                stuck_at = match.tick;
                stuck_position = event->position;
            } else if (event->kind == HC_MATCH_GRENADE_DETONATED) {
                assert(stuck_at && event->target == 1 && event->grenade == HC_PLASMA_GRENADE && event->material == 22);
                assert(!event->impact_normal[0] && !event->impact_normal[1] && !event->impact_normal[2]);
                assert(match.tick-stuck_at == physics.projectiles[HC_PLASMA_GRENADE].fuse_ticks);
                assert(event->position.x < stuck_position.x);
                ++detonated;
            }
        }
        controls[1].move_y = stuck_at && match.tick-stuck_at < 4 ? HC_AXIS_ONE : 0;
    }
    assert(bounced == 1 && stuck_at && detonated == 1 && !match.actors[0].grenades[HC_PLASMA_GRENADE]);

    /* A pre-existing attachment tracks the falling body, expires once,
       and cannot inflict another death. New contacts skip dead actors. */
    rules.respawn_ticks = 90;
    assert(hc_match_begin(&match, &config) == HC_OK);
    HcMatchActor *victim = &match.actors[1];
    victim->position = (HcCollisionPoint){2 * ONE, 0, 2 * ONE};
    victim->velocity.x = rules.biped.forward_speed[0];
    victim->airborne_ticks = 32;
    victim->shields = 0;
    victim->vitality = ONE;
    victim->embedded_needles = 1;
    match.needles[0] = (HcMatchEmbeddedNeedle){.active = 1, .target = 1,
        .target_generation = victim->generation, .fuse = 2};
    HcMatchGrenadeProjectile *attached = &match.thrown[0];
    *attached = (HcMatchGrenadeProjectile){.state = HC_GRENADE_ATTACHED, .target = 1,
        .target_generation = victim->generation, .type = HC_PLASMA_GRENADE,
        .attachment = {0, 0, ONE / 4}, .fuse = 6, .fuse_started = 1};
    match.projectiles[0] = (HcMatchProjectile){.position = {ONE, 0, 2 * ONE + ONE / 2},
        .velocity = {2 * ONE, 0, 0}, .range_left = 4 * ONE, .weapon = HC_PISTOL,
        .owner_generation = match.actors[0].generation, .active = 1};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(!victim->alive && !victim->airborne_ticks && !victim->grounded);
    assert(!victim->embedded_needles && !match.needles[0].active);
    const HcCollisionPoint death = victim->position, velocity = victim->velocity;
    assert(velocity.x > 0 && velocity.z < 0);
    HcMatchGrenadeProjectile *passing = &match.thrown[1];
    *passing = (HcMatchGrenadeProjectile){.state = HC_GRENADE_FLIGHT, .type = HC_PLASMA_GRENADE,
        .position = {ONE, 0, 2 * ONE + ONE / 4}, .velocity = {2 * ONE, 0, 0},
        .fuse = 60, .ignore_actor = HC_MATCH_NO_SLOT};
    controls[1] = (HcActions){.move_y = HC_AXIS_ONE, .pressed = HC_ACTION_BIT(HC_JUMP) | HC_ACTION_BIT(HC_FIRE)};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(!events.count && passing->position.x == 3 * ONE && passing->state == HC_GRENADE_FLIGHT);
    assert(victim->position.x == death.x + velocity.x &&
           victim->position.z == death.z + velocity.z - rules.biped.gravity);
    assert(attached->position.z == victim->position.z + ONE / 4 && attached->fuse == 4);
    passing->state = HC_GRENADE_FREE;
    controls[1] = (HcActions){0};
    for (unsigned t = 2; t <= 32; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(victim->airborne_ticks == t && victim->deaths == 1 && !victim->alive);
        if (t == 5) assert(attached->state == HC_GRENADE_FREE && events.count == 1 &&
                           items[0].kind == HC_MATCH_GRENADE_DETONATED);
        else assert(!events.count);
    }
    assert(victim->grounded && victim->position.z >= 0 && victim->position.z <= 64);
    assert(!victim->velocity.x && !victim->velocity.y && !victim->velocity.z);
    assert(match.actors[0].score == 1);
}

static void pistol_fire_mode_contract(HcMatchConfig config) {
    HcMatch match;
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items,HC_MATCH_EVENT_CAPACITY,0};
    config.roster = (HcRoster){1,0,HC_GAMEPLAY};
    for (unsigned automatic = 0; automatic < 2; ++automatic) {
        HcActions controls[HC_ACTORS] = {{0}};
        config.pistol_auto = (uint8_t)automatic;
        assert(hc_match_begin(&match,&config) == HC_OK);
        controls[0].held = controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
        unsigned fired = 0;
        for (unsigned tick = 0; tick < 4; ++tick) {
            assert(hc_match_tick(&match,controls,&events) == HC_OK);
            for (size_t i = 0; i < events.count; ++i)
                fired += events.items[i].kind == HC_MATCH_FIRED;
            controls[0].pressed = 0;
        }
        assert(fired == 1+automatic);
        if (!automatic) {
            controls[0].held = 0;
            controls[0].released = HC_ACTION_BIT(HC_FIRE);
            assert(hc_match_tick(&match,controls,&events) == HC_OK);
            controls[0].released = 0;
            controls[0].held = controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
            assert(hc_match_tick(&match,controls,&events) == HC_OK);
            assert(events.count && events.items[0].kind == HC_MATCH_FIRED);
        }
    }
}

static void weapon_thermal_contract(HcMatchConfig config) {
    enum { FULL = 1 << 24 };
    HcMatchRules rules = *config.rules;
    HcMatchWeaponThermal thermal[HC_WEAPONS] = {{0}};
    HcMatch match, before;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    const HcMatchWeapon *weapon = &match.actors[0].weapons[0];
    config.roster = (HcRoster){1, 0, HC_GAMEPLAY};
    config.rules = &rules;
    rules.weapon_thermal = thermal;
    thermal[HC_PISTOL] = (HcMatchWeaponThermal){FULL, FULL/4, FULL/8, FULL/2, 3*FULL/4, FULL/2};
    thermal[HC_PISTOL].recovery = FULL + 1;
    assert(hc_match_begin(&match, &config) == HC_INTEGRITY);
    thermal[HC_PISTOL].recovery = FULL/4;
    assert(hc_match_begin(&match, &config) == HC_OK);
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    before = match;
    events.capacity = 0;
    assert(hc_match_tick(&match, controls, &events) == HC_CAPACITY);
    assert(!memcmp(&before, &match, sizeof(match)));
    events.capacity = HC_MATCH_EVENT_CAPACITY;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(weapon->heat == 3*FULL/4 && weapon->age == FULL/2 && weapon->loaded == 1);
    controls[0].pressed = 0;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(weapon->heat == 21*FULL/32 && !weapon->overheated);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(weapon->heat == FULL && weapon->age == FULL && !weapon->loaded);
    for (unsigned tick = 4; tick < 16; ++tick) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(weapon->overheated && weapon->heat == FULL - (tick - 3)*FULL/16);
        assert(!weapon->reload_wait);
        assert(events.count == (tick == 4));
        if (tick == 4)
            assert(items[0].kind == HC_MATCH_WEAPON_OVERHEATED && items[0].weapon_slot == 0 &&
                   items[0].weapon == HC_PISTOL && !items[0].effect_variant);
    }
    controls[0].pressed = HC_ACTION_BIT(HC_SWITCH_WEAPON);
    controls[0].held = 0;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(!weapon->overheated && weapon->heat == 3*FULL/16 && match.actors[0].active_weapon == 1);
    assert(events.count == 2 && items[0].kind == HC_MATCH_WEAPON_RECOVERED &&
           items[0].weapon_slot == 0 && items[0].weapon_presented &&
           items[1].kind == HC_MATCH_WEAPON_SELECTED);
    controls[0].pressed = 0;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(weapon->heat == FULL/8 && !match.actors[0].weapons[1].heat);
    match.actors[0].weapons[0].heat = FULL/4;
    match.actors[0].weapons[0].overheated = 1;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(events.count == 1 && items[0].kind == HC_MATCH_WEAPON_RECOVERED &&
           items[0].weapon_slot == 0 && !items[0].weapon_presented);
}

static void plasma_bolt_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatchBoltRules bolts[HC_BOLT_COUNT] = {0};
    HcMatch match;
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchProjectile *projectile = &match.projectiles[0];
    const HcMatchBoltRules tap = {
        .impact = {10*ONE,10*ONE,ONE,ONE,10*ONE},
        .speed = ONE, .final_speed = ONE/2, .range = 4*ONE,
        .drag_start = 3*ONE/2, .deceleration_q24 = 1 << 22
    };
    config.rules = &rules;
    config.roster = (HcRoster){1,0,HC_GAMEPLAY};
    rules.plasma_bolts = bolts;
    bolts[HC_BOLT_PLASMA_TAP] = bolts[HC_BOLT_PLASMA_CHARGED] = tap;
    bolts[HC_BOLT_PLASMA_CHARGED].emp = 1;
    assert(hc_match_begin(&match, &config) == HC_OK);
    *projectile = (HcMatchProjectile){
        .position = {0,0,ONE}, .velocity = {ONE,0,0}, .range_left = tap.range,
        .owner_generation = match.actors[0].generation, .active = 1,
        .weapon = HC_PLASMA_PISTOL, .bolt = HC_BOLT_PLASMA_TAP
    };
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(projectile->position.x == ONE && projectile->velocity.x == ONE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(projectile->position.x == 2*ONE - ONE/32 && projectile->velocity.x == 7*ONE/8);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(projectile->velocity.x == 5*ONE/8);
    for (unsigned i = 0; i < 4 && projectile->active; ++i)
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(!projectile->active && !events.count);
    assert(projectile->position.x <= tap.range && projectile->position.x >= tap.range - 1);

    config.roster.humans = 2;
    bolts[HC_BOLT_PLASMA_CHARGED].radius = ONE/10;
    for (unsigned mode = HC_BOLT_PLASMA_TAP; mode < HC_BOLT_COUNT; ++mode) {
        HcCollisionPoint target;
        assert(hc_match_begin(&match, &config) == HC_OK);
        assert(hc_match_camera(&match, 1, &target) == HC_OK);
        target.x -= ONE/2;
        *projectile = (HcMatchProjectile){
            .position = target, .velocity = {ONE,0,0}, .range_left = tap.range,
            .owner_generation = match.actors[0].generation, .active = 1,
            .weapon = HC_PLASMA_PISTOL, .bolt = (uint8_t)mode
        };
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(!projectile->active && events.count == 1);
        assert(items[0].kind == HC_MATCH_DAMAGED && items[0].target == 1);
        assert(items[0].damage_flags == (HC_MATCH_SHIELD_HIT |
            (mode == HC_BOLT_PLASMA_CHARGED ? HC_MATCH_SHIELD_DEPLETED : 0)));
        assert(projectile->position.x > target.x && projectile->position.x < target.x + ONE/2);
        assert(match.actors[1].vitality == rules.biped.vitality);
        assert(match.actors[1].shields == (mode == HC_BOLT_PLASMA_TAP ? 15*ONE : 0));
    }

    enum { FULL = 1 << 24 };
    const uint32_t fire = HC_ACTION_BIT(HC_FIRE);
    HcMatchWeaponThermal thermal[HC_WEAPONS] = {0};
    thermal[HC_PLASMA_PISTOL] = (HcMatchWeaponThermal){FULL,FULL/4,FULL/8,0,FULL/8,FULL/32};
    HcMatchPlasmaTrigger trigger = {FULL,FULL/8,9*FULL/10,FULL/2,3,4,0};
    rules.weapon_thermal = thermal;
    rules.plasma_trigger = &trigger;
    config.weapon_primary = HC_PLASMA_PISTOL;
    config.weapon_secondary = HC_PISTOL;
    config.roster.humans = 1;
    assert(hc_match_begin(&match, &config) == HC_MISSING_SOURCE);
    config.plasma_preview = 1;
    assert(hc_match_begin(&match, &config) == HC_OK);
    HcMatchWeapon *active = &match.actors[0].weapons[0];
    HcActions edges[] = {{.pressed=fire,.held=fire},{.released=fire}};
    HcMatchInput input = {.actors=controls, .transitions={edges}, .transition_counts={2}};
    assert(hc_match_tick_inputs(&match, &input, &events) == HC_OK);
    assert(events.count == 1 && items[0].kind == HC_MATCH_FIRED && !items[0].effect_variant);
    assert(projectile->bolt == HC_BOLT_PLASMA_TAP && active->age == FULL/32);

    controls[0] = (HcActions){.pressed=fire,.held=fire};
    assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
    controls[0].pressed = 0;
    for (unsigned i = 0; i < 10; ++i)
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
    assert(active->charge_ticks == trigger.charge_ticks + trigger.charged_ticks + 1);
    controls[0] = (HcActions){.released=fire};
    events.capacity = 0;
    assert(hc_match_tick(&match, controls, &events) == HC_CAPACITY);
    assert(active->charge_ticks == trigger.charge_ticks + trigger.charged_ticks + 1);
    assert(active->age == FULL/32);
    events.capacity = HC_MATCH_EVENT_CAPACITY;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(events.count == 1 && items[0].kind == HC_MATCH_FIRED && items[0].effect_variant == 1);
    assert(active->heat == FULL && active->age == FULL/32 + FULL/8 && !active->charge_ticks);
    assert(hc_match_tick_inputs(&match, &input, &events) == HC_OK && events.count == 1 && active->overheated);
    assert(items[0].kind == HC_MATCH_WEAPON_OVERHEATED && items[0].effect_variant == 1);
    for (unsigned i = 0; i < 10 && active->overheated; ++i) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == !active->overheated);
        if (events.count)
            assert(items[0].kind == HC_MATCH_WEAPON_RECOVERED && items[0].effect_variant == 1 &&
                   items[0].weapon_presented);
    }
    assert(!active->overheated);

    controls[0] = (HcActions){.pressed=fire,.held=fire};
    assert(hc_match_tick(&match, controls, &events) == HC_OK && active->charge_ticks);
    controls[0] = (HcActions){.released=fire,.cancelled=1};
    assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count && !active->charge_ticks);
    active->age = FULL-1;
    trigger.misfire_chance = FULL;
    match.random = 1;
    assert(hc_match_tick_inputs(&match, &input, &events) == HC_OK);
    assert(events.count == 1 && items[0].kind == HC_MATCH_MISFIRE && active->age == FULL);
    assert(hc_match_tick_inputs(&match, &input, &events) == HC_OK);
    assert(events.count == 1 && items[0].kind == HC_MATCH_DRY && !active->charge_ticks);

    config.roster.humans = 2;
    assert(hc_match_begin(&match, &config) == HC_OK);
    controls[0] = (HcActions){0};
    controls[1] = (HcActions){.held=fire};
    input.transitions[1] = edges;
    input.transition_counts[1] = 1;
    assert(hc_match_tick_inputs(&match, &input, &events) == HC_OK);
    assert(events.count == 1 && items[0].actor == 0 && items[0].kind == HC_MATCH_FIRED);
    assert(!active->charge_ticks && match.actors[1].weapons[0].charge_ticks == 1);
    assert(active->age == thermal[HC_PLASMA_PISTOL].shot_age && !match.actors[1].weapons[0].age);

    const HcMatchPlasmaAim aim = {
        .autoaim_range=20*ONE, .magnetism_range=20*ONE, .player_guidance=ONE/2,
        .autoaim_turn=910, .magnetism_turn=2185, .deviation_turn=910
    };
    rules.plasma_aim = &aim;
    bolts[HC_BOLT_PLASMA_CHARGED].guidance_turn = 512;
    for (unsigned mode = 0; mode < 3; ++mode) {
        assert(hc_match_begin(&match, &config) == HC_OK);
        int blocked = mode == 1;
        int bot = mode == 2;
        match.actors[1].position.x = blocked ? 6*ONE : 3*ONE;
        match.actors[1].position.y = ONE/2;
        if (bot) match.actors[1].kind = HC_BOT;
        active->charge_ticks = trigger.charge_ticks;
        controls[0] = (HcActions){.released=fire};
        controls[1] = (HcActions){0};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].effect_variant == 1 && projectile->active);
        if (blocked) {
            assert(!projectile->guidance_slot && !projectile->velocity.y);
        } else {
            assert(projectile->guidance_slot == 2 &&
                   projectile->guidance_generation == match.actors[1].generation);
            int32_t y = projectile->velocity.y, z = projectile->velocity.z;
            int32_t low = bot ? 3200 : 1600, high = bot ? 3225 : 1615;
            assert(y > 0 && y*y + z*z >= low*low && y*y + z*z <= high*high);
            int32_t previous_y = projectile->velocity.y;
            ++match.actors[1].generation;
            controls[0].released = 0;
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            assert(!projectile->guidance_slot && projectile->velocity.y <= previous_y);
        }
    }
}

static void tracer_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatchWeaponRules *rifle = &rules.weapons[HC_ASSAULT_RIFLE];
    HcMatch match, before;
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    HcActions controls[HC_ACTORS] = {{0}};
    *rifle = (HcMatchWeaponRules){
        .magazine=16, .initial_ammo=16, .rounds_per_shot=1, .rounds_reloaded=16,
        .reload_ticks=3, .pellets=1, .interval_q16=ONE, .velocity=6*ONE, .range=10*ONE,
        .direct_ready=1, .has_contrail=1, .rounds_between_tracers=3,
        .fire_rate_rise_q24=559241, .fire_rate_fall_q24=5592406
    };
    config.rules = &rules;
    config.roster = (HcRoster){1,0,HC_GAMEPLAY};
    config.weapon_primary = HC_ASSAULT_RIFLE;
    config.weapon_secondary = HC_PISTOL;
    assert(hc_match_begin(&match,&config) == HC_OK);
    controls[0].held = controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
    before = match;
    events.capacity = 0;
    assert(hc_match_tick(&match,controls,&events) == HC_CAPACITY);
    assert(!memcmp(&match,&before,sizeof(match)));
    events.capacity = HC_MATCH_EVENT_CAPACITY;
    for (unsigned shot = 0; shot < 6; ++shot) {
        assert(hc_match_tick(&match,controls,&events) == HC_OK);
        controls[0].pressed = 0;
        assert(events.count == 1 && events.items[0].kind == HC_MATCH_FIRED);
        const HcMatchProjectile *p = &match.projectiles[0];
        assert(!p->active && p->trace_segment == (shot == 0 || shot == 4));
        if (p->trace_segment) {
            assert(!memcmp(&p->trace_start,&items[0].position,sizeof(p->trace_start)));
            assert(p->position.x <= 5*ONE && p->position.x >= 5*ONE - 6);
        }
    }
    controls[0].held = 0;
    for (unsigned tick = 0; tick < 3; ++tick) {
        assert(hc_match_tick(&match,controls,&events) == HC_OK);
        assert(!match.projectiles[0].trace_segment);
    }
    controls[0].held = controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
    assert(hc_match_tick(&match,controls,&events) == HC_OK && match.projectiles[0].trace_segment);

    rifle->range = ONE / 2;
    assert(hc_match_begin(&match,&config) == HC_OK);
    assert(hc_match_tick(&match,controls,&events) == HC_OK);
    const HcMatchProjectile *ranged = &match.projectiles[0];
    assert(!ranged->active && ranged->trace_segment);
    assert(ranged->position.x > ONE / 2 - 6 && ranged->position.x <= ONE / 2);

    rifle->range = 10*ONE;
    rifle->velocity = ONE;
    config.roster.humans = 2;
    assert(hc_match_begin(&match,&config) == HC_OK);
    controls[0].held = controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
    assert(hc_match_tick(&match,controls,&events) == HC_OK);
    assert(match.projectiles[0].active && match.projectiles[0].trace_segment);
    HcCollisionPoint segment_end = match.projectiles[0].position;
    controls[0] = (HcActions){0};
    assert(hc_match_tick(&match,controls,&events) == HC_OK);
    const HcMatchProjectile *p = &match.projectiles[0];
    assert(!p->active && p->trace_segment);
    assert(!memcmp(&p->trace_start,&segment_end,sizeof(segment_end)));
    assert(p->position.x > ONE && p->position.x < 2*ONE);
}

static void sandbox_cycle_contract(HcMatchConfig config) {
    HcMatch match;
    HcMatchEvent item;
    HcMatchEvents events = {&item,1,0};
    config.roster = (HcRoster){1,0,HC_GAMEPLAY};
    config.weapon_primary = HC_ASSAULT_RIFLE;
    config.weapon_secondary = HC_PISTOL;
    assert(hc_match_begin(&match,&config)==HC_OK);
    assert(hc_match_cycle_test_weapon(&match,0,&events)==HC_NOT_READY);
    config.test_weapon_mask = (1u<<HC_ASSAULT_RIFLE)|(1u<<HC_PISTOL);
    assert(hc_match_begin(&match,&config)==HC_OK);
    match.actors[0].weapons[1].loaded = 0;
    assert(hc_match_cycle_test_weapon(&match,0,&events)==HC_OK);
    assert(events.count==1 && item.kind==HC_MATCH_WEAPON_SELECTED && item.weapon==HC_PISTOL);
    assert(match.actors[0].active_weapon==1 && match.actors[0].weapons[1].loaded==2);
    assert(hc_match_cycle_test_weapon(&match,0,&events)==HC_CAPACITY && match.actors[0].active_weapon==1);
    config.roster.humans = 2;
    assert(hc_match_begin(&match,&config)==HC_OK);
    events.count = 0;
    assert(hc_match_cycle_test_weapon(&match,1,&events)==HC_OK);
    assert(events.count==1 && item.actor==1 && item.weapon==HC_PISTOL);
    assert(match.actors[0].active_weapon==0 && match.actors[1].active_weapon==1);
}

static uint32_t test_isqrt64(uint64_t value) {
    uint64_t root = 0, bit = UINT64_C(1) << 62;
    while (bit > value) bit >>= 2;
    while (bit != 0) {
        if (value >= root + bit) {
            value -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)root;
}

static uint32_t vector_sin_q16(HcCollisionPoint a, HcCollisionPoint b) {
    uint32_t la = test_isqrt64((uint64_t)((int64_t)a.x * a.x) +
                               (uint64_t)((int64_t)a.y * a.y) +
                               (uint64_t)((int64_t)a.z * a.z));
    uint32_t lb = test_isqrt64((uint64_t)((int64_t)b.x * b.x) +
                               (uint64_t)((int64_t)b.y * b.y) +
                               (uint64_t)((int64_t)b.z * b.z));
    assert(la > 0 && lb > 0);
    int64_t ax = (int64_t)a.x * ONE / la, ay = (int64_t)a.y * ONE / la, az = (int64_t)a.z * ONE / la;
    int64_t bx = (int64_t)b.x * ONE / lb, by = (int64_t)b.y * ONE / lb, bz = (int64_t)b.z * ONE / lb;
    int64_t cx = (ay * bz - az * by) / ONE;
    int64_t cy = (az * bx - ax * bz) / ONE;
    int64_t cz = (ax * by - ay * bx) / ONE;
    return test_isqrt64((uint64_t)(cx * cx + cy * cy + cz * cz));
}

static void bot_dispersion_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatchSpawn pair[2] = {
        {{0, 0, ONE / 8}, 1, 0},
        {{3 * ONE, 0, ONE / 8}, 2, 32768}
    };
    HcActions idle[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    uint32_t mean_sin[HC_SKILL_COUNT] = {0};
    uint32_t first_shot_tick[HC_SKILL_COUNT] = {0};

    /* Zero weapon-inherent spread isolates bot aim dispersion and pacing. */
    rules.biped.vitality = 2000 * ONE;
    rules.biped.shields = 0;
    rules.weapons[HC_PISTOL] = (HcMatchWeaponRules){
        .magazine = 200, .initial_ammo = 400, .reserve_maximum = 400,
        .rounds_per_shot = 1, .rounds_reloaded = 200, .reload_ticks = 3,
        .pellets = 1, .spread_min = 0, .spread_max = 0,
        .interval_q16 = ONE, .velocity = ONE / 4, .range = 10 * ONE,
        .damage_min = ONE, .damage_max = ONE,
        .flesh_modifier = ONE, .shield_modifier = ONE, .direct_ready = 1
    };
    rules.weapons[HC_ASSAULT_RIFLE] = rules.weapons[HC_PISTOL];

    config.rules = &rules;
    config.spawns = pair;
    config.spawn_count = 2;
    config.roster = (HcRoster){1, 1, HC_GAMEPLAY};
    config.time_limit_ticks = 900;
    config.score_limit = 50;
    config.weapon_primary = HC_PISTOL;
    config.weapon_secondary = HC_ASSAULT_RIFLE;
    config.bots_enabled = 1;
    config.seed = 1337;

    /* Invalid skill enum must fail closed. */
    {
        HcMatch bad;
        config.bot_difficulty = HC_SKILL_COUNT;
        assert(hc_match_begin(&bad, &config) == HC_INVALID_ARGUMENT);
    }

    for (unsigned skill = HC_SKILL_EASY; skill < HC_SKILL_COUNT; ++skill) {
        HcMatch match, replay;
        uint64_t sum_sin = 0;
        uint32_t shots = 0, nonzero_shots = 0, max_sin = 0;
        uint32_t first_acquired = 0, last_shot_tick = 0, burst_pauses = 0;
        config.bot_difficulty = (uint8_t)skill;
        assert(hc_match_begin(&match, &config) == HC_OK);
        assert(hc_match_begin(&replay, &config) == HC_OK);
        for (unsigned tick = 0; tick < 600; ++tick) {
            HcMatchProjectile prev_proj[HC_MATCH_PROJECTILES];
            memcpy(prev_proj, match.projectiles, sizeof(prev_proj));
            assert(hc_match_tick(&match, idle, &events) == HC_OK);
            assert(hc_match_tick(&replay, idle, NULL) == HC_OK);
            if (!first_acquired && match.bots[1].enemy == 0) first_acquired = match.tick;
            for (size_t e = 0; e < events.count; ++e) {
                if (events.items[e].kind != HC_MATCH_FIRED || events.items[e].actor != 1) continue;
                HcCollisionPoint origin = events.items[e].position;
                HcCollisionPoint target = match.actors[0].position;
                target.z += rules.biped.height[0] / 2;
                HcCollisionPoint true_dir = {target.x - origin.x, target.y - origin.y, target.z - origin.z};
                unsigned found = HC_MATCH_PROJECTILES;
                for (unsigned p = 0; p < HC_MATCH_PROJECTILES; ++p) {
                    if (!prev_proj[p].active && match.projectiles[p].owner == 1 &&
                        memcmp(&match.projectiles[p], &prev_proj[p], sizeof(prev_proj[p])) != 0) {
                        found = p;
                        break;
                    }
                }
                assert(found < HC_MATCH_PROJECTILES);
                uint32_t err = vector_sin_q16(true_dir, match.projectiles[found].velocity);
                sum_sin += err;
                if (err > 0) ++nonzero_shots;
                if (err > max_sin) max_sin = err;
                if (!first_shot_tick[skill]) first_shot_tick[skill] = match.tick;
                if (last_shot_tick && match.tick - last_shot_tick >= 3) ++burst_pauses;
                last_shot_tick = match.tick;
                ++shots;
            }
        }
        /* Deterministic PRNG replay must match byte-for-byte. */
        assert(memcmp(&match, &replay, sizeof(match)) == 0);
        /* Active firing, human reaction pause, burst cooldowns, and bounded non-laser spread. */
        assert(first_acquired > 0 && first_shot_tick[skill] > first_acquired);
        assert(shots >= 25);
        assert(burst_pauses >= 3);
        assert(nonzero_shots == shots);
        assert(max_sin > 0 && max_sin < 28000);
        mean_sin[skill] = (uint32_t)(sum_sin / shots);
    }

    /* Strictly monotonic skill-scaled angular dispersion: Easy > Normal > Heroic > Legendary > 0. */
    assert(mean_sin[HC_SKILL_EASY] > mean_sin[HC_SKILL_NORMAL]);
    assert(mean_sin[HC_SKILL_NORMAL] > mean_sin[HC_SKILL_HEROIC]);
    assert(mean_sin[HC_SKILL_HEROIC] > mean_sin[HC_SKILL_LEGENDARY]);
    assert(mean_sin[HC_SKILL_LEGENDARY] >= 400);
    /* Easy takes noticeably longer to react than Legendary. */
    assert(first_shot_tick[HC_SKILL_EASY] > first_shot_tick[HC_SKILL_LEGENDARY]);
}

static void bot_roster_and_combat_contract(HcMatchConfig config) {
    static const HcRoster mandatory_rosters[7] = {
        {1, 0, HC_GAMEPLAY}, {1, 1, HC_GAMEPLAY}, {1, 2, HC_GAMEPLAY}, {1, 3, HC_GAMEPLAY},
        {2, 0, HC_GAMEPLAY}, {2, 1, HC_GAMEPLAY}, {2, 2, HC_GAMEPLAY}
    };
    HcMatchRules rules = *config.rules;
    HcActions idle[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    rules.weapons[HC_PISTOL].magazine = 12;
    rules.weapons[HC_PISTOL].initial_ammo = 48;
    rules.weapons[HC_PISTOL].reserve_maximum = 60;
    rules.weapons[HC_PISTOL].rounds_reloaded = 12;
    rules.weapons[HC_PISTOL].damage_min = 25 * ONE;
    rules.weapons[HC_PISTOL].damage_max = 25 * ONE;
    rules.weapons[HC_ASSAULT_RIFLE] = rules.weapons[HC_PISTOL];

    config.rules = &rules;
    config.time_limit_ticks = 600;
    config.score_limit = 50;
    config.weapon_primary = HC_PISTOL;
    config.weapon_secondary = HC_ASSAULT_RIFLE;
    config.bots_enabled = 1;
    config.bot_difficulty = HC_SKILL_NORMAL;
    config.seed = 2026;

    /* Verify all 7 mandatory human/bot rosters initialize and run cleanly. */
    for (unsigned r = 0; r < 7; ++r) {
        HcMatch match;
        HcCollisionPoint initial_pos[HC_ACTORS];
        uint8_t moved_mask = 0, acquired_mask = 0, fired_mask = 0;
        unsigned bot_hits = 0;
        config.roster = mandatory_rosters[r];
        assert(hc_match_begin(&match, &config) == HC_OK);
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            HcActorKind expected = i < config.roster.humans ? HC_HUMAN :
                i < (unsigned)config.roster.humans + config.roster.bots ? HC_BOT : HC_EMPTY;
            assert(match.actors[i].kind == expected);
            assert(match.actors[i].alive == (expected != HC_EMPTY));
            initial_pos[i] = match.actors[i].position;
        }
        for (unsigned tick = 0; tick < 240; ++tick) {
            assert(hc_match_tick(&match, idle, &events) == HC_OK);
            for (unsigned i = config.roster.humans; i < (unsigned)config.roster.humans + config.roster.bots; ++i) {
                if (match.actors[i].position.x != initial_pos[i].x ||
                    match.actors[i].position.y != initial_pos[i].y)
                    moved_mask |= (uint8_t)(1u << i);
                if (match.actors[i].alive && match.bots[i].enemy < HC_ACTORS)
                    acquired_mask |= (uint8_t)(1u << i);
            }
            for (size_t e = 0; e < events.count; ++e) {
                const HcMatchEvent *ev = &events.items[e];
                if (ev->actor >= config.roster.humans &&
                    ev->actor < (unsigned)config.roster.humans + config.roster.bots) {
                    if (ev->kind == HC_MATCH_FIRED) fired_mask |= (uint8_t)(1u << ev->actor);
                    if (ev->kind == HC_MATCH_DAMAGED) ++bot_hits;
                }
            }
        }
        if (config.roster.bots) {
            uint8_t expected_bots = (uint8_t)(((1u << config.roster.bots) - 1u) << config.roster.humans);
            assert(moved_mask == expected_bots);
            assert(acquired_mask == expected_bots);
            assert(fired_mask == expected_bots);
            assert(bot_hits > 0);
        }
    }

    /* Verify solo (1H+1B) and split-screen (2H+2B) bots move, acquire, and hit across all 4 skills. */
    for (unsigned mode = 0; mode < 2; ++mode) {
        config.roster = mode == 0 ? (HcRoster){1, 1, HC_GAMEPLAY} : (HcRoster){2, 2, HC_GAMEPLAY};
        for (unsigned skill = HC_SKILL_EASY; skill < HC_SKILL_COUNT; ++skill) {
            HcMatch match;
            HcCollisionPoint initial_pos[HC_ACTORS];
            uint8_t moved_mask = 0, acquired_mask = 0;
            unsigned bot_hits = 0;
            config.bot_difficulty = (uint8_t)skill;
            assert(hc_match_begin(&match, &config) == HC_OK);
            for (unsigned i = 0; i < HC_ACTORS; ++i) initial_pos[i] = match.actors[i].position;
            for (unsigned tick = 0; tick < 300; ++tick) {
                assert(hc_match_tick(&match, idle, &events) == HC_OK);
                for (unsigned i = config.roster.humans; i < (unsigned)config.roster.humans + config.roster.bots; ++i) {
                    if (match.actors[i].position.x != initial_pos[i].x ||
                        match.actors[i].position.y != initial_pos[i].y)
                        moved_mask |= (uint8_t)(1u << i);
                    if (match.actors[i].alive && match.bots[i].enemy < HC_ACTORS)
                        acquired_mask |= (uint8_t)(1u << i);
                }
                for (size_t e = 0; e < events.count; ++e) {
                    const HcMatchEvent *ev = &events.items[e];
                    if (ev->kind == HC_MATCH_DAMAGED &&
                        ev->actor >= config.roster.humans &&
                        ev->actor < (unsigned)config.roster.humans + config.roster.bots)
                        ++bot_hits;
                }
            }
            uint8_t expected_bots = (uint8_t)(((1u << config.roster.bots) - 1u) << config.roster.humans);
            assert(moved_mask == expected_bots);
            assert(acquired_mask == expected_bots);
            assert(bot_hits > 0);
        }
    }
}

static void put_u16(uint8_t *dst, uint16_t value) {
    dst[0] = (uint8_t)(value >> 8);
    dst[1] = (uint8_t)value;
}

static void plasma_rifle_contract(HcMatchConfig config) {
    enum { FULL = 1 << 24 };
    HcMatchRules rules = *config.rules;
    HcMatchWeaponThermal thermal[HC_WEAPONS] = {{0}};
    HcMatchStunRules stun = {.stun_ticks = 10, .turn_scale_q16 = ONE / 2, .move_scale_q16 = ONE / 2};
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    thermal[HC_PLASMA_RIFLE] = (HcMatchWeaponThermal){
        .overheat = FULL, .recovery = FULL / 4, .cooling = FULL / 8,
        .age_cooling_penalty = 0, .shot_heat = FULL / 5, .shot_age = FULL / 40
    };
    rules.weapon_thermal = thermal;
    rules.plasma_stun = &stun;
    rules.weapons[HC_PLASMA_RIFLE] = (HcMatchWeaponRules){
        .ammo_kind = HC_WEAP_AMMO_BATTERY, .plasma_rifle_ready = 1,
        .pellets = 1, .interval_min_q16 = 3 * ONE, .interval_max_q16 = 5 * ONE,
        .fire_rate_rise_q24 = FULL / 3, .fire_rate_fall_q24 = FULL / 3,
        .velocity = ONE, .range = 10 * ONE,
        .damage_min = 10 * ONE, .damage_max = 10 * ONE,
        .flesh_modifier = ONE, .shield_modifier = ONE
    };
    config.rules = &rules;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.weapon_primary = HC_PLASMA_RIFLE;
    config.weapon_secondary = HC_PISTOL;
    config.time_limit_ticks = 300;
    assert(hc_match_begin(&match, &config) == HC_OK);

    /* Verify fire-rate ramp (6 -> 10 rps) and plasma stun on hit target. */
    uint32_t shot_ticks[8] = {0};
    unsigned shots = 0, overheated = 0, recovered = 0;
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    for (unsigned t = 0; t < 40; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = 0;
        for (size_t e = 0; e < events.count; ++e) {
            if (events.items[e].kind == HC_MATCH_FIRED && events.items[e].actor == 0 && shots < 8)
                shot_ticks[shots++] = match.tick;
            if (events.items[e].kind == HC_MATCH_WEAPON_OVERHEATED) ++overheated;
            if (events.items[e].kind == HC_MATCH_WEAPON_RECOVERED) ++recovered;
        }
        if (shots == 1) {
            /* Target gets hit within 2 ticks and receives plasma stun. */
        }
    }
    assert(shots >= 4);
    assert(shot_ticks[1] - shot_ticks[0] == 5);
    assert(shot_ticks[3] - shot_ticks[2] == 3);
    assert(match.actors[0].weapons[0].age > 0);
    /* Force overheat and verify cooling + recovery on battery weapon. */
    controls[0].held = 0;
    match.actors[0].weapons[0].heat = FULL;
    for (unsigned t = 0; t < 20; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        for (size_t e = 0; e < events.count; ++e) {
            if (events.items[e].kind == HC_MATCH_WEAPON_OVERHEATED) ++overheated;
            if (events.items[e].kind == HC_MATCH_WEAPON_RECOVERED) ++recovered;
        }
    }
    assert(overheated >= 1 && recovered >= 1 && !match.actors[0].weapons[0].overheated);

    /* Verify plasma stun reduces target turn rate and grounded movement speed. */
    HcMatch unstunned;
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(hc_match_begin(&unstunned, &config) == HC_OK);
    controls[0] = controls[1] = (HcActions){0};
    for (unsigned t = 0; t < 10; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(hc_match_tick(&unstunned, controls, &events) == HC_OK);
    }
    assert(match.actors[1].grounded && unstunned.actors[1].grounded);
    /* Hit Actor 1 with Plasma Rifle bolt in 'match' to apply plasma stun naturally. */
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    for (unsigned t = 0; t < 4 && !match.actors[1].stun_wait; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0] = (HcActions){0};
    }
    assert(match.actors[1].stun_wait > 0);
    controls[1] = (HcActions){.look_x = HC_AXIS_ONE, .move_y = HC_AXIS_ONE};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(hc_match_tick(&unstunned, controls, &events) == HC_OK);
    uint16_t yaw_stun = (uint16_t)(32768u - match.actors[1].yaw);
    uint16_t yaw_norm = (uint16_t)(32768u - unstunned.actors[1].yaw);
    assert(yaw_stun > 0 && yaw_stun < yaw_norm);
    assert(match.actors[1].velocity.x > unstunned.actors[1].velocity.x); /* moving -X: less negative when stunned */
}

static void needler_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    const HcMatchWeaponAim aim = {
        .autoaim_range = 20 * ONE, .magnetism_range = 20 * ONE, .player_guidance = ONE / 2,
        .autoaim_turn = 1820, .magnetism_turn = 3640, .deviation_turn = 1820
    };
    const HcMatchNeedleRules nr = {
        .fuse_ticks = 8, .supercombine_count = 3, .guidance_turn = 1024,
        .attached_damage = {10 * ONE, 10 * ONE, ONE, ONE, 10 * ONE},
        .supercombine_blast = {{140 * ONE, 140 * ONE, ONE, ONE, 100 * ONE}, ONE, 2 * ONE, ONE / 4, ONE / 8}
    };
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    rules.needler_aim = &aim;
    rules.needler = &nr;
    rules.weapons[HC_NEEDLER] = (HcMatchWeaponRules){
        .magazine = 20, .initial_ammo = 60, .reserve_maximum = 60,
        .rounds_per_shot = 1, .rounds_reloaded = 20, .reload_ticks = 10,
        .pellets = 1, .interval_min_q16 = ONE, .interval_max_q16 = 2 * ONE,
        .fire_rate_rise_q24 = (1 << 24) / 2, .fire_rate_fall_q24 = (1 << 24) / 2,
        .velocity = ONE / 3, .range = 10 * ONE,
        .damage_min = 4 * ONE, .damage_max = 4 * ONE,
        .flesh_modifier = ONE, .shield_modifier = ONE, .needle_ready = 1
    };
    config.rules = &rules;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.weapon_primary = HC_NEEDLER;
    config.weapon_secondary = HC_PISTOL;
    config.time_limit_ticks = 300;
    assert(hc_match_begin(&match, &config) == HC_OK);

    /* Part 1: Off-axis homing lock, stick, and single-needle fuse detonation. */
    match.actors[1].position.x = 3 * ONE;
    match.actors[1].position.y = ONE / 2;
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.projectiles[0].active && match.projectiles[0].guidance_slot == 2 &&
           match.projectiles[0].velocity.y > 0);
    controls[0] = (HcActions){0};
    unsigned stuck = 0, detonated = 0;
    for (unsigned t = 0; t < 25; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        for (size_t e = 0; e < events.count; ++e) {
            if (events.items[e].kind == HC_MATCH_NEEDLE_STUCK && events.items[e].target == 1) ++stuck;
            if (events.items[e].kind == HC_MATCH_NEEDLE_DETONATED && events.items[e].target == 1) ++detonated;
        }
    }
    assert(stuck == 1 && detonated == 1 && match.actors[1].embedded_needles == 0);

    /* Part 2: Rapidly embed 3 needles -> immediate Supercombine explosion + kill. */
    assert(hc_match_begin(&match, &config) == HC_OK);
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    unsigned supercombined = 0;
    stuck = 0;
    for (unsigned t = 0; t < 15 && !supercombined; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = 0;
        for (size_t e = 0; e < events.count; ++e) {
            if (events.items[e].kind == HC_MATCH_NEEDLE_STUCK && events.items[e].target == 1) ++stuck;
            if (events.items[e].kind == HC_MATCH_SUPERCOMBINE && events.items[e].target == 1) ++supercombined;
        }
    }
    assert(stuck == 3 && supercombined == 1);
    assert(!match.actors[1].alive && match.actors[1].embedded_needles == 0 && match.actors[0].score == 1);

    /* The multiplayer blast alone cannot consume a full shield and body.
       Use the exported threshold and blast with no direct impact damage. */
    HcMatchNeedleRules live = nr;
    live.fuse_ticks = 22;
    live.supercombine_count = 7;
    live.supercombine_blast = (HcMatchBlast){
        {60 * ONE, 60 * ONE, ONE, ONE, 40 * ONE}, ONE / 2, ONE, 0, 3058
    };
    rules.needler = &live;
    rules.weapons[HC_NEEDLER].damage_min = 0;
    rules.weapons[HC_NEEDLER].damage_max = 0;
    for (unsigned boosted = 0; boosted < 2; ++boosted) {
        assert(hc_match_begin(&match, &config) == HC_OK);
        HcMatchActor *victim = &match.actors[1];
        victim->vitality = 75 * ONE;
        victim->shields = (boosted ? 225 : 75) * ONE;
        if (boosted) {
            victim->overshield_ticks = 120;
            /* A nearby shooter takes the original radial damage. */
            match.actors[0].vitality = match.actors[0].shields = 75 * ONE;
            victim->position = match.actors[0].position;
            victim->position.x += 3 * ONE / 4;
        }
        controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
        unsigned count = 0, blasts = 0, deaths = 0;
        HcMatch before;
        for (unsigned tick = 0; tick < 32 && !blasts; ++tick) {
            before = match;
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            controls[0].pressed = 0;
            for (size_t j = 0; j < events.count; ++j) {
                const HcMatchEvent *e = &events.items[j];
                if (e->target != 1) continue;
                if (e->kind == HC_MATCH_NEEDLE_STUCK) ++count;
                if (e->kind == HC_MATCH_SUPERCOMBINE) {
                    assert(count == 7 && e->actor == 0);
                    ++blasts;
                }
                if (e->kind == HC_MATCH_DIED) {
                    assert(blasts == 1 && e->actor == 0 && e->weapon == HC_NEEDLER);
                    ++deaths;
                }
            }
            if (!blasts) assert(count < 7 && victim->alive && !victim->deaths);
        }
        assert(blasts == 1 && deaths == 1 && victim->deaths == 1);
        /* Replay the lethal tick with fire held by the victim. At this
           distance the seventh needle is already travelling. Then remove
           the incoming shots to prove that six needles alone allow fire. */
        if (!boosted) {
            assert(before.actors[1].embedded_needles == 6);
            HcActions reply[HC_ACTORS] = {0};
            reply[1].pressed = reply[1].held = HC_ACTION_BIT(HC_FIRE);
            HcMatch replay = before;
            assert(hc_match_tick(&replay, reply, &events) == HC_OK);
            assert(!replay.actors[1].alive && replay.actors[1].deaths == 1);
            assert(replay.actors[0].score == 1);
            for (size_t j = 0; j < events.count; ++j)
                assert(events.items[j].kind != HC_MATCH_FIRED || events.items[j].actor != 1);
            /* Reuse the actual incoming trajectory. Spread simultaneous
               arrivals across mask words, down to a completely empty stack. */
            HcMatchProjectile incoming = {0};
            for (unsigned j = 0; j < HC_MATCH_PROJECTILES; ++j) {
                const HcMatchProjectile *p = &before.projectiles[j];
                if (p->active && (!incoming.active || p->position.x > incoming.position.x))
                    incoming = *p;
            }
            assert(incoming.active && incoming.weapon == HC_NEEDLER);
            const unsigned slots[] = {0, 95, 32, 63, 64, 31, 48};
            for (unsigned arrivals = 2; arrivals <= 7; ++arrivals) {
                replay = before;
                for (unsigned j = 0; j < HC_MATCH_EMBEDDED_NEEDLES &&
                     replay.actors[1].embedded_needles > 7 - arrivals; ++j) {
                    if (!replay.needles[j].active || replay.needles[j].target != 1) continue;
                    replay.needles[j].active = 0;
                    --replay.actors[1].embedded_needles;
                }
                assert(replay.actors[1].embedded_needles == 7 - arrivals);
                memset(replay.projectiles, 0, sizeof replay.projectiles);
                for (unsigned j = 0; j < arrivals; ++j) replay.projectiles[slots[j]] = incoming;
                HcMatch miss = replay;
                /* An earlier slot travelling the other way sticks only in
                   the normal pass, after this tick's lethal stack. */
                HcMatchProjectile *other = &replay.projectiles[1];
                *other = incoming;
                other->owner = 1;
                other->owner_generation = replay.actors[1].generation;
                other->guidance_slot = 0;
                other->position.x = replay.actors[0].position.x + replay.actors[1].position.x - incoming.position.x;
                other->velocity.x = -incoming.velocity.x;
                assert(hc_match_tick(&replay, reply, &events) == HC_OK);
                unsigned sticks = 0, combines = 0, kills = 0;
                for (size_t j = 0; j < events.count; ++j) {
                    const HcMatchEvent *e = &items[j];
                    assert(e->kind != HC_MATCH_FIRED || e->actor != 1);
                    if (e->kind == HC_MATCH_NEEDLE_STUCK) {
                        if (e->target == 0) assert(kills == 1);
                        else ++sticks;
                    }
                    if (e->kind == HC_MATCH_SUPERCOMBINE) {
                        assert(sticks == arrivals && e->target == 1 && e->actor == 0);
                        ++combines;
                    }
                    if (e->kind == HC_MATCH_DIED) ++kills;
                }
                assert(combines == 1 && kills == 1 && replay.actors[0].score == 1);
                assert(!replay.actors[1].alive && !replay.actors[1].embedded_needles);
                assert(replay.actors[0].alive && replay.actors[0].embedded_needles == 1);

                /* A near miss is still in flight, but cannot complete the
                   stack. Ordinary impacts stay after the victim's shot. */
                miss.projectiles[95].position.y += 2 * ONE;
                assert(hc_match_tick(&miss, reply, &events) == HC_OK);
                assert(miss.actors[1].alive && miss.actors[1].embedded_needles == 6);
                assert(events.count && items[0].kind == HC_MATCH_FIRED && items[0].actor == 1);
                assert(miss.projectiles[95].active &&
                       miss.projectiles[95].position.x == incoming.position.x + incoming.velocity.x);
            }
            memset(before.projectiles, 0, sizeof before.projectiles);
            assert(hc_match_tick(&before, reply, &events) == HC_OK);
            unsigned fired = 0;
            for (size_t j = 0; j < events.count; ++j)
                fired += events.items[j].kind == HC_MATCH_FIRED && events.items[j].actor == 1;
            assert(before.actors[1].alive && fired == 1);
            assert(before.projectiles[0].active && before.projectiles[0].owner == 1);
            assert(before.projectiles[0].range_left < rules.weapons[HC_NEEDLER].range);
        }
        if (boosted) {
            assert(match.actors[0].vitality == 75 * ONE);
            assert(match.actors[0].shields == 25 * ONE);
        }
        assert(!victim->alive && !victim->vitality && !victim->shields && !victim->embedded_needles);
        assert(match.actors[0].alive && match.actors[0].score == 1);
        controls[0] = (HcActions){0};
        controls[1].pressed = controls[1].held = HC_ACTION_BIT(HC_FIRE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        for (size_t j = 0; j < events.count; ++j) {
            const HcMatchEvent *e = &events.items[j];
            assert(!(e->kind == HC_MATCH_FIRED && e->actor == 1));
            assert(!(e->kind == HC_MATCH_DIED && e->target == 1));
        }
        controls[1] = (HcActions){0};
    }
}

static void fuel_rod_and_flamethrower_contract(HcMatchConfig config) {
    enum { FULL = 1 << 24 };
    HcMatchRules rules = *config.rules;
    HcMatchWeaponThermal thermal[HC_WEAPONS] = {{0}};
    HcMatchBurnRules burn = {
        .duration_ticks = 9, .tick_interval = 3,
        .tick_damage = {12 * ONE, 12 * ONE, ONE, ONE, 12 * ONE},
        .radius = ONE
    };
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    thermal[HC_FUEL_ROD] = (HcMatchWeaponThermal){
        .overheat = FULL, .recovery = FULL / 4, .cooling = FULL / 8,
        .shot_heat = FULL / 4, .shot_age = FULL / 20
    };
    rules.weapon_thermal = thermal;
    rules.flamethrower_burn = &burn;
    rules.weapons[HC_FUEL_ROD] = (HcMatchWeaponRules){
        .ammo_kind = HC_WEAP_AMMO_BATTERY, .fuel_rod_ready = 1,
        .pellets = 1, .interval_q16 = 4 * ONE, .velocity = ONE, .range = 10 * ONE,
        .gravity = ONE / 16, .damage_min = 130 * ONE, .damage_max = 130 * ONE,
        .damage_base = 80 * ONE, .flesh_modifier = ONE, .shield_modifier = ONE,
        .blast_inner = ONE / 2, .blast_outer = 2 * ONE, .blast_core = ONE / 4, .blast_impulse = ONE / 8
    };
    rules.weapons[HC_FLAMETHROWER] = (HcMatchWeaponRules){
        .magazine = 100, .initial_ammo = 100, .reserve_maximum = 100,
        .rounds_per_shot = 1, .rounds_reloaded = 100, .reload_ticks = 10,
        .pellets = 1, .interval_q16 = ONE, .velocity = ONE / 2, .range = 6 * ONE,
        .projectile_lifetime_ticks = 4, .damage_min = 5 * ONE, .damage_max = 5 * ONE,
        .flesh_modifier = ONE, .shield_modifier = ONE, .burn_ready = 1
    };
    config.rules = &rules;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.weapon_primary = HC_FUEL_ROD;
    config.weapon_secondary = HC_FLAMETHROWER;
    config.time_limit_ticks = 300;
    assert(hc_match_begin(&match, &config) == HC_OK);

    /* Fuel Rod Gun: arcs under gravity, detonates with splash, drains battery age. */
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.projectiles[0].active && match.projectiles[0].velocity.z < 0);
    assert(match.actors[0].weapons[0].age == FULL / 20);
    controls[0] = (HcActions){0};
    unsigned detonated = 0;
    for (unsigned t = 0; t < 10 && !detonated; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        for (size_t e = 0; e < events.count; ++e)
            if (events.items[e].kind == HC_MATCH_DETONATED && events.items[e].weapon == HC_FUEL_ROD) ++detonated;
    }
    assert(detonated == 1 && !match.actors[1].alive);

    /* Flamethrower: lifetime expiry in open air + lingering burn DoT on hit. */
    config.weapon_primary = HC_FLAMETHROWER;
    config.weapon_secondary = HC_FUEL_ROD;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[1].position.x = 4 * ONE; /* out of 4-tick flame reach (4 * 0.5 = 2 units) */
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    controls[0] = (HcActions){0};
    for (unsigned t = 0; t < 3; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(!match.projectiles[0].active);

    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[1].position.x = ONE; /* within flame stream */
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    controls[0] = (HcActions){0};
    unsigned burn_hits = 0;
    for (unsigned t = 0; t < 16; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        for (size_t e = 0; e < events.count; ++e)
            if (events.items[e].kind == HC_MATCH_DAMAGED && events.items[e].target == 1 &&
                events.items[e].weapon == HC_FLAMETHROWER) ++burn_hits;
    }
    assert(burn_hits >= 3);
}

static void zoom_and_graduated_loadouts_contract(HcMatchConfig config) {
    enum { FULL = 1 << 24 };
    HcMatchRules rules = *config.rules;
    HcMatchWeaponThermal thermal[HC_WEAPONS] = {{0}};
    HcMatchBoltRules bolts[HC_BOLT_COUNT] = {0};
    HcMatchPlasmaTrigger trigger = {FULL, FULL / 8, 9 * FULL / 10, FULL / 2, 3, 4, 0};
    HcMatchPlasmaAim aim = {
        .autoaim_range = 20 * ONE, .magnetism_range = 20 * ONE, .player_guidance = ONE / 2,
        .autoaim_turn = 910, .magnetism_turn = 2185, .deviation_turn = 910
    };
    HcMatchNeedleRules nr = {
        .fuse_ticks = 8, .supercombine_count = 7, .guidance_turn = 512,
        .attached_damage = {10 * ONE, 10 * ONE, ONE, ONE, 10 * ONE},
        .supercombine_blast = {{100 * ONE, 100 * ONE, ONE, ONE, 80 * ONE}, ONE, 2 * ONE, ONE / 4, ONE / 8}
    };
    HcMatchBurnRules burn = {
        .duration_ticks = 6, .tick_interval = 2,
        .tick_damage = {5 * ONE, 5 * ONE, ONE, ONE, 5 * ONE}, .radius = ONE / 2
    };
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    uint16_t zoom_q8 = 0;

    bolts[HC_BOLT_PLASMA_TAP] = bolts[HC_BOLT_PLASMA_CHARGED] = (HcMatchBoltRules){
        .impact = {10 * ONE, 10 * ONE, ONE, ONE, 10 * ONE},
        .speed = ONE, .final_speed = ONE / 2, .range = 6 * ONE,
        .drag_start = 2 * ONE, .deceleration_q24 = 1 << 22
    };
    thermal[HC_PLASMA_PISTOL] = (HcMatchWeaponThermal){FULL, FULL / 4, FULL / 8, 0, FULL / 8, FULL / 32};
    thermal[HC_PLASMA_RIFLE] = thermal[HC_PLASMA_PISTOL];
    thermal[HC_FUEL_ROD] = thermal[HC_PLASMA_PISTOL];
    rules.weapon_thermal = thermal;
    rules.plasma_bolts = bolts;
    rules.plasma_trigger = &trigger;
    rules.plasma_aim = &aim;
    rules.needler_aim = &aim;
    rules.needler = &nr;
    rules.flamethrower_burn = &burn;

    /* Populate all 10 weapons to test graduated Plasma Pistol + Sniper zoom + 10-weapon radial. */
    rules.weapons[HC_PISTOL].zoom_levels = 1;
    rules.weapons[HC_PISTOL].zoom_min_q8 = 512;
    rules.weapons[HC_PISTOL].zoom_max_q8 = 512;
    rules.weapons[HC_PISTOL].melee_ticks = 5;
    rules.weapons[HC_PISTOL].melee_key = 1;
    rules.weapons[HC_SNIPER_RIFLE] = rules.weapons[HC_PISTOL];
    rules.weapons[HC_SNIPER_RIFLE].zoom_levels = 2;
    rules.weapons[HC_SNIPER_RIFLE].zoom_min_q8 = 512;
    rules.weapons[HC_SNIPER_RIFLE].zoom_max_q8 = 2560;
    rules.weapons[HC_ROCKET_LAUNCHER] = rules.weapons[HC_PISTOL];
    rules.weapons[HC_SHOTGUN] = rules.weapons[HC_PISTOL];
    rules.weapons[HC_NEEDLER] = rules.weapons[HC_PISTOL];
    rules.weapons[HC_NEEDLER].needle_ready = 1;
    rules.weapons[HC_PLASMA_RIFLE] = (HcMatchWeaponRules){
        .ammo_kind = HC_WEAP_AMMO_BATTERY, .plasma_rifle_ready = 1, .pellets = 1,
        .interval_q16 = 3 * ONE, .velocity = ONE, .range = 8 * ONE,
        .damage_min = 10 * ONE, .damage_max = 10 * ONE, .flesh_modifier = ONE, .shield_modifier = ONE
    };
    rules.weapons[HC_FUEL_ROD] = (HcMatchWeaponRules){
        .ammo_kind = HC_WEAP_AMMO_BATTERY, .fuel_rod_ready = 1, .pellets = 1,
        .interval_q16 = 5 * ONE, .velocity = ONE, .range = 8 * ONE, .gravity = ONE / 16,
        .damage_min = 80 * ONE, .damage_max = 80 * ONE, .flesh_modifier = ONE, .shield_modifier = ONE,
        .blast_inner = ONE / 2, .blast_outer = ONE, .blast_core = ONE / 4, .blast_impulse = ONE / 8
    };
    rules.weapons[HC_FLAMETHROWER] = rules.weapons[HC_PISTOL];
    rules.weapons[HC_FLAMETHROWER].burn_ready = 1;
    rules.weapons[HC_FLAMETHROWER].projectile_lifetime_ticks = 4;

    config.rules = &rules;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.weapon_primary = HC_SNIPER_RIFLE;
    config.weapon_secondary = HC_PLASMA_PISTOL;
    config.plasma_preview = 0; /* Graduated Plasma Pistol without preview flag! */
    config.time_limit_ticks = 300;
    assert(hc_match_begin(&match, &config) == HC_OK);

    /* Sniper 1x -> 2x -> 10x -> 1x cycle + inverse turn scaling. */
    assert(hc_match_zoom_factor_q8(&match, 0, &zoom_q8) == HC_OK && zoom_q8 == 256);
    controls[0].pressed = HC_ACTION_BIT(HC_ZOOM);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(events.count == 1 && items[0].kind == HC_MATCH_ZOOM_CHANGED && items[0].effect_variant == 1);
    assert(hc_match_zoom_factor_q8(&match, 0, &zoom_q8) == HC_OK && zoom_q8 == 512);

    controls[0] = (HcActions){.look_x = HC_AXIS_ONE};
    uint16_t yaw_before = match.actors[0].yaw;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    uint16_t turn_2x = (uint16_t)(yaw_before - match.actors[0].yaw);
    assert(turn_2x == rules.biped.turn_yaw / 2);

    controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_ZOOM)};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(hc_match_zoom_factor_q8(&match, 0, &zoom_q8) == HC_OK && zoom_q8 == 2560);
    controls[0] = (HcActions){.look_x = HC_AXIS_ONE};
    yaw_before = match.actors[0].yaw;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    uint16_t turn_10x = (uint16_t)(yaw_before - match.actors[0].yaw);
    assert(turn_10x < turn_2x && turn_10x >= 100 && turn_10x <= 105);

    /* Descope on taking damage. */
    controls[0] = (HcActions){0};
    match.actors[1].active_weapon = 0;
    rules.weapons[HC_SNIPER_RIFLE].damage_min = rules.weapons[HC_SNIPER_RIFLE].damage_max = 10 * ONE;
    controls[1].pressed = controls[1].held = HC_ACTION_BIT(HC_FIRE);
    unsigned descoped = 0;
    for (unsigned t = 0; t < 6 && !descoped; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[1] = (HcActions){0};
        for (size_t e = 0; e < events.count; ++e)
            if (events.items[e].kind == HC_MATCH_ZOOM_CHANGED && events.items[e].actor == 0 &&
                events.items[e].effect_variant == 0) descoped = 1;
    }
    assert(descoped && match.actors[0].zoom_level == 0);

    /* Descope on reload and weapon switch; Pistol 2x zoom cycle. */
    controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_ZOOM)};
    assert(hc_match_tick(&match, controls, &events) == HC_OK && match.actors[0].zoom_level == 1);
    match.actors[0].weapons[0].loaded = 1;
    controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_RELOAD)};
    assert(hc_match_tick(&match, controls, &events) == HC_OK && match.actors[0].zoom_level == 0);

    /* Solo all-10-weapon radial sandbox cycle. */
    config.roster = (HcRoster){1, 0, HC_GAMEPLAY};
    config.weapon_primary = HC_PISTOL;
    config.weapon_secondary = HC_ASSAULT_RIFLE;
    config.test_weapon_mask = (uint16_t)((1u << HC_WEAPONS) - 1u);
    assert(hc_match_begin(&match, &config) == HC_OK);
    uint16_t seen = (uint16_t)(1u << match.actors[0].weapons[0].id);
    for (unsigned step = 0; step < HC_WEAPONS; ++step) {
        events.count = 0;
        assert(hc_match_cycle_test_weapon(&match, 0, &events) == HC_OK);
        seen |= (uint16_t)(1u << match.actors[0].weapons[match.actors[0].active_weapon].id);
    }
    assert(seen == (uint16_t)((1u << HC_WEAPONS) - 1u));
}

static void ammo_economy_and_powerups_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatchPowerupRules powerups = {
        .overshield_ticks = 10, .camo_ticks = 20,
        .overshield_amount = 50 * ONE, .health_pack_amount = 60 * ONE,
        .health_datum = 0x1111u, .overshield_datum = 0x2222u, .camo_datum = 0x3333u
    };
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    rules.pickup_radius = ONE / 2;
    rules.powerups = &powerups;
    rules.weapons[HC_ROCKET_LAUNCHER] = rules.weapons[HC_PISTOL];
    rules.weapons[HC_ROCKET_LAUNCHER].weapon_datum = 0x4444u;
    rules.weapons[HC_PISTOL].weapon_datum = 0x5555u;

    /* Test binary HcMapPickupTable parsing via hc_match_prepare_weapon_sites. */
    {
        uint8_t pickup_buf[4 * HC_MAP_PICKUP_BYTES] = {0};
        uint8_t item_buf[4 * HC_MAP_ITEM_BYTES] = {0};
        const uint32_t classes[4] = {UINT32_C(0x77656170), UINT32_C(0x65716970),
                                     UINT32_C(0x65716970), UINT32_C(0x65716970)};
        const uint32_t datums[4] = {0x4444u, 0x1111u, 0x2222u, 0x3333u};
        for (unsigned i = 0; i < 4; ++i) {
            uint8_t *p = pickup_buf + i * HC_MAP_PICKUP_BYTES;
            uint8_t *it = item_buf + i * HC_MAP_ITEM_BYTES;
            put_u32(p + 0, (uint32_t)(i * ONE));
            put_u32(p + 12, i);
            put_u32(p + 20, i + 1u);
            put_u32(p + 24, i);
            put_u32(p + 28, 1);
            put_u16(p + 36, 15);
            put_u16(p + 48, HC_MAP_PICKUP_SLAYER);
            put_u32(it + 0, i + 1u);
            put_u32(it + 4, 0);
            put_u32(it + 8, datums[i]);
            put_u32(it + 12, classes[i]);
            put_u32(it + 16, UINT32_C(0x3f800000)); /* 1.0f */
        }
        HcMapPickupTable table = {pickup_buf, item_buf, 4, 4};
        HcMatchWeaponSite parsed[8];
        size_t count = 0;
        assert(hc_match_prepare_weapon_sites(&table, &rules, parsed, 8, &count) == HC_OK);
        assert(count == 4);
        assert(parsed[0].kind == HC_PICKUP_WEAPON && parsed[0].weapon == HC_ROCKET_LAUNCHER &&
               parsed[0].respawn_period == 15u * rules.tick_hz);
        assert(parsed[1].kind == HC_PICKUP_HEALTH);
        assert(parsed[2].kind == HC_PICKUP_OVERSHIELD);
        assert(parsed[3].kind == HC_PICKUP_CAMO);
    }

    /* Walk-over ammo refill (capped at reserve_maximum), HC_USE swap + drop, respawn timer. */
    HcMatchWeaponSite sites[5] = {
        {.position = {0, 0, ONE / 8}, .respawn_period = 6, .source_index = 1, .kind = HC_PICKUP_WEAPON, .weapon = HC_PISTOL},
        {.position = {0, 0, ONE / 8}, .respawn_period = 6, .source_index = 2, .kind = HC_PICKUP_WEAPON, .weapon = HC_ROCKET_LAUNCHER},
        {.position = {0, 0, ONE / 8}, .respawn_period = 60, .source_index = 3, .kind = HC_PICKUP_HEALTH, .weapon = HC_MATCH_NO_SLOT},
        {.position = {0, 0, ONE / 8}, .respawn_period = 60, .source_index = 4, .kind = HC_PICKUP_OVERSHIELD, .weapon = HC_MATCH_NO_SLOT},
        {.position = {0, 0, ONE / 8}, .respawn_period = 60, .source_index = 5, .kind = HC_PICKUP_CAMO, .weapon = HC_MATCH_NO_SLOT}
    };
    config.rules = &rules;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.weapon_primary = HC_PISTOL;
    config.weapon_secondary = HC_ASSAULT_RIFLE;
    config.weapon_sites = sites;
    config.weapon_site_count = 2;
    config.time_limit_ticks = 300;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[0].weapons[0].reserve = 1;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].weapons[0].reserve == rules.weapons[HC_PISTOL].reserve_maximum);
    assert(match.weapon_available_at[0] == 6);
    assert(events.count >= 1 && items[0].kind == HC_MATCH_WEAPON_PICKUP && items[0].weapon == HC_PISTOL);

    /* Swap active Pistol for Rocket via HC_USE -> drops Pistol & starts site respawn. */
    controls[0].pressed = HC_ACTION_BIT(HC_USE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    controls[0].pressed = 0;
    assert(match.actors[0].weapons[0].id == HC_ROCKET_LAUNCHER);
    assert(match.dropped_weapons[0].active && match.dropped_weapons[0].weapon.id == HC_PISTOL);
    assert(match.weapon_available_at[1] == 6);

    /* Death drops Actor 1's active weapon with remaining ammo. */
    match.actors[1].weapons[0].loaded = 1;
    match.actors[1].weapons[0].reserve = 3;
    match.actors[1].shields = 0;
    match.actors[1].vitality = 10 * ONE;
    match.actors[0].switch_wait = 0;
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    unsigned dropped_on_death = 0;
    for (unsigned t = 0; t < 6 && !dropped_on_death; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0] = (HcActions){0};
        for (size_t e = 0; e < events.count; ++e)
            if (events.items[e].kind == HC_MATCH_WEAPON_DROPPED && events.items[e].actor == 1)
                dropped_on_death = 1;
    }
    assert(dropped_on_death);
    assert(match.dropped_weapons[1].active && match.dropped_weapons[1].weapon.loaded == 1 &&
           match.dropped_weapons[1].weapon.reserve == 3);

    /* Health Pack, Overshield drain, and Active Camo bot-stealth check. */
    rules.weapons[HC_PISTOL].range = 8 * ONE;
    powerups.camo_ticks = 16;
    config.weapon_sites = &sites[2];
    config.weapon_site_count = 3;
    config.roster = (HcRoster){1, 1, HC_GAMEPLAY};
    config.bots_enabled = 1;
    config.bot_difficulty = HC_SKILL_LEGENDARY;
    HcMatchSpawn far_pair[2] = {{{0, 0, ONE / 8}, 1, 0}, {{0, 4 * ONE, ONE / 8}, 2, 49152}};
    config.spawns = far_pair;
    config.spawn_count = 2;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[0].vitality = 30 * ONE;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].vitality == 90 * ONE);
    assert(match.actors[0].shields == rules.biped.shields + powerups.overshield_amount);
    assert(match.actors[0].overshield_ticks == powerups.overshield_ticks);
    assert(match.actors[0].camo_ticks == powerups.camo_ticks);
    /* Advance to next bot refresh after camo pickup: bot drops lock while target is camouflaged. */
    for (unsigned t = 0; t < 4; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.bots[1].enemy == HC_MATCH_NO_SLOT);
    for (unsigned t = 0; t < 10; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.bots[1].enemy == HC_MATCH_NO_SLOT);
    }
    /* Overshield drains cleanly back to base shields. */
    assert(match.actors[0].shields == rules.biped.shields && match.actors[0].overshield_ticks == 0);
    /* Once camo expires, bot acquires Actor 0 cleanly. */
    unsigned acquired_after_camo = 0;
    for (unsigned t = 0; t < 20 && !acquired_after_camo; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        if (match.bots[1].enemy == 0) acquired_after_camo = 1;
    }
    assert(acquired_after_camo);
}

static void objective_carrier_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    const HcMapFlag bases[2] = {
        {{0, 0, ONE/8}, 0, 0, 0, HC_MAP_FLAG_CTF, 0},
        {{2*ONE, 0, ONE/8}, 1, 0, 0, HC_MAP_FLAG_CTF, 1}
    };
    const HcMatchObjectives objectives = {.ball = {2*ONE, 0, ONE/8}, .has_ball = 1};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    HcMatch match;
    config.rules = &rules;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.objectives = &objectives;
    config.ctf_bases = bases;
    config.score_limit = 10;
    config.time_limit_ticks = 1200;
    rules.pickup_radius = ONE/2;
    for (unsigned ball = 0; ball < 2; ++ball) {
        HcActions controls[HC_ACTORS] = {{0}};
        HcMatchFlag *item = &match.flags[ball ? 0 : 1];
        HcMatchActor *runner = &match.actors[0], *opponent = &match.actors[1];
        config.variant = ball ? HC_MODE_ODDBALL : HC_MODE_CTF;
        const HcMatchObjectiveMelee *profiles = rules.objective_melee;
        const HcMatchObjectiveMelee *bash = &profiles[ball];
        rules.objective_melee = NULL;
        assert(hc_match_begin(&match, &config) == HC_MISSING_SOURCE);
        rules.objective_melee = profiles;
        assert(hc_match_begin(&match, &config) == HC_OK);
        runner->position = objectives.ball;
        opponent->position = (HcCollisionPoint){2*ONE + 3*ONE/5, 0, ONE/8};
        opponent->yaw = 32768;
        opponent->shields = 0;
        opponent->shield_wait = rules.biped.shield_delay;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(item->state == HC_FLAG_CARRIED && item->carrier == 0);
        /* Carrier melee uses objective damage and key frame even when
           the stowed firearm has no melee rule in this fixture. */
        controls[0].pressed = HC_ACTION_BIT(HC_MELEE) | HC_ACTION_BIT(HC_FIRE);
        for (unsigned t = 0; t <= bash->melee_key; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            controls[0].pressed = 0;
            assert(runner->melee_wait == bash->melee_ticks - t - 1);
            assert(opponent->vitality == rules.biped.vitality -
                   (t == bash->melee_key ? bash->melee_damage.base : 0));
            for (size_t e = 0; e < events.count; ++e) assert(items[e].kind != HC_MATCH_FIRED);
        }
        /* A short switch chord between simulation ticks is a release.
           No inventory swap or instant pickup by the same player. */
        HcActions edges[2] = {{.pressed = HC_ACTION_BIT(HC_SWITCH_WEAPON)},
                              {.released = HC_ACTION_BIT(HC_SWITCH_WEAPON)}};
        HcMatchInput sub = {.actors = controls, .transitions = {edges}, .transition_counts = {2}};
        opponent->position.y = 3*ONE;
        assert(hc_match_tick_inputs(&match, &sub, &events) == HC_OK);
        assert(item->state == HC_FLAG_DROPPED && item->carrier == HC_MATCH_NO_SLOT);
        assert(items[0].kind == HC_MATCH_FLAG_DROPPED && items[0].actor == 0);
        assert(!runner->melee_wait && !runner->active_weapon && !runner->hill_ticks);
        for (unsigned i = 0; i < rules.tick_hz; ++i)
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(item->state == HC_FLAG_DROPPED && !runner->score && !item->falling);
        runner->position.y = ONE;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        runner->position.y = 0;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(item->carrier == 0 && items[0].kind == HC_MATCH_FLAG_TAKEN);
        /* A carrier killed away from either base drops the objective.
           The opposing player can return the flag or take the skull. */
        runner->position = (HcCollisionPoint){2*ONE, 0, ONE/8};
        runner->shields = 0;
        runner->vitality = ONE;
        opponent->position = (HcCollisionPoint){4*ONE, 0, ONE/8};
        controls[1].pressed = controls[1].held = HC_ACTION_BIT(HC_FIRE);
        for (unsigned t = 0; t < 5 && runner->alive; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            controls[1] = (HcActions){0};
        }
        assert(!runner->alive && item->state == HC_FLAG_DROPPED && !item->release_mask);
        assert(item->dropped_at == match.tick && !opponent->score);
        opponent->position = item->position;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(ball ? item->carrier == 1 : item->state == HC_FLAG_AT_BASE);

        /* Dropping mid-jump settles at the floor. An abandoned item
           eventually resets to its original source marker. */
        assert(hc_match_begin(&match, &config) == HC_OK);
        runner->position = objectives.ball;
        opponent->position = (HcCollisionPoint){4*ONE, 0, ONE/8};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        runner->position.z = 2*ONE;
        controls[0].pressed = HC_ACTION_BIT(HC_SWITCH_WEAPON);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = 0;
        runner->position.y = 2*ONE;
        assert(item->falling && item->position.z > ONE);
        for (unsigned t = 0; t < 30 && item->falling; ++t)
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(!item->falling && item->position.z >= 0 && item->position.z < ONE/8);
        match.tick = item->dropped_at + 17u * rules.tick_hz;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(item->state == HC_FLAG_AT_BASE && item->position.z == objectives.ball.z);

        /* A bot carrying either objective can defend itself despite the
           stowed firearm having no melee profile. */
        HcMatchConfig bot_config = config;
        bot_config.roster = (HcRoster){1, 1, HC_GAMEPLAY};
        bot_config.bots_enabled = 1;
        assert(hc_match_begin(&match, &bot_config) == HC_OK);
        item = &match.flags[0];
        opponent->position = item->base;
        opponent->yaw = 0;
        runner->position = item->base;
        runner->position.x += 3 * ONE / 4;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(item->carrier == 1);
        match.bots[1].reaction_wait = 1;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(item->carrier == 1 && opponent->melee_wait == bash->melee_ticks - 1);
    }
}

static void gametypes_and_chiron_teleporters_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    /* 1. Team Slayer: enemy kills score for team, teammate kills do not. */
    config.rules = &rules;
    config.variant = HC_MODE_TEAM_SLAYER;
    config.roster = (HcRoster){2, 2, HC_GAMEPLAY};
    config.bots_enabled = 0;
    config.score_limit = 2;
    config.time_limit_ticks = 300;
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(match.actors[0].team == 0 && match.actors[1].team == 1 &&
           match.actors[2].team == 0 && match.actors[3].team == 1);
    match.actors[1].shields = 0;
    match.actors[1].vitality = 40 * ONE;
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    for (unsigned t = 0; t < 5 && match.actors[1].alive; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0] = (HcActions){0};
    }
    assert(!match.actors[1].alive && match.team_score[0] == 1 && match.actors[0].score == 1);
    /* Friendly fire on slot 2 (team 0) must NOT increment team_score[0]. */
    match.actors[2].position = (HcCollisionPoint){ONE, 0, ONE / 8};
    match.actors[2].shields = 0;
    match.actors[2].vitality = 40 * ONE;
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    for (unsigned t = 0; t < 5 && match.actors[2].alive; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0] = (HcActions){0};
    }
    assert(!match.actors[2].alive && match.team_score[0] == 1);
    /* Second enemy kill wins Team Slayer for team 0. */
    match.actors[3].position = (HcCollisionPoint){ONE, 0, ONE / 8};
    match.actors[3].shields = 0;
    match.actors[3].vitality = 40 * ONE;
    match.actors[0].weapons[0].loaded = 2;
    match.actors[0].weapons[0].reload_wait = 0;
    match.actors[0].weapons[0].reload_phase = HC_RELOAD_NONE;
    match.actors[0].weapons[0].fire_wait = 0;
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    for (unsigned t = 0; t < 5 && match.phase == HC_MATCH_RUNNING; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0] = (HcActions){0};
    }
    assert(match.phase == HC_MATCH_FINISHED && match.end_reason == HC_MATCH_SCORE && match.winning_team == 0);

    /* 2. CTF: live flag take, drop on death, return by teammate, and capture win. */
    const HcMapFlag bases[2] = {
        {{0, 0, ONE / 8}, 0, 0, 0, HC_MAP_FLAG_CTF, 0},
        {{3 * ONE, 0, ONE / 8}, 1, 0, 0, HC_MAP_FLAG_CTF, 1}
    };
    rules.pickup_radius = ONE / 2;
    config.variant = HC_MODE_CTF;
    config.ctf_bases = bases;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.score_limit = 1;
    assert(hc_match_begin(&match, &config) == HC_OK);
    /* A lethal landing stays put. CTF's penalty extends the respawn
       deadline, never the first frame of the death animation. */
    HcMatchConfig penalty = config;
    penalty.suicide_penalty = 1;
    penalty.time_limit_ticks = 600;
    HcMatch fallen;
    assert(hc_match_begin(&fallen, &penalty) == HC_OK);
    HcMatchActor *body = &fallen.actors[1];
    body->position.z = 12 * ONE;
    for (unsigned t = 0; t < 60 && body->alive; ++t)
        assert(hc_match_tick(&fallen, controls, &events) == HC_OK);
    assert(!body->alive && body->grounded && !body->airborne_ticks);
    assert(body->respawn_at == fallen.tick + 300 + 150);
    HcCollisionPoint resting = body->position;
    uint32_t generation = body->generation;
    for (unsigned t = 1; t < 450; ++t) {
        assert(hc_match_tick(&fallen, controls, &events) == HC_OK);
        assert(!body->alive && body->airborne_ticks == t && body->deaths == 1);
        assert(!memcmp(&body->position, &resting, sizeof(resting)));
    }
    assert(hc_match_tick(&fallen, controls, &events) == HC_OK);
    assert(body->alive && !body->airborne_ticks && body->generation == generation + 1);

    /* Move Team 0 (actor 0) onto Team 1's flag -> take! */
    match.actors[0].position = (HcCollisionPoint){3 * ONE, 0, ONE / 8};
    match.actors[1].position = (HcCollisionPoint){3 * ONE, 2 * ONE, ONE / 8};
    match.actors[0].zoom_level = 1;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.flags[1].state == HC_FLAG_CARRIED && match.flags[1].carrier == 0);
    assert(!match.actors[0].zoom_level);
    /* Return actor 0 to Team 0's base -> capture & win! */
    match.actors[0].position = (HcCollisionPoint){0, 0, ONE / 8};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.team_score[0] == 1 && match.phase == HC_MATCH_FINISHED && match.winning_team == 0);

    /* The carrier can return to base with a visible opponent in pursuit. */
    config.roster = (HcRoster){1, 1, HC_GAMEPLAY};
    config.bots_enabled = 1;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[0].position = (HcCollisionPoint){0, 3 * ONE, ONE / 8};
    match.actors[1].position = (HcCollisionPoint){0, 0, ONE / 8};
    for (unsigned t = 0; t < 90 && match.phase == HC_MATCH_RUNNING; ++t)
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.team_score[1] == 1 && match.winning_team == 1);
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.bots_enabled = 0;

    /* 3. KOTH: uncontested hill scores, contested hill pauses. */
    config.variant = HC_MODE_KOTH;
    config.ctf_bases = NULL;
    config.hill_position = (HcCollisionPoint){0, 0, ONE / 8};
    config.hill_radius = ONE;
    config.score_limit = 1;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[1].position = (HcCollisionPoint){0, 0, ONE / 8}; /* contested! */
    for (unsigned t = 0; t < (unsigned)rules.tick_hz + 2u; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].score == 0 && match.actors[1].score == 0);
    match.actors[1].position = (HcCollisionPoint){3 * ONE, 0, ONE / 8}; /* actor 0 alone */
    for (unsigned t = 0; t < rules.tick_hz && match.phase == HC_MATCH_RUNNING; ++t)
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].score == 1 && match.phase == HC_MATCH_FINISHED && match.winner == 0);

    /* Nonsequential hill markers, an interior point, a secondary hill,
       and a duplicate ball ID must not change the active primary markers. */
    uint8_t rows[8][HC_MAP_FLAG_BYTES] = {{0}};
    const int xy[8][2] = {{-2,-1},{2,1},{-2,1},{2,-1},{0,0},{8,9},{1,0},{4,0}};
    HcCollisionPoint hill[HC_MATCH_HILL_LIMIT];
    HcMatchObjectives objectives;
    HcMapTable flags = {rows[0], 8, HC_MAP_FLAG_BYTES};
    for (unsigned i = 0; i < 8; ++i) {
        put_u32(rows[i], xy[i][0] * ONE);
        put_u32(rows[i] + 4, xy[i][1] * ONE);
        put_u32(rows[i] + 8, ONE / 8);
        put_u32(rows[i] + 12, i);
        rows[i][23] = i < 6 ? 8 : 2;
        rows[i][25] = i == 5;
    }
    assert(hc_match_read_objectives(&flags, hill, &objectives) == HC_OK);
    assert(objectives.count == 4 && objectives.has_ball && objectives.ball.x == ONE);
    config.hill_radius = 0;
    assert(hc_match_begin(&match, &config) == HC_MISSING_SOURCE);
    config.objectives = &objectives;
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(hc_match_in_hill(&match.config, (HcCollisionPoint){2 * ONE, ONE, ONE / 8}));
    assert(!hc_match_in_hill(&match.config, (HcCollisionPoint){0, ONE + 1, ONE / 8}));
    assert(!hc_match_in_hill(&match.config, (HcCollisionPoint){0, 0, 3 * ONE}));
    config.roster = (HcRoster){1, 1, HC_GAMEPLAY};
    config.bots_enabled = 1;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[0].position = (HcCollisionPoint){0, 3 * ONE, ONE / 8};
    match.actors[1].position = (HcCollisionPoint){3 * ONE, 0, ONE / 8};
    for (unsigned t = 0; t < 90 && match.phase == HC_MATCH_RUNNING; ++t)
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[1].score == 1 && match.winner == 1);
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.bots_enabled = 0;

    /* 4. Oddball uses its own source marker independently of the player and hill. */
    config.variant = HC_MODE_ODDBALL;
    config.score_limit = 1;
    config.objectives = NULL;
    assert(hc_match_begin(&match, &config) == HC_MISSING_SOURCE);
    config.objectives = &objectives;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[1].position = (HcCollisionPoint){3 * ONE, 0, ONE / 8};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.flags[0].state == HC_FLAG_AT_BASE && match.flags[0].base.x == ONE);
    match.actors[0].position = objectives.ball;
    match.actors[0].zoom_level = 1;
    match.actors[0].throw_frame = 1;
    match.actors[0].weapons[0].charge_ticks = 1;
    for (unsigned t = 0; t < (unsigned)rules.tick_hz + 2u && match.phase == HC_MATCH_RUNNING; ++t)
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.flags[0].state == HC_FLAG_CARRIED && match.flags[0].carrier == 0 &&
           match.actors[0].score == 1 && match.phase == HC_MATCH_FINISHED);
    assert(!match.actors[0].zoom_level && !match.actors[0].throw_frame &&
           !match.actors[0].weapons[0].charge_ticks);
    config.roster = (HcRoster){1, 1, HC_GAMEPLAY};
    config.bots_enabled = 1;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[0].position = (HcCollisionPoint){0, 3 * ONE, ONE / 8};
    match.actors[1].position = (HcCollisionPoint){3 * ONE, 0, ONE / 8};
    for (unsigned t = 0; t < 90 && match.phase == HC_MATCH_RUNNING; ++t)
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[1].score == 1 && match.winner == 1 && match.flags[0].carrier == 1);
    config.objectives = NULL;

    /* 5. Chiron-style chained multi-hop teleporters + bot anti-loop cooldown. */
    const HcMapTeleporter chain[4] = {
        {{0, 0, ONE / 8}, {2 * ONE, 0, ONE / 8}, 0},
        {{2 * ONE, 3 * ONE / 2, ONE / 8}, {0, 3 * ONE / 2, ONE / 8}, 0},
        {{0, 3 * ONE, ONE / 8}, {2 * ONE, 3 * ONE, ONE / 8}, 0},
        {{2 * ONE, 3 * ONE, ONE / 8}, {0, 0, ONE / 8}, 0}
    };
    config.variant = HC_MODE_SLAYER;
    config.teleporters = chain;
    config.teleporter_count = 4;
    config.roster = (HcRoster){1, 1, HC_GAMEPLAY};
    config.bots_enabled = 1;
    config.score_limit = 50;
    config.time_limit_ticks = 300;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[1].position = (HcCollisionPoint){3 * ONE, 4 * ONE, ONE / 8};
    /* Actor 0 hops portal 0 -> lands at (2, 0), no portal lock -> moves to (2, 1.5) -> immediately hops portal 1! */
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].position.x == 2 * ONE && match.actors[0].position.y == 0);
    assert(match.actors[0].teleporter_lock == UINT16_MAX);
    match.actors[0].position = (HcCollisionPoint){2 * ONE, 3 * ONE / 2, ONE / 8};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].position.x == 0 && match.actors[0].position.y == 3 * ONE / 2);
    /* Bot teleporting gets portal_cooldown > 0 to avoid Chiron ping-pong loops. */
    match.actors[1].position = (HcCollisionPoint){0, 3 * ONE, ONE / 8};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[1].position.x == 2 * ONE && match.actors[1].position.y == 3 * ONE);
    assert(match.actors[1].teleporter_lock == 3);
    assert(match.bots[1].portal_cooldown > 0);
}

#ifdef HC_MATCH_WARTHOGS
static HcWarthogRules make_chassis_rules(HcVehicleClass vclass) {
    HcWarthogRules r = {0};
    r.vehicle_class = (uint8_t)vclass;
    r.point_count = 4;
    r.points[0] = (HcVehicleMassSphere){{ONE / 4, ONE / 4, 0}, ONE / 8};
    r.points[1] = (HcVehicleMassSphere){{ONE / 4, -ONE / 4, 0}, ONE / 8};
    r.points[2] = (HcVehicleMassSphere){{-ONE / 4, ONE / 4, 0}, ONE / 8};
    r.points[3] = (HcVehicleMassSphere){{-ONE / 4, -ONE / 4, 0}, ONE / 8};
    r.forward_speed = ONE / 4;
    r.reverse_speed = ONE / 8;
    r.acceleration = ONE / 16;
    r.deceleration = ONE / 16;
    r.left_turn = 16384;
    r.right_turn = -16384;
    r.turn_step = 4096;
    r.ground_depth = ONE / 4;
    r.wheel_circumference = ONE;
    return r;
}

static void vehicle_multiclass_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    bool consumed = false;
    HcVehicleStepResult step_res = {0};

    /* Configure Rocket Launcher / Fuel Rod splash rules for mounted explosive weapons. */
    rules.weapons[HC_ROCKET_LAUNCHER] = rules.weapons[HC_PISTOL];
    rules.weapons[HC_ROCKET_LAUNCHER].direct_ready = 0;
    rules.weapons[HC_ROCKET_LAUNCHER].terminal_ready = 1;
    rules.weapons[HC_ROCKET_LAUNCHER].terminal_speed = ONE / 2;
    rules.weapons[HC_ROCKET_LAUNCHER].deceleration_q24 = 1 << 18;
    rules.weapons[HC_ROCKET_LAUNCHER].blast_inner = ONE / 2;
    rules.weapons[HC_ROCKET_LAUNCHER].blast_outer = 2 * ONE;
    rules.weapons[HC_ROCKET_LAUNCHER].blast_core = ONE / 4;
    rules.weapons[HC_ROCKET_LAUNCHER].blast_impulse = ONE / 8;
    rules.weapons[HC_ROCKET_LAUNCHER].damage_min = rules.weapons[HC_ROCKET_LAUNCHER].damage_max = 130 * ONE;

    const HcVehicleWeaponRules chaingun = {
        .muzzle_count = 1, .muzzle = {ONE / 2, 0, ONE / 2}, .interval_q16 = 2 * ONE,
        .velocity = ONE, .range = 10 * ONE, .pellets = 1,
        .weapon_id = HC_ASSAULT_RIFLE, .ready = 1
    };
    const HcVehicleWeaponRules twin_plasma = {
        .muzzle_count = 1, .muzzle = {ONE / 2, 0, ONE / 4}, .interval_q16 = 2 * ONE,
        .velocity = ONE, .range = 10 * ONE, .pellets = 2, .spread = 256,
        .weapon_id = HC_PISTOL, .ready = 1
    };
    const HcVehicleWeaponRules cannon = {
        .muzzle_count = 1, .muzzle = {ONE / 2, 0, ONE / 2}, .interval_q16 = 6 * ONE,
        .velocity = ONE, .range = 10 * ONE, .blast_outer = 2 * ONE, .pellets = 1, .explosive = 1,
        .weapon_id = HC_ROCKET_LAUNCHER, .ready = 1
    };

    /* 1. Warthog: multi-seat (Driver + Gunner + Passenger), suspension/wheel_spin,
          gunner turret aim+fire, splatter, vehicle-to-vehicle separation, and pose API. */
    HcMatchWarthogSource hog_src = {
        .chassis = make_chassis_rules(HC_VCLASS_WARTHOG),
        .mount = {0, ONE / 4, ONE / 4}, .camera = {-2 * ONE, 0, ONE},
        .radius = ONE / 2,
        .has_gunner = 1, .has_passenger = 1,
        .gunner_mount = {-ONE / 4, 0, ONE / 2}, .gunner_camera = {-ONE, 0, ONE},
        .passenger_mount = {0, -ONE / 4, ONE / 4}, .passenger_camera = {-2 * ONE, -ONE / 2, ONE},
        .primary_weapon = &chaingun,
        .splatter_speed = ONE / 8
    };
    HcMatchSpawn vspawns[4] = {
        {{0, 0, ONE / 8}, 1, 0},
        {{0, ONE / 2, ONE / 8}, 2, 0},
        {{0, -ONE / 2, ONE / 8}, 3, 0},
        {{2 * ONE, 0, ONE / 8}, 4, 32768}
    };
    config.rules = &rules;
    config.spawns = vspawns;
    config.spawn_count = 4;
    config.roster = (HcRoster){2, 2, HC_GAMEPLAY};
    config.bots_enabled = 0;
    config.time_limit_ticks = 300;
    config.score_limit = 10;
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(hc_match_warthog_add(&match, 10, (HcCollisionPoint){0, 0, ONE / 4}, 0, &hog_src) == HC_OK);
    assert(hc_match_warthog_add(&match, 11, (HcCollisionPoint){3 * ONE, 0, ONE / 4}, 0, &hog_src) == HC_OK);

    /* Actor 0 boards Driver, Actor 1 boards Gunner, Actor 2 boards Passenger! */
    HcActions use_act = {.pressed = HC_ACTION_BIT(HC_USE)};
    assert(hc_match_vehicle_step(&match, 0, &use_act, &step_res, &consumed) == HC_OK && consumed);
    assert(hc_match_vehicle_step(&match, 1, &use_act, &step_res, &consumed) == HC_OK && consumed);
    assert(hc_match_vehicle_step(&match, 2, &use_act, &step_res, &consumed) == HC_OK && consumed);
    HcVehicleSeat seat = HC_VSEAT_NONE;
    assert(hc_match_vehicle_occupant(&match, 0, &seat) == &match.warthogs[0] && seat == HC_VSEAT_DRIVER);
    assert(hc_match_vehicle_occupant(&match, 1, &seat) == &match.warthogs[0] && seat == HC_VSEAT_GUNNER);
    assert(hc_match_vehicle_occupant(&match, 2, &seat) == &match.warthogs[0] && seat == HC_VSEAT_PASSENGER);
    /* Driver cannot fire mounted gun on Warthog/Rocket Warthog (even via step); gunner CAN fire! */
    assert(hc_match_vehicle_fire(&match, 0, false, &step_res) == HC_NOT_READY);
    {
        HcActions driver_try_fire = {.pressed = HC_ACTION_BIT(HC_FIRE) | HC_ACTION_BIT(HC_THROW_GRENADE)};
        assert(hc_match_vehicle_step(&match, 0, &driver_try_fire, &step_res, &consumed) == HC_OK && consumed);
        assert(!step_res.fired_primary && !step_res.fired_secondary);
    }
    /* Distinct Open CE seat cameras: Driver 3P chase, Gunner elevated over-turret, Passenger 1P side-seat! */
    {
        HcCollisionPoint d_eye, d_fwd, g_eye, g_fwd, p_eye, p_fwd;
        /* Use identical legacy camera offsets to prove fallback also produces 3 distinct cameras! */
        HcMatchWarthogSource same_cam_src = hog_src;
        same_cam_src.gunner_camera = hog_src.camera;
        same_cam_src.passenger_camera = hog_src.camera;
        const HcMatchWarthogSource *orig_src = match.warthogs[0].source;
        match.warthogs[0].source = &same_cam_src;
        assert(hc_match_warthog_camera(&match, 0, &d_eye, &d_fwd) == HC_OK);
        assert(hc_match_warthog_camera(&match, 1, &g_eye, &g_fwd) == HC_OK);
        assert(hc_match_warthog_camera(&match, 2, &p_eye, &p_fwd) == HC_OK);
        assert(g_eye.z > d_eye.z); /* Gunner camera is distinctly elevated above driver chase cam. */
        assert(p_eye.x > d_eye.x + ONE); /* Passenger is seated 1P inside side seat, not 3P chase cam. */
        match.warthogs[0].source = orig_src;
    }
    {
        const HcMatch saved = match;
        HcMatchWarthogSource with_camera = hog_src;
        with_camera.driver_cam = (HcVehicleSeatCamera){
            .valid=1, .third_person=1, .pitch_min=-5461, .pitch_max=2731, .pitch_auto_level=-3277
        };
        with_camera.chassis.pitch_step=182;
        match.warthogs[0].source=&with_camera;
        match.actors[0].pitch=-3277;
        HcActions tilt={.look_y=HC_AXIS_ONE};
        HcCollisionPoint eye,dir;
        assert(hc_match_vehicle_step(&match,0,&tilt,&step_res,&consumed)==HC_OK && consumed);
        assert(match.actors[0].pitch==-3095);
        assert(hc_match_warthog_camera_ex(&match,0,true,&eye,&dir)==HC_OK && dir.z<0);
        assert(match.actors[1].pitch==saved.actors[1].pitch);
        match.actors[0].pitch=2730;
        assert(hc_match_vehicle_step(&match,0,&tilt,&step_res,&consumed)==HC_OK);
        assert(match.actors[0].pitch==2731);
        match.actors[0].pitch=-3300;
        const HcActions drive={.move_y=HC_AXIS_ONE};
        assert(hc_match_vehicle_step(&match,0,&drive,&step_res,&consumed)==HC_OK);
        assert(match.actors[0].pitch==-3277);
        match=saved;
    }
    HcActions gunner_fire = {.look_x = HC_AXIS_ONE / 4, .pressed = HC_ACTION_BIT(HC_FIRE)};
    assert(hc_match_vehicle_step(&match, 1, &gunner_fire, &step_res, &consumed) == HC_OK && consumed);
    assert(step_res.fired_primary == 1 && step_res.weapon_id == HC_ASSAULT_RIFLE);
    assert(match.warthogs[0].motion.turret_yaw != match.warthogs[0].motion.yaw);
    assert(match.projectiles[0].active && match.projectiles[0].owner == 1);
    /* Fail-closed when secondary weapon is unset. */
    assert(hc_match_vehicle_fire(&match, 1, true, &step_res) == HC_MISSING_SOURCE);

    /* Drive Warthog forward: wheel spin, ground settle, passenger sync, splatter Actor 3, stop before Warthog #11! */
    HcActions drive_fwd = {.move_y = HC_AXIS_ONE};
    {
        HcMatch objective = match;
        objective.config.variant = HC_MODE_CTF;
        objective.actors[0].team = 0;
        objective.actors[3].team = 1;
        objective.flags[0].state = HC_FLAG_CARRIED;
        objective.flags[0].carrier = 3;
        for (unsigned t = 0; t < 20 && objective.actors[3].alive; ++t) {
            ++objective.tick;
            assert(hc_match_vehicle_step(&objective, 0, &drive_fwd, &step_res, &consumed) == HC_OK);
        }
        assert(!objective.actors[3].alive && objective.actors[3].deaths == 1);
        assert(objective.flags[0].state == HC_FLAG_DROPPED && objective.flags[0].carrier == HC_MATCH_NO_SLOT);
        assert(objective.flags[0].dropped_at == objective.tick && !objective.team_score[0] && !objective.actors[0].score);
    }
    unsigned splattered = 0;
    for (unsigned t = 0; t < 20; ++t) {
        ++match.tick;
        assert(hc_match_vehicle_step(&match, 0, &drive_fwd, &step_res, &consumed) == HC_OK && consumed);
        if (step_res.splattered_mask & (1u << 3)) splattered = 1;
    }
    assert(splattered && !match.actors[3].alive && match.actors[0].score == 1);
    HcMatchVehiclePose pose;
    assert(hc_match_vehicle_pose(&match, 0, &pose) == HC_OK);
    assert(pose.vehicle_class == HC_VCLASS_WARTHOG && pose.wheel_spin != 0 &&
           pose.driver_slot == 0 && pose.gunner_slot == 1 && pose.passenger_slot == 2);
    /* Stopped before overlapping second Warthog at x = 3*ONE (combined radius = 1*ONE). */
    assert(pose.position.x <= 2 * ONE + 4);
    assert(match.warthogs[0].motion.grounded == 1);
    /* Gunner camera & safe dismount. */
    HcCollisionPoint eye, fwd;
    assert(hc_match_warthog_camera(&match, 1, &eye, &fwd) == HC_OK);
    assert(hc_match_vehicle_step(&match, 1, &use_act, &step_res, &consumed) == HC_OK && consumed);
    assert(hc_match_vehicle_occupant(&match, 1, &seat) == NULL && seat == HC_VSEAT_NONE);

    /* 2. Ghost: hover height clearance, lateral strafe, in-place yaw turn, driver twin plasma. */
    HcMatchWarthogSource ghost_src = {
        .chassis = make_chassis_rules(HC_VCLASS_GHOST),
        .mount = {0, 0, ONE / 4}, .camera = {-2 * ONE, 0, ONE},
        .radius = ONE / 2, .primary_weapon = &twin_plasma
    };
    ghost_src.chassis.hover_height = ONE / 2;
    ghost_src.chassis.strafe_speed = ONE / 6;
    ghost_src.chassis.suspension_step = ONE / 8;
    config.roster = (HcRoster){1, 0, HC_GAMEPLAY};
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(hc_match_warthog_add(&match, 20, (HcCollisionPoint){0, 0, ONE / 4}, 0, &ghost_src) == HC_OK);
    assert(hc_match_vehicle_step(&match, 0, &use_act, &step_res, &consumed) == HC_OK && consumed);
    HcActions ghost_act = {.move_x = HC_AXIS_ONE, .look_x = HC_AXIS_ONE / 2, .pressed = HC_ACTION_BIT(HC_FIRE)};
    for (unsigned t = 0; t < 8; ++t) {
        ++match.tick;
        assert(hc_match_vehicle_step(&match, 0, &ghost_act, &step_res, &consumed) == HC_OK && consumed);
        ghost_act.pressed = 0;
    }
    assert(hc_match_vehicle_pose(&match, 0, &pose) == HC_OK);
    assert(pose.vehicle_class == HC_VCLASS_GHOST);
    assert(pose.position.z >= ONE / 2); /* Hovered up to clearance above floor. */
    assert(pose.position.y != 0 && pose.yaw != 0 && pose.roll != 0); /* Strafed, turned in place, banked. */
    assert(match.projectiles[0].active && match.projectiles[1].active); /* Twin plasma pellets. */

    /* 3. Scorpion: hull turn + independent turret aim + primary cannon + secondary coaxial MG. */
    HcMatchWarthogSource tank_src = {
        .chassis = make_chassis_rules(HC_VCLASS_SCORPION),
        .mount = {0, 0, ONE / 3}, .camera = {-2 * ONE, 0, ONE},
        .radius = 3 * ONE / 4,
        .primary_weapon = &cannon, .secondary_weapon = &chaingun
    };
    tank_src.chassis.turret_turn_step = 2048;
    tank_src.chassis.pitch_step = 512;
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(hc_match_warthog_add(&match, 30, (HcCollisionPoint){0, 0, ONE / 4}, 0, &tank_src) == HC_OK);
    assert(hc_match_vehicle_step(&match, 0, &use_act, &step_res, &consumed) == HC_OK && consumed);
    HcActions tank_act = {
        .move_y = HC_AXIS_ONE, .move_x = HC_AXIS_ONE / 2,
        .look_x = -HC_AXIS_ONE, .look_y = HC_AXIS_ONE / 2,
        .pressed = HC_ACTION_BIT(HC_FIRE) | HC_ACTION_BIT(HC_THROW_GRENADE)
    };
    ++match.tick;
    assert(hc_match_vehicle_step(&match, 0, &tank_act, &step_res, &consumed) == HC_OK && consumed);
    assert(step_res.fired_primary == 1 && step_res.fired_secondary == 1);
    assert(hc_match_vehicle_pose(&match, 0, &pose) == HC_OK);
    assert(pose.vehicle_class == HC_VCLASS_SCORPION && pose.turret_yaw != pose.yaw && pose.turret_pitch > 0);

    /* 4. Banshee: 3D climb/dive, banking roll, altitude ceiling, ground slide recovery, dual guns. */
    HcMatchWarthogSource banshee_src = {
        .chassis = make_chassis_rules(HC_VCLASS_BANSHEE),
        .mount = {0, 0, ONE / 4}, .camera = {-2 * ONE, 0, ONE},
        .radius = ONE / 2,
        .primary_weapon = &twin_plasma, .secondary_weapon = &cannon
    };
    banshee_src.chassis.pitch_min = -8192;
    banshee_src.chassis.pitch_max = 8192;
    banshee_src.chassis.pitch_step = 1024;
    banshee_src.chassis.max_climb_speed = ONE / 4;
    banshee_src.chassis.altitude_ceiling = 2 * ONE;
    banshee_src.chassis.max_bank_roll = 5460;
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(hc_match_warthog_add(&match, 40, (HcCollisionPoint){0, 0, ONE / 4}, 0, &banshee_src) == HC_OK);
    assert(hc_match_vehicle_step(&match, 0, &use_act, &step_res, &consumed) == HC_OK && consumed);
    HcActions fly_up = {
        .move_y = HC_AXIS_ONE, .look_x = HC_AXIS_ONE / 2, .look_y = HC_AXIS_ONE,
        .pressed = HC_ACTION_BIT(HC_FIRE) | HC_ACTION_BIT(HC_THROW_GRENADE)
    };
    for (unsigned t = 0; t < 20; ++t) {
        ++match.tick;
        assert(hc_match_vehicle_step(&match, 0, &fly_up, &step_res, &consumed) == HC_OK && consumed);
        fly_up.pressed = 0;
    }
    assert(hc_match_vehicle_pose(&match, 0, &pose) == HC_OK);
    assert(pose.vehicle_class == HC_VCLASS_BANSHEE);
    assert(pose.position.z > ONE && pose.position.z <= 2 * ONE); /* Climbed & clamped at ceiling. */
    assert(pose.pitch > 0 && pose.roll != 0); /* Pitched up & banked into turn. */
    /* Dive toward floor: recovers cleanly along floor without sinking below z = 0. */
    HcActions fly_down = {.move_y = HC_AXIS_ONE, .look_y = -HC_AXIS_ONE};
    for (unsigned t = 0; t < 24; ++t) {
        ++match.tick;
        assert(hc_match_vehicle_step(&match, 0, &fly_down, &step_res, &consumed) == HC_OK && consumed);
    }
    assert(match.warthogs[0].motion.position.z >= 0);
    /* Unpowered Banshee in mid-air glides gently downward instead of freezing. */
    match.warthogs[0].motion.position.z = ONE;
    match.warthogs[0].motion.speed = 0;
    HcActions coast_zero = {0};
    ++match.tick;
    assert(hc_match_vehicle_step(&match, 0, &coast_zero, &step_res, &consumed) == HC_OK && consumed);
    assert(match.warthogs[0].motion.position.z < ONE);
    /* Grounded Banshee lifts off cleanly when forward throttle is held even at level pitch (0)
       and supports move_x steering fallback plus primary plasma & alt Fuel Rod Cannon fire! */
    match.warthogs[0].motion.position = (HcCollisionPoint){0, 0, ONE / 4};
    match.warthogs[0].motion.speed = 0;
    match.warthogs[0].motion.pitch = 0;
    match.warthogs[0].motion.yaw = 0;
    match.warthogs[0].motion.grounded = 1;
    match.warthogs[0].primary_wait_q16 = 0;
    match.warthogs[0].secondary_wait_q16 = 0;
    HcActions takeoff_act = {
        .move_y = HC_AXIS_ONE, .move_x = HC_AXIS_ONE / 2,
        .pressed = HC_ACTION_BIT(HC_FIRE) | HC_ACTION_BIT(HC_THROW_GRENADE)
    };
    int saw_primary = 0, saw_secondary = 0;
    for (unsigned t = 0; t < 12; ++t) {
        ++match.tick;
        assert(hc_match_vehicle_step(&match, 0, &takeoff_act, &step_res, &consumed) == HC_OK && consumed);
        if (step_res.fired_primary) saw_primary = 1;
        if (step_res.fired_secondary) saw_secondary = 1;
        takeoff_act.pressed = 0;
    }
    assert(saw_primary && saw_secondary);
    assert(match.warthogs[0].motion.position.x > ONE / 2);
    assert(match.warthogs[0].motion.position.z > ONE / 4);
    assert(match.warthogs[0].motion.yaw != 0);
    /* Banshee 3D camera orbit through +/-45 deg climb/dive keeps vehicle framed & aim aligned. */
    {
        HcCollisionPoint climb_eye, climb_fwd, dive_eye, dive_fwd;
        match.warthogs[0].motion.position = (HcCollisionPoint){0, 0, 3 * ONE};
        match.warthogs[0].motion.yaw = 0;
        match.warthogs[0].motion.pitch = 8192; /* +45 deg climb */
        assert(hc_match_warthog_camera_ex(&match, 0, false, &climb_eye, &climb_fwd) == HC_OK);
        assert(climb_fwd.z > 0 && climb_eye.z < 3 * ONE); /* Camera drops below to look up through Banshee. */
        match.warthogs[0].motion.pitch = -8192; /* -45 deg dive */
        assert(hc_match_warthog_camera_ex(&match, 0, false, &dive_eye, &dive_fwd) == HC_OK);
        assert(dive_fwd.z < 0 && dive_eye.z > 3 * ONE + ONE); /* Camera rises above to look down through Banshee. */
    }

    /* Banshee edge-case guards:
       - fallback ceiling enforced when rules->altitude_ceiling == 0
       - positive pitch while reversing (speed < 0) never dives
       - handbrake at speed == 0 does not act as a zero-speed VTOL elevator */
    {
        HcWarthogRules b_rules = banshee_src.chassis;
        b_rules.altitude_ceiling = 0;
        b_rules.max_climb_speed = 0;
        HcWarthogMotion bm = {.position = {0, 0, 64 * ONE - ONE / 8}, .speed = b_rules.forward_speed, .pitch = 8192};
        HcVehicleControls climb_ctl = {.throttle = HC_AXIS_ONE, .axis_full = HC_AXIS_ONE, .handbrake = 1};
        for (unsigned t = 0; t < 8; ++t)
            assert(hc_vehicle_move(&bm, &b_rules, &climb_ctl, 30, config.collision, config.collision_scratch) == HC_OK);
        assert(bm.position.z <= 64 * ONE);

        /* Reverse with positive pitch stays level (no inverted dive). */
        bm = (HcWarthogMotion){.position = {0, 0, ONE}, .speed = -b_rules.reverse_speed / 2, .pitch = 8192};
        HcVehicleControls rev_ctl = {.throttle = -HC_AXIS_ONE, .axis_full = HC_AXIS_ONE};
        assert(hc_vehicle_move(&bm, &b_rules, &rev_ctl, 30, config.collision, config.collision_scratch) == HC_OK);
        assert(bm.position.z == ONE && bm.vertical_vel == 0);

        /* Handbrake at speed == 0 glides downward instead of rising like a VTOL elevator. */
        bm = (HcWarthogMotion){.position = {0, 0, ONE}, .speed = 0, .pitch = 0};
        HcVehicleControls vtol_ctl = {.throttle = 0, .axis_full = HC_AXIS_ONE, .handbrake = 1};
        assert(hc_vehicle_move(&bm, &b_rules, &vtol_ctl, 30, config.collision, config.collision_scratch) == HC_OK);
        assert(bm.position.z < ONE);
    }

    /* 5. Gun Turret: stationary chassis, 360-deg yaw, clamped pitch, mounted fire, and
          shared camera pivot and 9-point track for both viewport layouts. */
    static const HcVehicleCameraTrack shade_track = {{
        { 11233, 0, 163788}, {-66820, 0, 148478}, {-117342, 0, 114328},
        {-136394, 0, 72149}, {-134218, 0, 27650}, {-115619, 0, 7818},
        {-91580, 0, -315},   {-73689, 0, -2274},  {-63976, 0, -2136}
    }};
    HcMatchWarthogSource turret_src = {
        .chassis = {.vehicle_class = HC_VCLASS_TURRET, .point_count = 1,
                    .points = {{{0, 0, ONE / 4}, ONE / 4}},
                    .ground_depth = ONE / 4, .turret_turn_step = 4096,
                    .pitch_step = 2048, .pitch_min = -4096, .pitch_max = 6144},
        .mount = {0, 0, ONE / 4}, .camera = {-ONE, 0, ONE / 2},
        .radius = ONE / 2, .primary_weapon = &chaingun,
        .driver_cam = {.pivot = {5702, 0, 47579}, .track = &shade_track,
                       .pitch_min = -4096, .pitch_max = 6144, .third_person = 1, .valid = 1}
    };
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(hc_match_warthog_add(&match, 50, (HcCollisionPoint){0, 0, ONE / 4}, 1000, &turret_src) == HC_OK);
    assert(hc_match_vehicle_step(&match, 0, &use_act, &step_res, &consumed) == HC_OK && consumed);
    /* Verify level Shade Turret camera sits behind & above the glowing upper pod, and
       changing viewport layout leaves the seat eye and aim unchanged. */
    {
        HcCollisionPoint eye_1p, fwd_1p, eye_2p, fwd_2p;
        assert(hc_match_warthog_camera_ex(&match, 0, false, &eye_1p, &fwd_1p) == HC_OK);
        assert(hc_match_warthog_camera_ex(&match, 0, true, &eye_2p, &fwd_2p) == HC_OK);
        assert(eye_1p.z > ONE); /* Above the pod (0.25 + 0.726 + 0.422 ~ 1.40 wu). */
        assert(eye_2p.x == eye_1p.x && eye_2p.y == eye_1p.y && eye_2p.z == eye_1p.z);
        assert(fwd_1p.x == fwd_2p.x && fwd_1p.y == fwd_2p.y && fwd_1p.z == fwd_2p.z);
    }
    HcActions turret_act = {
        .move_y = HC_AXIS_ONE, .look_x = -HC_AXIS_ONE, .look_y = HC_AXIS_ONE,
        .pressed = HC_ACTION_BIT(HC_FIRE)
    };
    for (unsigned t = 0; t < 10; ++t) {
        ++match.tick;
        assert(hc_match_vehicle_step(&match, 0, &turret_act, &step_res, &consumed) == HC_OK && consumed);
        turret_act.pressed = 0;
    }
    assert(hc_match_vehicle_pose(&match, 0, &pose) == HC_OK);
    assert(pose.vehicle_class == HC_VCLASS_TURRET);
    assert(pose.position.x == 0 && pose.position.y == 0 && pose.yaw == 1000); /* Stationary hull. */
    assert(pose.turret_yaw != pose.yaw && pose.turret_pitch == 6144); /* 360 yaw & clamped pitch. */
    assert(hc_match_warthog_camera(&match, 0, &eye, &fwd) == HC_OK && fwd.z > 0);
    assert(eye.z > ONE / 2); /* Looking upward keeps Shade camera cleanly above ground! */
    /* Advance tick so turret projectile flies through update_projectiles cleanly. */
    assert(hc_match_tick(&match, controls, &events) == HC_OK);

    /* 6. Warthog ground-following & slope pitch/roll response on sloped terrain. */
    {
        uint8_t slope_data[140];
        HcCollisionWireView slope_view;
        fixture(slope_data, &slope_view);
        put_u32(slope_data + 32, UINT32_C(0x0c000000)); /* tilted normal x */
        put_u32(slope_data + 36, UINT32_C(0x08000000)); /* tilted normal y */
        const HcCollisionWireLimits limits = {sizeof(slope_data), 3, 3, 1};
        assert(hc_collision_wire_open(slope_data, sizeof(slope_data), &limits, &slope_view) == HC_OK);
        HcWarthogMotion hog = {.position = {0, 0, ONE / 2}, .yaw = 0};
        for (unsigned t = 0; t < 6; ++t) {
            assert(hc_warthog_move(&hog, &hog_src.chassis, HC_AXIS_ONE / 2, 0, HC_AXIS_ONE,
                                   30, &slope_view, config.collision_scratch) == HC_OK);
        }
        assert(hog.grounded == 1 && hog.pitch != 0 && hog.roll != 0);
    }
}
#endif

static void melee_backsmack_and_bot_nav_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    /* 1. Directional melee with ordinary and boosted shields. */
    rules.biped.shields = 75 * ONE;
    rules.biped.vitality = 75 * ONE;
    rules.weapons[HC_PISTOL].melee_damage = (HcMatchDamage){40 * ONE, 40 * ONE, ONE, ONE, 40 * ONE};
    rules.weapons[HC_PISTOL].melee_ticks = 3;
    rules.weapons[HC_PISTOL].melee_key = 1;
    config.rules = &rules;
    config.weapon_primary = HC_PISTOL;
    config.weapon_secondary = HC_ASSAULT_RIFLE;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.score_limit = 5;
    config.time_limit_ticks = 600;
    const HcMatchSpawn duel_spawns[2] = {
        {{0, 0, ONE / 8}, 0, 0},
        {{3 * ONE / 5, 0, ONE / 8}, 1, 32768}
    };
    config.spawns = duel_spawns;
    config.spawn_count = 2;
    /* One press, then no further melee input. The victim can still turn on
       the contact tick. The oblique cases expose a yaw-only classification. */
    const struct {
        uint16_t attacker_yaw, victim_yaw;
        int16_t turn;
        int boosted, lethal;
    } cases[] = {
        {0, 32768, 0, 0, 0},           /* front */
        {0, 16384, 0, 0, 0},           /* side */
        {0, 49152, 0, 0, 0},           /* other side */
        {2048, 11776, 0, 0, 0},        /* grazing a flank */
        {63488, 10240, 0, 0, 1},       /* rear despite off-center aim */
        {0, 0, 0, 0, 1},               /* straight rear */
        {0, 65535, 0, 1, 1},           /* rear, boosted, yaw wrap */
        {0, 32768, 0, 1, 0},           /* front, boosted */
        {0, 10240, -HC_AXIS_ONE, 0, 0}, /* turned out */
        {0, 11264, HC_AXIS_ONE, 0, 1}   /* turned in */
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        assert(hc_match_begin(&match, &config) == HC_OK);
        HcMatchActor *target = &match.actors[1];
        match.actors[0].yaw = cases[i].attacker_yaw;
        target->yaw = cases[i].victim_yaw;
        if (cases[i].boosted) {
            target->shields = 225 * ONE;
            target->overshield_ticks = 120;
        }
        controls[0].pressed = HC_ACTION_BIT(HC_MELEE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_MELEE);
        controls[0].pressed = 0;
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
        controls[1].look_x = cases[i].turn;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[1].look_x = 0;
        assert(events.count == (cases[i].lethal ? 2 : 1));
        assert(items[0].kind == HC_MATCH_DAMAGED && items[0].actor == 0 &&
               items[0].target == 1 && items[0].weapon == HC_PISTOL);
        if (cases[i].lethal) {
            assert(items[0].damage_flags == (HC_MATCH_SHIELD_HIT | HC_MATCH_SHIELD_DEPLETED | HC_MATCH_FLESH_HIT));
            assert(items[1].kind == HC_MATCH_DIED && items[1].actor == 0 &&
                   items[1].target == 1 && items[1].weapon == HC_PISTOL);
            assert(!target->alive && !target->shields && !target->vitality && !target->overshield_ticks);
            assert(target->respawn_at == match.tick + rules.respawn_ticks);
        } else {
            assert(target->alive && target->vitality == rules.biped.vitality);
            assert(target->shields == (cases[i].boosted ? 225 * ONE - 3 * (150 * ONE / 120) : 75 * ONE) - 40 * ONE);
        }
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
        assert(match.actors[0].score == cases[i].lethal && target->deaths == cases[i].lethal);
    }

    /* Disabled and shield-immune profiles, misses and blocked contacts. */
    for (unsigned i = 0; i < 4; ++i) {
        const HcMatchDamage saved = rules.weapons[HC_PISTOL].melee_damage;
        if (!i) rules.weapons[HC_PISTOL].melee_damage = (HcMatchDamage){0};
        if (i == 3) rules.weapons[HC_PISTOL].melee_damage.shield_modifier = 0;
        assert(hc_match_begin(&match, &config) == HC_OK);
        match.actors[1].yaw = 0;
        if (i == 1) match.actors[1].position.x = 2 * ONE;
        if (i == 2) {
            match.actors[0].position.x = 5 * ONE - rules.biped.radius - 8;
            match.actors[1].position.x = 11 * ONE / 2 + rules.biped.radius + 8;
        }
        controls[0].pressed = HC_ACTION_BIT(HC_MELEE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_MELEE);
        controls[0].pressed = 0;
        for (unsigned t = 0; t < 3; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            if (i == 3 && t == 1) {
                assert(events.count == 1 && items[0].kind == HC_MATCH_DAMAGED && !items[0].damage_flags);
            } else assert(!events.count);
        }
        assert(match.actors[1].alive && match.actors[1].shields == rules.biped.shields);
        rules.weapons[HC_PISTOL].melee_damage = saved;
    }

    /* Team Slayer allows friendly damage but never awards a point for it. */
    HcMatchConfig teams = config;
    teams.variant = HC_MODE_TEAM_SLAYER;
    teams.roster = (HcRoster){2, 1, HC_GAMEPLAY};
    const HcMatchSpawn trio[] = {duel_spawns[0], {{3 * ONE, 0, ONE / 8}, 1, 0},
                                {{3 * ONE / 5, 0, ONE / 8}, 2, 0}};
    teams.spawns = trio;
    teams.spawn_count = 3;
    assert(hc_match_begin(&match, &teams) == HC_OK);
    assert(match.actors[0].team == match.actors[2].team);
    controls[0].pressed = HC_ACTION_BIT(HC_MELEE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    controls[0].pressed = 0;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(!match.actors[2].alive && match.actors[1].alive && !match.team_score[0] && !match.actors[0].score);
    assert(hc_match_begin(&match, &teams) == HC_OK);
    match.actors[1].position.x = 3 * ONE / 5;
    match.actors[2].position.x = 3 * ONE;
    controls[0].pressed = HC_ACTION_BIT(HC_MELEE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    controls[0].pressed = 0;
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(!match.actors[1].alive && match.actors[2].alive && match.team_score[0] == 1 && match.actors[0].score == 1);

    /* 2. Separated-room Chiron-style bot navigation: bot behind wall proactively takes teleporter,
     * acquires enemy in other room, and fires! */
    const HcMatchSpawn chiron_spawns[4] = {
        {{ONE, 0, ONE / 8}, 0, 0},       /* Human in west room (x < 5*ONE) */
        {{7 * ONE, 0, ONE / 8}, 1, 0},   /* Bot in east room (x > 5.5*ONE) */
        {{9 * ONE, 0, ONE / 8}, 2, 0},   /* Extra east-room spawn */
        {{2 * ONE, ONE, ONE / 8}, 3, 0}  /* West-room spawn */
    };
    const HcMapTeleporter chiron_portals[1] = {
        {{8 * ONE, 0, ONE / 8}, {2 * ONE, 0, ONE / 8}, 32768}
    };
    config.spawns = chiron_spawns;
    config.spawn_count = 4;
    config.teleporters = chiron_portals;
    config.teleporter_count = 1;
    config.roster = (HcRoster){1, 1, HC_GAMEPLAY};
    config.bots_enabled = 1;
    config.bot_difficulty = HC_SKILL_NORMAL;
    config.time_limit_ticks = 900;
    config.score_limit = 10;
    assert(hc_match_begin(&match, &config) == HC_OK);
    memset(controls, 0, sizeof(controls));
    int bot_teleported = 0;
    int bot_fired_after_portal = 0;
    for (unsigned t = 0; t < 240; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        for (unsigned e = 0; e < events.count; ++e) {
            if (events.items[e].kind == HC_MATCH_TELEPORTED && events.items[e].actor == 1)
                bot_teleported = 1;
            if (bot_teleported && events.items[e].kind == HC_MATCH_FIRED && events.items[e].actor == 1)
                bot_fired_after_portal = 1;
        }
        if (bot_fired_after_portal) break;
    }
    assert(bot_teleported == 1);
    assert(bot_fired_after_portal == 1);

    /* 3. Bot opportunistic pickup detour (Health Pack when injured) & overheated battery weapon switch. */
    HcMatchPowerupRules powerups = {.health_pack_amount = 75 * ONE, .health_datum = 101};
    HcMatchWeaponThermal thermals[HC_WEAPONS] = {{0}};
    thermals[HC_PLASMA_RIFLE] = (HcMatchWeaponThermal){
        .overheat = 1u << 24, .recovery = 1u << 22, .cooling = 1u << 17,
        .shot_heat = 1u << 22, .shot_age = 1u << 18
    };
    rules.powerups = &powerups;
    rules.weapon_thermal = thermals;
    rules.pickup_radius = ONE / 2;
    rules.weapons[HC_PLASMA_RIFLE] = rules.weapons[0];
    rules.weapons[HC_PLASMA_RIFLE].ammo_kind = HC_WEAP_AMMO_BATTERY;
    rules.weapons[HC_PLASMA_RIFLE].plasma_rifle_ready = 1;
    const HcMatchWeaponSite pickup_sites[1] = {
        {.position = {2 * ONE, 0, ONE / 8}, .respawn_period = 90, .source_index = 0,
         .kind = HC_PICKUP_HEALTH, .weapon = HC_WEAPONS}
    };
    const HcMatchSpawn open_spawns[2] = {
        {{0, 0, ONE / 8}, 0, 0},
        {{3 * ONE, 0, ONE / 8}, 1, 32768}
    };
    config.spawns = open_spawns;
    config.spawn_count = 2;
    config.teleporters = NULL;
    config.teleporter_count = 0;
    config.weapon_sites = pickup_sites;
    config.weapon_site_count = 1;
    config.weapon_primary = HC_PLASMA_RIFLE;
    config.weapon_secondary = HC_PISTOL;
    assert(hc_match_begin(&match, &config) == HC_OK);
    /* Force bot's Plasma Rifle into overheated state and injure bot so health pack is useful. */
    match.actors[1].weapons[0].overheated = 1;
    match.actors[1].weapons[0].heat = 1u << 24;
    match.actors[1].vitality = 20 * ONE;
    int bot_swapped = 0;
    int bot_healed = 0;
    for (unsigned t = 0; t < 150; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        if (match.actors[1].active_weapon == 1) bot_swapped = 1;
        for (unsigned e = 0; e < events.count; ++e) {
            if (events.items[e].kind == HC_MATCH_POWERUP_PICKUP && events.items[e].actor == 1)
                bot_healed = 1;
        }
        if (bot_swapped && bot_healed) break;
    }
    assert(bot_swapped == 1);
    assert(bot_healed == 1);
}

static void mp_parity_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    /* 1. Headshots: lethal when unshielded & upper head band hit; non-lethal on body or shields. */
    rules.biped.vitality = 100 * ONE;
    rules.biped.shields = 50 * ONE;
    rules.weapons[HC_PISTOL].magazine = 8;
    rules.weapons[HC_PISTOL].initial_ammo = 16;
    rules.weapons[HC_PISTOL].reserve_maximum = 16;
    rules.weapons[HC_PISTOL].damage_min = rules.weapons[HC_PISTOL].damage_max = 20 * ONE;
    rules.weapons[HC_PISTOL].damage_base = 20 * ONE;
    rules.weapons[HC_PISTOL].headshot = 1;
    rules.weapons[HC_PISTOL].melee_ticks = 6;
    rules.weapons[HC_PISTOL].melee_key = 1;
    rules.weapons[HC_PISTOL].melee_damage = (HcMatchDamage){35 * ONE, 35 * ONE, ONE, ONE, 35 * ONE};
    rules.weapons[HC_ASSAULT_RIFLE] = rules.weapons[HC_PISTOL];
    rules.weapons[HC_ASSAULT_RIFLE].headshot = 0;

    HcMatchSpawn pair[2] = {
        {{0, 0, ONE / 8}, 1, 0},
        {{2 * ONE, 0, ONE / 8}, 2, 32768}
    };
    config.rules = &rules;
    config.spawns = pair;
    config.spawn_count = 2;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.time_limit_ticks = 300;
    config.score_limit = 10;
    config.weapon_primary = HC_PISTOL;
    config.weapon_secondary = HC_ASSAULT_RIFLE;
    config.bots_enabled = 0;
    assert(hc_match_begin(&match, &config) == HC_OK);
    /* Settle both on floor first. */
    for (unsigned t = 0; t < 10; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    /* Eye height is 0.6 wu = 80% of 0.75 wu body height -> straight level shot hits head band (>= 75%). */
    /* With shields up: headshot must NOT instant-kill. */
    controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
    for (unsigned t = 0; t < 4; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = 0;
    }
    assert(match.actors[1].alive && match.actors[1].shields == 30 * ONE && match.actors[1].vitality == 100 * ONE);
    /* Strip shields and aim low (body shot): non-lethal 20 dmg. */
    match.actors[1].shields = 0;
    match.actors[0].pitch = -3000;
    controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
    for (unsigned t = 0; t < 4; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = 0;
    }
    assert(match.actors[1].alive && match.actors[1].vitality == 80 * ONE);
    /* Level head shot while unshielded: instant lethal kill! */
    match.actors[0].pitch = 0;
    controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
    for (unsigned t = 0; t < 4; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = 0;
    }
    assert(!match.actors[1].alive && match.actors[0].score == 1);

    /* 2. Dead camera pullback: pulls back/up from dead body and clamps safely before walls. */
    {
        HcCollisionPoint dead_cam = {0};
        /* Actor 1 faces -X (yaw=32768), so pullback goes +X toward x=3.6*ONE (clear of wall at 5*ONE). */
        assert(hc_match_camera(&match, 1, &dead_cam) == HC_OK);
        assert(dead_cam.x > match.actors[1].position.x + ONE);
        assert(dead_cam.z > match.actors[1].position.z + rules.biped.eye_height[0]);
        /* Move fallen body right next to wall at x = 5*ONE facing -X -> pullback must clamp < 5*ONE! */
        match.actors[1].position.x = 4 * ONE + ONE / 2;
        assert(hc_match_camera(&match, 1, &dead_cam) == HC_OK);
        assert(dead_cam.x < 5 * ONE && dead_cam.x >= match.actors[1].position.x);
    }

    /* 3. Fall damage: normal jump = 0 dmg, 5 wu drop = partial dmg, 12 wu drop = lethal! */
    {
        HcMatchSpawn fall_spawns[2] = {
            {{0, 0, ONE / 8}, 1, 0},
            {{2 * ONE, 0, 5 * ONE}, 2, 32768}
        };
        config.spawns = fall_spawns;
        assert(hc_match_begin(&match, &config) == HC_OK);
        for (unsigned t = 0; t < 40; ++t)
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        /* Actor 0 dropped 0.125 wu -> undamaged; Actor 1 dropped 5 wu -> damaged but alive! */
        assert(match.actors[0].alive && match.actors[0].shields == rules.biped.shields &&
               match.actors[0].vitality == rules.biped.vitality);
        assert(match.actors[1].alive &&
               (match.actors[1].shields < rules.biped.shields || match.actors[1].vitality < rules.biped.vitality));

        /* Drop from 12 wu -> lethal fall! */
        fall_spawns[1].position.z = 12 * ONE;
        assert(hc_match_begin(&match, &config) == HC_OK);
        for (unsigned t = 0; t < 60 && match.actors[1].alive; ++t)
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(!match.actors[1].alive && match.actors[1].deaths == 1);
    }

    /* 4. Flag carrier melee: cannot fire gun, CAN melee enemy! */
    {
        const HcMapFlag bases[2] = {
            {{0, 0, ONE / 8}, 0, 0, 0, HC_MAP_FLAG_CTF, 0},
            {{2 * ONE, 0, ONE / 8}, 1, 0, 0, HC_MAP_FLAG_CTF, 1}
        };
        HcMatchSpawn ctf_spawns[2] = {
            {{2 * ONE, 0, ONE / 8}, 1, 0},
            {{2 * ONE + ONE / 2, 0, ONE / 8}, 2, 32768}
        };
        HcMatchConfig ctf = config;
        rules.pickup_radius = ONE;
        ctf.spawns = ctf_spawns;
        ctf.mode = HC_GAME_SLAYER;
        ctf.variant = HC_MODE_CTF;
        ctf.ctf_bases = bases;
        assert(hc_match_begin(&match, &ctf) == HC_OK);
        /* Tick 1: Actor 0 (Team 0) picks up Team 1's flag at x=2*ONE. */
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.flags[1].state == HC_FLAG_CARRIED && match.flags[1].carrier == 0);
        /* Pressing FIRE as flag carrier must NOT fire gun. */
        controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        for (size_t e = 0; e < events.count; ++e) assert(events.items[e].kind != HC_MATCH_FIRED);
        /* Pressing MELEE as flag carrier MUST swing and damage Actor 1! */
        controls[0].pressed = HC_ACTION_BIT(HC_MELEE);
        int saw_melee = 0, saw_damage = 0;
        for (unsigned t = 0; t < 6; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            controls[0].pressed = 0;
            for (size_t e = 0; e < events.count; ++e) {
                if (events.items[e].kind == HC_MATCH_MELEE && events.items[e].actor == 0) saw_melee = 1;
                if (events.items[e].kind == HC_MATCH_DAMAGED && events.items[e].target == 1) saw_damage = 1;
            }
        }
        assert(saw_melee && saw_damage);
    }

    /* 5. Close-range bot melee behavior. */
    {
        HcMatchSpawn close_spawns[2] = {
            {{0, 0, ONE / 8}, 1, 0},
            {{3 * ONE / 4, 0, ONE / 8}, 2, 32768}
        };
        HcMatchConfig bcfg = config;
        bcfg.spawns = close_spawns;
        bcfg.roster = (HcRoster){1, 1, HC_GAMEPLAY};
        bcfg.bots_enabled = 1;
        bcfg.bot_difficulty = HC_SKILL_NORMAL;
        assert(hc_match_begin(&match, &bcfg) == HC_OK);
        int bot_meleed = 0;
        for (unsigned t = 0; t < 90 && !bot_meleed; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            for (size_t e = 0; e < events.count; ++e)
                if (events.items[e].kind == HC_MATCH_MELEE && events.items[e].actor == 1)
                    bot_meleed = 1;
        }
        assert(bot_meleed);
    }

#ifdef HC_MATCH_WARTHOGS
    /* 6. Warthog nearest open seat + passenger handheld weapon fire & flag carry! */
    {
        HcMatchWarthogSource hog_src = {
            .chassis = make_chassis_rules(HC_VCLASS_WARTHOG),
            .mount = {0, ONE / 4, ONE / 4}, .camera = {-2 * ONE, 0, ONE},
            .radius = ONE / 2,
            .has_gunner = 1, .has_passenger = 1,
            .gunner_mount = {-ONE / 4, 0, ONE / 2}, .gunner_camera = {-ONE, 0, ONE},
            .passenger_mount = {0, -ONE / 4, ONE / 4}, .passenger_camera = {-2 * ONE, -ONE / 2, ONE}
        };
        const HcMapFlag bases[2] = {
            {{0, 0, ONE / 8}, 0, 0, 0, HC_MAP_FLAG_CTF, 0},
            {{0, -ONE / 2, ONE / 8}, 1, 0, 0, HC_MAP_FLAG_CTF, 1}
        };
        HcMatchSpawn w_spawns[2] = {
            {{0, -ONE / 2, ONE / 8}, 1, 0},   /* Right side -> closest to PASSENGER seat */
            {{-ONE / 2, 0, ONE / 8}, 2, 0}    /* Rear -> closest to GUNNER seat */
        };
        HcMatchConfig wcfg = config;
        rules.pickup_radius = ONE;
        wcfg.spawns = w_spawns;
        wcfg.roster = (HcRoster){2, 0, HC_GAMEPLAY};
        wcfg.bots_enabled = 0;
        wcfg.variant = HC_MODE_CTF;
        wcfg.ctf_bases = bases;
        assert(hc_match_begin(&match, &wcfg) == HC_OK);
        assert(hc_match_warthog_add(&match, 77, (HcCollisionPoint){0, 0, ONE / 4}, 0, &hog_src) == HC_OK);
        /* Both press USE: Actor 0 on right boards PASSENGER, Actor 1 behind boards GUNNER! */
        controls[0].pressed = HC_ACTION_BIT(HC_USE);
        controls[1].pressed = HC_ACTION_BIT(HC_USE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = controls[1].pressed = 0;
        HcVehicleSeat seat0 = HC_VSEAT_NONE, seat1 = HC_VSEAT_NONE;
        assert(hc_match_vehicle_occupant(&match, 0, &seat0) == &match.warthogs[0] && seat0 == HC_VSEAT_PASSENGER);
        assert(hc_match_vehicle_occupant(&match, 1, &seat1) == &match.warthogs[0] && seat1 == HC_VSEAT_GUNNER);
        /* Passenger picks up enemy flag while riding in Warthog! */
        assert(match.flags[1].state == HC_FLAG_CARRIED && match.flags[1].carrier == 0);
        /* Now test passenger firing handheld weapon in Slayer, including boarding
           while melee_wait + buffered fire/melee are active (must clear buffers
           and never lock passenger weapons or auto-fire/melee). */
        wcfg.variant = HC_MODE_SLAYER;
        wcfg.ctf_bases = NULL;
        assert(hc_match_begin(&match, &wcfg) == HC_OK);
        assert(hc_match_warthog_add(&match, 78, (HcCollisionPoint){0, 0, ONE / 4}, 0, &hog_src) == HC_OK);
        controls[0].pressed = HC_ACTION_BIT(HC_MELEE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].melee_wait > 0);
        controls[0].pressed = HC_ACTION_BIT(HC_MELEE) | HC_ACTION_BIT(HC_FIRE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].reload_started_empty != 0);
        controls[0].pressed = HC_ACTION_BIT(HC_USE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(hc_match_vehicle_occupant(&match, 0, &seat0) == &match.warthogs[0] && seat0 == HC_VSEAT_PASSENGER);
        assert(match.actors[0].weapons[0].reload_started_empty == 0 && match.actors[0].melee_wait == 0);
        controls[0].pressed = 0;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].melee_wait == 0 && events.count == 0);
        controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = 0;
        int passenger_fired = 0;
        for (size_t e = 0; e < events.count; ++e)
            if (events.items[e].kind == HC_MATCH_FIRED && events.items[e].actor == 0)
                passenger_fired = 1;
        assert(passenger_fired == 1);
    }
#endif
    /* 7. Action cancellation clears buffered fire/melee inputs. */
    {
        HcMatchSpawn c_spawns[1] = {{{0, 0, ONE / 8}, 1, 0}};
        HcMatchConfig ccfg = config;
        ccfg.spawns = c_spawns;
        ccfg.spawn_count = 1;
        ccfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        ccfg.bots_enabled = 0;
        assert(hc_match_begin(&match, &ccfg) == HC_OK);
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_MELEE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].melee_wait > 0);
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_MELEE) | HC_ACTION_BIT(HC_FIRE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].reload_started_empty != 0);
        controls[0] = (HcActions){.cancelled = 1};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].reload_started_empty == 0);
        controls[0] = (HcActions){0};
    }
}

static void responsiveness_and_fastpath_contract(HcMatchConfig config) {
    enum { FULL = 1 << 24 };
    HcMatchRules rules = *config.rules;
    HcMatchWeaponThermal thermal[HC_WEAPONS] = {{0}};
    HcMatchBoltRules bolts[HC_BOLT_COUNT] = {0};
    HcMatchPlasmaTrigger trigger = {FULL, FULL / 8, 9 * FULL / 10, FULL / 2, 3, 4, 0};
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    /* Guard compact actor layout for Saturn High WRAM budget. */
    assert(sizeof(HcMatchActor) <= 184);

    /* 1. Plasma Pistol melee: cancels active charge and swings immediately. */
    thermal[HC_PLASMA_PISTOL] = (HcMatchWeaponThermal){FULL, FULL / 4, FULL / 8, 0, FULL / 8, FULL / 32};
    bolts[HC_BOLT_PLASMA_TAP] = bolts[HC_BOLT_PLASMA_CHARGED] = (HcMatchBoltRules){
        .impact = {10 * ONE, 10 * ONE, ONE, ONE, 10 * ONE},
        .speed = ONE, .final_speed = ONE / 2, .range = 6 * ONE,
        .drag_start = 2 * ONE, .deceleration_q24 = 1 << 22
    };
    rules.weapon_thermal = thermal;
    rules.plasma_bolts = bolts;
    rules.plasma_trigger = &trigger;
    rules.weapons[HC_PLASMA_PISTOL].melee_ticks = 4;
    rules.weapons[HC_PLASMA_PISTOL].melee_key = 1;
    rules.weapons[HC_PLASMA_PISTOL].melee_damage = (HcMatchDamage){35 * ONE, 35 * ONE, ONE, ONE, 35 * ONE};
    config.rules = &rules;
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.weapon_primary = HC_PLASMA_PISTOL;
    config.weapon_secondary = HC_PISTOL;
    config.plasma_preview = 1;
    config.bots_enabled = 0;
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[1].position.x = 3 * ONE / 5;
    controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_FIRE), .held = HC_ACTION_BIT(HC_FIRE)};
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].weapons[0].charge_ticks == 1);
    /* Tap melee via sub-tick transition while charging -> charge clears and melee hits! */
    {
        HcActions tap[2] = {
            {.pressed = HC_ACTION_BIT(HC_MELEE), .held = HC_ACTION_BIT(HC_FIRE) | HC_ACTION_BIT(HC_MELEE)},
            {.released = HC_ACTION_BIT(HC_MELEE), .held = HC_ACTION_BIT(HC_FIRE)}
        };
        HcMatchInput inp = {.actors = controls, .transitions = {tap}, .transition_counts = {2}};
        controls[0] = (HcActions){.held = HC_ACTION_BIT(HC_FIRE)};
        assert(hc_match_tick_inputs(&match, &inp, &events) == HC_OK);
        assert(match.actors[0].melee_wait == 4 && match.actors[0].weapons[0].charge_ticks == 0);
        assert(events.count == 1 && items[0].kind == HC_MATCH_MELEE && items[0].weapon == HC_PLASMA_PISTOL);
    }
    controls[0] = (HcActions){0};
    int melee_damaged = 0;
    for (unsigned t = 0; t < 4; ++t) {
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        for (size_t e = 0; e < events.count; ++e)
            if (events.items[e].kind == HC_MATCH_DAMAGED && events.items[e].target == 1) melee_damaged = 1;
    }
    assert(melee_damaged == 1);

    /* 2. Sub-tick tap+release edges in a single tick: jump, zoom, reload, weapon switch. */
    rules.weapons[HC_PISTOL].zoom_levels = 1;
    rules.weapons[HC_PISTOL].zoom_min_q8 = 512;
    rules.weapons[HC_PISTOL].zoom_max_q8 = 512;
    config.weapon_primary = HC_PISTOL;
    config.weapon_secondary = HC_ASSAULT_RIFLE;
    config.plasma_preview = 0;
    assert(hc_match_begin(&match, &config) == HC_OK);
    for (unsigned t = 0; t < 10; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].grounded);
    {
        HcActions tap_jump_zoom[2] = {
            {.pressed = HC_ACTION_BIT(HC_JUMP) | HC_ACTION_BIT(HC_ZOOM)},
            {.released = HC_ACTION_BIT(HC_JUMP) | HC_ACTION_BIT(HC_ZOOM)}
        };
        HcMatchInput inp = {.actors = controls, .transitions = {tap_jump_zoom}, .transition_counts = {2}};
        assert(hc_match_tick_inputs(&match, &inp, &events) == HC_OK);
        assert(!match.actors[0].grounded && match.actors[0].velocity.z > 0 && match.actors[0].zoom_level == 1);
    }
#ifdef HC_MATCH_WARTHOGS
    /* 3. Parked vehicle fast-path + stationary Scorpion turret responsiveness on every tick. */
    {
        HcMatchWarthogSource tank_src = {
            .chassis = make_chassis_rules(HC_VCLASS_SCORPION),
            .mount = {0, 0, ONE / 3}, .camera = {-2 * ONE, 0, ONE},
            .radius = 3 * ONE / 4
        };
        tank_src.chassis.turret_turn_step = 2048;
        tank_src.chassis.pitch_step = 512;
        config.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        assert(hc_match_begin(&match, &config) == HC_OK);
        /* Add 10 parked vehicles away from player plus 1 nearby tank. */
        assert(hc_match_warthog_add(&match, 100, (HcCollisionPoint){0, 0, ONE / 4}, 0, &tank_src) == HC_OK);
        for (uint16_t v = 1; v <= 10; ++v) {
            assert(hc_match_warthog_add(&match, (uint16_t)(100 + v),
                (HcCollisionPoint){(int32_t)(3 * ONE), (int32_t)(v * 2 * ONE), ONE / 4}, 0, &tank_src) == HC_OK);
        }
        assert(hc_match_warthog_use(&match, 0));
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_USE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(hc_match_vehicle_occupant(&match, 0, NULL) == &match.warthogs[0]);
        /* Settle tank onto floor first. */
        controls[0] = (HcActions){0};
        for (unsigned t = 0; t < 8; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.warthogs[0].motion.grounded == 1);
        /* Aim turret while stationary for 8 consecutive ticks -> MUST turn on EVERY tick! */
        controls[0] = (HcActions){.look_x = -HC_AXIS_ONE / 2, .look_y = HC_AXIS_ONE / 4};
        for (unsigned t = 0; t < 8; ++t) {
            uint16_t prev_yaw = match.warthogs[0].motion.turret_yaw;
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            assert(match.warthogs[0].motion.turret_yaw != prev_yaw);
        }
        /* Throttle from parked state -> MUST accelerate on the very first tick! */
        controls[0] = (HcActions){.move_y = HC_AXIS_ONE};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.warthogs[0].motion.speed > 0);
    }
#endif
}

static void flesh_hit_los_and_vehicle_visual_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    /* 1. HC_MATCH_FLESH_HIT: shield-only vs shield-break bleed-through vs unshielded flesh hit. */
    {
        HcMatchSpawn spawns[2] = {
            {{0, 0, ONE / 8}, 1, 0},
            {{2 * ONE, 0, ONE / 8}, 2, 32768}
        };
        rules.biped.shields = 25 * ONE;
        rules.biped.vitality = 100 * ONE;
        rules.weapons[HC_PISTOL].damage_min = 10 * ONE;
        rules.weapons[HC_PISTOL].damage_max = 10 * ONE;
        rules.weapons[HC_PISTOL].damage_base = 10 * ONE;
        rules.weapons[HC_PISTOL].velocity = 2 * ONE;
        rules.weapons[HC_PISTOL].interval_q16 = ONE;
        rules.weapons[HC_PISTOL].magazine = 12;
        rules.weapons[HC_PISTOL].initial_ammo = 24;
        rules.weapons[HC_PISTOL].reserve_maximum = 24;
        config.rules = &rules;
        config.spawns = spawns;
        config.spawn_count = 2;
        config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
        config.bots_enabled = 0;
        config.weapon_primary = HC_PISTOL;
        assert(hc_match_begin(&match, &config) == HC_OK);

        /* Hit 1: 10 dmg vs 25 shields -> SHIELD_HIT only (no FLESH_HIT). */
        controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
        uint8_t flags = 0;
        for (unsigned t = 0; t < 4 && !flags; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            controls[0].pressed = 0;
            for (size_t e = 0; e < events.count; ++e)
                if (events.items[e].kind == HC_MATCH_DAMAGED && events.items[e].target == 1)
                    flags = events.items[e].damage_flags;
        }
        assert(flags == HC_MATCH_SHIELD_HIT);
        assert(match.actors[1].shields == 15 * ONE && match.actors[1].vitality == 100 * ONE);

        /* Hit 2: set remaining shields to 5 so 10 dmg breaks shields and bleeds 5 into vitality. */
        match.actors[1].shields = 5 * ONE;
        controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
        flags = 0;
        for (unsigned t = 0; t < 4 && !flags; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            controls[0].pressed = 0;
            for (size_t e = 0; e < events.count; ++e)
                if (events.items[e].kind == HC_MATCH_DAMAGED && events.items[e].target == 1)
                    flags = events.items[e].damage_flags;
        }
        assert(flags == (HC_MATCH_SHIELD_HIT | HC_MATCH_SHIELD_DEPLETED | HC_MATCH_FLESH_HIT));
        assert(match.actors[1].shields == 0 && match.actors[1].vitality == 95 * ONE);

        /* Hit 3: shields already 0 -> pure FLESH_HIT (no SHIELD_HIT). */
        controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
        flags = 0;
        for (unsigned t = 0; t < 4 && !flags; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            controls[0].pressed = 0;
            for (size_t e = 0; e < events.count; ++e)
                if (events.items[e].kind == HC_MATCH_DAMAGED && events.items[e].target == 1)
                    flags = events.items[e].damage_flags;
        }
        assert(flags == HC_MATCH_FLESH_HIT);
        assert(match.actors[1].vitality == 85 * ONE);
    }

    /* 2. Bots must NOT fire through an occluding wall even between decision ticks. */
    {
        /* Wall in fixture() spans x = 5*ONE..5.5*ONE. Start both on x < 5*ONE so bot locks on,
           then move human behind wall to x = 6.5*ONE while bot.refresh_tick > match.tick. */
        HcMatchSpawn bspawns[2] = {
            {{4 * ONE, 0, ONE / 8}, 1, 32768},
            {{2 * ONE, 0, ONE / 8}, 2, 0}
        };
        HcMatchConfig bcfg = config;
        rules.weapons[HC_PISTOL].damage_min = 1 * ONE;
        rules.weapons[HC_PISTOL].damage_max = 1 * ONE;
        rules.weapons[HC_PISTOL].damage_base = 1 * ONE;
        rules.weapons[HC_PISTOL].interval_q16 = ONE;
        bcfg.rules = &rules;
        bcfg.spawns = bspawns;
        bcfg.spawn_count = 2;
        bcfg.roster = (HcRoster){1, 1, HC_GAMEPLAY};
        bcfg.bots_enabled = 1;
        bcfg.bot_difficulty = HC_SKILL_LEGENDARY;
        assert(hc_match_begin(&match, &bcfg) == HC_OK);
        memset(controls, 0, sizeof(controls));
        /* Step until bot acquires enemy 0 and reaction_wait reaches 0. */
        for (unsigned t = 0; t < 15; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            if (match.bots[1].enemy == 0 && !match.bots[1].reaction_wait &&
                match.bots[1].refresh_tick > match.tick + 2)
                break;
        }
        assert(match.bots[1].enemy == 0);
        /* Teleport human behind the solid wall (x = 5..5.5) between decision ticks! */
        match.actors[0].position = (HcCollisionPoint){6 * ONE + ONE / 2, 0, ONE / 8};
        match.bots[1].fire_cooldown = 0;
        match.bots[1].reaction_wait = 0;
        match.bots[1].refresh_tick = match.tick + 20;
        match.actors[1].yaw = 0;
        match.actors[1].pitch = 0;
        /* Bot must NEVER fire through the wall across all occluded ticks! */
        for (unsigned t = 0; t < 15; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            for (size_t e = 0; e < events.count; ++e) {
                assert(!(events.items[e].kind == HC_MATCH_FIRED && events.items[e].actor == 1));
                assert(!(events.items[e].kind == HC_MATCH_MELEE && events.items[e].actor == 1));
                assert(!(events.items[e].kind == HC_MATCH_GRENADE_THROWN && events.items[e].actor == 1));
            }
        }
    }

    /* 3. Guided projectiles drop homing lock when world BSP blocks LOS to locked target. */
    {
        HcMatchNeedleRules nr = {
            .fuse_ticks = 8, .supercombine_count = 3, .guidance_turn = 1024,
            .attached_damage = {10 * ONE, 10 * ONE, ONE, ONE, 10 * ONE},
            .supercombine_blast = {{140 * ONE, 140 * ONE, ONE, ONE, 100 * ONE}, ONE, 2 * ONE, ONE / 4, ONE / 8}
        };
        HcMatchWeaponAim naim = {
            .autoaim_range = 10 * ONE, .magnetism_range = 10 * ONE,
            .target_width = ONE / 2, .player_guidance = ONE,
            .autoaim_turn = 1024, .magnetism_turn = 1024, .deviation_turn = 1024
        };
        HcMatchSpawn gspawns[2] = {
            {{2 * ONE, 0, ONE / 8}, 1, 0},
            {{6 * ONE + ONE / 2, 0, ONE / 8}, 2, 32768}
        };
        HcMatchRules grules = rules;
        grules.needler = &nr;
        grules.needler_aim = &naim;
        grules.weapons[HC_NEEDLER] = grules.weapons[HC_PISTOL];
        grules.weapons[HC_NEEDLER].direct_ready = 0;
        grules.weapons[HC_NEEDLER].needle_ready = 1;
        grules.weapons[HC_NEEDLER].velocity = ONE / 4;
        HcMatchConfig gcfg = config;
        gcfg.rules = &grules;
        gcfg.spawns = gspawns;
        gcfg.spawn_count = 2;
        gcfg.roster = (HcRoster){2, 0, HC_GAMEPLAY};
        gcfg.bots_enabled = 0;
        assert(hc_match_begin(&match, &gcfg) == HC_OK);
        /* Inject a guided needle on x < 5 locked onto actor 1 behind the x = 5..5.5 wall. */
        match.projectiles[0] = (HcMatchProjectile){
            .position = {3 * ONE, 0, ONE / 2},
            .velocity = {0, ONE / 4, 0},
            .range_left = 10 * ONE,
            .owner_generation = match.actors[0].generation,
            .guidance_generation = match.actors[1].generation,
            .active = 1, .owner = 0, .weapon = HC_NEEDLER, .guidance_slot = 2
        };
        memset(controls, 0, sizeof(controls));
        for (unsigned t = 0; t < 3; ++t)
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.projectiles[0].active && match.projectiles[0].guidance_slot == 0);
    }

    /* 4. Thin-wall hit protrusion: projectile with radius heading into solid wall must NOT
          damage an actor standing behind the wall even if their inflated capsule pokes through. */
    {
        /* Create a thin 0.125-wu wall slab spanning x = 5.0..5.125 so a radius-0.25 projectile
           can intersect an actor at x = 5.35 before the wall center, triggering protrusion check. */
        uint8_t thin_data[140];
        HcCollisionWireView thin_view;
        fixture(thin_data, &thin_view);
        put_u32(thin_data + 92, 5 * ONE + ONE / 8); /* back face at x = 5.125 */
        const HcCollisionWireLimits thin_limits = {sizeof(thin_data), 3, 3, 1};
        assert(hc_collision_wire_open(thin_data, sizeof(thin_data), &thin_limits, &thin_view) == HC_OK);

        HcMatchSpawn tspawns[2] = {
            {{4 * ONE, 0, ONE / 8}, 1, 0},
            {{5 * ONE + 3 * ONE / 8, 0, ONE / 8}, 2, 32768}
        };
        rules.weapons[HC_PISTOL].radius = ONE / 4;
        rules.weapons[HC_PISTOL].velocity = 2 * ONE;
        rules.weapons[HC_PISTOL].damage_min = 50 * ONE;
        rules.weapons[HC_PISTOL].damage_max = 50 * ONE;
        rules.weapons[HC_PISTOL].damage_base = 50 * ONE;
        HcMatchConfig tcfg = config;
        tcfg.collision = &thin_view;
        tcfg.rules = &rules;
        tcfg.spawns = tspawns;
        tcfg.spawn_count = 2;
        tcfg.roster = (HcRoster){2, 0, HC_GAMEPLAY};
        tcfg.bots_enabled = 0;
        assert(hc_match_begin(&match, &tcfg) == HC_OK);
        match.projectiles[0] = (HcMatchProjectile){
            .position = {4 * ONE, 0, ONE / 2},
            .velocity = {2 * ONE, 0, 0},
            .range_left = 10 * ONE,
            .owner_generation = match.actors[0].generation,
            .active = 1, .owner = 0, .weapon = HC_PISTOL
        };
        memset(controls, 0, sizeof(controls));
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        /* Projectile must have hit the wall and retired WITHOUT damaging actor 1 behind the wall! */
        assert(!match.projectiles[0].active);
        assert(match.actors[1].shields == rules.biped.shields && match.actors[1].vitality == rules.biped.vitality);
        for (size_t e = 0; e < events.count; ++e)
            assert(events.items[e].kind != HC_MATCH_DAMAGED);
    }

#ifdef HC_MATCH_WARTHOGS
    /* 5. Vehicle projectile visual_kind overrides (Scorpion Shell, Gun Turret, Banshee Rod). */
    {
        HcVehicleWeaponRules tank_cannon = {
            .muzzle_count = 1, .muzzle = {ONE, 0, ONE / 2}, .interval_q16 = 2 * ONE, .velocity = ONE, .range = 10 * ONE,
            .blast_outer = ONE, .pellets = 1, .explosive = 1, .weapon_id = HC_ROCKET_LAUNCHER, .ready = 1
        };
        HcVehicleWeaponRules tank_coax = {
            .muzzle_count = 1, .muzzle = {ONE, 0, ONE / 2}, .interval_q16 = ONE, .velocity = ONE, .range = 10 * ONE,
            .pellets = 1, .explosive = 0, .weapon_id = HC_ASSAULT_RIFLE, .ready = 1
        };
        HcVehicleWeaponRules turret_bolt = {
            .muzzle_count = 1, .muzzle = {ONE, 0, ONE / 2}, .interval_q16 = ONE, .velocity = ONE, .range = 10 * ONE,
            .pellets = 1, .explosive = 0, .weapon_id = HC_PLASMA_RIFLE, .ready = 1
        };
        HcVehicleWeaponRules banshee_plasma = {
            .muzzle_count = 1, .muzzle = {ONE, 0, ONE / 2}, .interval_q16 = ONE, .velocity = ONE, .range = 10 * ONE,
            .pellets = 1, .explosive = 0, .weapon_id = HC_PLASMA_RIFLE, .ready = 1
        };
        HcVehicleWeaponRules banshee_rod = {
            .muzzle_count = 1, .muzzle = {ONE, 0, ONE / 2}, .interval_q16 = 2 * ONE, .velocity = ONE, .range = 10 * ONE,
            .blast_outer = ONE, .pellets = 1, .explosive = 1, .weapon_id = HC_FUEL_ROD, .ready = 1
        };
        HcMatchWarthogSource tank_src = {
            .chassis = make_chassis_rules(HC_VCLASS_SCORPION),
            .mount = {0, 0, ONE / 3}, .camera = {-2 * ONE, 0, ONE}, .radius = 3 * ONE / 4,
            .primary_weapon = &tank_cannon, .secondary_weapon = &tank_coax
        };
        HcMatchWarthogSource turret_src = {
            .chassis = make_chassis_rules(HC_VCLASS_TURRET),
            .mount = {0, 0, ONE / 3}, .camera = {-2 * ONE, 0, ONE}, .radius = ONE / 2,
            .primary_weapon = &turret_bolt
        };
        HcMatchWarthogSource banshee_src = {
            .chassis = make_chassis_rules(HC_VCLASS_BANSHEE),
            .mount = {0, 0, ONE / 3}, .camera = {-2 * ONE, 0, ONE}, .radius = 3 * ONE / 4,
            .primary_weapon = &banshee_plasma, .secondary_weapon = &banshee_rod
        };
        HcMatchSpawn vspawns[1] = {{{0, 0, ONE / 8}, 1, 0}};
        HcMatchConfig vcfg = config;
        HcMatchRules vrules = rules;
        vcfg.rules = &vrules;
        vcfg.spawns = vspawns;
        vcfg.spawn_count = 1;
        vcfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        vcfg.bots_enabled = 0;

        /* Quarter turns make the independent barrel, turret and chassis transforms exact. */
        HcVehicleWeaponRules hog_gun = tank_cannon;
        hog_gun.muzzle.y = ONE / 8;
        hog_gun.pitch_pivot = (HcCollisionPoint){ONE / 4, 0, ONE / 2};
        hog_gun.yaw_pivot = (HcCollisionPoint){-ONE / 4, 0, 0};
        HcMatchWarthogSource hog_src = {
            .chassis = make_chassis_rules(HC_VCLASS_WARTHOG), .radius = ONE,
            .has_gunner = 1, .primary_weapon = &hog_gun
        };
        for (unsigned rocket = 0; rocket < 2; ++rocket) {
            hog_gun.explosive = (uint8_t)rocket;
            hog_gun.weapon_id = rocket ? HC_ROCKET_LAUNCHER : HC_ASSAULT_RIFLE;
            assert(hc_match_begin(&match, &vcfg) == HC_OK);
            assert(hc_match_warthog_add(&match, 199, (HcCollisionPoint){ONE, 2 * ONE, ONE / 4},
                                        16384, &hog_src) == HC_OK);
            match.warthogs[0].gunner = 0;
            match.warthogs[0].motion.turret_yaw = 32768;
            match.warthogs[0].motion.turret_pitch = 16384;
            HcVehicleStepResult shot = {0};
            assert(hc_match_vehicle_fire(&match, 0, false, &shot) == HC_OK);
            const HcCollisionPoint p = match.projectiles[0].position;
            assert(shot.fired_primary && p.x == ONE / 2 && p.y == 13 * ONE / 8 && p.z == 3 * ONE / 2);
            assert(shot.primary_origin.x == p.x && shot.primary_origin.y == p.y && shot.primary_origin.z == p.z);
            assert(match.projectiles[0].vehicle_weapon ==
                   (rocket ? HC_VEH_WEP_ROCKET_WARTHOG : HC_VEH_WEP_WARTHOG_CHAINGUN));
        }

        /* Scorpion: primary -> TANK_SHELL, secondary -> NONE. */
        tank_coax.muzzle.y = ONE / 8;
        assert(hc_match_begin(&match, &vcfg) == HC_OK);
        assert(hc_match_warthog_add(&match, 200, (HcCollisionPoint){0, 0, ONE / 4}, 0, &tank_src) == HC_OK);
        match.warthogs[0].driver = 0;
        assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_OK);
        assert(match.projectiles[0].active && match.projectiles[0].visual_kind == HC_PROJ_OVERRIDE_TANK_SHELL);
        assert(hc_match_vehicle_fire(&match, 0, true, NULL) == HC_OK);
        assert(match.projectiles[1].active && match.projectiles[1].visual_kind == HC_PROJ_OVERRIDE_NONE);

        assert(match.projectiles[0].position.y == 0 && match.projectiles[1].position.y == ONE / 8);

        /* Both trigger events must retain their own flash origin in a shared tick. */
        assert(hc_match_begin(&match, &vcfg) == HC_OK);
        assert(hc_match_warthog_add(&match, 200, (HcCollisionPoint){0, 0, ONE / 4}, 0, &tank_src) == HC_OK);
        match.warthogs[0].driver = 0;
        memset(controls, 0, sizeof(controls));
        controls[0].pressed = HC_ACTION_BIT(HC_FIRE) | HC_ACTION_BIT(HC_THROW_GRENADE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        unsigned fired = 0;
        for (size_t e = 0; e < events.count; ++e) {
            const HcMatchEvent *ev = &events.items[e];
            if (ev->kind != HC_MATCH_FIRED) continue;
            if (ev->vehicle_weapon == HC_VEH_WEP_SCORPION_CANNON) {
                assert(ev->position.y == 0);
                fired |= 1;
            } else if (ev->vehicle_weapon == HC_VEH_WEP_SCORPION_COAX) {
                assert(ev->position.y == ONE / 8);
                fired |= 2;
            }
        }
        assert(fired == 3);

        /* Covenant Shade Gun Turret: primary -> GUN_TURRET. */
        turret_bolt.muzzle_count = 3;
        turret_bolt.muzzle_extra[0] = (HcCollisionPoint){ONE, ONE / 4, ONE / 2};
        turret_bolt.muzzle_extra[1] = (HcCollisionPoint){ONE, -ONE / 4, ONE / 2};
        assert(hc_match_begin(&match, &vcfg) == HC_OK);
        assert(hc_match_warthog_add(&match, 201, (HcCollisionPoint){0, 0, ONE / 4}, 0, &turret_src) == HC_OK);
        match.warthogs[0].driver = 0;
        assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_OK);
        assert(match.projectiles[0].active && match.projectiles[0].visual_kind == HC_PROJ_OVERRIDE_GUN_TURRET);

        assert(match.projectiles[0].position.y == 0);
        for (unsigned i = 1; i <= 3; ++i) {
            /* Calls during cooldown and skipped ticks cannot change the next barrel. */
            assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_OK);
            assert(!match.projectiles[i].active);
            match.tick += 8;
            assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_OK);
            assert(match.projectiles[i].active);
            assert(match.projectiles[i].position.y == (i == 1 ? ONE / 4 : i == 2 ? -ONE / 4 : 0));
        }

        /* Banshee: primary -> NONE (cyan plasma), secondary -> BANSHEE_ROD. */
        banshee_plasma.muzzle_count = 2;
        banshee_plasma.muzzle.y = ONE / 4;
        banshee_plasma.muzzle_extra[0] = (HcCollisionPoint){ONE, -ONE / 4, ONE / 2};
        assert(hc_match_begin(&match, &vcfg) == HC_OK);
        assert(hc_match_warthog_add(&match, 202, (HcCollisionPoint){0, 0, ONE / 4}, 0, &banshee_src) == HC_OK);
        match.warthogs[0].driver = 0;
        match.warthogs[0].motion.pitch = match.warthogs[0].motion.turret_pitch = 16384;
        match.warthogs[0].motion.roll = 16384;
        assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_OK);
        assert(match.projectiles[0].active && match.projectiles[0].visual_kind == HC_PROJ_OVERRIDE_NONE);
        assert(hc_match_vehicle_fire(&match, 0, true, NULL) == HC_OK);
        assert(match.projectiles[1].active && match.projectiles[1].visual_kind == HC_PROJ_OVERRIDE_BANSHEE_ROD);
        assert(match.projectiles[0].position.x == -ONE / 4 && match.projectiles[0].position.y == -ONE / 2 &&
               match.projectiles[0].position.z == 5 * ONE / 4);
        assert(match.projectiles[1].position.x == 0);
        ++match.tick;
        assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_OK);
        assert(match.projectiles[2].position.x == ONE / 4);

        /* Ghost: reject missing or malformed marker tables, then alternate the two rigid mounts. */
        HcMatchWarthogSource ghost_src = banshee_src;
        ghost_src.chassis = make_chassis_rules(HC_VCLASS_GHOST);
        ghost_src.secondary_weapon = NULL;
        assert(hc_match_begin(&match, &vcfg) == HC_OK);
        assert(hc_match_warthog_add(&match, 203, (HcCollisionPoint){0, 0, ONE / 4}, 0, &ghost_src) == HC_OK);
        match.warthogs[0].driver = 0;
        banshee_plasma.muzzle_count = 0;
        assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_MISSING_SOURCE);
        banshee_plasma.muzzle_count = 4;
        assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_INTEGRITY);
        banshee_plasma.muzzle_count = 2;
        assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_OK);
        ++match.tick;
        assert(hc_match_vehicle_fire(&match, 0, false, NULL) == HC_OK);
        assert(match.projectiles[0].position.y == ONE / 4 && match.projectiles[1].position.y == -ONE / 4);
    }
#endif
}

static void combat_responsiveness_and_grenade_fallback_contract(HcMatchConfig config) {
    enum { FULL = 1 << 24 };
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    /* 1. Grenade spawn auto-select, auto-fallback, reload/zoom cancel, and transition+actor press merge. */
    {
        uint8_t packed[38] = {0};
        const uint32_t compact_header[] = {3, 3, 1, 2, 0, sizeof(packed), UINT32_C(0x20001)};
        memcpy(packed, "HCCM", 4);
        for (unsigned i = 0; i < 7; ++i) put_u32(packed + 4 + i * 4, compact_header[i]);
        packed[32] = 0x26;
        packed[33] = 1;
        packed[34] = 8;
        packed[35] = 0x41;
        packed[36] = 0x80;
        packed[37] = 7;
        HcCollisionMaterials materials = {0};
        assert(hc_collision_materials_open(packed, sizeof(packed), &materials) == HC_OK);
        HcGrenadePhysics physics = {
            .velocity = 21845, .origin = {0, 3277, 0}, .release_frame = 4, .duration = 12,
            .body_material = 21, .shield_material = 22
        };
        for (unsigned type = 0; type < HC_GRENADES; ++type) {
            HcGrenadeProjectileRule *g = &physics.projectiles[type];
            g->gravity = 234;
            g->arm_ticks = 30;
            g->fuse_ticks = 15;
            g->timer_mode = 1;
            g->materials[7] = (HcGrenadeMaterialRule){.normal_keep = 13107, .tangent_keep = 6554, .response = 2};
            g->blast = (HcMatchBlast){{100 * ONE, 100 * ONE, ONE, ONE, 80 * ONE}, ONE, 2 * ONE, ONE / 4, ONE / 10};
            rules.grenades[type].maximum = 4;
        }
        rules.grenades[HC_FRAG].initial = 0;
        rules.grenades[HC_PLASMA_GRENADE].initial = 4;
        rules.grenade_physics = &physics;
        rules.weapons[HC_PISTOL].zoom_levels = 1;
        rules.weapons[HC_PISTOL].zoom_min_q8 = 512;
        rules.weapons[HC_PISTOL].zoom_max_q8 = 512;
        rules.weapons[HC_PISTOL].reload_ticks = 10;
        HcMatchConfig gcfg = config;
        gcfg.rules = &rules;
        gcfg.contact_materials = &materials;
        gcfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        assert(hc_match_begin(&match, &gcfg) == HC_OK);
        /* Spawn auto-selected Plasma since Frag initial == 0 and Plasma initial == 4. */
        assert(match.actors[0].selected_grenade == HC_PLASMA_GRENADE);

        /* Start reload + zoom, then throw via actors[].pressed while transition_counts > 0. */
        match.actors[0].weapons[0].loaded = 1;
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_RELOAD)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].reload_wait > 0);
        match.actors[0].zoom_level = 1;
        /* Force selected_grenade back to empty Frag to prove auto-fallback switches to Plasma! */
        match.actors[0].selected_grenade = HC_FRAG;
        HcActions noop_edge = {0};
        HcMatchInput inp = {.actors = controls, .transitions = {&noop_edge}, .transition_counts = {1}};
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_THROW_GRENADE)};
        assert(hc_match_tick_inputs(&match, &inp, &events) == HC_OK);
        assert(match.actors[0].selected_grenade == HC_PLASMA_GRENADE);
        assert(match.actors[0].throw_frame == 1 && match.actors[0].throw_type == HC_PLASMA_GRENADE);
        assert(match.actors[0].weapons[0].reload_wait == 0 && match.actors[0].zoom_level == 0);
        controls[0] = (HcActions){0};
        unsigned launched = 0;
        for (unsigned t = 0; t < 6; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            for (size_t e = 0; e < events.count; ++e)
                if (events.items[e].kind == HC_MATCH_GRENADE_THROWN &&
                    events.items[e].grenade == HC_PLASMA_GRENADE)
                    ++launched;
        }
        assert(launched == 1 && match.actors[0].grenades[HC_PLASMA_GRENADE] == 3);
    }

    /* 2. Semi-auto HC_FIRE 3-tick tap buffering (responsive, never eats near-ready taps). */
    {
        HcMatchRules srules = *config.rules;
        srules.weapons[HC_PISTOL].melee_ticks = 6;
        srules.weapons[HC_PISTOL].melee_key = 2;
        srules.weapons[HC_SNIPER_RIFLE] = srules.weapons[HC_PISTOL];
        srules.weapons[HC_SNIPER_RIFLE].semi_automatic = 1;
        srules.weapons[HC_SNIPER_RIFLE].magazine = 4;
        srules.weapons[HC_SNIPER_RIFLE].initial_ammo = 12;
        srules.weapons[HC_SNIPER_RIFLE].interval_q16 = 6 * ONE;
        srules.weapons[HC_SNIPER_RIFLE].melee_ticks = 6;
        srules.weapons[HC_SNIPER_RIFLE].melee_key = 2;
        HcMatchConfig scfg = config;
        scfg.rules = &srules;
        scfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        scfg.weapon_primary = HC_SNIPER_RIFLE;
        scfg.weapon_secondary = HC_PISTOL;
        assert(hc_match_begin(&match, &scfg) == HC_OK);

        /* Shot 1 at tick 1 -> sets fire_wait = 6*ONE. */
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_FIRE), .held = HC_ACTION_BIT(HC_FIRE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_FIRED);

        /* Wait 3 ticks (fire_wait -> 3*ONE), then tap FIRE (3 ticks early) and release! */
        controls[0] = (HcActions){0};
        for (unsigned t = 0; t < 2; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_FIRE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count); /* fire_wait == 3*ONE */
        controls[0] = (HcActions){0};
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count); /* fire_wait == 2*ONE */
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count); /* fire_wait == 1*ONE */
        /* Exact tick fire_wait hits 0: buffered tap fires immediately! */
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_FIRED);

        /* Tap 5 ticks early (outside 3-tick window): must expire without firing delayed shot. */
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_FIRE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count); /* fire_wait == 5*ONE */
        controls[0] = (HcActions){0};
        for (unsigned t = 0; t < 6; ++t)
            assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);

        /* 3. HC_MELEE immediately interrupts switch_wait, reload, and zoom, and buffers 1..3 ticks early. */
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_SWITCH_WEAPON)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].switch_wait > 0);
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_MELEE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_MELEE && match.actors[0].switch_wait == 0);
        /* Wait until melee_wait == 2, tap MELEE, verify it swings immediately when melee_wait hits 0. */
        controls[0] = (HcActions){0};
        while (match.actors[0].melee_wait > 2)
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_MELEE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
        controls[0] = (HcActions){0};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_MELEE);
    }

    /* 4. Plasma Pistol single-tick fast tap-fire (never drops a quick tap). */
    {
        const uint32_t fire = HC_ACTION_BIT(HC_FIRE);
        HcMatchRules prules = *config.rules;
        HcMatchWeaponThermal thermal[HC_WEAPONS] = {{0}};
        thermal[HC_PLASMA_PISTOL] = (HcMatchWeaponThermal){FULL, FULL / 4, FULL / 8, 0, FULL / 8, FULL / 32};
        HcMatchBoltRules bolts[HC_BOLT_COUNT];
        memset(bolts, 0, sizeof(bolts));
        bolts[HC_BOLT_PLASMA_TAP] = bolts[HC_BOLT_PLASMA_CHARGED] = (HcMatchBoltRules){
            .impact = {10 * ONE, 10 * ONE, ONE, ONE, 10 * ONE},
            .speed = ONE, .final_speed = ONE / 2, .range = 6 * ONE,
            .drag_start = ONE, .deceleration_q24 = 1 << 20
        };
        HcMatchPlasmaTrigger trigger = {FULL, FULL / 8, 9 * FULL / 10, FULL / 2, 3, 4, 0};
        prules.weapon_thermal = thermal;
        prules.plasma_bolts = bolts;
        prules.plasma_trigger = &trigger;
        HcMatchConfig pcfg = config;
        pcfg.rules = &prules;
        pcfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        pcfg.weapon_primary = HC_PLASMA_PISTOL;
        pcfg.weapon_secondary = HC_PISTOL;
        pcfg.plasma_preview = 1;
        assert(hc_match_begin(&match, &pcfg) == HC_OK);

        /* (a) pressed + released in same HcActions (held == 0). */
        controls[0] = (HcActions){.pressed = fire, .released = fire};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_FIRED && !items[0].effect_variant);

        /* (b) pressed in transitions[0], released only in actors[0].released. */
        HcActions edge = {.pressed = fire, .held = fire};
        HcMatchInput inp = {.actors = controls, .transitions = {&edge}, .transition_counts = {1}};
        controls[0] = (HcActions){.released = fire};
        assert(hc_match_tick_inputs(&match, &inp, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_FIRED && !items[0].effect_variant);

        /* (c) pressed with held == 0 and no explicit released bit (ultra-fast tap, not cancelled). */
        controls[0] = (HcActions){.pressed = fire};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && items[0].kind == HC_MATCH_FIRED && !items[0].effect_variant);
    }

    /* 5. Frag grenade micro-bounce / BSP-crease resilience: never vanishes on fraction==0. */
    {
        uint8_t packed[38] = {0};
        const uint32_t compact_header[] = {3, 3, 1, 2, 0, sizeof(packed), UINT32_C(0x20001)};
        memcpy(packed, "HCCM", 4);
        for (unsigned i = 0; i < 7; ++i) put_u32(packed + 4 + i * 4, compact_header[i]);
        packed[32] = 0x26; packed[33] = 1; packed[34] = 8;
        packed[35] = 0x41; packed[36] = 0x80; packed[37] = 7;
        HcCollisionMaterials materials = {0};
        assert(hc_collision_materials_open(packed, sizeof(packed), &materials) == HC_OK);
        HcGrenadePhysics physics = {
            .velocity = 21845, .origin = {0, 3277, 0}, .release_frame = 4, .duration = 12,
            .body_material = 21, .shield_material = 22
        };
        HcGrenadeProjectileRule *fg = &physics.projectiles[HC_FRAG];
        fg->gravity = 234;
        fg->arm_ticks = 4;
        fg->fuse_ticks = 4;
        fg->timer_mode = 1;
        fg->materials[0] = (HcGrenadeMaterialRule){.normal_keep = 13107, .tangent_keep = 6554, .response = 2};
        fg->materials[7] = fg->materials[0];
        fg->blast = (HcMatchBlast){{100 * ONE, 100 * ONE, ONE, ONE, 80 * ONE}, ONE, 2 * ONE, ONE / 4, ONE / 10};
        HcMatchRules grules = *config.rules;
        grules.grenades[HC_FRAG].maximum = 4;
        grules.grenade_physics = &physics;
        HcMatchConfig gcfg = config;
        gcfg.rules = &grules;
        gcfg.contact_materials = &materials;
        gcfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        assert(hc_match_begin(&match, &gcfg) == HC_OK);
        /* Place frag right on z=0 floor plane so sweep hits at fraction==0 (point_contact HC_NOT_READY). */
        match.thrown[0] = (HcMatchGrenadeProjectile){
            .position = {ONE, 0, 0}, .velocity = {0, 0, -234},
            .owner_generation = match.actors[0].generation,
            .fuse = fg->fuse_ticks, .state = HC_GRENADE_FLIGHT, .type = HC_FRAG,
            .owner = 0, .target = HC_MATCH_NO_SLOT, .ignore_actor = HC_MATCH_NO_SLOT,
            .material = HC_MATCH_NO_SLOT
        };
        memset(controls, 0, sizeof(controls));
        unsigned detonated = 0;
        for (unsigned t = 0; t < 20 && !detonated; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            for (size_t e = 0; e < events.count; ++e)
                if (events.items[e].kind == HC_MATCH_GRENADE_DETONATED) {
                    assert(events.items[e].position.z == 0);
                    assert(events.items[e].impact_normal[0] == 0 && events.items[e].impact_normal[1] == 0);
                    assert(events.items[e].impact_normal[2] == 0);
                    ++detonated;
                }
        }
        assert(detonated == 1);
        /* A proper crossing retains its support normal, without moving damage. */
        assert(hc_match_begin(&match, &gcfg) == HC_OK);
        match.thrown[0] = (HcMatchGrenadeProjectile){
            .position = {ONE, 0, 90}, .velocity = {0, 0, -234},
            .owner_generation = match.actors[0].generation,
            .fuse = fg->fuse_ticks, .state = HC_GRENADE_FLIGHT, .type = HC_FRAG,
            .owner = 0, .target = HC_MATCH_NO_SLOT, .ignore_actor = HC_MATCH_NO_SLOT,
            .material = HC_MATCH_NO_SLOT
        };
        detonated = 0;
        for (unsigned t = 0; t < 20 && !detonated; ++t) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            for (size_t e = 0; e < events.count; ++e) {
                if (events.items[e].kind != HC_MATCH_GRENADE_DETONATED) continue;
                assert(events.items[e].position.z >= 0 && events.items[e].position.z < 5);
                assert(events.items[e].impact_normal[0] == 0 && events.items[e].impact_normal[1] == 0);
                assert(events.items[e].impact_normal[2] == INT16_MAX);
                ++detonated;
            }
        }
        assert(detonated == 1);
    }
}

static void track1_gameplay_contracts(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    /* 1. Empty-magazine auto-reload (descopes + reloads automatically, respects melee/throw/reserve). */
    {
        HcMatchRules arules = rules;
        arules.weapons[HC_PISTOL].magazine = 2;
        arules.weapons[HC_PISTOL].initial_ammo = 6;
        arules.weapons[HC_PISTOL].reserve_maximum = 6;
        arules.weapons[HC_PISTOL].rounds_per_shot = 1;
        arules.weapons[HC_PISTOL].rounds_reloaded = 2;
        arules.weapons[HC_PISTOL].reload_ticks = 4;
        arules.weapons[HC_PISTOL].interval_q16 = 2 * ONE;
        arules.weapons[HC_PISTOL].zoom_levels = 1;
        arules.weapons[HC_PISTOL].zoom_min_q8 = 512;
        arules.weapons[HC_PISTOL].zoom_max_q8 = 512;
        arules.weapons[HC_PISTOL].melee_ticks = 4;
        arules.weapons[HC_PISTOL].melee_key = 1;
        arules.weapons[HC_PISTOL].melee_damage = (HcMatchDamage){20 * ONE, 20 * ONE, ONE, ONE, 20 * ONE};
        HcMatchConfig acfg = config;
        acfg.rules = &arules;
        acfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        acfg.weapon_primary = HC_PISTOL;
        acfg.weapon_secondary = HC_ASSAULT_RIFLE;
        acfg.pistol_auto = 0;
        assert(hc_match_begin(&match, &acfg) == HC_OK);
        /* Zoom in, empty mag with single taps, release fire without pressing HC_RELOAD. */
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_ZOOM)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].zoom_level == 1);
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_FIRE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].loaded == 1);
        controls[0] = (HcActions){0};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_FIRE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].loaded == 0 && match.actors[0].weapons[0].fire_wait > 0);
        assert(match.actors[0].weapons[0].reload_wait == 0);
        /* Release fire completely; once fire_wait clears, auto-reload descopes and starts! */
        controls[0] = (HcActions){0};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].reload_wait == 0);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].reload_wait == 4 && match.actors[0].zoom_level == 0);
        /* Melee during auto-reload cancels reload and blocks re-trigger while melee_wait > 0. */
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_MELEE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].melee_wait > 0 && match.actors[0].weapons[0].reload_wait == 0);
        controls[0] = (HcActions){0};
        while (match.actors[0].melee_wait > 1) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            assert(match.actors[0].weapons[0].reload_wait == 0);
        }
        /* Once melee finishes, empty mag with reserve resumes auto-reload and finishes cleanly. */
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].melee_wait == 0 && match.actors[0].weapons[0].reload_wait == 4);
        for (unsigned t = 0; t < 4; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].loaded == 2 && match.actors[0].weapons[0].reserve == 2);
        /* Zero reserve must never trigger auto-reload. */
        match.actors[0].weapons[0].loaded = 0;
        match.actors[0].weapons[0].reserve = 0;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].reload_wait == 0);
    }

    /* 2. Grenade/blast knockback distance falloff, dead-actor skip, and vertical velocity cap. */
    {
        HcMatchRules brules = rules;
        brules.biped.vitality = 200 * ONE;
        brules.biped.shields = 200 * ONE;
        brules.biped.jump_velocity = ONE / 8;
        HcMatchWeaponRules *rocket = &brules.weapons[HC_ROCKET_LAUNCHER];
        *rocket = brules.weapons[HC_PISTOL];
        rocket->direct_ready = 0;
        rocket->terminal_ready = 1;
        rocket->terminal_speed = ONE / 2;
        rocket->deceleration_q24 = 1 << 18;
        rocket->blast_inner = ONE / 2;
        rocket->blast_outer = 4 * ONE;
        rocket->blast_core = ONE / 4;
        rocket->blast_impulse = ONE / 2; /* Large enough to exceed jump_velocity*3/2 without clamp */
        rocket->damage_min = rocket->damage_max = 60 * ONE;
        rocket->damage_base = 20 * ONE;
        HcMatchSpawn bspawns[3] = {
            {{0, 0, ONE / 8}, 1, 0},
            {{3 * ONE / 2, 0, ONE / 8}, 2, 32768},
            {{3 * ONE, 0, ONE / 8}, 3, 32768}
        };
        HcMatchConfig bcfg = config;
        bcfg.rules = &brules;
        bcfg.spawns = bspawns;
        bcfg.spawn_count = 3;
        bcfg.roster = (HcRoster){2, 1, HC_GAMEPLAY};
        bcfg.bots_enabled = 0;
        bcfg.weapon_primary = HC_ROCKET_LAUNCHER;
        bcfg.weapon_secondary = HC_PISTOL;
        assert(hc_match_begin(&match, &bcfg) == HC_OK);
        memset(controls, 0, sizeof(controls));
        for (unsigned t = 0; t < 6; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        /* Place a rocket detonation at x = 0.5 wu (inside wall-free region):
           Actor 0 is at x=0 (d ~ 0.5 wu, high scale, jumping up -> vz capped at 3/2 * jump_velocity!),
           Actor 1 is at x=1.5 wu (closer -> larger horizontal knockback),
           Actor 2 is at x=3.0 wu (farther -> strictly smaller knockback via distance falloff!). */
        match.actors[0].velocity.z = brules.biped.jump_velocity;
        match.actors[1].velocity = (HcCollisionPoint){0, 0, 0};
        match.actors[2].velocity = (HcCollisionPoint){0, 0, 0};
        /* Make rocket detonate on next tick at x = 5*ONE wall by aiming actor 0 at wall, OR spawn
           a rocket right before wall x = 5*ONE with actors at x = 4.6, 3.5, 2.0! */
        match.actors[0].position = (HcCollisionPoint){4 * ONE + ONE / 2, 0, ONE / 8};
        match.actors[1].position = (HcCollisionPoint){3 * ONE + ONE / 2, 0, ONE / 8};
        match.actors[2].position = (HcCollisionPoint){2 * ONE, 0, ONE / 8};
        match.actors[0].velocity = (HcCollisionPoint){0, 0, brules.biped.jump_velocity};
        match.actors[1].velocity = (HcCollisionPoint){0, 0, 0};
        match.actors[2].velocity = (HcCollisionPoint){0, 0, 0};
        match.projectiles[0] = (HcMatchProjectile){
            .position = {4 * ONE + 3 * ONE / 4, 0, ONE / 2},
            .velocity = {ONE, 0, 0},
            .range_left = 10 * ONE,
            .owner_generation = match.actors[0].generation,
            .active = 1, .owner = 0, .weapon = HC_ROCKET_LAUNCHER
        };
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(!match.projectiles[0].active);
        const int32_t max_vz = (brules.biped.jump_velocity * 3) / 2;
        /* Actor 0's vertical launch must be capped <= 3/2 * jump_velocity. */
        assert(match.actors[0].velocity.z <= max_vz);
        /* Distance falloff: Actor 1 (1.5 wu from blast) pushed harder than Actor 2 (3.0 wu from blast). */
        assert(match.actors[1].velocity.x < 0 && match.actors[2].velocity.x < 0);
        assert(-match.actors[1].velocity.x > -match.actors[2].velocity.x);

        /* Dead actor killed by blast must receive zero impulse. */
        match.actors[1].position = (HcCollisionPoint){4 * ONE + ONE / 2, 0, 0};
        match.actors[1].grounded = 1;
        match.actors[1].velocity = (HcCollisionPoint){0, 0, 0};
        match.actors[1].shields = 0;
        match.actors[1].vitality = 10 * ONE;
        match.projectiles[0] = (HcMatchProjectile){
            .position = {4 * ONE + 3 * ONE / 4, 0, ONE / 2},
            .velocity = {ONE, 0, 0},
            .range_left = 10 * ONE,
            .owner_generation = match.actors[0].generation,
            .active = 1, .owner = 0, .weapon = HC_ROCKET_LAUNCHER
        };
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(!match.actors[1].alive);
        assert(match.actors[1].velocity.x == 0 && match.actors[1].velocity.y == 0 &&
               match.actors[1].velocity.z == 0);
    }

    /* 3. Bot ladder breakout (top reached, same-Z target, and timeout) + roof drop + base escape. */
    {
        uint8_t ladder_rec[HC_MAP_LADDER_BYTES] = {0};
        put_u32(ladder_rec + 0, 1u);
        put_u32(ladder_rec + 4, (uint32_t)(2 * ONE));     /* x = 2.0 */
        put_u32(ladder_rec + 8, 0u);                      /* y = 0.0 */
        put_u16(ladder_rec + 12, (uint16_t)(-16384));     /* normal_x = -1.0 (Q2.14) */
        put_u16(ladder_rec + 14, 0u);                     /* normal_y = 0 */
        put_u32(ladder_rec + 16, (uint32_t)(ONE / 2));    /* half_width = 0.5 */
        put_u32(ladder_rec + 20, 0u);                     /* bottom = 0 */
        put_u32(ladder_rec + 24, (uint32_t)(2 * ONE));    /* top = 2.0 */
        HcMatchConfig lcfg = config;
        HcMatchSpawn lspawns[4] = {
            {{0, 0, ONE / 8}, 0, 0},
            {{ONE, 0, 2 * ONE}, 1, 0},
            {{3 * ONE, 0, ONE / 8}, 2, 0},
            {{3 * ONE, ONE, ONE / 8}, 3, 0}
        };
        lcfg.spawns = lspawns;
        lcfg.spawn_count = 4;
        lcfg.roster = (HcRoster){1, 1, HC_GAMEPLAY};
        lcfg.bots_enabled = 1;
        lcfg.bot_difficulty = HC_SKILL_NORMAL;
        lcfg.ladders = (HcMapTable){ladder_rec, 1, HC_MAP_LADDER_BYTES};
        lcfg.time_limit_ticks = 600;
        assert(hc_match_begin(&match, &lcfg) == HC_OK);
        /* (a) Ladder top breakout: bot near face.top clears stale BOT_TRAVERSAL_LADDER immediately. */
        match.actors[0].position = (HcCollisionPoint){7 * ONE, 0, 4 * ONE}; /* behind wall, different Z */
        match.actors[1].position = (HcCollisionPoint){ONE, 0, 2 * ONE};     /* at ladder top */
        match.bots[1].traversal_kind = 1; /* BOT_TRAVERSAL_LADDER */
        match.bots[1].traversal = 0;
        match.bots[1].refresh_tick = 0;
        memset(controls, 0, sizeof(controls));
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.bots[1].traversal_kind == 0 && match.bots[1].traversal == UINT16_MAX);

        /* (b) Traversal timeout breakout: stuck portal traversal clears cleanly within 150 ticks. */
        const HcMapTeleporter dummy_portal = {{8 * ONE, 0, ONE / 8}, {9 * ONE, 0, ONE / 8}, 0};
        lcfg.teleporters = &dummy_portal;
        lcfg.teleporter_count = 1;
        assert(hc_match_begin(&match, &lcfg) == HC_OK);
        match.actors[0].position = (HcCollisionPoint){7 * ONE, 0, ONE / 8};
        match.actors[1].position = (HcCollisionPoint){ONE, 0, ONE / 8};
        match.bots[1].traversal_kind = 2; /* BOT_TRAVERSAL_PORTAL */
        match.bots[1].traversal = 0;
        match.bots[1].refresh_tick = UINT32_MAX; /* Isolate bot_actions timeout counter */
        for (unsigned t = 0; t < 150 && match.bots[1].traversal_kind != 0; ++t)
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.bots[1].traversal_kind == 0 && match.bots[1].traversal == UINT16_MAX);

        /* (c) Enclosed-base waypoint escape: top-3 spawns nearest enemy are all behind wall at x=5,
           while spawn 1 is a clear doorway waypoint inside the bot's room! */
        HcMatchSpawn esc_spawns[6] = {
            {{9 * ONE, 0, ONE / 8}, 0, 32768},  /* Human across wall (east) */
            {{ONE, 0, ONE / 8}, 1, 0},          /* Bot start (west) */
            {{3 * ONE, 2 * ONE, ONE / 8}, 2, 0},/* Clear west doorway waypoint */
            {{8 * ONE, 0, ONE / 8}, 3, 0},      /* Blocked east spawn 1 (closer to seek) */
            {{8 * ONE, ONE, ONE / 8}, 4, 0},    /* Blocked east spawn 2 (closer to seek) */
            {{8 * ONE, -ONE, ONE / 8}, 5, 0}    /* Blocked east spawn 3 (closer to seek) */
        };
        lcfg.teleporters = NULL;
        lcfg.teleporter_count = 0;
        lcfg.ladders = (HcMapTable){0};
        lcfg.spawns = esc_spawns;
        lcfg.spawn_count = 6;
        assert(hc_match_begin(&match, &lcfg) == HC_OK);
        match.bots[1].refresh_tick = 0;
        for (unsigned t = 0; t < 10 && match.bots[1].waypoint == UINT16_MAX; ++t)
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.bots[1].waypoint == 2);

        /* (d) Roof drop: bot standing 1.5 wu above z=0 floor navigating toward +X keeps
           heading == 0 instead of refusing the drop (downward probe reaches -3*body.height = -2.25 wu). */
        HcMatchSpawn roof_spawns[2] = {
            {{7 * ONE, 0, ONE / 8}, 0, 32768},
            {{ONE, 0, 3 * ONE / 2}, 1, 0}
        };
        lcfg.spawns = roof_spawns;
        lcfg.spawn_count = 2;
        assert(hc_match_begin(&match, &lcfg) == HC_OK);
        match.actors[1].grounded = 1;
        match.bots[1].refresh_tick = 0;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        /* Heading must stay 0 (+X) across the 1.5 wu drop, NOT deflected 90 deg (16384)! */
        assert(match.bots[1].heading == 0);
    }

    /* 4. Sim pool exhaustion zero-freeze: 96 full projectiles & >128 events in one tick return HC_OK! */
    {
        HcMatchConfig pcfg = config;
        HcMatchRules prules = rules;
        prules.weapons[HC_PISTOL].pellets = 8;
        prules.weapons[HC_PISTOL].magazine = 8;
        prules.weapons[HC_PISTOL].initial_ammo = 16;
        prules.weapons[HC_PISTOL].reserve_maximum = 16;
        pcfg.rules = &prules;
        pcfg.roster = (HcRoster){2, 0, HC_GAMEPLAY};
        pcfg.weapon_primary = HC_PISTOL;
        pcfg.weapon_secondary = HC_ASSAULT_RIFLE;
        assert(hc_match_begin(&match, &pcfg) == HC_OK);
        /* Saturate all 96 projectile slots with non-explosive active projectiles. */
        for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
            match.projectiles[i] = (HcMatchProjectile){
                .position = {ONE, 0, ONE}, .velocity = {0, ONE / 64, 0},
                .range_left = (int32_t)((i + 1u) * ONE / 16),
                .owner_generation = match.actors[0].generation,
                .active = 1, .owner = 0, .weapon = HC_PISTOL
            };
        }
        memset(controls, 0, sizeof(controls));
        controls[0].pressed = HC_ACTION_BIT(HC_FIRE);
        /* Must recycle oldest non-explosive projectiles and return HC_OK instead of HC_CAPACITY! */
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].weapons[0].loaded == 7);

        /* Saturate >128 events in a single tick: returns HC_OK and preserves critical HC_MATCH_DIED! */
        uint8_t cmat_packed[38] = {0};
        const uint32_t cmat_hdr[] = {3, 3, 1, 2, 0, sizeof(cmat_packed), UINT32_C(0x20001)};
        memcpy(cmat_packed, "HCCM", 4);
        for (unsigned i = 0; i < 7; ++i) put_u32(cmat_packed + 4 + i * 4, cmat_hdr[i]);
        cmat_packed[32] = 0x26; cmat_packed[33] = 1; cmat_packed[34] = 8;
        cmat_packed[35] = 0x41; cmat_packed[36] = 0x80; cmat_packed[37] = 7;
        HcCollisionMaterials cmat = {0};
        assert(hc_collision_materials_open(cmat_packed, sizeof(cmat_packed), &cmat) == HC_OK);
        prules.weapons[HC_PISTOL].zoom_levels = 1;
        prules.weapons[HC_PISTOL].zoom_min_q8 = 512;
        prules.weapons[HC_PISTOL].zoom_max_q8 = 512;
        pcfg.contact_materials = &cmat;
        assert(hc_match_begin(&match, &pcfg) == HC_OK);
        /* 95 projectiles hitting wall x=5*ONE -> 95 HC_MATCH_WORLD_IMPACT events, plus
           1 lethal projectile hitting actor 1 -> HC_MATCH_DAMAGED + HC_MATCH_DIED, plus
           48 zoom toggles across two actors -> >140 total events in one tick! */
        match.actors[1].shields = 0;
        match.actors[1].vitality = 10 * ONE;
        for (unsigned i = 0; i < HC_MATCH_PROJECTILES - 1u; ++i) {
            match.projectiles[i] = (HcMatchProjectile){
                .position = {4 * ONE + ONE / 2, 0, ONE}, .velocity = {ONE, 0, 0},
                .range_left = 4 * ONE, .owner_generation = match.actors[0].generation,
                .active = 1, .owner = 0, .weapon = HC_PISTOL
            };
        }
        match.projectiles[HC_MATCH_PROJECTILES - 1u] = (HcMatchProjectile){
            .position = {match.actors[1].position.x - ONE / 2, match.actors[1].position.y, ONE / 2},
            .velocity = {ONE, 0, 0}, .range_left = 4 * ONE,
            .owner_generation = match.actors[0].generation,
            .active = 1, .owner = 0, .weapon = HC_PISTOL
        };
        HcActions zoom_edges[24];
        for (unsigned i = 0; i < 24; ++i) zoom_edges[i] = (HcActions){.pressed = HC_ACTION_BIT(HC_ZOOM)};
        memset(controls, 0, sizeof(controls));
        HcMatchInput heavy = {.actors = controls, .transitions = {zoom_edges, zoom_edges}, .transition_counts = {24, 24}};
        assert(hc_match_tick_inputs(&match, &heavy, &events) == HC_OK);
        assert(events.count == HC_MATCH_EVENT_CAPACITY);
        assert(!match.actors[1].alive);
        unsigned saw_died = 0;
        for (size_t e = 0; e < events.count; ++e)
            if (events.items[e].kind == HC_MATCH_DIED && events.items[e].target == 1) saw_died = 1;
        assert(saw_died == 1);
    }

    /* 5. Pickup gametype variant filtering & 50/50 multi-permutation itmc cycling. */
    {
        HcMatchRules vrules = rules;
        HcMatchPowerupRules vpow = {
            .overshield_ticks = 10, .camo_ticks = 10,
            .overshield_amount = 50 * ONE, .health_pack_amount = 50 * ONE,
            .health_datum = 0x1111u, .overshield_datum = 0x2222u, .camo_datum = 0x3333u
        };
        vrules.powerups = &vpow;
        vrules.pickup_radius = ONE / 2;
        vrules.weapons[HC_PISTOL].weapon_datum = 0x5555u;
        vrules.weapons[HC_ROCKET_LAUNCHER] = vrules.weapons[HC_PISTOL];
        vrules.weapons[HC_ROCKET_LAUNCHER].weapon_datum = 0x6666u;
        vrules.grenades[HC_FRAG] = (HcMatchGrenadeRules){0x7777u, ONE / 10, 4, 0};

        /* Build 4 pickups:
           0: CTF-only Rocket Launcher (types[0]=1)
           1: Slayer-only Pistol (types[0]=2, selector_flags=SLAYER)
           2: All-games 50/50 Overshield + Active Camo collection (types[0]=12, 2 items)
           3: CTF-only Frag Grenade (types[0]=1) */
        uint8_t pbuf[4 * HC_MAP_PICKUP_BYTES] = {0};
        uint8_t ibuf[5 * HC_MAP_ITEM_BYTES] = {0};
        /* Pickup 0: CTF Rocket */
        put_u32(pbuf + 0 * 52 + 12, 0);
        put_u32(pbuf + 0 * 52 + 20, 1);
        put_u32(pbuf + 0 * 52 + 24, 0);
        put_u32(pbuf + 0 * 52 + 28, 1);
        put_u16(pbuf + 0 * 52 + 36, 10);
        put_u16(pbuf + 0 * 52 + 40, 1); /* CTF */
        put_u32(ibuf + 0 * 20 + 0, 1); put_u32(ibuf + 0 * 20 + 4, 0);
        put_u32(ibuf + 0 * 20 + 8, 0x6666u); put_u32(ibuf + 0 * 20 + 12, UINT32_C(0x77656170));
        put_u32(ibuf + 0 * 20 + 16, UINT32_C(0x3f800000));
        /* Pickup 1: Slayer Pistol */
        put_u32(pbuf + 1 * 52 + 12, 1);
        put_u32(pbuf + 1 * 52 + 20, 2);
        put_u32(pbuf + 1 * 52 + 24, 1);
        put_u32(pbuf + 1 * 52 + 28, 1);
        put_u16(pbuf + 1 * 52 + 36, 10);
        put_u16(pbuf + 1 * 52 + 40, 2); /* Slayer */
        put_u16(pbuf + 1 * 52 + 48, HC_MAP_PICKUP_SLAYER);
        put_u32(ibuf + 1 * 20 + 0, 2); put_u32(ibuf + 1 * 20 + 4, 0);
        put_u32(ibuf + 1 * 20 + 8, 0x5555u); put_u32(ibuf + 1 * 20 + 12, UINT32_C(0x77656170));
        put_u32(ibuf + 1 * 20 + 16, UINT32_C(0x3f800000));
        /* Pickup 2: All-Games 50/50 Overshield + Active Camo */
        put_u32(pbuf + 2 * 52 + 12, 2);
        put_u32(pbuf + 2 * 52 + 20, 3);
        put_u32(pbuf + 2 * 52 + 24, 2);
        put_u32(pbuf + 2 * 52 + 28, 2);
        put_u16(pbuf + 2 * 52 + 36, 1); /* 1s = 30 ticks */
        put_u16(pbuf + 2 * 52 + 40, 12); /* ALL_GAMES */
        put_u16(pbuf + 2 * 52 + 48, HC_MAP_PICKUP_SLAYER);
        put_u32(ibuf + 2 * 20 + 0, 3); put_u32(ibuf + 2 * 20 + 4, 0);
        put_u32(ibuf + 2 * 20 + 8, 0x2222u); put_u32(ibuf + 2 * 20 + 12, UINT32_C(0x65716970));
        put_u32(ibuf + 2 * 20 + 16, UINT32_C(0x3f800000));
        put_u32(ibuf + 3 * 20 + 0, 3); put_u32(ibuf + 3 * 20 + 4, 1);
        put_u32(ibuf + 3 * 20 + 8, 0x3333u); put_u32(ibuf + 3 * 20 + 12, UINT32_C(0x65716970));
        put_u32(ibuf + 3 * 20 + 16, UINT32_C(0x3f800000));
        /* Pickup 3: CTF-only Frag Grenade */
        put_u32(pbuf + 3 * 52 + 12, 3);
        put_u32(pbuf + 3 * 52 + 20, 4);
        put_u32(pbuf + 3 * 52 + 24, 4);
        put_u32(pbuf + 3 * 52 + 28, 1);
        put_u16(pbuf + 3 * 52 + 36, 10);
        put_u16(pbuf + 3 * 52 + 40, 1); /* CTF */
        put_u32(ibuf + 4 * 20 + 0, 4); put_u32(ibuf + 4 * 20 + 4, 0);
        put_u32(ibuf + 4 * 20 + 8, 0x7777u); put_u32(ibuf + 4 * 20 + 12, UINT32_C(0x65716970));
        put_u32(ibuf + 4 * 20 + 16, UINT32_C(0x3f800000));

        HcMapPickupTable ptable = {pbuf, ibuf, 4, 5};
        HcMatchWeaponSite wsites[8];
        HcMatchGrenadeSite gsites[8];
        size_t wcount = 0, gcount = 0;

        /* Slayer gets Pistol + 50/50 Powerup (no CTF Rocket, no CTF Frag). */
        assert(hc_match_prepare_weapon_sites(&ptable, &vrules, wsites, 8, &wcount) == HC_OK);
        assert(wcount == 2 && wsites[0].weapon == HC_PISTOL && !(wsites[0].has_alt & HC_SITE_FLAG_HAS_ALT));
        assert(wsites[1].kind == HC_PICKUP_OVERSHIELD && (wsites[1].has_alt & HC_SITE_FLAG_HAS_ALT) &&
               wsites[1].alt_kind == HC_PICKUP_CAMO && wsites[1].alt_weight_q8 == 128);
        assert(hc_match_prepare_grenade_sites(&ptable, &vrules, gsites, 8, &gcount) == HC_OK);
        assert(gcount == 0);

        /* CTF gets Rocket + 50/50 Powerup + Frag (no Slayer-only Pistol). */
        assert(hc_match_prepare_weapon_sites_for_variant(&ptable, &vrules, HC_MODE_CTF, wsites, 8, &wcount) == HC_OK);
        assert(wcount == 2 && wsites[0].weapon == HC_ROCKET_LAUNCHER && (wsites[1].has_alt & HC_SITE_FLAG_HAS_ALT));
        assert(hc_match_prepare_grenade_sites_for_variant(&ptable, &vrules, HC_MODE_CTF, gsites, 8, &gcount) == HC_OK);
        assert(gcount == 1 && gsites[0].grenade == HC_FRAG);

        /* Verify deterministic 50/50 Overshield <-> Active Camo cycling across respawns! */
        HcMatchWeaponSite center[1] = {wsites[1]};
        center[0].position = (HcCollisionPoint){0, 0, ONE / 8};
        center[0].respawn_period = 5;
        HcMatchConfig vcfg = config;
        vcfg.rules = &vrules;
        vcfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        vcfg.weapon_sites = center;
        vcfg.weapon_site_count = 1;
        assert(hc_match_begin(&match, &vcfg) == HC_OK);
        memset(controls, 0, sizeof(controls));
        uint8_t cur_k = 0, cur_w = 0;
        hc_match_weapon_site_current(&match, 0, &cur_k, &cur_w);
        assert(cur_k == HC_PICKUP_OVERSHIELD);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].overshield_ticks > 0);
        hc_match_weapon_site_current(&match, 0, &cur_k, &cur_w);
        assert(cur_k == HC_PICKUP_CAMO);
        for (unsigned t = 0; t < 5; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].camo_ticks > 0);
        hc_match_weapon_site_current(&match, 0, &cur_k, &cur_w);
        assert(cur_k == HC_PICKUP_OVERSHIELD);
    }
}

static void put_plane(uint8_t *dst, int32_t nx, int32_t ny, int32_t nz, int32_t d) {
    put_u32(dst + 0, (uint32_t)nx);
    put_u32(dst + 4, (uint32_t)ny);
    put_u32(dst + 8, (uint32_t)nz);
    put_u32(dst + 12, (uint32_t)d);
    put_u32(dst + 16, 0);
    put_u32(dst + 20, 0);
}

/* 4-plane BSP:
   x < 2: upper deck floor at z = 0
   2 <= x < 5: lower deck floor at z = -2.5 wu
   x >= 5: bottomless void (open all the way down past void_kill_z = -12 wu) */
static void deck_void_fixture(uint8_t data[176], HcCollisionWireView *view) {
    const uint32_t header[] = {1, 4, 4, 1, 32, 128, 176};
    const uint32_t nodes[] = {
        1, 1, 2,                                    /* node 0: x = 2 -> back: node 1, front: node 2 */
        0, UINT32_MAX, UINT32_C(0x80000000),        /* node 1: z = 0 -> back: SOLID, front: LEAF */
        3, 3, UINT32_C(0x80000000),                 /* node 2: x = 5 -> back: node 3, front: VOID LEAF */
        2, UINT32_MAX, UINT32_C(0x80000000)         /* node 3: z = -2.5 -> back: SOLID, front: LEAF */
    };
    const HcCollisionWireLimits limits = {176, 4, 4, 1};
    memset(data, 0, 176);
    memcpy(data, "HCCL", 4);
    for (unsigned i = 0; i < 7; ++i) put_u32(data + 4 + 4 * i, header[i]);
    put_plane(data + 32 + 0 * 24, 0, 0, 1 << 30, 0);
    put_plane(data + 32 + 1 * 24, 1 << 30, 0, 0, 2 * ONE);
    put_plane(data + 32 + 2 * 24, 0, 0, 1 << 30, -(5 * ONE) / 2);
    put_plane(data + 32 + 3 * 24, 1 << 30, 0, 0, 5 * ONE);
    for (unsigned i = 0; i < 12; ++i) put_u32(data + 128 + 4 * i, nodes[i]);
    assert(hc_collision_wire_open(data, 176, &limits, view) == HC_OK);
}

/* 1-plane sloped beach BSP: (7/25)*x + (24/25)*z = 1.92 wu.
   x = 0 -> z = 2.00 wu (dry beach), x = 1.61 -> z = 1.53 wu (shoreline), x = 3.0 -> z = 1.125 wu (ocean). */
static void beach_fixture(uint8_t data[68], HcCollisionWireView *view) {
    const uint32_t header[] = {1, 1, 1, 1, 32, 56, 68};
    const uint32_t nodes[] = {0, UINT32_MAX, UINT32_C(0x80000000)};
    const HcCollisionWireLimits limits = {68, 1, 1, 1};
    memset(data, 0, 68);
    memcpy(data, "HCCL", 4);
    for (unsigned i = 0; i < 7; ++i) put_u32(data + 4 + 4 * i, header[i]);
    put_plane(data + 32, 300647711, 0, 1030792152, 125829);
    for (unsigned i = 0; i < 3; ++i) put_u32(data + 56 + 4 * i, nodes[i]);
    assert(hc_collision_wire_open(data, 68, &limits, view) == HC_OK);
}

/* 2-plane overhang corridor: solid below z = -1.0 wu, solid above z = +0.70 wu. */
static void overhang_fixture(uint8_t data[104], HcCollisionWireView *view) {
    const uint32_t header[] = {1, 2, 2, 1, 32, 80, 104};
    const uint32_t nodes[] = {
        0, UINT32_MAX, 1,                           /* z < -1.0: SOLID, else node 1 */
        1, UINT32_C(0x80000000), UINT32_MAX         /* z < 0.70: LEAF, z > 0.70: SOLID ceiling */
    };
    const HcCollisionWireLimits limits = {104, 2, 2, 1};
    memset(data, 0, 104);
    memcpy(data, "HCCL", 4);
    for (unsigned i = 0; i < 7; ++i) put_u32(data + 4 + 4 * i, header[i]);
    put_plane(data + 32 + 0 * 24, 0, 0, 1 << 30, -ONE);
    put_plane(data + 32 + 1 * 24, 0, 0, 1 << 30, (ONE * 7) / 10);
    for (unsigned i = 0; i < 6; ++i) put_u32(data + 80 + 4 * i, nodes[i]);
    assert(hc_collision_wire_open(data, 104, &limits, view) == HC_OK);
}

static void dropped_weapon_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    rules.pickup_radius = ONE / 2;
    rules.respawn_ticks = 120;
    rules.weapons[HC_ROCKET_LAUNCHER] = rules.weapons[HC_PISTOL];
    config.rules = &rules;
    assert(sizeof(HcMatchDroppedWeapon) == 56);

    /* Human and bot opponents release the active slot, preserving partial ammo. */
    for (unsigned bot = 0; bot < 2; ++bot) {
        config.roster = (HcRoster){2 - bot, bot, HC_GAMEPLAY};
        config.bots_enabled = (uint8_t)bot;
        assert(hc_match_begin(&match, &config) == HC_OK);
        HcMatchActor *victim = &match.actors[1];
        victim->position = (HcCollisionPoint){2 * ONE, 0, 2 * ONE};
        victim->shields = 0;
        victim->vitality = 10 * ONE;
        victim->active_weapon = 1;
        victim->weapons[1] = (HcMatchWeapon){.id = HC_ROCKET_LAUNCHER, .loaded = 1, .reserve = 3};
        match.projectiles[0] = (HcMatchProjectile){
            .position = {ONE, 0, 2 * ONE + ONE / 2}, .velocity = {2 * ONE, 0, 0},
            .range_left = 4 * ONE, .owner_generation = match.actors[0].generation,
            .active = 1, .owner = 0, .weapon = HC_PISTOL
        };
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(!victim->alive);
        HcMatchDroppedWeapon *drop = &match.dropped_weapons[0];
        int32_t release = victim->position.z + rules.biped.eye_height[0];
        assert(drop->active && drop->position.z == release && drop->weapon.id == HC_ROCKET_LAUNCHER);
        HcMatchActor *collector = &match.actors[0];
        collector->position = victim->position;
        collector->position.z = ONE / 8;
        for (int t = 1; t <= 32 && drop->fall_tick; ++t) {
            assert(!hc_match_weapon_use(&match, 0));
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            if (drop->fall_tick)
                assert(drop->position.z == release - rules.biped.gravity * t * (t + 1) / 2);
        }
        assert(drop->active && !drop->fall_tick && drop->position.z >= 0 && drop->position.z <= 64);
        assert(!victim->alive && victim->grounded && victim->position.z >= 0 && victim->position.z <= 64);
        int32_t settled = drop->position.z;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(drop->position.z == settled && hc_match_weapon_use(&match, 0));

        /* Walk-over with a free slot takes the exact weapon. A duplicate
           scavenges only the rounds that fit and leaves the rest behind. */
        HcMatch walk = match;
        walk.actors[0].weapons[1].id = HC_MATCH_NO_SLOT;
        assert(!hc_match_weapon_use(&walk, 0));
        assert(hc_match_tick(&walk, controls, &events) == HC_OK);
        HcMatchWeapon *taken = &walk.actors[0].weapons[1];
        assert(!walk.dropped_weapons[0].active && taken->id == HC_ROCKET_LAUNCHER &&
               taken->loaded == 1 && taken->reserve == 3);
        walk = match;
        *taken = drop->weapon;
        taken->reserve = rules.weapons[taken->id].reserve_maximum - 2;
        assert(hc_match_tick(&walk, controls, &events) == HC_OK);
        assert(taken->reserve == rules.weapons[taken->id].reserve_maximum);
        assert(walk.dropped_weapons[0].active && walk.dropped_weapons[0].weapon.loaded == 1 &&
               walk.dropped_weapons[0].weapon.reserve == 1);

        controls[0].pressed = HC_ACTION_BIT(HC_USE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        controls[0].pressed = 0;
        assert(collector->weapons[0].id == HC_ROCKET_LAUNCHER &&
               collector->weapons[0].loaded == 1 && collector->weapons[0].reserve == 3);
        assert(drop->active && drop->fall_tick && drop->weapon.id == HC_PISTOL);
    }

    /* A long fall clears a ledge to the lower deck. An unsupported drop exits the world. */
    uint8_t data[176];
    HcCollisionWireView view;
    deck_void_fixture(data, &view);
    config.roster = (HcRoster){1, 0, HC_GAMEPLAY};
    config.bots_enabled = 0;
    config.collision = &view;
    config.has_void_kill_z = 1;
    config.void_kill_z = -12 * ONE;
    assert(hc_match_begin(&match, &config) == HC_OK);
    HcMatchDroppedWeapon *drop = match.dropped_weapons;
    drop[0] = (HcMatchDroppedWeapon){.position = {3 * ONE, 0, 5 * ONE}, .active = 1,
        .fall_tick = 1, .despawn_at = 100, .weapon = {.id = HC_ROCKET_LAUNCHER}};
    drop[1] = drop[0];
    drop[1].position.x = 6 * ONE;
    for (unsigned t = 0; t < 60; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(drop[0].active && !drop[0].fall_tick && !drop[1].active);
    assert(drop[0].position.z >= -5 * ONE / 2 && drop[0].position.z <= -5 * ONE / 2 + 64);

    beach_fixture(data, &view);
    HcMatchSpawn beach_spawn = {{0, 0, 2 * ONE + ONE / 8}, 0, 0};
    config.spawns = &beach_spawn;
    config.spawn_count = 1;
    assert(hc_match_begin(&match, &config) == HC_OK);
    drop[0] = (HcMatchDroppedWeapon){.position = {3 * ONE, 0, 5 * ONE}, .active = 1,
        .fall_tick = 1, .despawn_at = 40, .weapon = {.id = HC_ROCKET_LAUNCHER}};
    for (unsigned t = 0; t < 39; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(drop[0].active && !drop[0].fall_tick);
    assert(drop[0].position.z >= 9 * ONE / 8 - 1 && drop[0].position.z <= 9 * ONE / 8 + 64);
    assert(hc_match_tick(&match, controls, &events) == HC_OK && !drop[0].active);
}

static void rc_v21_bounds_nav_and_pickups_contract(HcMatchConfig config) {
    HcMatchRules rules = *config.rules;
    HcMatch match;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};

    /* Guard compact struct sizes (zero growth on pickup sites and actor/vehicle structs). */
    assert(sizeof(HcMatchGrenadeSite) == 20);
    assert(sizeof(HcMatchWeaponSite) == 24);
    assert(sizeof(HcMatchActor) <= 184);

    /* 1. Void-ledge guard: allows 2.5 wu deck-to-deck drop, blocks void step-off & void jump,
          and void_kill_z immediately kills actors falling past the threshold. */
    {
        uint8_t dv_data[176];
        HcCollisionWireView dv_view;
        deck_void_fixture(dv_data, &dv_view);
        HcMatchSpawn dv_spawns[3] = {
            {{ONE, 0, ONE / 8}, 0, 0},
            {{(9 * ONE) / 2, 0, -(5 * ONE) / 2 + ONE / 8}, 1, 0},
            {{7 * ONE, 0, -11 * ONE}, 2, 0}
        };
        HcMatchConfig dv_cfg = config;
        dv_cfg.collision = &dv_view;
        dv_cfg.spawns = dv_spawns;
        dv_cfg.spawn_count = 3;
        dv_cfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        dv_cfg.bots_enabled = 0;
        dv_cfg.has_void_kill_z = 1;
        dv_cfg.void_kill_z = -12 * ONE;
        dv_cfg.void_ledge_guard = 1;
        dv_cfg.time_limit_ticks = 600;

        /* (a) 2.5 wu deck-to-deck drop (x = 1 -> x > 2) must succeed normally! */
        assert(hc_match_begin(&match, &dv_cfg) == HC_OK);
        memset(controls, 0, sizeof(controls));
        for (unsigned t = 0; t < 10; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].grounded);
        controls[0].move_y = HC_AXIS_ONE;
        for (unsigned t = 0; t < 45; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].alive && match.actors[0].position.x > 2 * ONE &&
               match.actors[0].position.z < -2 * ONE && match.actors[0].position.z > -3 * ONE);

        /* (b) Walking diagonally (+X, +Y) into bottomless void at x = 5 must slide along +Y,
               never cross x = 5, and stay grounded! */
        match.actors[0].position = (HcCollisionPoint){(9 * ONE) / 2, 0, -(5 * ONE) / 2 + ONE / 64};
        match.actors[0].velocity = (HcCollisionPoint){0, 0, 0};
        match.actors[0].yaw = 0;
        match.actors[0].grounded = 1;
        controls[0] = (HcActions){.move_y = HC_AXIS_ONE, .move_x = -HC_AXIS_ONE};
        for (unsigned t = 0; t < 30; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].alive && match.actors[0].grounded &&
               match.actors[0].position.x <= 5 * ONE && match.actors[0].position.y > ONE);

        /* (c) Jumping toward bottomless void at x = 5 must clamp outward X and land back on deck! */
        match.actors[0].position = (HcCollisionPoint){5 * ONE - ONE / 8, 0, -(5 * ONE) / 2 + ONE / 64};
        match.actors[0].velocity = (HcCollisionPoint){0, 0, 0};
        match.actors[0].yaw = 0;
        match.actors[0].grounded = 1;
        for (unsigned t = 0; t < 30; ++t) {
            controls[0] = (HcActions){.move_y = HC_AXIS_ONE, .pressed = (t == 0) ? HC_ACTION_BIT(HC_JUMP) : 0};
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        }
        assert(match.actors[0].alive && match.actors[0].position.x <= 5 * ONE &&
               match.actors[0].position.z >= -(5 * ONE) / 2 - ONE / 8);

        /* (d) void_kill_z immediately kills an actor falling below -12 wu (even with full shields). */
        match.actors[0].position = (HcCollisionPoint){7 * ONE, 0, -12 * ONE + ONE / 64};
        match.actors[0].velocity = (HcCollisionPoint){0, 0, -ONE / 4};
        match.actors[0].grounded = 0;
        match.actors[0].shields = rules.biped.shields;
        match.actors[0].vitality = rules.biped.vitality;
        controls[0] = (HcActions){0};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(!match.actors[0].alive);
        unsigned saw_void_death = 0;
        for (size_t e = 0; e < events.count; ++e)
            if (events.items[e].kind == HC_MATCH_DIED && events.items[e].target == 0 &&
                events.items[e].actor == HC_MATCH_NO_SLOT)
                saw_void_death = 1;
        assert(saw_void_death == 1);
    }

    /* 2. min_walkable_z (Death Island shoreline): human walk + uphill escape, airborne bunny-hop,
          bots (waypoint & offshore pickup skip), and ground vehicle vs Banshee + dismount guard. */
    {
        uint8_t b_data[68];
        HcCollisionWireView b_view;
        beach_fixture(b_data, &b_view);
        const int32_t shore_z = 100270; /* 1.53 wu */
        HcMatchSpawn b_spawns[4] = {
            {{0, 0, 2 * ONE + ONE / 8}, 0, 0},              /* Dry beach (z ~ 2.00) */
            {{ONE / 2, 0, 2 * ONE}, 1, 0},                  /* Near shore (z ~ 1.85) */
            {{-ONE, 2 * ONE, 2 * ONE + ONE / 2}, 2, 0},     /* Inland dry spawn (z ~ 2.29) */
            {{3 * ONE, 0, ONE + ONE / 4}, 3, 32768}         /* Offshore deep-water spawn (z ~ 1.125) */
        };
        HcMatchConfig b_cfg = config;
        b_cfg.collision = &b_view;
        b_cfg.spawns = b_spawns;
        b_cfg.spawn_count = 4;
        b_cfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        b_cfg.bots_enabled = 0;
        b_cfg.has_min_walkable_z = 1;
        b_cfg.min_walkable_z = shore_z;
        b_cfg.time_limit_ticks = 600;

        /* (a) Human grounded walk diagonally into ocean: stops at shoreline and slides along +Y. */
        assert(hc_match_begin(&match, &b_cfg) == HC_OK);
        memset(controls, 0, sizeof(controls));
        for (unsigned t = 0; t < 15; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].grounded);
        controls[0] = (HcActions){.move_y = HC_AXIS_ONE, .move_x = -HC_AXIS_ONE};
        for (unsigned t = 0; t < 50; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].position.z >= shore_z && match.actors[0].position.y > ONE);

        /* (b) Human placed below min_walkable_z walking uphill (-X) must climb back freely! */
        match.actors[0].position = (HcCollisionPoint){2 * ONE + ONE / 2, 0, (127 * ONE) / 100 + ONE / 8};
        match.actors[0].velocity = (HcCollisionPoint){0, 0, 0};
        match.actors[0].grounded = 0;
        controls[0] = (HcActions){0};
        for (unsigned t = 0; t < 15; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        const int32_t start_z = match.actors[0].position.z;
        assert(start_z < shore_z);
        controls[0] = (HcActions){.move_y = -HC_AXIS_ONE}; /* -X is uphill */
        for (unsigned t = 0; t < 40; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].position.z >= shore_z && match.actors[0].position.z > start_z);

        /* (c) Human airborne bunny-hop toward ocean must NOT jump deep past min_walkable_z! */
        match.actors[0].position = (HcCollisionPoint){ONE + ONE / 4, 0, (164 * ONE) / 100 + ONE / 16};
        match.actors[0].velocity = (HcCollisionPoint){0, 0, 0};
        match.actors[0].grounded = 0;
        controls[0] = (HcActions){0};
        for (unsigned t = 0; t < 15; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].grounded && match.actors[0].position.z >= shore_z);
        for (unsigned t = 0; t < 60; ++t) {
            controls[0] = (HcActions){.move_y = HC_AXIS_ONE, .pressed = (t % 12u == 0u) ? HC_ACTION_BIT(HC_JUMP) : 0};
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
        }
        assert(match.actors[0].position.z >= shore_z);

        /* (d) Bot avoids offshore spawns/pickups and never walks into ocean below min_walkable_z! */
        {
            HcMatchRules brules = rules;
            brules.pickup_radius = ONE / 2;
            const HcMatchWeaponSite offshore_site[1] = {
                {.position = {3 * ONE, 0, (115 * ONE) / 100}, .respawn_period = 60,
                 .source_index = 48, .kind = HC_PICKUP_WEAPON, .weapon = HC_PISTOL}
            };
            HcMatchConfig bot_cfg = b_cfg;
            bot_cfg.rules = &brules;
            bot_cfg.roster = (HcRoster){1, 1, HC_GAMEPLAY};
            bot_cfg.bots_enabled = 1;
            bot_cfg.bot_difficulty = HC_SKILL_NORMAL;
            bot_cfg.weapon_sites = offshore_site;
            bot_cfg.weapon_site_count = 1;
            assert(hc_match_begin(&match, &bot_cfg) == HC_OK);
            memset(controls, 0, sizeof(controls));
            for (unsigned t = 0; t < 90; ++t) {
                assert(hc_match_tick(&match, controls, &events) == HC_OK);
                assert(match.bots[1].waypoint != 3); /* Must never select offshore spawn #3! */
            }
            assert(match.actors[1].position.z >= shore_z);
        }

#ifdef HC_MATCH_WARTHOGS
        /* (e) Ground vehicle (Warthog) clamped at shoreline; Banshee flies freely over ocean,
               and dismount_seat rejects dismounting over deep water below min_walkable_z! */
        {
            HcMatchWarthogSource hog_src = {
                .chassis = make_chassis_rules(HC_VCLASS_WARTHOG),
                .mount = {0, 0, ONE / 3}, .camera = {-2 * ONE, 0, ONE}, .radius = ONE / 2
            };
            HcMatchWarthogSource ban_src = {
                .chassis = make_chassis_rules(HC_VCLASS_BANSHEE),
                .mount = {0, 0, ONE / 3}, .camera = {-2 * ONE, 0, ONE}, .radius = ONE / 2
            };
            HcMatchConfig v_cfg = b_cfg;
            v_cfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
            assert(hc_match_begin(&match, &v_cfg) == HC_OK);
            assert(hc_match_warthog_add(&match, 300, (HcCollisionPoint){ONE / 2, 0, 2 * ONE + ONE / 8}, 0, &hog_src) == HC_OK);
            match.warthogs[0].driver = 0;
            controls[0] = (HcActions){.move_y = HC_AXIS_ONE};
            for (unsigned t = 0; t < 60; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
            /* Ground vehicle must never drive far out into deep ocean (x <= ~2.0 wu). */
            assert(match.warthogs[0].motion.position.x < 2 * ONE + ONE / 4);

            /* Banshee is exempt from ground-vehicle shoreline clamp and flies over ocean (x > 3 wu). */
            assert(hc_match_begin(&match, &v_cfg) == HC_OK);
            assert(hc_match_warthog_add(&match, 301, (HcCollisionPoint){ONE / 2, 0, 2 * ONE + ONE / 2}, 0, &ban_src) == HC_OK);
            match.warthogs[0].driver = 0;
            controls[0] = (HcActions){.move_y = HC_AXIS_ONE};
            for (unsigned t = 0; t < 60; ++t) assert(hc_match_tick(&match, controls, &events) == HC_OK);
            assert(match.warthogs[0].motion.position.x > 3 * ONE);

            /* Attempting to dismount Banshee over deep ocean (floor z < min_walkable_z) must be rejected! */
            match.warthogs[0].motion.position = (HcCollisionPoint){3 * ONE + ONE / 2, 0, ONE + ONE / 2};
            match.actors[0].position = match.warthogs[0].motion.position;
            controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_USE)};
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            assert(hc_match_vehicle_occupant(&match, 0, NULL) == &match.warthogs[0]);
        }
#endif
    }

    /* 3. Overhang / capsule recovery: downward -Z recovery drops capsule clear of ceiling overhang. */
    {
        uint8_t oh_data[104];
        HcCollisionWireView oh_view;
        overhang_fixture(oh_data, &oh_view);
        const HcSweepBody body = {rules.biped.radius, rules.biped.height[0]}; /* r=0.20, h=0.75 */
        /* Feet at z = +0.05 wu -> head at +0.80 wu overlaps ceiling at +0.70 wu by 0.10 wu (> 64). */
        const HcCollisionPoint stuck = {0, 0, ONE / 20};
        HcCollisionPoint clear = stuck;
        assert(hc_collision_recover(&oh_view, stuck, body, 64, config.collision_scratch, &clear) == HC_NOT_READY);
        assert(hc_collision_recover(&oh_view, stuck, body, body.radius, config.collision_scratch, &clear) == HC_OK);
        assert(clear.z < stuck.z);
        HcSweepHit check;
        assert(hc_collision_sweep(&oh_view, clear, clear, body, config.collision_scratch, &check) == HC_OK && !check.hit);

        /* In live simulation, actor starting with head overlapping overhang recovers cleanly via move_capsule! */
        HcMatchSpawn oh_spawn[1] = {{{0, 0, -ONE / 2}, 0, 0}};
        HcMatchConfig oh_cfg = config;
        oh_cfg.collision = &oh_view;
        oh_cfg.spawns = oh_spawn;
        oh_cfg.spawn_count = 1;
        oh_cfg.roster = (HcRoster){1, 0, HC_GAMEPLAY};
        oh_cfg.bots_enabled = 0;
        assert(hc_match_begin(&match, &oh_cfg) == HC_OK);
        match.actors[0].position = stuck;
        match.actors[0].grounded = 0;
        controls[0] = (HcActions){.move_y = HC_AXIS_ONE};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(match.actors[0].position.z < stuck.z && match.actors[0].position.x > 0);
    }

    /* 4. Non-levitating pickup floor snapping + levitate flag preservation. */
    {
        HcMatchRules prules = rules;
        HcMatchPowerupRules ppow = {
            .overshield_ticks = 10, .camo_ticks = 10,
            .overshield_amount = 50 * ONE, .health_pack_amount = 50 * ONE,
            .health_datum = 0x1111u, .overshield_datum = 0x2222u, .camo_datum = 0x3333u
        };
        prules.powerups = &ppow;
        prules.pickup_radius = ONE / 2;
        prules.weapons[HC_PISTOL].weapon_datum = 0x5555u;
        prules.grenades[HC_FRAG] = (HcMatchGrenadeRules){0x7777u, ONE / 10, 4, 0};
        prules.grenades[HC_PLASMA_GRENADE] = (HcMatchGrenadeRules){0x8888u, ONE / 10, 4, 0};

        /* 5 pickups: 0=floating non-lev weap, 1=floating lev powerup, 2=sunken non-lev weap,
                      3=floating non-lev frag, 4=floating lev plasma */
        uint8_t pbuf[5 * HC_MAP_PICKUP_BYTES] = {0};
        uint8_t ibuf[5 * HC_MAP_ITEM_BYTES] = {0};
        const int32_t zs[5] = {5 * ONE / 4, 5 * ONE / 4, -ONE / 50, ONE, ONE};
        const uint32_t flags[5] = {0u, 1u, 0u, 0u, 1u};
        const uint32_t datums[5] = {0x5555u, 0x2222u, 0x5555u, 0x7777u, 0x8888u};
        const uint32_t classes[5] = {
            UINT32_C(0x77656170), UINT32_C(0x65716970), UINT32_C(0x77656170),
            UINT32_C(0x65716970), UINT32_C(0x65716970)
        };
        for (unsigned i = 0; i < 5; ++i) {
            uint8_t *p = pbuf + i * HC_MAP_PICKUP_BYTES;
            uint8_t *it = ibuf + i * HC_MAP_ITEM_BYTES;
            put_u32(p + 0, (uint32_t)(ONE));
            put_u32(p + 4, 0);
            put_u32(p + 8, (uint32_t)zs[i]);
            put_u32(p + 12, i);
            put_u32(p + 16, flags[i]);
            put_u32(p + 20, i + 1u);
            put_u32(p + 24, i);
            put_u32(p + 28, 1);
            put_u16(p + 36, 10);
            put_u16(p + 40, 12); /* ALL_GAMES */
            put_u16(p + 48, HC_MAP_PICKUP_SLAYER);
            put_u32(it + 0, i + 1u);
            put_u32(it + 4, 0);
            put_u32(it + 8, datums[i]);
            put_u32(it + 12, classes[i]);
            put_u32(it + 16, UINT32_C(0x3f800000));
        }
        HcMapPickupTable ptable = {pbuf, ibuf, 5, 5};
        HcMatchWeaponSite wsites[4];
        HcMatchGrenadeSite gsites[4];
        size_t wcount = 0, gcount = 0;
        assert(hc_match_prepare_weapon_sites(&ptable, &prules, wsites, 4, &wcount) == HC_OK && wcount == 3);
        assert(hc_match_prepare_grenade_sites(&ptable, &prules, gsites, 4, &gcount) == HC_OK && gcount == 2);
        assert(!(wsites[0].has_alt & HC_SITE_FLAG_LEVITATE));
        assert((wsites[1].has_alt & HC_SITE_FLAG_LEVITATE) != 0);
        assert(!(wsites[2].has_alt & HC_SITE_FLAG_LEVITATE));
        assert(gsites[0].levitate == 0 && gsites[1].levitate == 1);

        assert(hc_match_snap_pickups_to_floor(config.collision, config.collision_scratch,
                                              wsites, wcount, gsites, gcount) == HC_OK);
        /* Non-levitating floating & sunken sites snap onto z = 0 floor; levitating stay untouched! */
        assert(wsites[0].position.z >= 0 && wsites[0].position.z <= 64);
        assert(wsites[1].position.z == 5 * ONE / 4);
        assert(wsites[2].position.z >= 0 && wsites[2].position.z <= 64);
        assert(gsites[0].position.z >= 0 && gsites[0].position.z <= 64);
        assert(gsites[1].position.z == ONE);
    }
}

int main(void) {
    uint8_t data[140];
    HcCollisionWireView view;
    HcSweepInterval intervals[32];
    HcSweepScratch scratch = {.intervals=intervals,.interval_capacity=32,.visit_limit=1000};
    HcMatchRules rules = fixture_rules();
    HcMatchSpawn spawns[] = {{{0, 0, ONE/8}, 15, 0},
                             {{2*ONE, 0, ONE/8}, 4, 32768},
                             {{3*ONE, ONE, ONE/8}, 9, 0},
                             {{4*ONE, ONE, ONE/8}, 12, 32768}};
    HcMatchConfig config = {
        .rules=&rules, .spawns=spawns, .spawn_count=4, .collision=&view, .collision_scratch=&scratch,
        .roster={2, 0, HC_GAMEPLAY}, .time_limit_ticks=180, .score_limit=2, .seed=37,
        .weapon_primary=HC_PISTOL, .weapon_secondary=HC_ASSAULT_RIFLE, .pistol_auto=1
    };
    HcMatch match, same, saved;
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    fixture(data, &view);
    sandbox_cycle_contract(config);
    mp_parity_contract(config);
    sweep_contract(&view, &scratch);
    sweep_cache_contract(&view,scratch);
    decoded_node_contract();
    shallow_floor_contract(config);
    impact_contract(config);
    pistol_fire_mode_contract(config);
    weapon_thermal_contract(config);
    plasma_bolt_contract(config);
    tracer_contract(config);
    bot_dispersion_contract(config);
    bot_roster_and_combat_contract(config);
    plasma_rifle_contract(config);
    needler_contract(config);
    fuel_rod_and_flamethrower_contract(config);
    zoom_and_graduated_loadouts_contract(config);
    ammo_economy_and_powerups_contract(config);
    gametypes_and_chiron_teleporters_contract(config);
    objective_carrier_contract(config);
    melee_backsmack_and_bot_nav_contract(config);
    responsiveness_and_fastpath_contract(config);
    flesh_hit_los_and_vehicle_visual_contract(config);
    combat_responsiveness_and_grenade_fallback_contract(config);
    track1_gameplay_contracts(config);
    dropped_weapon_contract(config);
    rc_v21_bounds_nav_and_pickups_contract(config);
#ifdef HC_MATCH_WARTHOGS
    vehicle_multiclass_contract(config);
#endif
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(match.actors[0].source_spawn == 15 && match.actors[1].source_spawn == 4);
    HcCollisionPoint forward;
    assert(hc_match_view_direction(&match,0,&forward) == HC_OK &&
           forward.x == ONE && !forward.y && !forward.z);
    match.actors[1].pitch = 8192;
    assert(hc_match_view_direction(&match,1,&forward) == HC_OK &&
           forward.x < 0 && !forward.y && forward.z == -forward.x);
    match.actors[1].pitch = 0;
    assert(hc_match_view_direction(&match,2,&forward) == HC_NOT_READY);
    for (unsigned i = 0; i < 10; ++i) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].grounded && match.actors[1].grounded);
    controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_FIRE);
    events.capacity = 0;
    saved = match;
    assert(hc_match_tick(&match, controls, &events) == HC_CAPACITY);
    assert(!memcmp(&match, &saved, sizeof(match)));
    events.capacity = HC_MATCH_EVENT_CAPACITY;
    {
        HcMatchInput input = {0};
        HcActions edges[3] = {{.pressed=HC_ACTION_BIT(HC_FIRE)},
                              {.released=HC_ACTION_BIT(HC_FIRE)},
                              {.pressed=HC_ACTION_BIT(HC_FIRE)}};
        input.actors = controls;
        input.transitions[0] = edges;
        input.transition_counts[0] = 3;
        assert(hc_match_tick_inputs(&match, &input, &events) == HC_OK);
        assert(events.count == 1 && events.items[0].kind == HC_MATCH_FIRED);
        assert(match.actors[0].weapons[0].loaded == 1);
    }
    controls[0].pressed = 0;
    for (unsigned i = 0; i < 5; ++i) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].score == 1 && match.actors[1].deaths == 1);
    assert(match.actors[0].weapons[0].reload_wait > 0);
    controls[0].held = 0;
    for (unsigned i = 0; i < 5; ++i) assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(match.actors[0].weapons[0].loaded == 2);
    assert(match.actors[1].alive && match.actors[1].generation == 2);
    assert(hc_match_end(&match) == HC_OK && match.phase == HC_MATCH_FINISHED);
    assert(hc_match_tick(&match, controls, NULL) == HC_NOT_READY);
    config.roster = (HcRoster){1, 0, HC_GAMEPLAY};
    config.time_limit_ticks = 100;
    assert(hc_match_begin(&match, &config) == HC_OK);
    assert(hc_match_begin(&same, &config) == HC_OK);
    controls[0].move_y = HC_AXIS_ONE;
    for (unsigned i = 0; i < 100; ++i) {
        assert(hc_match_tick(&match, controls, NULL) == HC_OK);
        assert(hc_match_tick(&same, controls, NULL) == HC_OK);
    }
    assert(match.actors[0].position.x > 4 * ONE && match.actors[0].position.x < 5 * ONE);
    assert(match.end_reason == HC_MATCH_TIME && match.winner == 0);
    assert(match.actors[0].position.x == same.actors[0].position.x && match.random == same.random);
    config.weapon_primary = HC_FUEL_ROD;
    saved = match;
    assert(hc_match_begin(&match, &config) == HC_MISSING_SOURCE);
    assert(!memcmp(&match, &saved, sizeof(match)));
    config.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    config.weapon_primary = HC_PISTOL;
    rules.weapons[HC_PISTOL].melee_ticks = 5;
    rules.weapons[HC_PISTOL].melee_key = 1;
    rules.weapons[HC_PISTOL].melee_damage = (HcMatchDamage){12 * ONE, 12 * ONE, ONE, ONE, 0};
    assert(hc_match_begin(&match, &config) == HC_OK);
    match.actors[1].position.x = 3 * ONE / 4;
    controls[0].pressed = HC_ACTION_BIT(HC_MELEE);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(events.count == 1 && events.items[0].kind == HC_MATCH_MELEE);
    controls[0].pressed = 0;
    assert(hc_match_tick(&match, controls, &events) == HC_OK && events.count == 0);
    assert(hc_match_tick(&match, controls, &events) == HC_OK);
    assert(events.count >= 1 && events.items[0].kind == HC_MATCH_DAMAGED && events.items[0].target == 1);
    {
        HcMatchWeaponRules *rocket = &rules.weapons[HC_ROCKET_LAUNCHER];
        *rocket = rules.weapons[HC_PISTOL];
        rocket->direct_ready = 0;
        rocket->terminal_ready = 1;
        rocket->terminal_speed = ONE / 2;
        rocket->deceleration_q24 = 1 << 18;
        rocket->blast_inner = ONE / 2;
        rocket->blast_outer = ONE;
        rocket->blast_core = ONE / 5;
        rocket->blast_impulse = ONE / 8;
        rocket->damage_min = rocket->damage_max = 130 * ONE;
        config.weapon_primary = HC_ROCKET_LAUNCHER;
        assert(hc_match_begin(&match, &config) == HC_OK);
        controls[0] = (HcActions){.pressed = HC_ACTION_BIT(HC_FIRE)};
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 1 && events.items[0].kind == HC_MATCH_FIRED);
        controls[0].pressed = 0;
        assert(hc_match_tick(&match, controls, &events) == HC_OK);
        assert(events.count == 3 && events.items[0].kind == HC_MATCH_DETONATED &&
            events.items[1].kind == HC_MATCH_DAMAGED && events.items[2].kind == HC_MATCH_DIED);
        assert(match.actors[0].alive && match.actors[0].score == 1 && !match.actors[1].alive);
    }
    {
        const HcMapTeleporter links[] = {
            {{0, 0, ONE/8}, {2*ONE, 0, ONE/8}, 8192},
            {{2*ONE, 0, ONE/8}, {0, 0, ONE/8}, 0},
            {{4*ONE, ONE, ONE/8}, {21*ONE/4, ONE, ONE/8}, 0}
        };
        config.weapon_primary = HC_PISTOL;
        config.teleporters = links;
        config.teleporter_count = sizeof(links) / sizeof(*links);
        memset(controls, 0, sizeof(controls));
        assert(hc_match_begin(&match, &config) == HC_OK);
        /* Occupied exit, including when both bipeds begin on paired entrances. */
        assert(hc_match_tick(&match, controls, &events) == HC_OK && events.count == 1);
        assert(events.items[0].kind == HC_MATCH_TELEPORT_BLOCKED && events.items[0].actor == 0 &&
               events.items[0].target == 1 && match.actors[0].telefrag_ticks == 1 && match.actors[1].telefrag_ticks == 1);
        match.actors[1].position = spawns[2].position;
        assert(hc_match_tick(&match, controls, &events) == HC_OK && events.count == 1);
        assert(events.items[0].kind == HC_MATCH_TELEPORTED && match.actors[0].yaw == 8192 &&
               match.actors[0].position.x == 2*ONE && match.actors[0].teleporter_lock == 1);
        assert(!match.actors[0].telefrag_ticks && !match.actors[1].telefrag_ticks);
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
        match.actors[0].position.x = 4*ONE;
        match.actors[0].position.y = ONE;
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
        assert(match.actors[0].teleporter_lock == UINT16_MAX && match.actors[0].position.x == 4*ONE);
        match.actors[0].position.x = 2*ONE;
        match.actors[0].position.y = 0;
        assert(hc_match_tick(&match, controls, &events) == HC_OK && events.count == 1);
        assert(events.items[0].kind == HC_MATCH_TELEPORTED && match.actors[0].position.x == 0);

        config.teleporter_count = 1;
        assert(hc_match_begin(&match, &config) == HC_OK);
        for (unsigned tick = 1; tick < 90; ++tick) {
            assert(hc_match_tick(&match, controls, &events) == HC_OK);
            assert(match.actors[1].alive && match.actors[1].telefrag_ticks == tick);
        }
        saved = match;
        HcMatchEvents short_events = {items, 1, 0};
        assert(hc_match_tick(&match, controls, &short_events) == HC_CAPACITY);
        assert(!memcmp(&saved, &match, sizeof(match)) && !short_events.count);
        assert(hc_match_tick(&match, controls, &events) == HC_OK && events.count == 2);
        assert(events.items[0].kind == HC_MATCH_DIED && events.items[0].target == 1 &&
               events.items[0].actor == HC_MATCH_NO_SLOT && events.items[1].kind == HC_MATCH_TELEFRAGGED);
        assert(!match.actors[1].alive && match.actors[1].deaths == 1 && match.actors[0].score == 0);
        assert(hc_match_tick(&match, controls, &events) == HC_OK && events.count == 1);
        assert(events.items[0].kind == HC_MATCH_TELEPORTED && match.actors[0].position.x == 2*ONE);
    }
    {
        const HcMatchGrenadeSite sites[] = {{{0, 0, ONE/8}, 3, 4, HC_FRAG, 0},
                                            {{0, 0, ONE/8}, 5, 9, HC_PLASMA_GRENADE, 0}};
        rules.pickup_radius = ONE/2;
        rules.grenades[HC_FRAG] = (HcMatchGrenadeRules){1, ONE/10, 2, 1};
        rules.grenades[HC_PLASMA_GRENADE] = (HcMatchGrenadeRules){2, ONE/10, 2, 0};
        config.teleporters = NULL;
        config.teleporter_count = 0;
        config.grenade_sites = sites;
        config.grenade_site_count = sizeof(sites) / sizeof(*sites);
        memset(controls, 0, sizeof(controls));
        assert(hc_match_begin(&match, &config) == HC_OK);
        saved = match;
        HcMatchEvents short_events = {items, 1, 0};
        assert(hc_match_tick(&match, controls, &short_events) == HC_CAPACITY);
        assert(!memcmp(&saved, &match, sizeof(match)) && !short_events.count);
        assert(hc_match_tick(&match, controls, &events) == HC_OK && events.count == 2);
        assert(events.items[0].kind == HC_MATCH_GRENADE_PICKUP && events.items[0].grenade == HC_FRAG &&
               events.items[1].kind == HC_MATCH_GRENADE_PICKUP && events.items[1].grenade == HC_PLASMA_GRENADE);
        assert(match.actors[0].grenades[HC_FRAG] == 2 && match.actors[0].grenades[HC_PLASMA_GRENADE] == 1);
        assert(match.grenade_available_at[0] == 3 && match.grenade_available_at[1] == 5);
        controls[0].pressed = HC_ACTION_BIT(HC_SWITCH_GRENADE);
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
        assert(match.actors[0].selected_grenade == HC_PLASMA_GRENADE);
        controls[0].pressed = 0;
        assert(hc_match_tick(&match, controls, &events) == HC_OK && !events.count);
        --match.actors[0].grenades[HC_FRAG];
        assert(hc_match_tick(&match, controls, &events) == HC_OK && events.count == 1);
        assert(events.items[0].grenade == HC_FRAG && match.grenade_available_at[0] == 6);
    }
    return 0;
}

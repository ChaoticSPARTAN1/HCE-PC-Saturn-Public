#include "hc/sim.h"
#include <string.h>

enum { MATCH_ONE = 65536, MATCH_WORLD_BOUND = 1 << 28, MATCH_SLIDE_STEPS = 3,
       TELEFRAG_TICKS = 90, TELEPORT_NOTICE_ATTEMPTS = 120,
       CTF_RETURN_SECONDS = 17, CTF_RESPAWN_TICKS = 300, CTF_SUICIDE_TICKS = 150 };
enum { BOT_TRAVERSAL_NONE, BOT_TRAVERSAL_LADDER, BOT_TRAVERSAL_PORTAL };
#define MATCH_NORMAL_ONE INT64_C(1073741824)

/* Rounded mathematical sine samples for one quadrant, Q1.15. */
static const uint16_t sine_quarter[65] = {0,804,1608,2411,3212,4011,4808,5602,6393,7180,7962,8740,9512,10279,11039,11793,12540,13279,14010,14733,15447,16151,16846,17531,18205,18868,19520,20160,20788,21403,22006,22595,23170,23732,24279,24812,25330,25833,26320,26791,27246,27684,28106,28511,28899,29269,29622,29957,30274,30572,30853,31114,31357,31581,31786,31972,32138,32286,32413,32522,32610,32679,32729,32758,32768};

static int32_t match_sine(uint16_t angle) {
    unsigned quarter = angle >> 14;
    unsigned phase = angle & 16383u;
    unsigned index, offset;
    int32_t sine;
    if (quarter & 1u) phase = 16384u - phase;
    index = phase >> 8;
    offset = phase & 255u;
    sine = sine_quarter[index];
    if (offset != 0) sine += (sine_quarter[index + 1] - sine) * (int32_t)offset / 256;
    return quarter >= 2 ? -sine : sine;
}

static int32_t match_cosine(uint16_t angle) {
    return match_sine((uint16_t)(angle + 16384u));
}

static uint64_t match_magnitude(int64_t value) {
    return value < 0 ? (uint64_t)(-(value + 1)) + 1 : (uint64_t)value;
}

static uint32_t match_sqrt(uint64_t value) {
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

static uint32_t match_length(int32_t x, int32_t y, int32_t z) {
    return match_sqrt((uint64_t)((int64_t)x*x) + (uint64_t)((int64_t)y*y) + (uint64_t)((int64_t)z*z));
}

static int32_t scale_q16(int32_t value, int32_t scale) {
    return (int32_t)((int64_t)value * scale / MATCH_ONE);
}

static int32_t stance_value(const int32_t values[2], uint16_t stance) {
    return values[0] + (int32_t)(((int64_t)values[1] - values[0]) * stance / UINT16_MAX);
}

static int32_t clamp_pitch(int32_t pitch) {
    if (pitch < -16384) return -16384;
    if (pitch > 16384) return 16384;
    return pitch;
}

static int in_world(HcCollisionPoint point) {
    return match_magnitude(point.x) <= MATCH_WORLD_BOUND && match_magnitude(point.y) <= MATCH_WORLD_BOUND &&
           match_magnitude(point.z) <= MATCH_WORLD_BOUND;
}

static int point_add(HcCollisionPoint left, HcCollisionPoint right, HcCollisionPoint *out) {
    int64_t x = (int64_t)left.x + right.x;
    int64_t y = (int64_t)left.y + right.y;
    int64_t z = (int64_t)left.z + right.z;
    if (match_magnitude(x) > MATCH_WORLD_BOUND || match_magnitude(y) > MATCH_WORLD_BOUND ||
        match_magnitude(z) > MATCH_WORLD_BOUND) return 0;
    *out = (HcCollisionPoint){(int32_t)x, (int32_t)y, (int32_t)z};
    return 1;
}

static HcCollisionPoint step_fraction(HcCollisionPoint delta, uint32_t fraction) {
    return (HcCollisionPoint){scale_q16(delta.x, (int32_t)fraction),
        scale_q16(delta.y, (int32_t)fraction), scale_q16(delta.z, (int32_t)fraction)};
}

static HcCollisionPoint difference(HcCollisionPoint end, HcCollisionPoint start) {
    return (HcCollisionPoint){end.x - start.x, end.y - start.y, end.z - start.z};
}

static HcCollisionPoint scaled_direction(HcCollisionPoint direction, uint32_t length, int32_t magnitude) {
    if (!length) return (HcCollisionPoint){0, 0, 0};
    return (HcCollisionPoint){(int32_t)((int64_t)direction.x * magnitude / length),
        (int32_t)((int64_t)direction.y * magnitude / length),
        (int32_t)((int64_t)direction.z * magnitude / length)};
}

static HcSweepBody body_for(const HcMatch *match, const HcMatchActor *actor) {
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    return (HcSweepBody){rules->radius, stance_value(rules->height, actor->stance)};
}

enum { MATCH_FIRE_RATE_ONE = 1 << 24 };

static int valid_thermal(const HcMatchWeaponThermal *rules) {
    return rules->overheat <= MATCH_FIRE_RATE_ONE && rules->recovery <= rules->overheat &&
        rules->cooling <= MATCH_FIRE_RATE_ONE && rules->age_cooling_penalty <= MATCH_FIRE_RATE_ONE &&
        rules->shot_heat <= MATCH_FIRE_RATE_ONE && rules->shot_age <= MATCH_FIRE_RATE_ONE &&
        (!rules->shot_heat || (rules->cooling && rules->recovery));
}

static int valid_bolt(const HcMatchBoltRules *bolt) {
    const HcMatchDamage *damage = &bolt->impact;
    return bolt->final_speed > 0 && bolt->speed > bolt->final_speed &&
        bolt->speed <= MATCH_WORLD_BOUND / 8 && bolt->range <= MATCH_WORLD_BOUND &&
        bolt->drag_start >= 0 && bolt->drag_start < bolt->range && bolt->deceleration_q24 > 0 &&
        bolt->gravity >= 0 && bolt->gravity <= MATCH_ONE && bolt->radius >= 0 &&
        bolt->radius <= 16 * MATCH_ONE && bolt->emp <= 1 && bolt->guidance_turn <= 16384 &&
        damage->base >= 0 && damage->minimum >= 0 && damage->maximum >= damage->minimum &&
        damage->base <= damage->maximum && damage->maximum <= MATCH_WORLD_BOUND / 8 &&
        damage->flesh_modifier >= 0 && damage->flesh_modifier <= 16 * MATCH_ONE &&
        damage->shield_modifier >= 0 && damage->shield_modifier <= 16 * MATCH_ONE;
}

static int valid_weapon(const HcMatchWeaponRules *weapon) {
    return (weapon->direct_ready || weapon->terminal_ready) && weapon->magazine > 0 && weapon->rounds_per_shot > 0 &&
        weapon->rounds_per_shot <= weapon->magazine && weapon->rounds_reloaded > 0 &&
        weapon->initial_ammo >= weapon->rounds_per_shot &&
        (uint32_t)weapon->initial_ammo <= (uint32_t)weapon->magazine + weapon->reserve_maximum &&
        weapon->interval_q16 >= MATCH_ONE && weapon->pellets > 0 && weapon->pellets <= HC_MATCH_PROJECTILES &&
        weapon->has_contrail <= 1 && weapon->rounds_between_tracers <= INT16_MAX &&
        weapon->fire_rate_rise_q24 <= MATCH_FIRE_RATE_ONE && weapon->fire_rate_fall_q24 <= MATCH_FIRE_RATE_ONE &&
        weapon->spread_min <= weapon->spread_max && weapon->spread_max <= 16384 &&
        weapon->velocity > 0 && weapon->velocity <= MATCH_WORLD_BOUND / 8 &&
        weapon->range > 0 && weapon->range <= MATCH_WORLD_BOUND &&
        weapon->radius >= 0 && weapon->radius <= 16 * MATCH_ONE &&
        weapon->gravity >= 0 && weapon->gravity <= MATCH_ONE &&
        weapon->damage_min >= 0 && weapon->damage_max >= weapon->damage_min &&
        weapon->damage_max <= MATCH_WORLD_BOUND / 8 &&
        weapon->damage_base >= 0 && weapon->damage_base <= weapon->damage_max &&
        weapon->flesh_modifier >= 0 && weapon->flesh_modifier <= 16 * MATCH_ONE &&
        weapon->shield_modifier >= 0 && weapon->shield_modifier <= 16 * MATCH_ONE &&
        (!weapon->reload_enter_ticks || (weapon->reload_ticks && weapon->rounds_reloaded == 1 &&
            weapon->reload_exit_empty_ticks && weapon->reload_exit_full_ticks)) &&
        ((!weapon->terminal_speed && !weapon->deceleration_q24 && !weapon->drag_start) ||
            (weapon->terminal_speed > 0 && weapon->terminal_speed < weapon->velocity &&
             weapon->deceleration_q24 > 0 && weapon->drag_start >= 0 && weapon->drag_start < weapon->range)) &&
        (!weapon->melee_ticks || (weapon->melee_key < weapon->melee_ticks &&
            weapon->melee_damage.minimum >= 0 && weapon->melee_damage.maximum >= weapon->melee_damage.minimum &&
            weapon->melee_damage.maximum <= MATCH_WORLD_BOUND / 16 &&
            weapon->melee_damage.flesh_modifier >= 0 && weapon->melee_damage.flesh_modifier <= 16 * MATCH_ONE &&
            weapon->melee_damage.shield_modifier >= 0 && weapon->melee_damage.shield_modifier <= 16 * MATCH_ONE &&
            weapon->melee_damage.base >= 0 && weapon->melee_damage.base <= weapon->melee_damage.maximum)) &&
        (!weapon->terminal_ready || (!weapon->direct_ready && weapon->terminal_speed > 0 &&
            weapon->terminal_speed < weapon->velocity && weapon->deceleration_q24 > 0 &&
            weapon->blast_inner >= 0 && weapon->blast_outer > weapon->blast_inner &&
            weapon->blast_outer <= 16 * MATCH_ONE && weapon->blast_core >= 0 &&
            weapon->blast_core <= weapon->blast_outer && weapon->blast_impulse >= 0 &&
            weapon->blast_impulse <= MATCH_ONE));
}

static int valid_biped(const HcMatchBipedRules *rules) {
    if (rules->radius <= 0 || rules->radius > 16 * MATCH_ONE ||
        rules->gravity <= 0 || rules->gravity > MATCH_ONE ||
        rules->jump_velocity <= 0 || rules->jump_velocity > 16 * MATCH_ONE ||
        rules->air_acceleration < 0 || rules->air_acceleration > MATCH_ONE ||
        rules->slope_normal <= 0 || rules->slope_normal > MATCH_NORMAL_ONE ||
        rules->vitality <= 0 || rules->vitality > MATCH_WORLD_BOUND ||
        rules->shields < 0 || rules->shields > MATCH_WORLD_BOUND ||
        rules->shield_recharge < 0 || rules->shield_recharge > MATCH_WORLD_BOUND ||
        !rules->turn_yaw || !rules->turn_pitch || !rules->crouch_ticks)
        return 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (rules->height[i] < 2 * rules->radius || rules->height[i] > 32 * MATCH_ONE ||
            rules->eye_height[i] <= 0 || rules->eye_height[i] > rules->height[i] ||
            rules->forward_speed[i] <= 0 || rules->forward_speed[i] > 16 * MATCH_ONE ||
            rules->backward_speed[i] <= 0 || rules->backward_speed[i] > 16 * MATCH_ONE ||
            rules->strafe_speed[i] <= 0 || rules->strafe_speed[i] > 16 * MATCH_ONE ||
            rules->acceleration[i] <= 0 || rules->acceleration[i] > MATCH_ONE) return 0;
    }
    return rules->height[0] >= rules->height[1];
}

static int weapon_available(const HcMatchConfig *config, unsigned id) {
    const HcMatchRules *rules = config->rules;
    if (id == HC_PLASMA_PISTOL && config->plasma_preview)
        return rules->plasma_bolts && rules->plasma_trigger && rules->weapon_thermal &&
            rules->weapon_thermal[id].overheat && rules->weapon_thermal[id].cooling &&
            rules->weapon_thermal[id].recovery;
    return valid_weapon(&rules->weapons[id]);
}

static HcMatchWeapon load_weapon(const HcMatchRules *rules, uint8_t id) {
    HcMatchWeapon result = {0};
    result.id = id;
    if (id != HC_MATCH_NO_SLOT) {
        const HcMatchWeaponRules *weapon = &rules->weapons[id];
        result.loaded = weapon->initial_ammo < weapon->magazine ? weapon->initial_ammo : weapon->magazine;
        result.reserve = weapon->initial_ammo - result.loaded;
    }
    return result;
}

static int spawn_occupied(const HcMatch *match, unsigned slot, HcCollisionPoint position) {
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    int64_t diameter = (int64_t)rules->radius * 2;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *actor = &match->actors[i];
        int64_t dx, dy, dz;
        if (i == slot || !actor->alive) continue;
        dx = (int64_t)actor->position.x - position.x;
        dy = (int64_t)actor->position.y - position.y;
        dz = (int64_t)actor->position.z - position.z;
        if (dz > -body_for(match, actor).height && dz < rules->height[0] &&
            dx * dx + dy * dy < diameter * diameter) return 1;
    }
    return 0;
}

static HcStatus respawn(HcMatch *match, unsigned slot, HcActorKind kind) {
    HcMatchActor *actor = &match->actors[slot];
    const HcMatchConfig *config = &match->config;
    const HcMatchBipedRules *rules = &config->rules->biped;
    unsigned ctf = config->mode == HC_GAME_CTF;
    size_t count = ctf ? config->source_spawns.count : config->spawn_count;
    size_t first = ((size_t)slot + actor->generation) % count;
    actor->team = ctf ? slot % HC_CTF_TEAMS : HC_MATCH_NO_SLOT;
    for (size_t i = 0; i < count; ++i) {
        size_t index = (first + i) % count;
        HcMatchSpawn source;
        const HcMatchSpawn *spawn;
        if (ctf) {
            HcMapSpawn row;
            HcStatus status = hc_map_spawn_at(&config->source_spawns,(uint32_t)index,&row);
            if (status != HC_OK) return status;
            if (row.team != actor->team || row.bsp > 0) continue;
            unsigned eligible = 0;
            for (unsigned t = 0; t < 4; ++t)
                eligible |= row.types[t] == HC_MAP_SPAWN_TYPE_CTF || row.types[t] == HC_MAP_SPAWN_TYPE_ALL_GAMES;
            if (!eligible) continue;
            source = (HcMatchSpawn){{row.position[0],row.position[1],row.position[2]},row.source_index,row.yaw};
            const int32_t *base = config->ctf_bases[actor->team].position;
            const int32_t *other = config->ctf_bases[actor->team ^ 1u].position;
            int64_t a = 0, b = 0;
            for (unsigned axis = 0; axis < 3; ++axis) {
                int64_t own = (int64_t)row.position[axis] - base[axis], enemy = (int64_t)row.position[axis] - other[axis];
                a += own * own;
                b += enemy * enemy;
            }
            if (a > b) continue;
            spawn = &source;
        } else spawn = &config->spawns[index];
        HcCollisionPoint position = spawn->position;
        HcSweepHit hit;
        HcStatus status;
        if (spawn_occupied(match, slot, position)) continue;
        status = hc_collision_sweep(config->collision, position, position,
            (HcSweepBody){rules->radius, rules->height[0]}, config->collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        if (actor->generation == UINT32_MAX) return HC_CAPACITY;
        ++actor->generation;
        actor->position = position;
        actor->velocity = (HcCollisionPoint){0, 0, 0};
        actor->source_spawn = spawn->source_index;
        actor->respawn_at = 0;
        actor->vitality = rules->vitality;
        actor->shields = rules->shields;
        actor->pitch = 0;
        actor->yaw = spawn->yaw;
        actor->shield_wait = 0;
        actor->stance = 0;
        actor->switch_wait = 0;
        actor->melee_wait = 0;
        actor->airborne_ticks = 0;
        actor->teleporter_lock = UINT16_MAX;
        actor->telefrag_ticks = 0;
        actor->telefrag_exit = UINT16_MAX;
        actor->ladder = UINT16_MAX;
        actor->ladder_exit_x = actor->ladder_exit_y = 0;
        actor->kind = (uint8_t)kind;
        actor->alive = 1;
        actor->grounded = 0;
        actor->active_weapon = 0;
        for (unsigned i = 0; i < HC_GRENADES; ++i)
            actor->grenades[i] = config->rules->grenades[i].initial;
        actor->selected_grenade = actor->grenades[HC_FRAG] || !actor->grenades[HC_PLASMA_GRENADE] ? HC_FRAG : HC_PLASMA_GRENADE;
        actor->weapons[0] = load_weapon(config->rules, config->weapon_primary);
        actor->weapons[1] = load_weapon(config->rules,
            config->weapon_secondary < 0 ? HC_MATCH_NO_SLOT : (uint8_t)config->weapon_secondary);
        match->bots[slot] = (HcMatchBot){.checkpoint = position, .heading = spawn->yaw,
            .waypoint = UINT16_MAX, .traversal = UINT16_MAX, .enemy = HC_MATCH_NO_SLOT};
        if (kind == HC_BOT) {
            unsigned delay = slot - config->roster.humans + 1;
            match->bots[slot].refresh_tick = match->tick <= UINT32_MAX - delay ? match->tick + delay : UINT32_MAX;
        }
        return HC_OK;
    }
    return HC_NOT_READY;
}

HcStatus hc_match_prepare_grenade_sites(const HcMapPickupTable *table, const HcMatchRules *rules,
                                      HcMatchGrenadeSite *sites, size_t capacity, size_t *count) {
    size_t used = 0;
    if (!table || !rules || !sites || !count || !rules->tick_hz) return HC_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < table->count; ++i) {
        HcMapPickup pickup;
        HcStatus status = hc_map_pickup_at(table, i, &pickup);
        if (status != HC_OK) return status;
        if (!(pickup.selector_flags & HC_MAP_PICKUP_SLAYER) || pickup.items != 1) continue;
        HcMapItem item;
        status = hc_map_item_at(table, pickup.first_item, &item);
        if (status != HC_OK) return status;
        if (item.tag_class != UINT32_C(0x65716970)) continue;
        for (unsigned type = 0; type < HC_GRENADES; ++type) {
            const HcMatchGrenadeRules *grenade = &rules->grenades[type];
            if (!grenade->maximum || grenade->equipment_datum != item.datum) continue;
            if (used == capacity || pickup.source_index > UINT16_MAX) return HC_CAPACITY;
            int seconds = pickup.spawn_time ? pickup.spawn_time : pickup.collection_spawn_time;
            if (seconds < 0 || !item.weight_f32) return HC_INTEGRITY;
            if (!seconds) seconds = 30;
            sites[used++] = (HcMatchGrenadeSite){
                {pickup.position[0], pickup.position[1], pickup.position[2]},
                (uint32_t)seconds * rules->tick_hz, (uint16_t)pickup.source_index, (uint8_t)type
            };
        }
    }
    *count = used;
    return HC_OK;
}

HcStatus hc_match_begin(HcMatch *match, const HcMatchConfig *config) {
    HcRosterLayout layout;
    HcMatch next = {0};
    HcStatus status;
    if (!match || !config || !config->rules || !config->spawns || !config->spawn_count ||
        config->spawn_count > UINT16_MAX || !config->collision || !config->collision_scratch ||
        (unsigned)config->mode > HC_GAME_CTF ||
        (config->mode == HC_GAME_CTF && (config->roster.humans + config->roster.bots < 2 ||
            !config->ctf_bases || !config->source_spawns.records || !config->source_spawns.count ||
            config->source_spawns.count > UINT16_MAX || config->source_spawns.stride != HC_MAP_SPAWN_BYTES ||
            config->time_limit_ticks > UINT32_MAX - CTF_RESPAWN_TICKS - CTF_SUICIDE_TICKS)) ||
        config->teleporter_count >= UINT16_MAX || (config->teleporter_count && !config->teleporters) ||
        config->classic_ladders > 1 || config->ladders.count > HC_MAP_LADDER_LIMIT ||
        (config->ladders.count && (!config->ladders.records || config->ladders.stride != HC_MAP_LADDER_BYTES)) ||
        config->grenade_site_count > HC_MATCH_GRENADE_SITES || (config->grenade_site_count && !config->grenade_sites) ||
        config->weapon_primary >= HC_WEAPONS || config->weapon_secondary < -1 ||
        config->weapon_secondary >= HC_WEAPONS || config->weapon_secondary == config->weapon_primary ||
        !config->time_limit_ticks || !config->score_limit || config->pistol_auto > 1 ||
        config->suicide_penalty > 1 || config->bots_enabled > 1 || config->bot_difficulty > 3 ||
        config->plasma_preview > 1 || config->test_weapon_mask >= (1u<<HC_WEAPONS) ||
        (config->test_weapon_mask && config->roster.humans != 1) ||
        !config->rules->tick_hz || !config->rules->respawn_ticks ||
        config->time_limit_ticks > UINT32_MAX - config->rules->respawn_ticks - config->rules->suicide_penalty_ticks)
        return HC_INVALID_ARGUMENT;
    status = hc_roster_layout(config->roster, &layout);
    if (status != HC_OK) return status;
    if (config->roster.kind != HC_GAMEPLAY) return HC_NOT_READY;
    if (!valid_biped(&config->rules->biped) ||
        !weapon_available(config, config->weapon_primary) ||
        (config->weapon_secondary >= 0 && !weapon_available(config, (unsigned)config->weapon_secondary)))
        return HC_MISSING_SOURCE;
    if (config->rules->weapon_thermal) {
        for (unsigned i = 0; i < HC_WEAPONS; ++i)
            if (!valid_thermal(&config->rules->weapon_thermal[i])) return HC_INTEGRITY;
    }
    if (config->rules->plasma_bolts) {
        for (unsigned i = HC_BOLT_PLASMA_TAP; i < HC_BOLT_COUNT; ++i)
            if (!valid_bolt(&config->rules->plasma_bolts[i])) return HC_INTEGRITY;
    }
    if (config->rules->plasma_trigger) {
        const HcMatchPlasmaTrigger *trigger = config->rules->plasma_trigger;
        if (!trigger->charge_ticks || !trigger->charged_ticks ||
            (unsigned)trigger->charge_ticks + trigger->charged_ticks >= UINT16_MAX ||
            trigger->charged_heat > MATCH_FIRE_RATE_ONE || trigger->charged_age > MATCH_FIRE_RATE_ONE ||
            trigger->misfire_start >= MATCH_FIRE_RATE_ONE || trigger->misfire_chance > MATCH_FIRE_RATE_ONE)
            return HC_INTEGRITY;
    }
    if (config->rules->plasma_aim) {
        const HcMatchPlasmaAim *aim = config->rules->plasma_aim;
        if (aim->autoaim_range <= 0 || aim->autoaim_range > MATCH_WORLD_BOUND ||
            aim->magnetism_range <= 0 || aim->magnetism_range > MATCH_WORLD_BOUND ||
            aim->target_width < 0 || aim->target_width > MATCH_ONE ||
            aim->player_guidance < 0 || aim->player_guidance > MATCH_ONE ||
            !aim->autoaim_turn || aim->autoaim_turn > 16384 ||
            !aim->magnetism_turn || aim->magnetism_turn > 16384 ||
            aim->deviation_turn > 16384) return HC_INTEGRITY;
    }
    for (size_t i = 0; i < config->spawn_count; ++i) {
        if (!in_world(config->spawns[i].position)) return HC_INTEGRITY;
    }
    for (size_t i = 0; i < config->teleporter_count; ++i) {
        const HcMapTeleporter *link = &config->teleporters[i];
        if (!in_world((HcCollisionPoint){link->entrance[0], link->entrance[1], link->entrance[2]}) ||
            !in_world((HcCollisionPoint){link->exit[0], link->exit[1], link->exit[2]})) return HC_INTEGRITY;
    }
    if (config->contact_materials && (!config->contact_materials->projections ||
        config->contact_materials->plane_count != config->collision->plane_count ||
        config->contact_materials->leaf_count != config->collision->leaf_count)) return HC_INTEGRITY;
    if (config->rules->pickup_radius < 0 || config->rules->pickup_radius > 16 * MATCH_ONE ||
        (config->grenade_site_count && !config->rules->pickup_radius)) return HC_INTEGRITY;
    for (unsigned type = 0; type < HC_GRENADES; ++type) {
        const HcMatchGrenadeRules *grenade = &config->rules->grenades[type];
        if (grenade->initial > grenade->maximum || grenade->radius < 0 || grenade->radius > 16 * MATCH_ONE)
            return HC_INTEGRITY;
    }
    for (size_t i = 0; i < config->grenade_site_count; ++i) {
        const HcMatchGrenadeSite *site = &config->grenade_sites[i];
        if (site->grenade >= HC_GRENADES || !config->rules->grenades[site->grenade].maximum ||
            !site->respawn_period || !in_world(site->position)) return HC_INTEGRITY;
    }
    next.config = *config;
    next.random = config->seed;
    next.phase = HC_MATCH_RUNNING;
    next.winner = HC_MATCH_NO_SLOT;
    next.winning_team = HC_MATCH_NO_SLOT;
    if (config->mode == HC_GAME_CTF) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) {
            const HcMapFlag *row = &config->ctf_bases[team];
            HcCollisionPoint base = {row->position[0],row->position[1],row->position[2]};
            if (row->usage_id != (int16_t)team || row->type != HC_MAP_FLAG_CTF || !in_world(base)) return HC_INTEGRITY;
            next.flags[team] = (HcMatchFlag){base,base,0,HC_FLAG_AT_BASE,HC_MATCH_NO_SLOT};
        }
    }
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        if (layout.actors[i] == HC_EMPTY) continue;
        status = respawn(&next, i, layout.actors[i]);
        if (status != HC_OK) return status;
    }
    *match = next;
    return HC_OK;
}

HcStatus hc_match_end(HcMatch *match) {
    if (!match) return HC_INVALID_ARGUMENT;
    if (match->phase != HC_MATCH_RUNNING) return HC_NOT_READY;
    match->phase = HC_MATCH_FINISHED;
    match->end_reason = HC_MATCH_QUIT;
    match->winner = HC_MATCH_NO_SLOT;
    return HC_OK;
}

HcStatus hc_match_camera(const HcMatch *match, uint8_t actor, HcCollisionPoint *out) {
    const HcMatchActor *selected;
    int32_t height;
    if (!match || !out || actor >= HC_ACTORS) return HC_INVALID_ARGUMENT;
    selected = &match->actors[actor];
    if (match->phase == HC_MATCH_IDLE || selected->kind == HC_EMPTY) return HC_NOT_READY;
    height = stance_value(match->config.rules->biped.eye_height, selected->stance);
    if (!point_add(selected->position, (HcCollisionPoint){0, 0, height}, out)) return HC_CAPACITY;
    return HC_OK;
}

HcStatus hc_match_view_direction(const HcMatch *match, uint8_t actor, HcCollisionPoint *out) {
    if (!match || !out || actor >= HC_ACTORS) return HC_INVALID_ARGUMENT;
    const HcMatchActor *selected = &match->actors[actor];
    if (match->phase == HC_MATCH_IDLE || selected->kind == HC_EMPTY) return HC_NOT_READY;
    uint16_t pitch = (uint16_t)selected->pitch;
    int32_t horizontal = match_cosine(pitch) * 2;
    *out = (HcCollisionPoint){
        (int32_t)((int64_t)horizontal * match_cosine(selected->yaw) / 32768),
        (int32_t)((int64_t)horizontal * match_sine(selected->yaw) / 32768),
        match_sine(pitch) * 2
    };
    return HC_OK;
}

static HcCollisionPoint slide(HcCollisionPoint delta, const int32_t normal[3]) {
    int64_t dot = ((int64_t)delta.x * normal[0] + (int64_t)delta.y * normal[1] +
        (int64_t)delta.z * normal[2]) / MATCH_NORMAL_ONE;
    if (dot >= 0) return delta;
    delta.x -= (int32_t)(dot * normal[0] / MATCH_NORMAL_ONE);
    delta.y -= (int32_t)(dot * normal[1] / MATCH_NORMAL_ONE);
    delta.z -= (int32_t)(dot * normal[2] / MATCH_NORMAL_ONE);
    return delta;
}

static HcStatus move_capsule(HcMatch *match, HcMatchActor *actor) {
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    HcSweepBody body = body_for(match, actor);
    HcCollisionPoint remaining = actor->velocity;
    unsigned grounded = 0;
    for (unsigned i = 0; i < MATCH_SLIDE_STEPS; ++i) {
        HcCollisionPoint end, advanced;
        HcSweepHit hit;
        HcStatus status;
        if (!remaining.x && !remaining.y && !remaining.z) break;
        if (!point_add(actor->position, remaining, &end)) return HC_CAPACITY;
        status = hc_collision_sweep(match->config.collision, actor->position, end, body,
            match->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (!hit.hit) {
            actor->position = end;
            break;
        }
        if (!hit.normal_valid) {
            grounded |= actor->grounded && remaining.z <= 0;
            actor->velocity = (HcCollisionPoint){0, 0, 0};
            break;
        }
        advanced = step_fraction(remaining, hit.fraction - 1);
        if (!point_add(actor->position, advanced, &actor->position)) return HC_CAPACITY;
        remaining.x -= advanced.x;
        remaining.y -= advanced.y;
        remaining.z -= advanced.z;
        if (remaining.z <= 0 && hit.normal[2] >= rules->slope_normal) grounded = 1;
        remaining = slide(remaining, hit.normal);
        actor->velocity = slide(actor->velocity, hit.normal);
    }
    actor->grounded = (uint8_t)grounded;
    return HC_OK;
}

/* The GBA lift profile uses 2.0 units/sec and a quarter-step rise response at 30 Hz.
   Keep source BSP feet/normal coordinates here and let the normal capsule sweep
   own all motion, including the step away from the top of the climbable face. */
static uint16_t ladder_contact(const HcMatch *match, const HcMatchActor *actor, HcMapLadder *out) {
    const HcMapTable *table = &match->config.ladders;
    int32_t radius = match->config.rules->biped.radius;
    uint16_t best = UINT16_MAX;
    int32_t closest = INT32_MAX;
    for (uint16_t i = 0; i < table->count; ++i) {
        HcMapLadder face;
        if (hc_map_ladder_at(table, i, &face) != HC_OK) continue;
        if (actor->position.z < face.bottom - MATCH_ONE / 5 || actor->position.z >= face.top) continue;
        int32_t dx = actor->position.x - face.x, dy = actor->position.y - face.y;
        if (match_magnitude(dx) > (uint32_t)(face.half_width + radius + MATCH_ONE / 4) ||
            match_magnitude(dy) > (uint32_t)(face.half_width + radius + MATCH_ONE / 4)) continue;
        int32_t front = (int32_t)(((int64_t)dx * face.normal_x + (int64_t)dy * face.normal_y) / 16384);
        int32_t side = (int32_t)(((int64_t)dy * face.normal_x - (int64_t)dx * face.normal_y) / 16384);
        if (front < 0 || front > radius + MATCH_ONE / 4 ||
            match_magnitude(side) > (uint32_t)(face.half_width + MATCH_ONE / 20) ||
            (front > closest || (front == closest && face.top <= out->top))) continue;
        closest = front;
        best = i;
        *out = face;
    }
    return best;
}

static HcStatus ladder_step_off(const HcMatch *match, const HcMatchActor *actor, const HcMapLadder *face,
                                HcCollisionPoint *direction) {
    const HcSweepBody body = body_for(match, actor);
    const int16_t directions[][2] = {
        {-face->normal_x, -face->normal_y}, {face->normal_x, face->normal_y},
        {-face->normal_y, face->normal_x}, {face->normal_y, -face->normal_x}
    };
    HcCollisionPoint rise = actor->position;
    HcSweepHit hit;
    rise.z = face->top + MATCH_ONE / 8;
    HcStatus status = hc_collision_sweep(match->config.collision, actor->position, rise, body,
                                        match->config.collision_scratch, &hit);
    if (status != HC_OK) return status;
    if (hit.hit) return HC_NOT_READY;
    for (unsigned i = 0; i < sizeof(directions) / sizeof(*directions); ++i) {
        HcCollisionPoint edge = rise, foot;
        int32_t reach = 2 * body.radius + MATCH_ONE / 4;
        if (i >= 2 && face->half_width > reach) reach = face->half_width + body.radius;
        edge.x += (int32_t)((int64_t)directions[i][0] * reach / 16384);
        edge.y += (int32_t)((int64_t)directions[i][1] * reach / 16384);
        status = hc_collision_sweep(match->config.collision, rise, edge, body, match->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        foot = edge;
        foot.z -= MATCH_ONE;
        status = hc_collision_sweep(match->config.collision, edge, foot, body, match->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (!hit.hit || !hit.normal_valid || hit.normal[2] < match->config.rules->biped.slope_normal) continue;
        *direction = (HcCollisionPoint){directions[i][0], directions[i][1], 0};
        return HC_OK;
    }
    return HC_NOT_READY;
}

static HcStatus move_actor(HcMatch *match, HcMatchActor *actor, const HcActions *actions,
                           uint32_t pressed) {
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    int32_t target_x, target_y, forward, strafe, cosine, sine, dx, dy, acceleration;
    HcMapLadder face = {0};
    uint16_t ladder;
    uint32_t length, stance_step = (UINT16_MAX + (uint32_t)rules->crouch_ticks - 1) / rules->crouch_ticks;
    actor->yaw = (uint16_t)(actor->yaw - (int32_t)actions->look_x * rules->turn_yaw / HC_AXIS_ONE);
    actor->pitch = (int16_t)clamp_pitch(actor->pitch + (int32_t)actions->look_y * rules->turn_pitch / HC_AXIS_ONE);
    if (actions->held & HC_ACTION_BIT(HC_CROUCH)) {
        uint32_t stance = actor->stance + stance_step;
        actor->stance = stance > UINT16_MAX ? UINT16_MAX : (uint16_t)stance;
    } else if (actor->stance) {
        uint16_t stance = stance_step >= actor->stance ? 0 : (uint16_t)(actor->stance - stance_step);
        HcSweepBody body = {rules->radius, stance_value(rules->height, stance)};
        HcSweepHit hit;
        HcStatus status = hc_collision_sweep(match->config.collision, actor->position, actor->position,
            body, match->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (!hit.hit) actor->stance = stance;
    }
    forward = (int32_t)((int64_t)actions->move_y *
        stance_value(actions->move_y < 0 ? rules->backward_speed : rules->forward_speed, actor->stance) / HC_AXIS_ONE);
    strafe = (int32_t)((int64_t)actions->move_x *
        stance_value(rules->strafe_speed, actor->stance) / HC_AXIS_ONE);
    cosine = match_cosine(actor->yaw);
    sine = match_sine(actor->yaw);
    ladder = ladder_contact(match, actor, &face);
    if (ladder != UINT16_MAX && match->config.classic_ladders &&
        (int64_t)cosine * face.normal_x + (int64_t)sine * face.normal_y > INT64_C(32768) * 8192)
        ladder = UINT16_MAX;
    if (ladder != UINT16_MAX || actions->move_x || actions->move_y)
        actor->ladder_exit_x = actor->ladder_exit_y = 0;
    target_x = (int32_t)(((int64_t)cosine * forward + (int64_t)sine * strafe) / 32768);
    target_y = (int32_t)(((int64_t)sine * forward - (int64_t)cosine * strafe) / 32768);
    dx = target_x - actor->velocity.x;
    dy = target_y - actor->velocity.y;
    acceleration = actor->grounded ? stance_value(rules->acceleration, actor->stance) : rules->air_acceleration;
    if (!actor->grounded && ladder != UINT16_MAX && !match->config.classic_ladders)
        acceleration = (int32_t)(INT64_C(320) * 30 * 30 /
            ((uint32_t)match->config.rules->tick_hz * match->config.rules->tick_hz));
    length = match_length(dx, dy, 0);
    if (length > (uint32_t)acceleration) {
        dx = (int32_t)((int64_t)dx * acceleration / length);
        dy = (int32_t)((int64_t)dy * acceleration / length);
    }
    actor->velocity.x += dx;
    actor->velocity.y += dy;
    if (ladder != UINT16_MAX) {
        if (match->config.classic_ladders)
            actor->velocity.z = actions->move_y > 0 ? rules->forward_speed[0] :
                                actions->move_y < 0 ? -rules->backward_speed[0] : 0;
        else {
            int32_t lift_speed = (2 * MATCH_ONE + match->config.rules->tick_hz / 2) / match->config.rules->tick_hz;
            actor->velocity.z += (lift_speed - actor->velocity.z) / 4;
        }
        if (actor->velocity.z > 0 && actor->position.z + actor->velocity.z >= face.top - MATCH_ONE / 64) {
            HcCollisionPoint exit;
            HcStatus step = ladder_step_off(match, actor, &face, &exit);
            if (step != HC_OK && step != HC_NOT_READY) return step;
            if (step == HC_OK) {
                actor->ladder_exit_x = (int16_t)exit.x;
                actor->ladder_exit_y = (int16_t)exit.y;
            }
        }
        actor->grounded = 0;
    } else if (actor->grounded && (pressed & HC_ACTION_BIT(HC_JUMP))) actor->velocity.z = rules->jump_velocity;
    else if (actor->velocity.z < INT32_MIN + rules->gravity) return HC_CAPACITY;
    else actor->velocity.z -= rules->gravity;
    actor->ladder = ladder;
    if (actor->ladder_exit_x || actor->ladder_exit_y) {
        actor->velocity.x = (int32_t)((int64_t)rules->forward_speed[0] * actor->ladder_exit_x / 16384);
        actor->velocity.y = (int32_t)((int64_t)rules->forward_speed[0] * actor->ladder_exit_y / 16384);
    }
    HcStatus status = move_capsule(match, actor);
    if (actor->grounded) {
        actor->airborne_ticks = 0;
        actor->ladder_exit_x = actor->ladder_exit_y = 0;
    }
    else if (actor->airborne_ticks != UINT16_MAX) ++actor->airborne_ticks;
    return status;
}

static HcStatus emit_event(HcMatchEvents *events, HcMatchEventKind kind, HcCollisionPoint position,
                           uint8_t actor, uint8_t target, uint8_t weapon) {
    if (events->count == events->capacity) return HC_CAPACITY;
    events->items[events->count++] = (HcMatchEvent){.kind=kind,.position=position,.actor=actor,
        .target=target,.weapon=weapon,.grenade=HC_MATCH_NO_SLOT,.material=HC_MATCH_NO_SLOT,
        .weapon_slot=HC_MATCH_NO_SLOT,.team=HC_MATCH_NO_SLOT};
    return HC_OK;
}

static unsigned carried_flag(const HcMatch *match, uint8_t slot) {
    if (match->config.mode == HC_GAME_CTF) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team)
            if (match->flags[team].state == HC_FLAG_CARRIED && match->flags[team].carrier == slot) return team;
    }
    return HC_CTF_TEAMS;
}

static HcStatus flag_event(HcMatchEvents *events, HcMatchEventKind kind, HcCollisionPoint position,
                           uint8_t actor, uint8_t team) {
    HcStatus status = emit_event(events,kind,position,actor,HC_MATCH_NO_SLOT,HC_MATCH_NO_SLOT);
    if (status == HC_OK) events->items[events->count-1].team = team;
    return status;
}

static void reset_flag(HcMatchFlag *flag) {
    flag->position = flag->base;
    flag->state = HC_FLAG_AT_BASE;
    flag->carrier = HC_MATCH_NO_SLOT;
    flag->dropped_at = 0;
}

static int flag_in_reach(HcCollisionPoint actor, HcCollisionPoint position, int32_t radius) {
    int64_t x = (int64_t)actor.x - position.x, y = (int64_t)actor.y - position.y, z = (int64_t)actor.z - position.z;
    return x*x + y*y + z*z < (int64_t)radius*radius;
}

static HcStatus update_flags(HcMatch *match, uint8_t slot, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    unsigned carried = carried_flag(match,slot);
    if (carried < HC_CTF_TEAMS) {
        HcMatchFlag *flag = &match->flags[carried];
        flag->position = actor->position;
        if (flag_in_reach(actor->position,match->flags[actor->team].base,MATCH_ONE)) {
            if (match->team_score[actor->team] != UINT16_MAX) ++match->team_score[actor->team];
            if (actor->score != UINT16_MAX) ++actor->score;
            reset_flag(flag);
            return flag_event(events,HC_MATCH_FLAG_CAPTURED,actor->position,slot,actor->team);
        }
        return HC_OK;
    }
    const int32_t radius = match->config.rules->pickup_radius;
    for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) {
        HcMatchFlag *flag = &match->flags[team];
        if (flag->state == HC_FLAG_CARRIED || !flag_in_reach(actor->position,flag->position,radius)) continue;
        if (team == actor->team) {
            if (flag->state == HC_FLAG_AT_BASE) continue;
            reset_flag(flag);
            HcStatus status = flag_event(events,HC_MATCH_FLAG_RETURNED,flag->position,slot,(uint8_t)team);
            if (status != HC_OK) return status;
        } else {
            int first_take = flag->state == HC_FLAG_AT_BASE;
            flag->state = HC_FLAG_CARRIED;
            flag->carrier = slot;
            flag->position = actor->position;
            if (first_take) return flag_event(events,HC_MATCH_FLAG_TAKEN,actor->position,slot,actor->team);
        }
    }
    return HC_OK;
}

HcStatus hc_match_cycle_test_weapon(HcMatch *match, HcMatchEvents *events) {
    if (!match || !events || (events->capacity && !events->items) || events->count > events->capacity)
        return HC_INVALID_ARGUMENT;
    if (match->phase != HC_MATCH_RUNNING || !match->config.test_weapon_mask ||
        match->config.roster.humans != 1 || !match->actors[0].alive)
        return HC_NOT_READY;
    HcMatchActor *actor = &match->actors[0];
    unsigned slot = actor->active_weapon;
    unsigned id = actor->weapons[slot].id;
    for (unsigned attempt = 0; attempt < HC_WEAPONS; ++attempt) {
        id = (id+1u)%HC_WEAPONS;
        if (!(match->config.test_weapon_mask & (1u<<id)) || !weapon_available(&match->config,id)) continue;
        HcStatus status = emit_event(events,HC_MATCH_WEAPON_SELECTED,actor->position,0,HC_MATCH_NO_SLOT,(uint8_t)id);
        if (status != HC_OK) return status;
        actor->weapons[slot].reload_wait = 0;
        actor->weapons[slot].reload_phase = HC_RELOAD_NONE;
        actor->weapons[slot].charge_ticks = 0;
        if (actor->weapons[1u-slot].id == id) slot ^= 1u;
        actor->weapons[slot] = load_weapon(match->config.rules,(uint8_t)id);
        actor->active_weapon = (uint8_t)slot;
        actor->switch_wait = 0;
        return HC_OK;
    }
    return HC_NOT_READY;
}

static uint32_t random_word(HcMatch *match) {
    /* The port owns replay seed/stream isolation. No platform RNG dependency. */
    match->random = match->random * UINT32_C(1664525) + UINT32_C(1013904223);
    return match->random;
}

static HcStatus muzzle_angles(HcMatch *match, const HcMatchActor *actor,
                              const HcMatchWeaponRules *weapon, uint16_t *yaw, int16_t *pitch) {
    int32_t x, y;
    int32_t spread = weapon->spread_min;
    if (weapon->spread_max != weapon->spread_min)
        spread += (int32_t)((uint64_t)(weapon->spread_max - weapon->spread_min) *
                            (random_word(match) >> 16) / UINT16_MAX);
    *yaw = actor->yaw;
    *pitch = actor->pitch;
    if (!spread) return HC_OK;
    for (unsigned i = 0; i < 16; ++i) {
        x = (int32_t)(random_word(match) >> 16) - 32768;
        y = (int32_t)(random_word(match) >> 16) - 32768;
        if ((int64_t)x*x + (int64_t)y*y > INT64_C(1073741824)) continue;
        *yaw = (uint16_t)(actor->yaw + x * spread / 32768);
        *pitch = (int16_t)clamp_pitch(actor->pitch + y * spread / 32768);
        return HC_OK;
    }
    return HC_NOT_READY;
}

static void add_weapon_heat(HcMatchActor *actor, HcMatchWeapon *active,
                            uint32_t heat_limit, uint32_t heat, uint32_t age) {
    active->heat += heat;
    if (active->heat > heat_limit) active->heat = heat_limit;
    if (actor->kind == HC_HUMAN) {
        active->age += age;
        if (active->age > MATCH_FIRE_RATE_ONE) active->age = MATCH_FIRE_RATE_ONE;
    }
}

static HcStatus fire_weapon(HcMatch *match, uint8_t slot, HcMatchEvents *events,
                            uint32_t carry) {
    HcMatchActor *actor = &match->actors[slot];
    HcMatchWeapon *active = &actor->weapons[actor->active_weapon];
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[active->id];
    HcCollisionPoint origin;
    HcStatus status;
    unsigned found = 0;
    if (active->loaded < weapon->rounds_per_shot) return HC_NOT_READY;
    status = hc_match_camera(match, slot, &origin);
    if (status != HC_OK) return status;
    for (unsigned i = 0; i < HC_MATCH_PROJECTILES && found < weapon->pellets; ++i) {
        HcMatchProjectile *projectile = &match->projectiles[i];
        uint16_t yaw;
        int16_t pitch;
        int32_t horizontal;
        if (projectile->active) continue;
        status = muzzle_angles(match, actor, weapon, &yaw, &pitch);
        if (status != HC_OK) return status;
        horizontal = (int32_t)((int64_t)weapon->velocity * match_cosine((uint16_t)pitch) / 32768);
        projectile->velocity.x = (int32_t)((int64_t)horizontal * match_cosine(yaw) / 32768);
        projectile->velocity.y = (int32_t)((int64_t)horizontal * match_sine(yaw) / 32768);
        projectile->velocity.z = (int32_t)((int64_t)weapon->velocity * match_sine((uint16_t)pitch) / 32768);
        projectile->position = origin;
        projectile->range_left = weapon->range;
        projectile->owner = slot;
        projectile->owner_generation = actor->generation;
        projectile->deceleration_remainder = 0;
        projectile->weapon = active->id;
        projectile->bolt = HC_BOLT_NONE;
        projectile->guidance_slot = 0;
        projectile->guidance_generation = 0;
        projectile->tracer = 0;
        if (weapon->has_contrail) {
            if (!active->fire_rate_q24 || active->non_tracer_rounds >= weapon->rounds_between_tracers) {
                projectile->tracer = 1;
                active->non_tracer_rounds = 0;
            } else {
                ++active->non_tracer_rounds;
            }
        }
        projectile->active = 1;
        ++found;
    }
    if (found != weapon->pellets) return HC_CAPACITY;
    active->loaded -= weapon->rounds_per_shot;
    if (match->config.rules->weapon_thermal) {
        const HcMatchWeaponThermal *thermal = &match->config.rules->weapon_thermal[active->id];
        uint32_t heat_limit = actor->kind == HC_HUMAN ? MATCH_FIRE_RATE_ONE : thermal->overheat;
        add_weapon_heat(actor, active, heat_limit, thermal->shot_heat, thermal->shot_age);
    }
    active->fire_wait = weapon->interval_q16 - carry;
    active->chamber_wait = weapon->chamber_ticks;
    active->reload_wait = 0;
    active->reload_phase = HC_RELOAD_NONE;
    return emit_event(events, HC_MATCH_FIRED, origin, slot, HC_MATCH_NO_SLOT, active->id);
}

static HcStatus reload_phase(HcMatchActor *actor, uint8_t slot, HcMatchWeapon *active,
                             HcMatchReloadPhase phase, uint16_t ticks, HcMatchEvents *events) {
    HcStatus status = emit_event(events, HC_MATCH_RELOAD, actor->position, slot, HC_MATCH_NO_SLOT, active->id);
    if (status != HC_OK) return status;
    active->reload_phase = (uint8_t)phase;
    active->reload_wait = ticks;
    events->items[events->count - 1].effect_variant = (uint8_t)phase;
    return HC_OK;
}

static HcStatus start_reload(HcMatchActor *actor, uint8_t slot, HcMatchWeapon *active,
                              const HcMatchWeaponRules *weapon, HcMatchEvents *events) {
    if (!active->reserve || active->loaded >= weapon->magazine || active->reload_wait) return HC_OK;
    if (!weapon->reload_ticks) return HC_MISSING_SOURCE;
    active->reload_started_empty = !active->loaded;
    return reload_phase(actor, slot, active, weapon->reload_enter_ticks ? HC_RELOAD_ENTER : HC_RELOAD_INSERT,
                        weapon->reload_enter_ticks ? weapon->reload_enter_ticks : weapon->reload_ticks, events);
}

static HcStatus exit_reload(HcMatchActor *actor, uint8_t slot, HcMatchWeapon *active,
                             const HcMatchWeaponRules *weapon, HcMatchEvents *events) {
    return active->reload_started_empty ?
        reload_phase(actor, slot, active, HC_RELOAD_EXIT_EMPTY, weapon->reload_exit_empty_ticks, events) :
        reload_phase(actor, slot, active, HC_RELOAD_EXIT_FULL, weapon->reload_exit_full_ticks, events);
}

static HcStatus finish_reload_phase(HcMatchActor *actor, uint8_t slot, HcMatchWeapon *active,
                                     const HcMatchWeaponRules *weapon, int repeat, HcMatchEvents *events) {
    switch (active->reload_phase) {
    case HC_RELOAD_ENTER:
        if (!repeat && active->loaded >= weapon->rounds_per_shot) return exit_reload(actor, slot, active, weapon, events);
        return reload_phase(actor, slot, active, HC_RELOAD_INSERT, weapon->reload_ticks, events);
    case HC_RELOAD_EXIT_EMPTY:
    case HC_RELOAD_EXIT_FULL:
        active->reload_phase = HC_RELOAD_NONE;
        return HC_OK;
    case HC_RELOAD_INSERT:
    case HC_RELOAD_NONE:
        break;
    default:
        return HC_INTEGRITY;
    }
    uint16_t rounds = weapon->magazine - active->loaded;
    if (rounds > active->reserve) rounds = active->reserve;
    if (rounds > weapon->rounds_reloaded) rounds = weapon->rounds_reloaded;
    active->loaded += rounds;
    active->reserve -= rounds;
    if (weapon->reload_enter_ticks) {
        if (!repeat || !active->reserve || active->loaded == weapon->magazine)
            return exit_reload(actor, slot, active, weapon, events);
        return reload_phase(actor, slot, active, HC_RELOAD_INSERT, weapon->reload_ticks, events);
    }
    active->reload_phase = HC_RELOAD_NONE;
    if (weapon->rounds_reloaded < weapon->magazine && repeat)
        return start_reload(actor, slot, active, weapon, events);
    return HC_OK;
}

static int32_t aim_dot(HcCollisionPoint a, HcCollisionPoint b) {
    return (int32_t)(((int64_t)a.x*b.x + (int64_t)a.y*b.y + (int64_t)a.z*b.z) / MATCH_ONE);
}

static HcCollisionPoint unit_direction(HcCollisionPoint delta) {
    return scaled_direction(delta, match_length(delta.x, delta.y, delta.z), MATCH_ONE);
}

static HcCollisionPoint turn_toward(HcCollisionPoint from, HcCollisionPoint toward,
                                  uint16_t turn, int clamp) {
    int32_t dot = aim_dot(from, toward);
    HcCollisionPoint tangent;
    if (dot <= 0 || !turn) return from;
    if (clamp && dot >= 2 * match_cosine(turn)) return toward;
    tangent = unit_direction(difference(toward, step_fraction(from, (uint32_t)dot)));
    if ((!tangent.x && !tangent.y && !tangent.z) || dot >= MATCH_ONE) return from;
    HcCollisionPoint base = step_fraction(from, (uint32_t)(2 * match_cosine(turn)));
    HcCollisionPoint side = step_fraction(tangent, (uint32_t)(2 * match_sine(turn)));
    return unit_direction((HcCollisionPoint){base.x + side.x, base.y + side.y, base.z + side.z});
}

static uint16_t aim_angle(int32_t dot) {
    unsigned low = 0, high = 16384;
    while (low < high) {
        unsigned middle = (low + high) / 2;
        if (2 * match_cosine((uint16_t)middle) > dot) low = middle + 1;
        else high = middle;
    }
    return (uint16_t)low;
}

static int32_t aim_attenuation(uint32_t value, uint32_t limit) {
    if (value >= limit) return 0;
    if (value <= limit / 2) return MATCH_ONE;
    return (int32_t)((uint64_t)(limit - value) * MATCH_ONE / (limit - limit / 2));
}

static HcCollisionPoint aim_capsule(const HcMatch *match, const HcMatchActor *target,
                                    HcCollisionPoint origin, HcCollisionPoint dir, int32_t width) {
    HcSweepBody body = body_for(match, target);
    HcCollisionPoint delta = difference(target->position, origin);
    int64_t horizontal = (int64_t)dir.x*dir.x + (int64_t)dir.y*dir.y;
    int64_t height = body.radius;
    if (horizontal) {
        int64_t along = (int64_t)delta.x*dir.x + (int64_t)delta.y*dir.y;
        height = along * dir.z / horizontal - delta.z;
    }
    if (height < body.radius) height = body.radius;
    if (height > body.height - body.radius) height = body.height - body.radius;
    delta.z += (int32_t)height;
    int32_t along = aim_dot(delta, dir);
    if (along > 0 && width) {
        HcCollisionPoint offset = difference(delta, step_fraction(dir, (uint32_t)along));
        uint32_t length = match_length(offset.x, offset.y, offset.z);
        if (length > (uint32_t)width) offset = scaled_direction(offset, length, width);
        delta = difference(delta, offset);
    }
    return delta;
}

static HcStatus acquire_plasma_target(HcMatch *match, uint8_t owner, HcCollisionPoint origin,
                                       HcCollisionPoint *direction, uint8_t *target_slot) {
    const HcMatchPlasmaAim *aim = match->config.rules->plasma_aim;
    uint32_t best_distance = UINT32_MAX;
    int32_t best_auto = 0, best_magnet = 0;
    uint16_t best_angle = UINT16_MAX;
    HcCollisionPoint best_direction = *direction;
    uint32_t range = aim->autoaim_range > aim->magnetism_range ?
        (uint32_t)aim->autoaim_range : (uint32_t)aim->magnetism_range;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *actor = &match->actors[i];
        HcCollisionPoint delta, normalized, target;
        HcSweepHit hit;
        HcStatus status;
        if (i == owner || !actor->alive) continue;
        delta = difference(actor->position, origin);
        if (match_magnitude(delta.x) > range + (uint32_t)aim->target_width ||
            match_magnitude(delta.y) > range + (uint32_t)aim->target_width) continue;
        delta = aim_capsule(match, actor, origin, *direction, aim->target_width);
        uint32_t distance = match_length(delta.x, delta.y, delta.z);
        if (!distance || distance >= range) continue;
        normalized = scaled_direction(delta, distance, MATCH_ONE);
        int32_t dot = aim_dot(*direction, normalized);
        if (dot <= 0) continue;
        uint16_t angle = aim_angle(dot);
        int32_t autoaim = scale_q16(aim_attenuation(distance, (uint32_t)aim->autoaim_range),
                                    aim_attenuation(angle, aim->autoaim_turn));
        int32_t magnetism = scale_q16(aim_attenuation(distance, (uint32_t)aim->magnetism_range),
                                       aim_attenuation(angle, aim->magnetism_turn));
        if (!autoaim && !magnetism) continue;
        if (autoaim < best_auto || (autoaim == best_auto &&
            (magnetism < best_magnet || (magnetism == best_magnet &&
            (distance > best_distance || (distance == best_distance && angle >= best_angle)))))) continue;
        if (!point_add(origin, delta, &target)) return HC_CAPACITY;
        status = hc_collision_sweep(match->config.collision, origin, target, (HcSweepBody){0,0},
                                    match->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        best_auto = autoaim;
        best_magnet = magnetism;
        best_distance = distance;
        best_angle = angle;
        best_direction = normalized;
        *target_slot = (uint8_t)(i + 1);
    }
    if (best_auto) {
        HcCollisionPoint adjusted;
        if (!point_add(*direction, step_fraction(difference(best_direction, *direction), (uint32_t)best_auto),
                       &adjusted)) return HC_CAPACITY;
        *direction = turn_toward(*direction, unit_direction(adjusted), aim->deviation_turn, 1);
    }
    return HC_OK;
}

static HcStatus fire_plasma(HcMatch *match, uint8_t slot, HcMatchWeapon *active, int charged,
                            HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    const HcMatchPlasmaTrigger *trigger = match->config.rules->plasma_trigger;
    const HcMatchWeaponThermal *thermal = &match->config.rules->weapon_thermal[HC_PLASMA_PISTOL];
    HcMatchBolt type = charged ? HC_BOLT_PLASMA_CHARGED : HC_BOLT_PLASMA_TAP;
    const HcMatchBoltRules *bolt = &match->config.rules->plasma_bolts[type];
    HcCollisionPoint origin, direction;
    HcStatus status = hc_match_camera(match, slot, &origin);
    HcMatchEventKind kind = HC_MATCH_FIRED;
    if (status != HC_OK) return status;
    if (active->age > trigger->misfire_start && trigger->misfire_chance) {
        uint32_t chance = (uint32_t)((uint64_t)(active->age - trigger->misfire_start) *
            trigger->misfire_chance / (MATCH_FIRE_RATE_ONE - trigger->misfire_start));
        if ((random_word(match) >> 8) < chance) kind = HC_MATCH_MISFIRE;
    }
    if (kind == HC_MATCH_FIRED) {
        unsigned index = 0;
        uint8_t target = 0;
        while (index < HC_MATCH_PROJECTILES && match->projectiles[index].active) ++index;
        if (index == HC_MATCH_PROJECTILES) return HC_CAPACITY;
        status = hc_match_view_direction(match, slot, &direction);
        if (status != HC_OK) return status;
        if (charged && match->config.rules->plasma_aim) {
            status = acquire_plasma_target(match, slot, origin, &direction, &target);
            if (status != HC_OK) return status;
        }
        match->projectiles[index] = (HcMatchProjectile){
            .position = origin, .range_left = bolt->range, .owner_generation = actor->generation,
            .velocity = {scale_q16(direction.x, bolt->speed), scale_q16(direction.y, bolt->speed),
                         scale_q16(direction.z, bolt->speed)},
            .active = 1, .owner = slot, .weapon = HC_PLASMA_PISTOL, .bolt = (uint8_t)type,
            .guidance_slot = target, .guidance_generation = target ? match->actors[target - 1].generation : 0
        };
    }
    uint32_t previous_heat = active->heat;
    add_weapon_heat(actor, active, actor->kind == HC_HUMAN ? MATCH_FIRE_RATE_ONE : thermal->overheat,
                    charged ? trigger->charged_heat : thermal->shot_heat,
                    charged ? trigger->charged_age : thermal->shot_age);
    if (previous_heat < thermal->overheat && active->heat >= thermal->overheat)
        active->overheat_variant = (uint8_t)charged;
    status = emit_event(events, kind, origin, slot, HC_MATCH_NO_SLOT, HC_PLASMA_PISTOL);
    if (status == HC_OK) events->items[events->count - 1].effect_variant = (uint8_t)charged;
    return status;
}

static HcStatus plasma_controls(HcMatch *match, uint8_t slot, HcMatchWeapon *active,
                               uint32_t pressed, uint32_t released, HcMatchEvents *events) {
    const uint32_t fire = HC_ACTION_BIT(HC_FIRE);
    if ((pressed & fire) && !active->charge_ticks && !active->overheated) {
        if (active->age == MATCH_FIRE_RATE_ONE)
            return emit_event(events, HC_MATCH_DRY, match->actors[slot].position, slot,
                              HC_MATCH_NO_SLOT, HC_PLASMA_PISTOL);
        active->charge_ticks = 1;
    }
    if ((released & fire) && active->charge_ticks) {
        int charged = active->charge_ticks > match->config.rules->plasma_trigger->charge_ticks;
        active->charge_ticks = 0;
        return fire_plasma(match, slot, active, charged, events);
    }
    return HC_OK;
}

static HcStatus weapon_controls(HcMatch *match, uint8_t slot, uint32_t pressed, uint32_t released, uint32_t held,
                                 HcMatchEvents *events, uint32_t *carry) {
    HcMatchActor *actor = &match->actors[slot];
    HcMatchWeapon *active;
    const HcMatchWeaponRules *weapon;
    unsigned automatic, trigger;
    HcStatus status;
    if (actor->melee_wait) return HC_OK;
    if ((pressed & HC_ACTION_BIT(HC_SWITCH_WEAPON)) && !actor->switch_wait &&
        actor->weapons[1 - actor->active_weapon].id != HC_MATCH_NO_SLOT) {
        actor->weapons[actor->active_weapon].reload_wait = 0;
        actor->weapons[actor->active_weapon].reload_phase = HC_RELOAD_NONE;
        actor->weapons[actor->active_weapon].charge_ticks = 0;
        actor->active_weapon ^= 1;
        actor->switch_wait = match->config.rules->biped.swap_ticks;
        *carry = 0;
        status = emit_event(events, HC_MATCH_WEAPON_SELECTED, actor->position,
            slot, HC_MATCH_NO_SLOT, actor->weapons[actor->active_weapon].id);
        if (status != HC_OK) return status;
    }
    if (actor->switch_wait) return HC_OK;
    active = &actor->weapons[actor->active_weapon];
    weapon = &match->config.rules->weapons[active->id];
    if (active->id == HC_PLASMA_PISTOL && match->config.plasma_preview) {
        if (actor->kind == HC_BOT) released |= pressed & HC_ACTION_BIT(HC_FIRE);
        return plasma_controls(match, slot, active, pressed, released, events);
    }
    if ((pressed & HC_ACTION_BIT(HC_MELEE)) && weapon->melee_ticks) {
        actor->melee_wait = weapon->melee_ticks;
        active->reload_wait = 0;
        active->reload_phase = HC_RELOAD_NONE;
        return emit_event(events, HC_MATCH_MELEE, actor->position, slot, HC_MATCH_NO_SLOT, active->id);
    }
    if (pressed & HC_ACTION_BIT(HC_RELOAD)) {
        status = start_reload(actor, slot, active, weapon, events);
        if (status != HC_OK) return status;
    }
    automatic = active->id == HC_PISTOL ? match->config.pistol_auto : !weapon->semi_automatic;
    trigger = (pressed & HC_ACTION_BIT(HC_FIRE)) != 0 || (automatic && (held & HC_ACTION_BIT(HC_FIRE)));
    if (!trigger || active->overheated || active->fire_wait || active->chamber_wait) return HC_OK;
    if (active->reload_wait && weapon->reload_enter_ticks) {
        if (active->loaded >= weapon->rounds_per_shot && active->reload_phase <= HC_RELOAD_INSERT)
            return exit_reload(actor, slot, active, weapon, events);
        return HC_OK;
    }
    if (active->reload_wait && (weapon->rounds_reloaded >= weapon->magazine ||
        active->loaded < weapon->rounds_per_shot)) return HC_OK;
    if (active->loaded < weapon->rounds_per_shot) {
        if (active->reserve) return start_reload(actor, slot, active, weapon, events);
        if (!(pressed & HC_ACTION_BIT(HC_FIRE))) return HC_OK;
        return emit_event(events, HC_MATCH_DRY, actor->position, slot, HC_MATCH_NO_SLOT, active->id);
    }
    status = fire_weapon(match, slot, events, *carry);
    *carry = 0;
    return status;
}

static HcStatus weapon_heat_event(HcMatchEvents *events, HcMatchEventKind kind,
                                  const HcMatchActor *actor, uint8_t slot, unsigned weapon_slot) {
    const HcMatchWeapon *weapon = &actor->weapons[weapon_slot];
    HcStatus status = emit_event(events,kind,actor->position,slot,HC_MATCH_NO_SLOT,weapon->id);
    if (status == HC_OK) {
        HcMatchEvent *event = &events->items[events->count-1];
        event->weapon_slot = (uint8_t)weapon_slot;
        event->effect_variant = weapon->overheat_variant;
        event->weapon_presented = actor->active_weapon == weapon_slot;
    }
    return status;
}

static HcStatus update_weapons(HcMatch *match, uint8_t slot, const HcMatchInput *input,
                               HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    const HcActions *action = &input->actors[slot];
    uint32_t carry = 0;
    HcStatus status;
    if (actor->switch_wait) --actor->switch_wait;
    for (unsigned i = 0; i < 2; ++i) {
        HcMatchWeapon *active = &actor->weapons[i];
        const HcMatchWeaponRules *weapon;
        if (active->id == HC_MATCH_NO_SLOT) continue;
        weapon = &match->config.rules->weapons[active->id];
        int charged = 0;
        if (active->charge_ticks) {
            const HcMatchPlasmaTrigger *trigger = match->config.rules->plasma_trigger;
            if (active->charge_ticks <= (unsigned)trigger->charge_ticks + trigger->charged_ticks)
                ++active->charge_ticks;
            charged = active->charge_ticks > trigger->charge_ticks;
        }
        if (active->heat && !charged) {
            const HcMatchWeaponThermal *thermal = &match->config.rules->weapon_thermal[active->id];
            uint32_t cooling = thermal->cooling;
            if (active->heat >= thermal->overheat && !active->overheated) {
                active->overheated = 1;
                status = weapon_heat_event(events,HC_MATCH_WEAPON_OVERHEATED,actor,slot,i);
                if (status != HC_OK) return status;
            }
            if (thermal->age_cooling_penalty && active->age) {
                uint32_t penalty = (uint32_t)((uint64_t)thermal->age_cooling_penalty *
                    active->age >> 24);
                cooling = (uint32_t)((uint64_t)cooling * (MATCH_FIRE_RATE_ONE - penalty) >> 24);
            }
            active->heat = active->heat > cooling ? active->heat - cooling : 0;
            if (active->overheated && active->heat < thermal->recovery) {
                active->overheated = 0;
                status = weapon_heat_event(events,HC_MATCH_WEAPON_RECOVERED,actor,slot,i);
                if (status != HC_OK) return status;
                active->overheat_variant = 0;
            }
        }
        if (active->fire_wait > MATCH_ONE) active->fire_wait -= MATCH_ONE;
        else if (active->fire_wait) {
            if (i == actor->active_weapon) carry = MATCH_ONE - active->fire_wait;
            active->fire_wait = 0;
        }
        if (active->chamber_wait) --active->chamber_wait;
        if (active->reload_wait && --active->reload_wait == 0) {
            const int repeat = i == actor->active_weapon && !(action->held & HC_ACTION_BIT(HC_FIRE));
            status = finish_reload_phase(actor, slot, active, weapon, repeat, events);
            if (status != HC_OK) return status;
        }
    }
    if (input->transition_counts[slot]) {
        for (unsigned i = 0; i < input->transition_counts[slot]; ++i) {
            const HcActions *edge = &input->transitions[slot][i];
            if (edge->cancelled) actor->weapons[actor->active_weapon].charge_ticks = 0;
            status = weapon_controls(match, slot, edge->pressed, edge->released, 0, events, &carry);
            if (status != HC_OK) return status;
        }
        status = weapon_controls(match, slot, 0, 0, action->held, events, &carry);
    } else {
        if (action->cancelled) actor->weapons[actor->active_weapon].charge_ticks = 0;
        status = weapon_controls(match, slot, action->pressed, action->released, action->held, events, &carry);
    }
    if (status != HC_OK) return status;
    if (!(action->held & HC_ACTION_BIT(HC_FIRE))) actor->weapons[actor->active_weapon].charge_ticks = 0;

    for (unsigned i = 0; i < 2; ++i) {
        HcMatchWeapon *active = &actor->weapons[i];
        if (active->id == HC_MATCH_NO_SLOT) continue;
        const HcMatchWeaponRules *weapon = &match->config.rules->weapons[active->id];
        if (!weapon->has_contrail || !weapon->rounds_between_tracers) continue;
        uint32_t rate = active->fire_rate_q24;
        if (i == actor->active_weapon && (action->held & HC_ACTION_BIT(HC_FIRE))) {
            rate += weapon->fire_rate_rise_q24;
            if (rate > MATCH_FIRE_RATE_ONE) rate = MATCH_FIRE_RATE_ONE;
        } else {
            rate = rate > weapon->fire_rate_fall_q24 ? rate - weapon->fire_rate_fall_q24 : 0;
        }
        active->fire_rate_q24 = rate;
    }
    return HC_OK;
}

static int64_t hit_coordinate(int32_t start, int32_t delta, uint32_t fraction) {
    return start + (int64_t)delta * fraction / MATCH_ONE;
}

/* For each parameter the closest point on the capsule axis is its projected
   height clamped to the two sphere centers. The derivative of the squared
   distance is monotone, even when the closest center changes. */
static int64_t capsule_metric(HcCollisionPoint start, HcCollisionPoint delta, uint32_t fraction,
    HcCollisionPoint origin, HcSweepBody body, int derivative) {
    int64_t x = hit_coordinate(start.x, delta.x, fraction) - origin.x;
    int64_t y = hit_coordinate(start.y, delta.y, fraction) - origin.y;
    int64_t z = hit_coordinate(start.z, delta.z, fraction) - origin.z;
    if (z < body.radius) z -= body.radius;
    else if (z > body.height - body.radius) z -= body.height - body.radius;
    else z = 0;
    if (derivative) return x * delta.x + y * delta.y + z * delta.z;
    return x*x + y*y + z*z;
}

static int could_intersect_axis(int32_t start, int32_t end, int64_t lower, int64_t upper) {
    return (start >= lower || end >= lower) && (start <= upper || end <= upper);
}

static uint32_t actor_hit_fraction(HcCollisionPoint start, HcCollisionPoint end,
    const HcMatchActor *actor, HcSweepBody body, int32_t extra_radius) {
    HcCollisionPoint position = actor->position;
    HcCollisionPoint delta = {end.x - start.x, end.y - start.y, end.z - start.z};
    /* Three reconstruction LSBs conservatively cover quantized coordinates. */
    int64_t radius = (int64_t)body.radius + extra_radius + 3;
    int64_t squared = radius * radius;
    uint32_t lo = 0, hi = MATCH_ONE;
    if (!could_intersect_axis(start.x, end.x, position.x - radius, position.x + radius) ||
        !could_intersect_axis(start.y, end.y, position.y - radius, position.y + radius) ||
        !could_intersect_axis(start.z, end.z, (int64_t)position.z + body.radius - radius,
            (int64_t)position.z + body.height - body.radius + radius))
        return MATCH_ONE + 1;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (capsule_metric(start, delta, mid, position, body, 1) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (capsule_metric(start, delta, lo, position, body, 0) > squared) return MATCH_ONE + 1;
    hi = lo;
    lo = 0;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (capsule_metric(start, delta, mid, position, body, 0) > squared) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static HcStatus kill_actor(HcMatch *match, uint8_t target, uint8_t attacker, uint8_t weapon,
                           uint8_t grenade, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[target];
    actor->alive = 0;
    actor->vitality = 0;
    actor->grounded = 0;
    actor->respawn_at = match->tick + match->config.rules->respawn_ticks;
    if (match->config.mode == HC_GAME_CTF) actor->respawn_at = match->tick + CTF_RESPAWN_TICKS;
    if (actor->deaths != UINT16_MAX) ++actor->deaths;
    if (attacker < HC_ACTORS && attacker != target) {
        HcMatchActor *scorer = &match->actors[attacker];
        if (match->config.mode == HC_GAME_SLAYER && scorer->score != UINT16_MAX) ++scorer->score;
        if (match->config.mode == HC_GAME_CTF && scorer->team == actor->team && match->config.suicide_penalty)
            actor->respawn_at += CTF_SUICIDE_TICKS;
    } else if (match->config.suicide_penalty) {
        actor->respawn_at += match->config.mode == HC_GAME_CTF ?
            CTF_SUICIDE_TICKS : match->config.rules->suicide_penalty_ticks;
    }
    HcStatus status = emit_event(events, HC_MATCH_DIED, actor->position, attacker, target, weapon);
    if (status == HC_OK) {
        events->items[events->count-1].grenade = grenade;
        unsigned carried = carried_flag(match,target);
        if (carried < HC_CTF_TEAMS) {
            HcMatchFlag *flag = &match->flags[carried];
            flag->state = HC_FLAG_DROPPED;
            flag->carrier = HC_MATCH_NO_SLOT;
            flag->position = actor->position;
            flag->dropped_at = match->tick;
            status = flag_event(events,HC_MATCH_FLAG_DROPPED,actor->position,target,(uint8_t)carried);
        }
    }
    return status;
}

static HcStatus apply_damage(HcMatch *match, uint8_t target, uint8_t attacker, uint8_t weapon_id, uint8_t grenade,
                             HcMatchDamage rules, int32_t scale, int emp, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[target];
    int32_t damage = rules.minimum;
    int32_t shields_before = actor->shields;
    HcStatus status;
    if (rules.maximum != rules.minimum)
        damage += (int32_t)((int64_t)(rules.maximum - rules.minimum) *
            (random_word(match) >> 16) / UINT16_MAX);
    damage = rules.base + scale_q16(damage - rules.base, scale);
    if (damage <= 0) return HC_OK;
    if (actor->shields) {
        int32_t shield_damage = scale_q16(damage, rules.shield_modifier);
        damage = shield_damage > actor->shields ? shield_damage - actor->shields : 0;
        actor->shields = !emp && shield_damage < actor->shields ? actor->shields - shield_damage : 0;
    }
    actor->shield_wait = match->config.rules->biped.shield_delay;
    {
        int64_t body_damage = (int64_t)damage * rules.flesh_modifier / MATCH_ONE;
        actor->vitality = body_damage < actor->vitality ? actor->vitality - (int32_t)body_damage : 0;
    }
    status = emit_event(events, HC_MATCH_DAMAGED, actor->position, attacker, target, weapon_id);
    if (status != HC_OK) return status;
    HcMatchEvent *event = &events->items[events->count-1];
    event->grenade = grenade;
    if (actor->shields < shields_before) {
        event->damage_flags = HC_MATCH_SHIELD_HIT;
        if (!actor->shields) event->damage_flags |= HC_MATCH_SHIELD_DEPLETED;
    }
    return actor->vitality ? HC_OK : kill_actor(match, target, attacker, weapon_id, grenade, events);
}

static int teleporter_near(const HcMapTeleporter *link, HcCollisionPoint position, int32_t radius) {
    int32_t x = link->entrance[0] - position.x;
    if (x < -radius || x > radius) return 0;
    int32_t y = link->entrance[1] - position.y;
    if (y < -radius || y > radius) return 0;
    int32_t z = link->entrance[2] - position.z;
    if (z < -radius || z > radius) return 0;
    return (int64_t)x * x + (int64_t)y * y + (int64_t)z * z <= (int64_t)radius * radius;
}

static uint16_t first_teleporter(const HcMatchConfig *config, HcCollisionPoint position, int32_t radius) {
    for (size_t i = 0; i < config->teleporter_count; ++i)
        if (teleporter_near(&config->teleporters[i], position, radius)) return (uint16_t)i;
    return UINT16_MAX;
}

static uint8_t exit_blocker(const HcMatch *match, unsigned slot, HcCollisionPoint exit, HcSweepBody body) {
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *other = &match->actors[i];
        if (i == slot || !other->alive) continue;
        HcSweepBody obstacle = body_for(match, other);
        int64_t x = (int64_t)exit.x - other->position.x, y = (int64_t)exit.y - other->position.y;
        int64_t z = (int64_t)exit.z - other->position.z;
        int64_t lo = z + body.radius - obstacle.height + obstacle.radius;
        int64_t hi = z + body.height - body.radius - obstacle.radius;
        int64_t gap = lo > 0 ? lo : hi < 0 ? -hi : 0;
        int64_t radius = (int64_t)body.radius + obstacle.radius;
        if (x * x + y * y + gap * gap < radius * radius) return (uint8_t)i;
    }
    return HC_MATCH_NO_SLOT;
}

static HcStatus portal_landing(const HcMatchConfig *config, uint16_t entrance, HcCollisionPoint exit,
                               HcSweepBody body, HcCollisionPoint *landing) {
    HcSweepHit hit;
    HcStatus status;
    if (!config->teleporter_landings)
        return hc_collision_recover(config->collision, exit, body, 2 * body.radius,
                                    config->collision_scratch, landing);
    status = hc_collision_sweep(config->collision, exit, exit, body, config->collision_scratch, &hit);
    if (status != HC_OK) return status;
    if (hit.hit) {
        const HcMatchPortalLanding *prepared = &config->teleporter_landings[entrance];
        if (!prepared->available) return HC_NOT_READY;
        exit = prepared->position;
        status = hc_collision_sweep(config->collision, exit, exit, body, config->collision_scratch, &hit);
        if (status != HC_OK || hit.hit) return status == HC_OK ? HC_NOT_READY : status;
    }
    *landing = exit;
    return HC_OK;
}

static HcStatus update_teleporter(HcMatch *match, uint8_t slot, uint8_t *blocked, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    const HcMatchConfig *config = &match->config;
    if (actor->teleporter_lock < config->teleporter_count &&
        !teleporter_near(&config->teleporters[actor->teleporter_lock], actor->position, MATCH_ONE))
        actor->teleporter_lock = UINT16_MAX;
    uint16_t entrance = first_teleporter(config, actor->position, MATCH_ONE / 2);
    if (entrance == UINT16_MAX || entrance == actor->teleporter_lock) return HC_OK;
    const HcMapTeleporter *link = &config->teleporters[entrance];
    HcCollisionPoint exit = {link->exit[0], link->exit[1], link->exit[2]};
    HcCollisionPoint landing;
    HcSweepBody body = body_for(match, actor);
    uint8_t blocker = exit_blocker(match, slot, exit, body);
    HcStatus status = HC_OK;
    if (blocker == HC_MATCH_NO_SLOT) {
        status = portal_landing(config, entrance, exit, body, &landing);
        if (status != HC_OK && status != HC_NOT_READY) return status;
        if (status == HC_OK) blocker = exit_blocker(match, slot, landing, body);
    }
    if (blocker < HC_ACTORS || status == HC_NOT_READY) {
        if (blocker < HC_ACTORS) {
            HcMatchActor *other = &match->actors[blocker];
            *blocked |= (uint8_t)(1u << blocker);
            other->telefrag_exit = entrance;
            if (other->telefrag_ticks < TELEFRAG_TICKS) ++other->telefrag_ticks;
        }
        if (match->teleport_notice_wait) {
            --match->teleport_notice_wait;
            return HC_OK;
        }
        match->teleport_notice_wait = TELEPORT_NOTICE_ATTEMPTS;
        return emit_event(events, HC_MATCH_TELEPORT_BLOCKED, actor->position, slot, blocker, HC_MATCH_NO_SLOT);
    }
    actor->position = landing;
    actor->yaw = (uint16_t)(actor->yaw + link->yaw_delta);
    actor->grounded = 0;
    actor->ladder = UINT16_MAX;
    actor->ladder_exit_x = actor->ladder_exit_y = 0;
    actor->teleporter_lock = first_teleporter(config, landing, MATCH_ONE);
    if (actor->kind == HC_BOT) {
        HcMatchBot *bot = &match->bots[slot];
        bot->waypoint = bot->traversal = UINT16_MAX;
        bot->traversal_kind = BOT_TRAVERSAL_NONE;
        bot->refresh_tick = 0;
        bot->checkpoint = landing;
    }
    return emit_event(events, HC_MATCH_TELEPORTED, landing, slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT);
}

static HcStatus update_telefrag(HcMatch *match, uint8_t blocked, HcMatchEvents *events) {
    for (uint8_t slot = 0; slot < HC_ACTORS; ++slot) {
        HcMatchActor *actor = &match->actors[slot];
        if (!actor->alive || !actor->telefrag_ticks) continue;
        if (!(blocked & (1u << slot))) {
            if (!--actor->telefrag_ticks) actor->telefrag_exit = UINT16_MAX;
        } else if (actor->telefrag_ticks >= TELEFRAG_TICKS) {
            HcStatus status = kill_actor(match, slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT, events);
            if (status != HC_OK) return status;
            actor->telefrag_ticks = 0;
            actor->telefrag_exit = UINT16_MAX;
            status = emit_event(events, HC_MATCH_TELEFRAGGED, actor->position, slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT);
            if (status != HC_OK) return status;
        }
    }
    return HC_OK;
}

static HcStatus grenade_event(HcMatchEvents *events, HcMatchEventKind kind, HcCollisionPoint position,
                             uint8_t owner, uint8_t target, uint8_t grenade, uint8_t material) {
    HcStatus status = emit_event(events, kind, position, owner, target, HC_MATCH_NO_SLOT);
    if (status == HC_OK) {
        events->items[events->count-1].grenade = grenade;
        events->items[events->count-1].material = material;
    }
    return status;
}

static HcStatus launch_grenade(HcMatch *match, uint8_t slot, HcMatchEvents *events) {
    const HcGrenadePhysics *physics = match->config.rules->grenade_physics;
    HcMatchActor *actor = &match->actors[slot];
    HcMatchGrenadeProjectile *projectile = NULL;
    HcCollisionPoint origin, offset;
    HcSweepHit hit;
    uint8_t type = actor->throw_type;
    int32_t cy, sy, cp, sp;
    HcStatus status;
    for (unsigned i = 0; i < HC_MATCH_GRENADE_PROJECTILES; ++i)
        if (match->thrown[i].state == HC_GRENADE_FREE) { projectile = &match->thrown[i]; break; }
    if (!projectile || !actor->grenades[type]) return HC_OK;
    status = hc_match_camera(match, slot, &origin);
    if (status != HC_OK) return status;
    cy = match_cosine(actor->yaw); sy = match_sine(actor->yaw);
    cp = match_cosine((uint16_t)actor->pitch); sp = match_sine((uint16_t)actor->pitch);
    int32_t forward = (int32_t)(((int64_t)physics->origin[0]*cp - (int64_t)physics->origin[1]*sp)/32768);
    offset = (HcCollisionPoint){
        (int32_t)(((int64_t)forward*cy - (int64_t)physics->origin[2]*sy)/32768),
        (int32_t)(((int64_t)forward*sy + (int64_t)physics->origin[2]*cy)/32768),
        (int32_t)(((int64_t)physics->origin[0]*sp + (int64_t)physics->origin[1]*cp)/32768)};
    HcCollisionPoint start;
    if (!point_add(origin, offset, &start)) return HC_CAPACITY;
    status = hc_collision_sweep(match->config.collision, origin, start, (HcSweepBody){0,0},
                                match->config.collision_scratch, &hit);
    if (status != HC_OK) return status;
    if (hit.hit && !point_add(origin, step_fraction(offset, hit.fraction ? hit.fraction-1 : 0), &start))
        return HC_CAPACITY;
    int32_t speed = (int32_t)((int64_t)physics->velocity*cp/32768);
    *projectile = (HcMatchGrenadeProjectile){
        .position=start,
        .velocity={(int32_t)((int64_t)speed*cy/32768), (int32_t)((int64_t)speed*sy/32768),
                   (int32_t)((int64_t)physics->velocity*sp/32768)},
        .owner_generation=actor->generation, .fuse=physics->projectiles[type].fuse_ticks,
        .state=HC_GRENADE_FLIGHT, .type=type, .owner=slot, .target=HC_MATCH_NO_SLOT,
        .ignore_actor=HC_MATCH_NO_SLOT, .material=HC_MATCH_NO_SLOT
    };
    --actor->grenades[type];
    if (!actor->grenades[type] && actor->grenades[type ^ 1u]) actor->selected_grenade = type ^ 1u;
    return grenade_event(events, HC_MATCH_GRENADE_THROWN, start, slot, HC_MATCH_NO_SLOT, type, HC_MATCH_NO_SLOT);
}

static HcStatus update_grenades(HcMatch *match, uint8_t slot, const HcMatchInput *input, HcMatchEvents *events) {
    const HcMatchConfig *config = &match->config;
    HcMatchActor *actor = &match->actors[slot];
    for (size_t i = 0; i < config->grenade_site_count; ++i) {
        const HcMatchGrenadeSite *site = &config->grenade_sites[i];
        const HcMatchGrenadeRules *grenade = &config->rules->grenades[site->grenade];
        int32_t radius = config->rules->pickup_radius + grenade->radius;
        HcSweepHit hit;
        if (match->grenade_available_at[i] > match->tick || actor->grenades[site->grenade] >= grenade->maximum)
            continue;
        int32_t x = site->position.x - actor->position.x;
        if (x < -radius || x > radius) continue;
        int32_t y = site->position.y - actor->position.y;
        if (y < -radius || y > radius) continue;
        int32_t z = site->position.z - actor->position.z;
        if (z < -radius || z > radius ||
            (int64_t)x*x + (int64_t)y*y + (int64_t)z*z > (int64_t)radius*radius) continue;
        HcStatus status = hc_collision_sweep(config->collision, actor->position, site->position,
            (HcSweepBody){0, 0}, config->collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        ++actor->grenades[site->grenade];
        if (!actor->grenades[actor->selected_grenade]) actor->selected_grenade = site->grenade;
        uint32_t delay = site->respawn_period - match->tick % site->respawn_period;
        match->grenade_available_at[i] = delay > UINT32_MAX - match->tick ? UINT32_MAX : match->tick + delay;
        status = emit_event(events, HC_MATCH_GRENADE_PICKUP, site->position, slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT);
        if (status != HC_OK) return status;
        events->items[events->count - 1].grenade = site->grenade;
    }
    const HcActions *actions = input->transitions[slot];
    unsigned count = input->transition_counts[slot];
    if (!count) {
        actions = &input->actors[slot];
        count = 1;
    }
    const HcGrenadePhysics *physics = config->contact_materials ? config->rules->grenade_physics : NULL;
    if (physics && actor->throw_frame && ++actor->throw_frame >= physics->duration) actor->throw_frame = 0;
    for (unsigned i = 0; i < count; ++i) {
        if ((actions[i].pressed & HC_ACTION_BIT(HC_SWITCH_GRENADE)) && actor->grenades[actor->selected_grenade ^ 1u])
            actor->selected_grenade ^= 1u;
        if (physics && !actor->throw_frame && actor->grenades[actor->selected_grenade] &&
            (actions[i].pressed & HC_ACTION_BIT(HC_THROW_GRENADE))) {
            actor->throw_type = actor->selected_grenade;
            actor->throw_frame = 1;
        }
    }
    if (physics && actor->throw_frame == physics->release_frame) return launch_grenade(match, slot, events);
    return HC_OK;
}

static HcStatus update_melee(HcMatch *match, uint8_t slot, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    uint8_t id = actor->weapons[actor->active_weapon].id, target = HC_MATCH_NO_SLOT;
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[id];
    HcCollisionPoint origin, forward, left, up;
    uint32_t best = MATCH_ONE + 1;
    int32_t cosine, sine, pitch_cosine, pitch_sine, velocity, scale;
    HcStatus status;
    if (!actor->melee_wait) return HC_OK;
    if (actor->melee_wait-- != weapon->melee_ticks - weapon->melee_key) return HC_OK;
    status = hc_match_camera(match, slot, &origin);
    if (status != HC_OK) return status;
    cosine = match_cosine(actor->yaw);
    sine = match_sine(actor->yaw);
    pitch_cosine = match_cosine((uint16_t)actor->pitch);
    pitch_sine = match_sine((uint16_t)actor->pitch);
    forward = (HcCollisionPoint){cosine * pitch_cosine / 32768, sine * pitch_cosine / 32768, pitch_sine};
    left = (HcCollisionPoint){-sine, cosine, 0};
    up = (HcCollisionPoint){-cosine * pitch_sine / 32768, -sine * pitch_sine / 32768, pitch_cosine};
    /* Retail first-person melee fans five rays across each camera-plane axis.
       The head marker is represented by the current biped eye anchor. */
    for (int u = -2; u <= 2; ++u) {
        for (int v = -2; v <= 2; ++v) {
            HcCollisionPoint end, ray = {
                (8 * forward.x + u * left.x + v * up.x) / 5,
                (8 * forward.y + u * left.y + v * up.y) / 5,
                (8 * forward.z + u * left.z + v * up.z) / 5};
            HcSweepHit world;
            if (!point_add(origin, ray, &end)) continue;
            status = hc_collision_sweep(match->config.collision, origin, end, (HcSweepBody){0, 0},
                match->config.collision_scratch, &world);
            if (status != HC_OK) return status;
            for (unsigned i = 0; i < HC_ACTORS; ++i) {
                HcMatchActor *other = &match->actors[i];
                uint32_t fraction;
                if (i == slot || !other->alive) continue;
                fraction = actor_hit_fraction(origin, end, other, body_for(match, other), 0);
                if (fraction >= best || (world.hit && fraction >= world.fraction)) continue;
                best = fraction;
                target = (uint8_t)i;
            }
        }
    }
    if (target == HC_MATCH_NO_SLOT) return HC_OK;
    velocity = (int32_t)(((int64_t)actor->velocity.x * cosine + (int64_t)actor->velocity.y * sine) / 32768);
    scale = match->config.rules->biped.forward_speed[0];
    if (actor->airborne_ticks > 15) scale = MATCH_ONE + MATCH_ONE / 2;
    else if (velocity <= 0) scale = 0;
    else if (velocity >= scale) scale = MATCH_ONE;
    else scale = (int32_t)((int64_t)velocity * MATCH_ONE / scale);
    return apply_damage(match, target, slot, id, HC_MATCH_NO_SLOT, weapon->melee_damage, scale, 0, events);
}

static HcStatus blast_visible(HcMatch *match, HcCollisionPoint origin, HcCollisionPoint center,
                              HcCollisionPoint delta, uint32_t distance, int32_t core, int *visible) {
    HcSweepHit hit;
    HcStatus status;
    if (!core || !distance) {
        status = hc_collision_sweep(match->config.collision, origin, center, (HcSweepBody){0, 0},
            match->config.collision_scratch, &hit);
        if (status == HC_OK) *visible = !hit.hit;
        return status;
    }
    uint32_t horizontal = match_length(delta.x, delta.y, 0);
    HcCollisionPoint lateral = horizontal ?
        scaled_direction((HcCollisionPoint){-delta.y, delta.x, 0}, horizontal, core) :
        (HcCollisionPoint){core, 0, 0};
    HcCollisionPoint f = scaled_direction(delta, distance, MATCH_ONE);
    HcCollisionPoint vertical = {
        (int32_t)(((int64_t)f.y * lateral.z - (int64_t)f.z * lateral.y) / MATCH_ONE),
        (int32_t)(((int64_t)f.z * lateral.x - (int64_t)f.x * lateral.z) / MATCH_ONE),
        (int32_t)(((int64_t)f.x * lateral.y - (int64_t)f.y * lateral.x) / MATCH_ONE)};
    HcCollisionPoint offsets[] = {lateral, {-lateral.x, -lateral.y, -lateral.z},
                                  vertical, {-vertical.x, -vertical.y, -vertical.z}};
    *visible = 0;
    for (unsigned i = 0; i < 4; ++i) {
        HcCollisionPoint start, end;
        uint32_t fraction;
        if (!point_add(origin, offsets[i], &end)) continue;
        status = hc_collision_sweep(match->config.collision, origin, end, (HcSweepBody){0, 0},
            match->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        fraction = hit.hit ? (hit.fraction ? hit.fraction - 1 : 0) : MATCH_ONE;
        if (!point_add(origin, step_fraction(offsets[i], fraction), &start)) continue;
        status = hc_collision_sweep(match->config.collision, start, center, (HcSweepBody){0, 0},
            match->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (!hit.hit) *visible = 1;
    }
    return HC_OK;
}

static HcStatus apply_blast(HcMatch *match, HcCollisionPoint position, uint8_t owner,
                            uint8_t weapon, uint8_t grenade, const HcMatchBlast *blast, HcMatchEvents *events) {
    HcStatus status;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        HcMatchActor *actor = &match->actors[i];
        HcCollisionPoint center, delta, impulse;
        uint32_t distance, length;
        int32_t scale;
        int visible;
        if (!actor->alive || !point_add(actor->position, (HcCollisionPoint){0, 0, body_for(match, actor).height / 2},
            &center)) continue;
        delta = (HcCollisionPoint){center.x - position.x, center.y - position.y, center.z - position.z};
        distance = match_length(delta.x, delta.y, delta.z);
        if (distance >= (uint32_t)blast->outer) continue;
        status = blast_visible(match, position, center, delta, distance, blast->core, &visible);
        if (status != HC_OK) return status;
        if (!visible) continue;
        scale = distance <= (uint32_t)blast->inner ? MATCH_ONE :
            (int32_t)((int64_t)(blast->outer - (int32_t)distance) * MATCH_ONE /
                      (blast->outer - blast->inner));
        status = apply_damage(match, (uint8_t)i, owner, weapon, grenade, blast->damage, scale, 0, events);
        if (status != HC_OK) return status;
        delta = scaled_direction(delta, distance, MATCH_ONE);
        delta.z += 29491; /* Retail instantaneous damage impulse adds 0.45 up. */
        length = match_length(delta.x, delta.y, delta.z);
        impulse = scaled_direction(delta, length, blast->impulse);
        actor->velocity.x += impulse.x;
        actor->velocity.y += impulse.y;
        actor->velocity.z += impulse.z;
    }
    return HC_OK;
}

static HcStatus detonate_projectile(HcMatch *match, HcMatchProjectile *p,
                                    const HcMatchWeaponRules *weapon, HcMatchEvents *events) {
    const HcMatchBlast blast = {{weapon->damage_min, weapon->damage_max, weapon->flesh_modifier,
        weapon->shield_modifier, weapon->damage_base}, weapon->blast_inner, weapon->blast_outer,
        weapon->blast_core, weapon->blast_impulse};
    HcStatus status = emit_event(events, HC_MATCH_DETONATED, p->position, p->owner,
        HC_MATCH_NO_SLOT, p->weapon);
    if (status == HC_OK)
        status = apply_blast(match, p->position, p->owner, p->weapon, HC_MATCH_NO_SLOT, &blast, events);
    if (status == HC_OK) p->active = 0;
    return status;
}

static HcStatus emit_world_impact(HcMatch *match, const HcMatchProjectile *projectile,
                                  HcCollisionPoint end, const HcSweepHit *hit, int32_t radius,
                                  HcMatchEvents *events) {
    HcPointContact point;
    uint8_t material;
    HcCollisionPoint start = projectile->position;
    if (radius && hit->normal_valid) {
        HcCollisionPoint offset = {
            (int32_t)(-(int64_t)radius*hit->normal[0]/MATCH_NORMAL_ONE),
            (int32_t)(-(int64_t)radius*hit->normal[1]/MATCH_NORMAL_ONE),
            (int32_t)(-(int64_t)radius*hit->normal[2]/MATCH_NORMAL_ONE)
        };
        /* Trace the sphere's contact-side support point to the nominal plane. */
        if (!point_add(start,offset,&start) || !point_add(end,offset,&end)) return HC_OK;
    }
    HcStatus status = hc_collision_point_contact(match->config.collision,start,end,hit,&point);
    if (status == HC_OK) status = hc_collision_contact_material(match->config.contact_materials, &point, &material);
    if (status == HC_NOT_READY || status == HC_MISSING_SOURCE) return HC_OK;
    if (status != HC_OK) return status;
    status = emit_event(events, HC_MATCH_WORLD_IMPACT, point.position, projectile->owner,
                        HC_MATCH_NO_SLOT, projectile->weapon);
    if (status == HC_OK) {
        HcMatchEvent *event = &events->items[events->count - 1];
        event->material = material;
        event->effect_variant = projectile->bolt == HC_BOLT_PLASMA_CHARGED;
        for (unsigned axis = 0; axis < 3; ++axis)
            event->impact_normal[axis] = (int16_t)((int64_t)hit->normal[axis]*INT16_MAX/MATCH_NORMAL_ONE);
    }
    return status;
}

static void step_projectile_drag(HcMatchProjectile *p, int32_t range, int32_t drag_start, int32_t final_speed,
                                 uint32_t deceleration_q24, int32_t gravity, uint32_t speed,
                                 HcCollisionPoint *delta, HcCollisionPoint *next_velocity) {
    int32_t remaining = drag_start - (range - p->range_left);
    if (speed > (uint32_t)final_speed && remaining < (int32_t)speed) {
        uint32_t drag_time = remaining <= 0 ? MATCH_ONE :
            MATCH_ONE - (uint32_t)((int64_t)remaining * MATCH_ONE / speed);
        uint32_t deceleration = (uint32_t)((uint64_t)deceleration_q24 * drag_time >> 16) +
            p->deceleration_remainder;
        uint32_t step = deceleration >> 8;
        uint32_t loss = speed - (uint32_t)final_speed;
        uint32_t slowing_time = drag_time;
        if (loss < step) slowing_time = (uint32_t)((uint64_t)drag_time * loss / step);
        else loss = step;
        p->deceleration_remainder = (uint16_t)(deceleration & 255u);
        if (loss) {
            uint32_t average_loss = (uint32_t)((uint64_t)loss * (2 * drag_time - slowing_time) /
                (2 * MATCH_ONE));
            *next_velocity = scaled_direction(*delta, speed, (int32_t)(speed - loss));
            *delta = scaled_direction(*delta, speed, (int32_t)(speed - average_loss));
        }
    }
    delta->z -= gravity / 2;
    next_velocity->z -= gravity;
}

static int32_t projectile_impact_scale(int32_t initial, int32_t final, uint32_t speed) {
    if (speed <= (uint32_t)final) return 0;
    if (speed >= (uint32_t)initial) return MATCH_ONE;
    return (int32_t)((int64_t)(speed - (uint32_t)final) * MATCH_ONE / (initial - final));
}

static HcCollisionPoint steer_bolt(HcMatch *match, HcMatchProjectile *shot,
                                  const HcMatchBoltRules *rules, HcCollisionPoint velocity) {
    unsigned index = shot->guidance_slot - 1u;
    if (index >= HC_ACTORS || !match->actors[index].alive ||
        match->actors[index].generation != shot->guidance_generation) {
        shot->guidance_slot = 0;
        return velocity;
    }
    const HcMatchActor *target = &match->actors[index];
    HcCollisionPoint delta = difference(target->position, shot->position);
    delta.z += body_for(match, target).height / 2;
    uint16_t turn = rules->guidance_turn;
    if (target->kind == HC_HUMAN)
        turn = (uint16_t)scale_q16(turn, match->config.rules->plasma_aim->player_guidance);
    uint32_t speed = match_length(velocity.x, velocity.y, velocity.z);
    HcCollisionPoint from = scaled_direction(velocity, speed, MATCH_ONE);
    HcCollisionPoint steered = turn_toward(from, unit_direction(delta), turn, 0);
    if (steered.x == from.x && steered.y == from.y && steered.z == from.z) return velocity;
    return scaled_direction(steered, MATCH_ONE, (int32_t)speed);
}

static HcStatus update_projectiles(HcMatch *match, HcMatchEvents *events) {
    for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
        HcMatchProjectile *projectile = &match->projectiles[i];
        const HcMatchWeaponRules *weapon;
        const HcMatchBoltRules *bolt = NULL;
        HcCollisionPoint end, delta, next_velocity, trace_end;
        HcSweepHit world;
        uint32_t distance, best;
        int32_t radius;
        uint8_t target = HC_MATCH_NO_SLOT;
        HcStatus status;
        projectile->trace_segment = 0;
        if (!projectile->active) continue;
        weapon = &match->config.rules->weapons[projectile->weapon];
        if (projectile->bolt != HC_BOLT_NONE) {
            if (projectile->bolt >= HC_BOLT_COUNT || projectile->weapon != HC_PLASMA_PISTOL ||
                !match->config.rules->plasma_bolts) return HC_INTEGRITY;
            bolt = &match->config.rules->plasma_bolts[projectile->bolt];
        }
        radius = bolt ? bolt->radius : weapon->radius;
        delta = projectile->velocity;
        distance = match_length(delta.x, delta.y, delta.z);
        next_velocity = delta;
        if (bolt) {
            step_projectile_drag(projectile, bolt->range, bolt->drag_start, bolt->final_speed,
                                 (uint32_t)bolt->deceleration_q24, bolt->gravity, distance, &delta, &next_velocity);
            if (projectile->guidance_slot && bolt->guidance_turn && match->config.rules->plasma_aim)
                next_velocity = steer_bolt(match, projectile, bolt, next_velocity);
            distance = match_length(delta.x, delta.y, delta.z);
        } else if (weapon->direct_ready && weapon->deceleration_q24) {
            step_projectile_drag(projectile, weapon->range, weapon->drag_start, weapon->terminal_speed,
                                 (uint32_t)weapon->deceleration_q24, weapon->gravity, distance, &delta, &next_velocity);
            distance = match_length(delta.x, delta.y, delta.z);
        } else if (weapon->terminal_ready && distance > (uint32_t)weapon->terminal_speed) {
            uint32_t deceleration = (uint32_t)weapon->deceleration_q24 + projectile->deceleration_remainder;
            uint32_t step = deceleration >> 8;
            uint32_t speed = distance - (uint32_t)weapon->terminal_speed <= step ?
                (uint32_t)weapon->terminal_speed : distance - step;
            projectile->deceleration_remainder = (uint16_t)(deceleration & 255);
            next_velocity = scaled_direction(delta, distance, (int32_t)speed);
            delta = scaled_direction(delta, distance, (int32_t)((distance + speed) / 2));
            distance = match_length(delta.x, delta.y, delta.z);
        }
        if (distance > (uint32_t)projectile->range_left) {
            uint32_t fraction = (uint32_t)((uint64_t)projectile->range_left * MATCH_ONE / distance);
            delta = step_fraction(delta, fraction);
            distance = (uint32_t)projectile->range_left;
        }
        if (!point_add(projectile->position, delta, &end)) return HC_CAPACITY;
        /* Shift the sphere's feet down so its center remains the projectile
           position. Both BSP and actor sweeps use the original source axes. */
        {
            HcCollisionPoint offset = {0, 0, -radius};
            HcCollisionPoint from_feet, to_feet;
            if (!point_add(projectile->position, offset, &from_feet) ||
                !point_add(end, offset, &to_feet)) return HC_CAPACITY;
            status = hc_collision_sweep(match->config.collision, from_feet, to_feet,
                (HcSweepBody){radius, 2 * radius}, match->config.collision_scratch, &world);
        }
        if (status != HC_OK) return status;
        best = world.hit ? world.fraction : MATCH_ONE + 1;
        for (unsigned j = 0; j < HC_ACTORS; ++j) {
            HcMatchActor *actor = &match->actors[j];
            uint32_t fraction;
            if (!actor->alive || (j == projectile->owner && actor->generation == projectile->owner_generation))
                continue;
            fraction = actor_hit_fraction(projectile->position, end, actor, body_for(match, actor), radius);
            if (fraction < best) {
                best = fraction;
                target = (uint8_t)j;
            }
        }
        trace_end = end;
        if (projectile->tracer || bolt) {
            if (best <= MATCH_ONE &&
                !point_add(projectile->position, step_fraction(delta, best), &trace_end)) return HC_CAPACITY;
        }
        if (projectile->tracer) {
            projectile->trace_start = projectile->position;
            projectile->trace_segment = trace_end.x != projectile->trace_start.x ||
                trace_end.y != projectile->trace_start.y || trace_end.z != projectile->trace_start.z;
        }
        if (world.hit && target == HC_MATCH_NO_SLOT && (!radius || bolt) && match->config.contact_materials) {
            status = emit_world_impact(match, projectile, end, &world, radius, events);
            if (status != HC_OK) return status;
        }
        if (!bolt && weapon->terminal_ready && (best <= MATCH_ONE || distance >= (uint32_t)projectile->range_left)) {
            uint32_t fraction = best > MATCH_ONE ? MATCH_ONE : best;
            if (!point_add(projectile->position, step_fraction(delta, fraction ? fraction - 1 : 0),
                &projectile->position)) return HC_CAPACITY;
            status = detonate_projectile(match, projectile, weapon, events);
            if (status != HC_OK) return status;
        } else if (target != HC_MATCH_NO_SLOT) {
            HcMatchDamage damage = {weapon->damage_min, weapon->damage_max,
                weapon->flesh_modifier, weapon->shield_modifier, weapon->damage_base};
            int32_t scale = MATCH_ONE;
            if (bolt) {
                damage = bolt->impact;
                scale = projectile_impact_scale(bolt->speed, bolt->final_speed,
                    match_length(next_velocity.x, next_velocity.y, next_velocity.z));
            } else if (weapon->deceleration_q24) {
                const int32_t travel = weapon->range - projectile->range_left +
                    (int32_t)((uint64_t)distance * best / MATCH_ONE);
                const int64_t initial = weapon->velocity, terminal = weapon->terminal_speed;
                uint32_t speed = (uint32_t)initial;
                if (travel > weapon->drag_start) {
                    const int64_t loss = 2 * (int64_t)weapon->deceleration_q24 * (travel - weapon->drag_start) / 256;
                    const int64_t squared = initial * initial - loss;
                    speed = squared > terminal * terminal ? match_sqrt((uint64_t)squared) : (uint32_t)terminal;
                }
                scale = projectile_impact_scale(weapon->velocity, weapon->terminal_speed,
                    speed);
            }
            status = apply_damage(match, target, projectile->owner, projectile->weapon, HC_MATCH_NO_SLOT,
                                  damage, scale, bolt && bolt->emp, events);
            if (status != HC_OK) return status;
            projectile->active = 0;
        } else if (world.hit || !distance || distance >= (uint32_t)projectile->range_left) {
            projectile->active = 0;
        } else {
            projectile->position = end;
            projectile->range_left -= (int32_t)distance;
            if (!bolt && !(weapon->direct_ready && weapon->deceleration_q24)) {
                if (next_velocity.z < INT32_MIN + weapon->gravity) return HC_CAPACITY;
                next_velocity.z -= weapon->gravity;
            }
            projectile->velocity = next_velocity;
        }
        if ((projectile->tracer || bolt) && !projectile->active) projectile->position = trace_end;
    }
    return HC_OK;
}

enum { GRENADE_DISAPPEAR, GRENADE_DETONATE, GRENADE_REFLECT, GRENADE_PENETRATE, GRENADE_ATTACH };

static HcCollisionPoint rotate_attachment(HcCollisionPoint offset, uint16_t yaw) {
    int32_t cosine = match_cosine(yaw), sine = match_sine(yaw);
    return (HcCollisionPoint){
        (int32_t)(((int64_t)offset.x*cosine - (int64_t)offset.y*sine)/32768),
        (int32_t)(((int64_t)offset.x*sine + (int64_t)offset.y*cosine)/32768), offset.z};
}

static HcStatus grenade_blast(HcMatch *match, HcMatchGrenadeProjectile *p,
                              const HcGrenadeProjectileRule *rules, HcMatchEvents *events) {
    uint8_t target = p->state == HC_GRENADE_ATTACHED ? p->target : HC_MATCH_NO_SLOT;
    HcStatus status = grenade_event(events, HC_MATCH_GRENADE_DETONATED, p->position, p->owner,
                                    target, p->type, p->material);
    if (status == HC_OK)
        status = apply_blast(match, p->position, p->owner, HC_MATCH_NO_SLOT, p->type, &rules->blast, events);
    if (status == HC_OK && target != HC_MATCH_NO_SLOT && match->actors[target].alive &&
        rules->attached_damage.maximum)
        status = apply_damage(match, target, p->owner, HC_MATCH_NO_SLOT, p->type,
                              rules->attached_damage, MATCH_ONE, 0, events);
    if (status == HC_OK) p->state = HC_GRENADE_FREE;
    return status;
}

static HcCollisionPoint actor_contact_normal(const HcMatch *match, const HcMatchActor *actor,
                                              HcCollisionPoint position, HcCollisionPoint velocity) {
    HcSweepBody body = body_for(match, actor);
    int32_t z = position.z-actor->position.z;
    if (z < body.radius) z = body.radius;
    if (z > body.height-body.radius) z = body.height-body.radius;
    HcCollisionPoint normal = {position.x-actor->position.x, position.y-actor->position.y,
                               position.z-actor->position.z-z};
    uint32_t length = match_length(normal.x,normal.y,normal.z);
    if (!length) {
        normal = (HcCollisionPoint){-velocity.x,-velocity.y,-velocity.z};
        length = match_length(normal.x,normal.y,normal.z);
    }
    return scaled_direction(normal,length,1 << 30);
}

static unsigned grenade_response(HcMatch *match, const HcGrenadeMaterialRule *rule,
                                 int unit, int32_t into, uint32_t speed, uint8_t *variant) {
    if (!rule->alternative || (rule->units_only && !unit)) return rule->response;
    if (rule->speed_max && (into < rule->speed_min || into > rule->speed_max)) return rule->response;
    if (rule->angle_max && ((int64_t)into*MATCH_ONE < (int64_t)rule->angle_min*speed ||
                           (int64_t)into*MATCH_ONE > (int64_t)rule->angle_max*speed)) return rule->response;
    if (rule->skip && (random_word(match) >> 16) < rule->skip) return rule->response;
    *variant = 1;
    return rule->alternative;
}

static HcStatus grenade_motion(HcMatch *match, HcMatchGrenadeProjectile *p, const HcGrenadePhysics *physics,
                                const HcGrenadeProjectileRule *rules, HcMatchEvents *events) {
    uint32_t remaining = MATCH_ONE;
    for (unsigned attempt = 0; remaining && p->state == HC_GRENADE_FLIGHT && attempt < 10; ++attempt) {
        HcCollisionPoint delta = step_fraction(p->velocity, remaining), end, normal;
        HcSweepHit world;
        uint8_t target = HC_MATCH_NO_SLOT, material = HC_MATCH_NO_SLOT;
        delta.z -= scale_q16(scale_q16(rules->gravity, (int32_t)remaining), (int32_t)remaining)/2;
        if (!point_add(p->position, delta, &end)) {
            p->state = HC_GRENADE_FREE;
            return HC_OK;
        }
        HcStatus status = hc_collision_sweep(match->config.collision,p->position,end,(HcSweepBody){0,0},
                                           match->config.collision_scratch,&world);
        if (status != HC_OK) return status;
        uint32_t hit = world.hit ? world.fraction : MATCH_ONE+1;
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            const HcMatchActor *actor = &match->actors[i];
            if (!actor->alive || i == p->ignore_actor ||
                (i == p->owner && actor->generation == p->owner_generation)) continue;
            uint32_t t = actor_hit_fraction(p->position,end,actor,body_for(match,actor),0);
            if (t < hit) { hit = t; target = (uint8_t)i; }
        }
        if (hit > MATCH_ONE) {
            p->position = end;
            p->velocity.z -= scale_q16(rules->gravity,(int32_t)remaining);
            return HC_OK;
        }
        if (target != HC_MATCH_NO_SLOT) {
            const HcMatchActor *actor = &match->actors[target];
            material = actor->shields ? physics->shield_material : physics->body_material;
        } else {
            HcPointContact contact;
            status = hc_collision_point_contact(match->config.collision,p->position,end,&world,&contact);
            if (status == HC_OK)
                status = hc_collision_contact_material(match->config.contact_materials,&contact,&material);
            if (status != HC_OK && status != HC_NOT_READY && status != HC_MISSING_SOURCE) return status;
        }
        if (!point_add(p->position,step_fraction(delta,hit ? hit-1 : 0),&p->position)) return HC_CAPACITY;
        uint32_t elapsed = (uint32_t)((uint64_t)remaining*hit/MATCH_ONE);
        p->velocity.z -= scale_q16(rules->gravity,(int32_t)elapsed);
        remaining -= elapsed ? elapsed : 1;
        status = grenade_event(events,HC_MATCH_GRENADE_CONTACT,p->position,p->owner,target,p->type,material);
        if (status != HC_OK) return status;
        if (material >= HC_MATCH_MATERIAL_TYPES) {
            p->state = HC_GRENADE_FREE;
            return HC_OK;
        }
        if (target == HC_MATCH_NO_SLOT) normal = (HcCollisionPoint){world.normal[0],world.normal[1],world.normal[2]};
        else normal = actor_contact_normal(match,&match->actors[target],p->position,p->velocity);
        int32_t dot = (int32_t)(((int64_t)p->velocity.x*normal.x + (int64_t)p->velocity.y*normal.y +
                                  (int64_t)p->velocity.z*normal.z)/(1 << 30));
        const HcGrenadeMaterialRule *rule = &rules->materials[material];
        p->material = material;
        unsigned response = grenade_response(match,rule,target != HC_MATCH_NO_SLOT,-dot,
            match_length(p->velocity.x,p->velocity.y,p->velocity.z),&events->items[events->count-1].effect_variant);
        if (response == GRENADE_DISAPPEAR) {
            p->state = HC_GRENADE_FREE;
        } else if (response == GRENADE_DETONATE) {
            p->state = HC_GRENADE_REST;
            p->fuse = 0;
        } else if (response == GRENADE_PENETRATE && target != HC_MATCH_NO_SLOT) {
            p->ignore_actor = target;
        } else if (response == GRENADE_ATTACH || response == GRENADE_PENETRATE) {
            p->state = HC_GRENADE_REST;
            if (target != HC_MATCH_NO_SLOT) {
                const HcMatchActor *actor = &match->actors[target];
                HcCollisionPoint offset = {p->position.x-actor->position.x,p->position.y-actor->position.y,
                                           p->position.z-actor->position.z};
                p->attachment = rotate_attachment(offset,(uint16_t)-actor->yaw);
                p->target = target;
                p->target_generation = actor->generation;
                p->state = HC_GRENADE_ATTACHED;
                status = grenade_event(events,HC_MATCH_GRENADE_STUCK,p->position,p->owner,target,p->type,material);
                if (status != HC_OK) return status;
            }
        } else {
            HcCollisionPoint n = scaled_direction(normal,1 << 30,dot);
            p->velocity = (HcCollisionPoint){
                scale_q16(p->velocity.x-n.x,rule->tangent_keep)-scale_q16(n.x,rule->normal_keep),
                scale_q16(p->velocity.y-n.y,rule->tangent_keep)-scale_q16(n.y,rule->normal_keep),
                scale_q16(p->velocity.z-n.z,rule->tangent_keep)-scale_q16(n.z,rule->normal_keep)};
            if (match_length(p->velocity.x,p->velocity.y,p->velocity.z) < 656) {
                p->fuse_started = 1;
                if (normal.z > 322122547) p->state = HC_GRENADE_REST;
            }
        }
    }
    return HC_OK;
}

static HcStatus update_thrown_grenades(HcMatch *match, HcMatchEvents *events) {
    const HcGrenadePhysics *physics = match->config.rules->grenade_physics;
    for (unsigned i = 0; i < HC_MATCH_GRENADE_PROJECTILES; ++i) {
        HcMatchGrenadeProjectile *p = &match->thrown[i];
        if (p->state == HC_GRENADE_FREE) continue;
        const HcGrenadeProjectileRule *rules = &physics->projectiles[p->type];
        if (p->age < UINT16_MAX) ++p->age;
        if (p->state == HC_GRENADE_ATTACHED) {
            const HcMatchActor *actor = &match->actors[p->target];
            if (actor->generation != p->target_generation) p->state = HC_GRENADE_REST;
            else if (!point_add(actor->position,rotate_attachment(p->attachment,actor->yaw),&p->position))
                return HC_CAPACITY;
        }
        /* The retail first-bounce branch falls through to the stopped test. */
        if (p->fuse && (p->fuse_started || p->state != HC_GRENADE_FLIGHT || !rules->timer_mode)) --p->fuse;
        if (p->state == HC_GRENADE_FLIGHT && (p->fuse || p->age < rules->arm_ticks)) {
            HcStatus status = grenade_motion(match,p,physics,rules,events);
            if (status != HC_OK) return status;
        }
        if (p->state != HC_GRENADE_FREE && !p->fuse && p->age >= rules->arm_ticks) {
            HcStatus status = grenade_blast(match,p,rules,events);
            if (status != HC_OK) return status;
        }
    }
    return HC_OK;
}

static void settle_result(HcMatch *match) {
    if (match->config.mode == HC_GAME_CTF) {
        uint16_t red = match->team_score[0], blue = match->team_score[1];
        uint16_t best = red > blue ? red : blue;
        if (best < match->config.score_limit && match->tick < match->config.time_limit_ticks) return;
        match->phase = HC_MATCH_FINISHED;
        match->end_reason = best >= match->config.score_limit ? HC_MATCH_SCORE : HC_MATCH_TIME;
        match->winning_team = red == blue ? HC_MATCH_NO_SLOT : red > blue ? 0 : 1;
        return;
    }
    uint16_t best = 0;
    uint8_t winner = HC_MATCH_NO_SLOT;
    unsigned tied = 0;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *actor = &match->actors[i];
        if (actor->kind == HC_EMPTY) continue;
        if (winner == HC_MATCH_NO_SLOT || actor->score > best) {
            best = actor->score;
            winner = (uint8_t)i;
            tied = 0;
        } else if (actor->score == best) tied = 1;
    }
    if (best < match->config.score_limit && match->tick < match->config.time_limit_ticks) return;
    match->phase = HC_MATCH_FINISHED;
    match->end_reason = best >= match->config.score_limit ? HC_MATCH_SCORE : HC_MATCH_TIME;
    match->winner = tied ? HC_MATCH_NO_SLOT : winner;
}

static uint64_t squared_length(HcCollisionPoint p) {
    return (uint64_t)((int64_t)p.x * p.x) + (uint64_t)((int64_t)p.y * p.y) +
        (uint64_t)((int64_t)p.z * p.z);
}

static uint16_t bearing(int32_t x, int32_t y) {
    uint32_t ax = (uint32_t)match_magnitude(x), ay = (uint32_t)match_magnitude(y);
    unsigned lo = 0, hi = 16384;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if ((uint64_t)match_sine((uint16_t)mid) * ax < (uint64_t)match_cosine((uint16_t)mid) * ay)
            lo = mid + 1;
        else hi = mid;
    }
    if (x < 0) lo = 32768u - lo;
    return (uint16_t)(y < 0 ? -lo : lo);
}

static int32_t turn_delta(uint16_t target, uint16_t current) {
    uint16_t delta = (uint16_t)(target - current);
    return delta > 32767 ? (int32_t)delta - 65536 : delta;
}

static int16_t bot_axis(int32_t turn, uint16_t rate, unsigned limit) {
    int32_t axis = turn * HC_AXIS_ONE / rate;
    if (axis < -(int32_t)limit) axis = -(int32_t)limit;
    if (axis > (int32_t)limit) axis = (int32_t)limit;
    return (int16_t)axis;
}

static int bot_clear(HcMatch *match, HcCollisionPoint start, HcCollisionPoint end,
                     HcSweepBody body) {
    HcSweepHit hit;
    return hc_collision_sweep(match->config.collision, start, end, body,
        match->config.collision_scratch, &hit) == HC_OK && !hit.hit;
}

static HcCollisionPoint bot_target(const HcMatch *match, unsigned slot) {
    const HcMatchActor *actor = &match->actors[slot];
    HcCollisionPoint p = actor->position;
    p.z += body_for(match, actor).height / 2;
    return p;
}

static uint16_t bot_find_waypoint(HcMatch *match, unsigned slot, HcCollisionPoint camera) {
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchBot *bot = &match->bots[slot];
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    size_t count = match->config.spawn_count;
    unsigned start = bot->waypoint < count ? (unsigned)bot->waypoint + 1u :
        (unsigned)(actor->generation + slot);
    unsigned probes = count < 6 ? (unsigned)count : 6;
    for (unsigned step = 0; step < probes; ++step) {
        uint16_t index = (uint16_t)((start + step + bot->patrol_step) % count);
        HcCollisionPoint destination = match->config.spawns[index].position;
        HcCollisionPoint delta = difference(destination, actor->position);
        if (match_magnitude(delta.z) > (uint32_t)rules->height[0] ||
            squared_length(delta) < (uint64_t)rules->height[0] * rules->height[0])
            continue;
        destination.z += rules->eye_height[0];
        if (in_world(destination) && bot_clear(match, camera, destination, (HcSweepBody){0, 0}))
            return index;
    }
    return UINT16_MAX;
}

static uint16_t bot_open_heading(HcMatch *match, unsigned slot, uint16_t desired) {
    const HcMatchActor *actor = &match->actors[slot];
    HcSweepBody body = body_for(match, actor);
    HcCollisionPoint start;
    const int offsets[] = {0, 8192, -8192, 16384, -16384, 32768};
    const int32_t distance = 2 * body.radius;
    if (!point_add(actor->position, (HcCollisionPoint){0, 0, body.radius / 8}, &start))
        return desired;
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        uint16_t heading = (uint16_t)(desired + offsets[i]);
        HcCollisionPoint end, support;
        HcCollisionPoint step = {(int32_t)((int64_t)match_cosine(heading) * distance / 32768),
            (int32_t)((int64_t)match_sine(heading) * distance / 32768), 0};
        if (!point_add(start, step, &end) || !point_add(end, (HcCollisionPoint){0, 0, -body.radius}, &support))
            continue;
        if (bot_clear(match, start, end, body) && !bot_clear(match, end, support, body))
            return heading;
    }
    return (uint16_t)(desired + 16384u);
}

static HcCollisionPoint bot_ladder_foot(const HcMapLadder *face, int32_t radius) {
    int32_t depth = radius + MATCH_ONE / 16;
    return (HcCollisionPoint){face->x + (int32_t)((int64_t)face->normal_x * depth / 16384),
                              face->y + (int32_t)((int64_t)face->normal_y * depth / 16384),
                              face->bottom};
}

static int bot_traversal_point(const HcMatch *match, const HcMatchBot *bot, HcCollisionPoint *point) {
    if (bot->traversal_kind == BOT_TRAVERSAL_LADDER) {
        HcMapLadder face;
        if (hc_map_ladder_at(&match->config.ladders, bot->traversal, &face) != HC_OK) return 0;
        *point = bot_ladder_foot(&face, match->config.rules->biped.radius);
        return 1;
    }
    if (bot->traversal_kind == BOT_TRAVERSAL_PORTAL && bot->traversal < match->config.teleporter_count) {
        const HcMapTeleporter *link = &match->config.teleporters[bot->traversal];
        *point = (HcCollisionPoint){link->entrance[0],link->entrance[1],link->entrance[2]};
        return 1;
    }
    return 0;
}

static void bot_find_traversal(HcMatch *match, unsigned slot, HcCollisionPoint eye) {
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchConfig *config = &match->config;
    const HcMatchBipedRules *rules = &config->rules->biped;
    HcMatchBot *bot = &match->bots[slot];
    HcCollisionPoint candidate = {0};
    uint64_t distance_limit = (uint64_t)8 * MATCH_ONE * (8 * MATCH_ONE);
    uint16_t index = UINT16_MAX;
    uint8_t kind = BOT_TRAVERSAL_NONE;
    const uint16_t rejected = bot->traversal;
    const uint8_t rejected_kind = bot->traversal_kind;
    for (uint16_t i = 0; i < config->teleporter_count; ++i) {
        const HcMapTeleporter *link = &config->teleporters[i];
        HcCollisionPoint point = {link->entrance[0],link->entrance[1],link->entrance[2]};
        uint64_t distance = squared_length(difference(point, actor->position));
        if (i == actor->teleporter_lock || (i == rejected && rejected_kind == BOT_TRAVERSAL_PORTAL) ||
            match_magnitude(point.z - actor->position.z) > (uint32_t)rules->height[0] || distance >= distance_limit)
            continue;
        candidate = point;
        distance_limit = distance;
        index = i;
        kind = BOT_TRAVERSAL_PORTAL;
    }
    for (uint16_t i = 0; i < config->ladders.count; ++i) {
        HcMapLadder face;
        if ((i == rejected && rejected_kind == BOT_TRAVERSAL_LADDER) ||
            hc_map_ladder_at(&config->ladders,i,&face) != HC_OK ||
            face.top - actor->position.z < rules->height[0]) continue;
        HcCollisionPoint point = bot_ladder_foot(&face, rules->radius);
        uint64_t distance = squared_length(difference(point, actor->position));
        if (match_magnitude(point.z - actor->position.z) > (uint32_t)rules->height[0] || distance >= distance_limit)
            continue;
        candidate = point;
        distance_limit = distance;
        index = i;
        kind = BOT_TRAVERSAL_LADDER;
    }
    if (kind != BOT_TRAVERSAL_NONE) candidate.z += rules->eye_height[0];
    if (kind == BOT_TRAVERSAL_NONE || !in_world(candidate) ||
        !bot_clear(match, eye, candidate, (HcSweepBody){0,0})) {
        kind = BOT_TRAVERSAL_NONE;
        index = UINT16_MAX;
    }
    bot->traversal_kind = kind;
    bot->traversal = index;
}

static void bot_refresh(HcMatch *match, unsigned slot, HcCollisionPoint eye) {
    static const unsigned decisions_per_second[] = {3, 5, 6, 10};
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[actor->weapons[actor->active_weapon].id];
    HcMatchBot *bot = &match->bots[slot];
    uint64_t distance_limit = (uint64_t)weapon->range * weapon->range;
    unsigned rate = decisions_per_second[match->config.bot_difficulty];
    uint32_t interval = ((uint32_t)match->config.rules->tick_hz + rate - 1) / rate;
    uint16_t desired = bot->heading;
    bot->refresh_tick = match->tick > UINT32_MAX - interval ? UINT32_MAX : match->tick + interval;
    if (squared_length(difference(actor->position,bot->checkpoint)) < (uint64_t)MATCH_ONE * MATCH_ONE / 256) {
        if (bot->stalled < UINT8_MAX) ++bot->stalled;
    } else bot->stalled = 0;
    bot->checkpoint = actor->position;
    if (bot->stalled >= 3) {
        bot->waypoint = UINT16_MAX;
        ++bot->patrol_step;
    }
    bot->enemy = HC_MATCH_NO_SLOT;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        HcCollisionPoint target;
        uint64_t distance;
        if (i == slot || !match->actors[i].alive ||
            (match->config.mode == HC_GAME_CTF && match->actors[i].team == actor->team)) continue;
        target = bot_target(match, i);
        distance = squared_length(difference(target, eye));
        if (distance >= distance_limit || !bot_clear(match, eye, target, (HcSweepBody){0, 0})) continue;
        distance_limit = distance;
        bot->enemy = (uint8_t)i;
    }
    if (bot->enemy != HC_MATCH_NO_SLOT) {
        HcCollisionPoint delta = difference(bot_target(match, bot->enemy), eye);
        desired = bearing(delta.x, delta.y);
    } else {
        HcCollisionPoint target;
        if (match->config.mode == HC_GAME_CTF) {
            unsigned carrying = carried_flag(match,(uint8_t)slot);
            target = carrying < HC_CTF_TEAMS ? match->flags[actor->team].base : match->flags[actor->team ^ 1u].position;
            HcCollisionPoint delta = difference(target,actor->position);
            if (match_magnitude(delta.z) <= (uint32_t)body_for(match,actor).height) {
                target.z += match->config.rules->biped.eye_height[0];
                if (in_world(target) && bot_clear(match,eye,target,(HcSweepBody){0,0})) {
                    bot->heading = bot_open_heading(match,slot,bearing(delta.x,delta.y));
                    return;
                }
            }
        }
        if (bot->waypoint != UINT16_MAX) {
            HcCollisionPoint delta = difference(match->config.spawns[bot->waypoint].position, actor->position);
            if (squared_length(delta) < (uint64_t)body_for(match, actor).height * body_for(match, actor).height)
                bot->waypoint = bot_find_waypoint(match, slot, eye);
        } else bot->waypoint = bot_find_waypoint(match, slot, eye);
        if (bot->stalled >= 3 || (bot->waypoint == UINT16_MAX && bot->traversal_kind == BOT_TRAVERSAL_NONE))
            bot_find_traversal(match, slot, eye);
        if (bot_traversal_point(match, bot, &target)) {
            HcCollisionPoint delta = difference(target,actor->position);
            desired = bearing(delta.x, delta.y);
        } else if (bot->waypoint != UINT16_MAX) {
            HcCollisionPoint delta = difference(match->config.spawns[bot->waypoint].position, actor->position);
            desired = bearing(delta.x, delta.y);
        } else {
            ++bot->patrol_step;
            if (!actor->velocity.x && !actor->velocity.y) desired = (uint16_t)(desired + 8192);
        }
    }
    bot->heading = bot_open_heading(match, slot, desired);
}

static HcActions bot_actions(HcMatch *match, unsigned slot) {
    static const unsigned turn_limits[] = {HC_AXIS_ONE / 3, HC_AXIS_ONE / 2, HC_AXIS_ONE * 3 / 4, HC_AXIS_ONE};
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    const HcMatchWeapon *active = &actor->weapons[actor->active_weapon];
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[active->id];
    HcMatchBot *bot = &match->bots[slot];
    HcActions action = {0};
    HcCollisionPoint eye;
    uint16_t desired, pitch = 0;
    int32_t yaw_error, pitch_error, tolerance = 0;
    unsigned limit = turn_limits[match->config.bot_difficulty];
    if (actor->ladder != UINT16_MAX) {
        HcMapLadder face;
        if (hc_map_ladder_at(&match->config.ladders,actor->ladder,&face) == HC_OK) {
            uint16_t inward = bearing(-face.normal_x,-face.normal_y);
            action.look_x = bot_axis(-turn_delta(inward,actor->yaw),rules->turn_yaw,limit);
            action.move_y = HC_AXIS_ONE;
            return action;
        }
    }
    if (actor->telefrag_exit < match->config.teleporter_count) {
        const HcMapTeleporter *link = &match->config.teleporters[actor->telefrag_exit];
        int32_t x = actor->position.x - link->exit[0], y = actor->position.y - link->exit[1];
        uint16_t away = x || y ? bearing(x,y) : actor->yaw;
        uint16_t direction = (uint16_t)(bot_open_heading(match, slot, away) - actor->yaw);
        action.move_y = (int16_t)(match_cosine(direction) * HC_AXIS_ONE / 32768);
        action.move_x = (int16_t)(-match_sine(direction) * HC_AXIS_ONE / 32768);
        return action;
    }
    if (hc_match_camera(match, (uint8_t)slot, &eye) != HC_OK) return action;
    if (!bot->refresh_tick || match->tick >= bot->refresh_tick) bot_refresh(match, slot, eye);
    desired = bot->heading;
    if (bot->enemy < HC_ACTORS && match->actors[bot->enemy].alive) {
        const HcMatchActor *target = &match->actors[bot->enemy];
        HcCollisionPoint delta = difference(bot_target(match, bot->enemy), eye);
        uint32_t horizontal = match_length(delta.x, delta.y, 0);
        desired = bearing(delta.x, delta.y);
        pitch = bearing((int32_t)horizontal, delta.z);
        tolerance = (int32_t)bearing((int32_t)horizontal, body_for(match, target).radius);
        if (tolerance < 4) tolerance = 4;
    }
    yaw_error = turn_delta(desired, actor->yaw);
    pitch_error = turn_delta(pitch, (uint16_t)actor->pitch);
    action.look_x = bot_axis(-yaw_error, rules->turn_yaw, limit);
    action.look_y = bot_axis(pitch_error, rules->turn_pitch, limit);
    if (tolerance && active->loaded >= weapon->rounds_per_shot && active->fire_wait <= MATCH_ONE &&
        match_magnitude(yaw_error + (int32_t)action.look_x * rules->turn_yaw / HC_AXIS_ONE) <= (uint32_t)tolerance &&
        match_magnitude(pitch_error - (int32_t)action.look_y * rules->turn_pitch / HC_AXIS_ONE) <= (uint32_t)tolerance)
        action.pressed |= HC_ACTION_BIT(HC_FIRE);
    if (active->loaded < weapon->rounds_per_shot) {
        if (active->reserve) action.pressed |= HC_ACTION_BIT(HC_RELOAD);
        else if (actor->weapons[actor->active_weapon ^ 1u].loaded ||
                 actor->weapons[actor->active_weapon ^ 1u].reserve)
            action.pressed |= HC_ACTION_BIT(HC_SWITCH_WEAPON);
    }
    if (!tolerance || !action.pressed) {
        uint16_t yaw = (uint16_t)(actor->yaw - (int32_t)action.look_x * rules->turn_yaw / HC_AXIS_ONE);
        uint16_t direction = (uint16_t)(bot->heading - yaw);
        action.move_y = (int16_t)(match_cosine(direction) * (HC_AXIS_ONE / 2) / 32768);
        action.move_x = (int16_t)(-match_sine(direction) * (HC_AXIS_ONE / 2) / 32768);
    }
    return action;
}

HcStatus hc_match_tick_inputs(HcMatch *match, const HcMatchInput *input, HcMatchEvents *events) {
    HcMatch next;
    HcMatchInput resolved;
    HcActions resolved_actions[HC_ACTORS];
    HcMatchEvent pending_items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents pending = {pending_items, HC_MATCH_EVENT_CAPACITY, 0};
    HcStatus status;
    if (!match || !input || !input->actors || (events && events->capacity && !events->items))
        return HC_INVALID_ARGUMENT;
    if (match->phase != HC_MATCH_RUNNING) return HC_NOT_READY;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        if ((input->transition_counts[i] && !input->transitions[i]) ||
            input->transition_counts[i] > HC_INPUT_QUEUE) return HC_INVALID_ARGUMENT;
    }
    next = *match;
    ++next.tick;
    if (next.config.bots_enabled && next.config.roster.bots) {
        resolved = *input;
        memcpy(resolved_actions, input->actors, sizeof(resolved_actions));
        resolved.actors = resolved_actions;
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            if (next.actors[i].kind != HC_BOT) continue;
            resolved_actions[i] = next.actors[i].alive ? bot_actions(&next, i) : (HcActions){0};
            resolved.transition_counts[i] = 0;
        }
        input = &resolved;
    }
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        HcMatchActor *actor = &next.actors[i];
        const HcActions *actions = &input->actors[i];
        const HcMatchBipedRules *rules = &next.config.rules->biped;
        uint32_t pressed = actions->pressed;
        if (actor->kind == HC_EMPTY) continue;
        if (!actor->alive) {
            if (next.tick < actor->respawn_at) continue;
            status = respawn(&next, i, (HcActorKind)actor->kind);
            if (status == HC_NOT_READY) continue;
            if (status != HC_OK) return status;
            status = emit_event(&pending, HC_MATCH_SPAWNED, actor->position, (uint8_t)i,
                HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT);
            if (status != HC_OK) return status;
            continue;
        }
        if (actor->shield_wait) --actor->shield_wait;
        else if (actor->shields < rules->shields) {
            int64_t shields = (int64_t)actor->shields + rules->shield_recharge;
            actor->shields = shields >= rules->shields ? rules->shields : (int32_t)shields;
        }
        for (unsigned j = 0; j < input->transition_counts[i]; ++j) pressed |= input->transitions[i][j].pressed;
        status = move_actor(&next, actor, actions, pressed);
        if (status != HC_OK) return status;
    }
    if (next.config.teleporter_count) {
        uint8_t blocked = 0;
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            if (!next.actors[i].alive) continue;
            status = update_teleporter(&next, (uint8_t)i, &blocked, &pending);
            if (status != HC_OK) return status;
        }
        status = update_telefrag(&next, blocked, &pending);
        if (status != HC_OK) return status;
    }
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        if (!next.actors[i].alive) continue;
        if (next.config.mode == HC_GAME_CTF) {
            status = update_flags(&next,(uint8_t)i,&pending);
            if (status != HC_OK) return status;
            if (carried_flag(&next,(uint8_t)i) < HC_CTF_TEAMS) continue;
        }
        if (next.config.rules->pickup_radius || next.config.rules->grenade_physics) {
            status = update_grenades(&next, (uint8_t)i, input, &pending);
            if (status != HC_OK) return status;
        }
        status = update_melee(&next, (uint8_t)i, &pending);
        if (status != HC_OK) return status;
        status = update_weapons(&next, (uint8_t)i, input, &pending);
        if (status != HC_OK) return status;
    }
    status = update_projectiles(&next, &pending);
    if (status != HC_OK) return status;
    if (next.config.rules->grenade_physics && next.config.contact_materials) {
        status = update_thrown_grenades(&next,&pending);
        if (status != HC_OK) return status;
    }
    if (next.config.mode == HC_GAME_CTF) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) {
            HcMatchFlag *flag = &next.flags[team];
            if (flag->state != HC_FLAG_DROPPED ||
                next.tick - flag->dropped_at <= (uint32_t)CTF_RETURN_SECONDS * next.config.rules->tick_hz) continue;
            reset_flag(flag);
            status = flag_event(&pending,HC_MATCH_FLAG_RETURNED,flag->position,HC_MATCH_NO_SLOT,(uint8_t)team);
            if (status != HC_OK) return status;
        }
    }
    settle_result(&next);
    if (events && pending.count > events->capacity) return HC_CAPACITY;
    *match = next;
    if (events) {
        if (pending.count) memcpy(events->items, pending_items, pending.count * sizeof(*pending_items));
        events->count = pending.count;
    }
    return HC_OK;
}

HcStatus hc_match_tick(HcMatch *match, const HcActions actions[HC_ACTORS], HcMatchEvents *events) {
    HcMatchInput input = {0};
    input.actors = actions;
    return hc_match_tick_inputs(match, &input, events);
}
/* Exit: Bind authoritative tuning and engine observations; prove fixed-tick determinism, generation-safe handles, each weapon/vehicle descriptor, all seven rosters, bots/difficulties and separate empty diagnostics. */
HcStatus hc_sim_start_match(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_fixed_tick(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_move_actor(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_update_health(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_damage(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_death_respawn(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_weapon_update(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_projectile_update(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_grenade_update(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_melee(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_equipment_update(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_vehicle_update(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_bot_navigate(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_bot_decide(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_score_match(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_snapshot(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_sim_replay(HcRuntime *runtime, const HcSimRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}

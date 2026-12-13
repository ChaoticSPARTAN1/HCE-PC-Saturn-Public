#include "hc/sim.h"
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
#include "../target/saturn/weapon_impact_layer.h"
#endif
#ifdef HC_RELIEF
#include "../target/saturn/relief.h"
#endif
#include <string.h>

#if defined(__GNUC__) && defined(__sh__)
#define HC_SIM_COLD __attribute__((optimize("Os"), noinline))
#else
#define HC_SIM_COLD
#endif

enum { MATCH_ONE = 65536, MATCH_WORLD_BOUND = 1 << 28, MATCH_SLIDE_STEPS = 4,
       TELEFRAG_TICKS = 90, TELEPORT_NOTICE_ATTEMPTS = 120,
       CTF_RETURN_SECONDS = 17, CTF_RESPAWN_TICKS = 300, CTF_SUICIDE_TICKS = 150 };
enum { BOT_TRAVERSAL_NONE, BOT_TRAVERSAL_LADDER, BOT_TRAVERSAL_PORTAL };
enum { BOT_STRAFE_BIT = 1u, BOT_TRAV_AGE_SHIFT = 1u, BOT_TRAV_MAX_HALF_TICKS = 70u };

static inline int bot_strafe_dir(const HcMatchBot *bot) {
    return (bot->strafe_dir & BOT_STRAFE_BIT) != 0;
}

static inline void bot_set_strafe_dir(HcMatchBot *bot, unsigned dir) {
    bot->strafe_dir = (uint8_t)((bot->strafe_dir & ~BOT_STRAFE_BIT) | (dir & BOT_STRAFE_BIT));
}

static inline void bot_flip_strafe_dir(HcMatchBot *bot) {
    bot->strafe_dir ^= BOT_STRAFE_BIT;
}

static inline unsigned bot_trav_age(const HcMatchBot *bot) {
    return (unsigned)(bot->strafe_dir >> BOT_TRAV_AGE_SHIFT);
}

static inline void bot_set_trav_age(HcMatchBot *bot, unsigned age) {
    if (age > 127u) age = 127u;
    bot->strafe_dir = (uint8_t)((bot->strafe_dir & BOT_STRAFE_BIT) | (age << BOT_TRAV_AGE_SHIFT));
}

static inline void bot_clear_traversal(HcMatchBot *bot) {
    bot->traversal_kind = BOT_TRAVERSAL_NONE;
    bot->traversal = UINT16_MAX;
    bot_set_trav_age(bot, 0u);
}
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
    if (!value) return 0;
    if (value <= UINT32_MAX) {
        uint32_t v = (uint32_t)value, root = 0, bit = UINT32_C(1) << 30;
        while (bit > v) bit >>= 2;
        while (bit != 0) {
            if (v >= root + bit) {
                v -= root + bit;
                root = (root >> 1) + bit;
            } else {
                root >>= 1;
            }
            bit >>= 2;
        }
        return root;
    }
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

static inline unsigned sim_msb_u32(uint32_t v) {
    unsigned b = 0;
    if (v >= 0x10000u) { v >>= 16; b += 16u; }
    if (v >= 0x100u)   { v >>= 8;  b += 8u;  }
    if (v >= 0x10u)    { v >>= 4;  b += 4u;  }
    if (v >= 0x4u)     { v >>= 2;  b += 2u;  }
    if (v >= 0x2u)     { b += 1u; }
    return b;
}

/* Exact floor(p / 32767) for p < 2^46 without ___divdi3/___udivdi3. */
static inline uint64_t div_u64_32767(uint64_t p) {
    uint64_t q = (p >> 15) + (p >> 30);
    uint64_t rem = p - ((q << 15) - q);
    while (rem >= 32767u) {
        ++q;
        rem -= 32767u;
    }
    return q;
}

/* Exact floor(p / 65535) for p < 2^48 without ___divdi3/___udivdi3. */
static inline uint64_t div_u64_65535(uint64_t p) {
    uint64_t q = (p >> 16) + (p >> 32);
    uint64_t rem = p - ((q << 16) - q);
    while (rem >= 65535u) {
        ++q;
        rem -= 65535u;
    }
    return q;
}

/* Exact 64-bit unsigned division without ___udivdi3. */
#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
static uint64_t sim_udiv64(uint64_t num, uint64_t den) {
    if (!den || num < den) return 0u;
    if (num <= UINT32_MAX) return (uint32_t)num / (uint32_t)den;
    if (den <= 65535u) {
        uint32_t d = (uint32_t)den;
        uint32_t hi = (uint32_t)(num >> 32);
        uint32_t lo = (uint32_t)num;
        uint32_t qhi = hi >= d ? hi / d : 0u;
        uint32_t r = hi - qhi * d;
        uint32_t w1 = (r << 16) | (lo >> 16);
        uint32_t q1 = w1 / d;
        r = w1 - q1 * d;
        uint32_t w0 = (r << 16) | (lo & 0xFFFFu);
        uint32_t q0 = w0 / d;
        return ((uint64_t)qhi << 32) | ((uint64_t)q1 << 16) | q0;
    }
    uint32_t nhi = (uint32_t)(num >> 32);
    uint32_t dhi = (uint32_t)(den >> 32);
    unsigned nb = nhi ? 32u + sim_msb_u32(nhi) : sim_msb_u32((uint32_t)num);
    unsigned db = dhi ? 32u + sim_msb_u32(dhi) : sim_msb_u32((uint32_t)den);
    unsigned shift = nb - db;
    uint64_t q = 0u;
    uint64_t rem = num;
    uint64_t sub = den << shift;
    for (;;) {
        q <<= 1;
        if (rem >= sub) {
            rem -= sub;
            q |= 1u;
        }
        if (!shift) break;
        --shift;
        sub >>= 1;
    }
    return q;
}

static inline int64_t sim_sdiv64(int64_t num, int64_t den) {
    int neg = (num < 0) ^ (den < 0);
    uint64_t q = sim_udiv64(match_magnitude(num), match_magnitude(den));
    return neg ? -(int64_t)q : (int64_t)q;
}

static int32_t scale_q16(int32_t value, int32_t scale) {
    return (int32_t)((int64_t)value * scale / MATCH_ONE);
}

static int32_t scale_axis(int16_t axis, int32_t value) {
    if (!axis) return 0;
    if (axis == HC_AXIS_ONE) return value;
    if (axis == -HC_AXIS_ONE) return -value;
    int64_t prod = (int64_t)axis * value;
    uint64_t q = div_u64_32767(match_magnitude(prod));
    return prod < 0 ? -(int32_t)q : (int32_t)q;
}

static int32_t stance_value(const int32_t values[2], uint16_t stance) {
    if (!stance) return values[0];
    if (stance == UINT16_MAX) return values[1];
    int64_t prod = ((int64_t)values[1] - values[0]) * stance;
    uint64_t q = div_u64_65535(match_magnitude(prod));
    return values[0] + (prod < 0 ? -(int32_t)q : (int32_t)q);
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
    if (magnitude >= 0 && length == (uint32_t)magnitude) return direction;
    if (length == MATCH_ONE)
        return (HcCollisionPoint){scale_q16(direction.x, magnitude),
            scale_q16(direction.y, magnitude), scale_q16(direction.z, magnitude)};
    if (length == (1u << 30))
        return (HcCollisionPoint){
            (int32_t)((int64_t)direction.x * magnitude / MATCH_NORMAL_ONE),
            (int32_t)((int64_t)direction.y * magnitude / MATCH_NORMAL_ONE),
            (int32_t)((int64_t)direction.z * magnitude / MATCH_NORMAL_ONE)};
    return (HcCollisionPoint){
        (int32_t)sim_sdiv64((int64_t)direction.x * magnitude, (int64_t)length),
        (int32_t)sim_sdiv64((int64_t)direction.y * magnitude, (int64_t)length),
        (int32_t)sim_sdiv64((int64_t)direction.z * magnitude, (int64_t)length)};
}

static HcSweepBody body_for(const HcMatch *match, const HcMatchActor *actor) {
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    return (HcSweepBody){rules->radius, stance_value(rules->height, actor->stance)};
}

enum { MATCH_FIRE_RATE_ONE = 1 << 24 };

static int valid_damage(const HcMatchDamage *damage) {
    return damage->base >= 0 && damage->minimum >= 0 && damage->maximum >= damage->minimum &&
        damage->base <= damage->maximum && damage->maximum <= MATCH_WORLD_BOUND / 8 &&
        damage->flesh_modifier >= 0 && damage->flesh_modifier <= 16 * MATCH_ONE &&
        damage->shield_modifier >= 0 && damage->shield_modifier <= 16 * MATCH_ONE;
}

static int valid_blast(const HcMatchBlast *blast) {
    return valid_damage(&blast->damage) && blast->inner >= 0 && blast->outer > blast->inner &&
        blast->outer <= 16 * MATCH_ONE && blast->core >= 0 && blast->core <= blast->outer &&
        blast->impulse >= 0 && blast->impulse <= MATCH_ONE;
}

static int valid_aim(const HcMatchWeaponAim *aim) {
    return aim->autoaim_range > 0 && aim->autoaim_range <= MATCH_WORLD_BOUND &&
        aim->magnetism_range > 0 && aim->magnetism_range <= MATCH_WORLD_BOUND &&
        aim->target_width >= 0 && aim->target_width <= MATCH_ONE &&
        aim->player_guidance >= 0 && aim->player_guidance <= MATCH_ONE &&
        aim->autoaim_turn > 0 && aim->autoaim_turn <= 16384 &&
        aim->magnetism_turn > 0 && aim->magnetism_turn <= 16384 &&
        aim->deviation_turn <= 16384;
}

static int valid_thermal(const HcMatchWeaponThermal *rules) {
    return rules->overheat <= MATCH_FIRE_RATE_ONE && rules->recovery <= rules->overheat &&
        rules->cooling <= MATCH_FIRE_RATE_ONE && rules->age_cooling_penalty <= MATCH_FIRE_RATE_ONE &&
        rules->shot_heat <= MATCH_FIRE_RATE_ONE && rules->shot_age <= MATCH_FIRE_RATE_ONE &&
        (!rules->shot_heat || (rules->cooling && rules->recovery));
}

static int valid_bolt(const HcMatchBoltRules *bolt) {
    return bolt->final_speed > 0 && bolt->speed > bolt->final_speed &&
        bolt->speed <= MATCH_WORLD_BOUND / 8 && bolt->range <= MATCH_WORLD_BOUND &&
        bolt->drag_start >= 0 && bolt->drag_start < bolt->range && bolt->deceleration_q24 > 0 &&
        bolt->gravity >= 0 && bolt->gravity <= MATCH_ONE && bolt->radius >= 0 &&
        bolt->radius <= 16 * MATCH_ONE && bolt->emp <= 1 && bolt->guidance_turn <= 16384 &&
        valid_damage(&bolt->impact);
}

static HcMatchVariant resolved_variant(const HcMatchConfig *config) {
    if (config->variant != HC_MODE_DEFAULT) return (HcMatchVariant)config->variant;
    return config->mode == HC_GAME_CTF ? HC_MODE_CTF : HC_MODE_SLAYER;
}

static int is_team_variant(HcMatchVariant variant) {
    return variant == HC_MODE_CTF || variant == HC_MODE_TEAM_SLAYER;
}

static int plasma_pistol_active(const HcMatchConfig *config) {
    const HcMatchRules *rules = config->rules;
    if (!rules->plasma_bolts || !rules->plasma_trigger || !rules->weapon_thermal ||
        !rules->weapon_thermal[HC_PLASMA_PISTOL].overheat ||
        !rules->weapon_thermal[HC_PLASMA_PISTOL].cooling ||
        !rules->weapon_thermal[HC_PLASMA_PISTOL].recovery) return 0;
    return config->plasma_preview || rules->plasma_aim != NULL;
}

static int valid_weapon(const HcMatchRules *rules, unsigned id) {
    const HcMatchWeaponRules *weapon = &rules->weapons[id];
    int has_mode = weapon->direct_ready || weapon->terminal_ready || weapon->plasma_rifle_ready ||
                   weapon->needle_ready || weapon->fuel_rod_ready || weapon->burn_ready;
    int battery = weapon->ammo_kind == HC_WEAP_AMMO_BATTERY;
    int has_ramp = weapon->interval_min_q16 || weapon->interval_max_q16;
    if (!has_mode || weapon->ammo_kind > HC_WEAP_AMMO_BATTERY) return 0;
    if (battery) {
        if (!rules->weapon_thermal || !valid_thermal(&rules->weapon_thermal[id]) ||
            !rules->weapon_thermal[id].overheat || !rules->weapon_thermal[id].cooling ||
            !rules->weapon_thermal[id].recovery) return 0;
    } else {
        if (!weapon->magazine || !weapon->rounds_per_shot || weapon->rounds_per_shot > weapon->magazine ||
            !weapon->rounds_reloaded || weapon->initial_ammo < weapon->rounds_per_shot ||
            (uint32_t)weapon->initial_ammo > (uint32_t)weapon->magazine + weapon->reserve_maximum)
            return 0;
    }
    if (has_ramp) {
        if (weapon->interval_min_q16 < MATCH_ONE || weapon->interval_max_q16 < weapon->interval_min_q16)
            return 0;
    } else if (weapon->interval_q16 < MATCH_ONE) {
        return 0;
    }
    if (weapon->zoom_levels && (weapon->zoom_levels > 4 || weapon->zoom_min_q8 < 256 ||
        weapon->zoom_max_q8 < weapon->zoom_min_q8)) return 0;
    if (weapon->plasma_rifle_ready && !battery) return 0;
    if (weapon->needle_ready && !rules->needler) return 0;
    if (weapon->burn_ready && (!rules->flamethrower_burn || !weapon->projectile_lifetime_ticks)) return 0;
    if (weapon->fuel_rod_ready && (weapon->blast_inner < 0 || weapon->blast_outer <= weapon->blast_inner ||
        weapon->blast_outer > 16 * MATCH_ONE || weapon->blast_core < 0 ||
        weapon->blast_core > weapon->blast_outer || weapon->blast_impulse < 0 ||
        weapon->blast_impulse > MATCH_ONE)) return 0;
    return weapon->pellets > 0 && weapon->pellets <= HC_MATCH_PROJECTILES &&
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
        (!weapon->terminal_ready || weapon->fuel_rod_ready || (!weapon->direct_ready && weapon->terminal_speed > 0 &&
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
    if (id == HC_PLASMA_PISTOL && plasma_pistol_active(config)) return 1;
    return valid_weapon(config->rules, id);
}

static HcMatchWeapon load_weapon(const HcMatchRules *rules, uint8_t id) {
    HcMatchWeapon result = {0};
    result.id = id;
    if (id != HC_MATCH_NO_SLOT) {
        const HcMatchWeaponRules *weapon = &rules->weapons[id];
        if (weapon->ammo_kind != HC_WEAP_AMMO_BATTERY) {
            result.loaded = weapon->initial_ammo < weapon->magazine ? weapon->initial_ammo : weapon->magazine;
            result.reserve = weapon->initial_ammo - result.loaded;
        }
    }
    return result;
}

static void clear_actor_needles(HcMatch *match, uint8_t slot) {
    for (unsigned i = 0; i < HC_MATCH_EMBEDDED_NEEDLES; ++i) {
        if (match->needles[i].active && match->needles[i].target == slot)
            match->needles[i].active = 0;
    }
    match->actors[slot].embedded_needles = 0;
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

/* ScenarioSpawnType is shared by starting locations and equipment. */
static int scenario_type(const int16_t types[4], HcMatchVariant variant) {
    enum { SLAYER = 2, ODDBALL = 3, KING = 4, EXCEPT_CTF = 13, EXCEPT_RACE_CTF = 14 };
    const int wanted = variant == HC_MODE_CTF ? HC_MAP_SPAWN_TYPE_CTF :
        variant == HC_MODE_KOTH ? KING : variant == HC_MODE_ODDBALL ? ODDBALL : SLAYER;
    for (unsigned i = 0; i < 4; ++i)
        if (types[i] == wanted || types[i] == HC_MAP_SPAWN_TYPE_ALL_GAMES ||
            (variant != HC_MODE_CTF && (types[i] == EXCEPT_CTF || types[i] == EXCEPT_RACE_CTF))) return 1;
    return 0;
}

static HcStatus respawn(HcMatch *match, unsigned slot, HcActorKind kind) {
    HcMatchActor *actor = &match->actors[slot];
    const HcMatchConfig *config = &match->config;
    const HcMatchBipedRules *rules = &config->rules->biped;
    HcMatchVariant variant = resolved_variant(config);
    const int scenario_spawns = config->source_spawns.count &&
        (variant == HC_MODE_CTF || variant == HC_MODE_KOTH || variant == HC_MODE_ODDBALL);
    size_t count = scenario_spawns ? config->source_spawns.count : config->spawn_count;
    size_t first = ((size_t)slot + actor->generation) % count;
    actor->team = is_team_variant(variant) ? (uint8_t)(slot % HC_CTF_TEAMS) : HC_MATCH_NO_SLOT;
    for (size_t i = 0; i < count; ++i) {
        size_t index = (first + i) % count;
        HcMatchSpawn source;
        const HcMatchSpawn *spawn;
        if (scenario_spawns) {
            HcMapSpawn row;
            HcStatus status = hc_map_spawn_at(&config->source_spawns,(uint32_t)index,&row);
            if (status != HC_OK) return status;
            if (row.bsp > 0 || !scenario_type(row.types, variant)) continue;
            source = (HcMatchSpawn){{row.position[0],row.position[1],row.position[2]},row.source_index,row.yaw};
            if (!in_world(source.position)) return HC_INTEGRITY;
            if (variant == HC_MODE_CTF) {
                if (row.team != actor->team) continue;
                const int32_t *base = config->ctf_bases[actor->team].position;
                const int32_t *other = config->ctf_bases[actor->team ^ 1u].position;
                int64_t a = 0, b = 0;
                for (unsigned axis = 0; axis < 3; ++axis) {
                    int64_t own = (int64_t)row.position[axis] - base[axis], enemy = (int64_t)row.position[axis] - other[axis];
                    a += own * own;
                    b += enemy * enemy;
                }
                if (a > b) continue;
            }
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
        actor->zoom_level = 0;
        actor->stun_wait = 0;
        actor->burn_ticks = 0;
        actor->burn_interval_wait = 0;
        actor->burn_attacker = HC_MATCH_NO_SLOT;
        actor->burn_attacker_generation = 0;
        actor->overshield_ticks = 0;
        actor->camo_ticks = 0;
        actor->hill_ticks = 0;
        clear_actor_needles(match, (uint8_t)slot);
        for (unsigned i = 0; i < HC_GRENADES; ++i)
            actor->grenades[i] = config->rules->grenades[i].initial;
        actor->selected_grenade = actor->grenades[HC_FRAG] || !actor->grenades[HC_PLASMA_GRENADE] ? HC_FRAG : HC_PLASMA_GRENADE;
        actor->throw_frame = 0;
        actor->throw_type = 0;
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

static int pickup_matches_variant(const HcMapPickup *pickup, HcMatchVariant variant) {
    if (pickup->selector_flags & HC_MAP_PICKUP_SLAYER) {
        if (variant == HC_MODE_SLAYER || variant == HC_MODE_TEAM_SLAYER || variant == HC_MODE_DEFAULT ||
            !(pickup->types[0] || pickup->types[1] || pickup->types[2] || pickup->types[3])) return 1;
    }
    return scenario_type(pickup->types, variant);
}

/* Pure-integer IEEE-754 positive float ratio w1 / (w0 + w1) scaled to Q0.8 (1..255). */
static uint8_t f32_alt_weight_q8(uint32_t w0, uint32_t w1) {
    if (!w0 || !w1 || w0 == w1) return 128u;
    uint32_t e0 = (w0 >> 23) & 0xFFu;
    uint32_t e1 = (w1 >> 23) & 0xFFu;
    uint32_t m0 = (w0 & 0x7FFFFFu) | (e0 ? 0x800000u : 0u);
    uint32_t m1 = (w1 & 0x7FFFFFu) | (e1 ? 0x800000u : 0u);
    uint32_t emax = e0 > e1 ? e0 : e1;
    if (e0 < emax) m0 = (emax - e0 >= 24u) ? 0u : (m0 >> (emax - e0));
    if (e1 < emax) m1 = (emax - e1 >= 24u) ? 0u : (m1 >> (emax - e1));
    uint32_t s0 = m0 >> 8;
    uint32_t s1 = m1 >> 8;
    uint32_t sum = s0 + s1;
    if (!sum) return 128u;
    uint32_t q = (s1 * 256u + sum / 2u) / sum;
    if (q < 1u) q = 1u;
    if (q > 255u) q = 255u;
    return (uint8_t)q;
}

static void resolve_pickup_item(const HcMatchRules *rules, const HcMapItem *item,
                                uint8_t *kind, uint8_t *weapon) {
    *kind = HC_MATCH_NO_SLOT;
    *weapon = HC_MATCH_NO_SLOT;
    if (item->tag_class == UINT32_C(0x77656170)) {
        for (unsigned w = 0; w < HC_WEAPONS; ++w) {
            if (rules->weapons[w].weapon_datum && rules->weapons[w].weapon_datum == item->datum) {
                *kind = HC_PICKUP_WEAPON;
                *weapon = (uint8_t)w;
                return;
            }
        }
    } else if (item->tag_class == UINT32_C(0x65716970) && rules->powerups) {
        if (rules->powerups->health_datum && item->datum == rules->powerups->health_datum)
            *kind = HC_PICKUP_HEALTH;
        else if (rules->powerups->overshield_datum && item->datum == rules->powerups->overshield_datum)
            *kind = HC_PICKUP_OVERSHIELD;
        else if (rules->powerups->camo_datum && item->datum == rules->powerups->camo_datum)
            *kind = HC_PICKUP_CAMO;
    }
}

HC_SIM_COLD HcStatus hc_match_prepare_grenade_sites_for_variant(const HcMapPickupTable *table, const HcMatchRules *rules,
                                                    HcMatchVariant variant, HcMatchGrenadeSite *sites,
                                                    size_t capacity, size_t *count) {
    size_t used = 0;
    if (!table || !rules || !sites || !count || !rules->tick_hz || (unsigned)variant >= HC_MODE_COUNT)
        return HC_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < table->count; ++i) {
        HcMapPickup pickup;
        HcStatus status = hc_map_pickup_at(table, i, &pickup);
        if (status != HC_OK) return status;
        if (!pickup_matches_variant(&pickup, variant) || pickup.items != 1) continue;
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
                (uint32_t)seconds * rules->tick_hz, (uint16_t)pickup.source_index, (uint8_t)type,
                (uint8_t)((pickup.flags & 1u) != 0u)
            };
        }
    }
    *count = used;
    return HC_OK;
}

HcStatus hc_match_prepare_grenade_sites(const HcMapPickupTable *table, const HcMatchRules *rules,
                                      HcMatchGrenadeSite *sites, size_t capacity, size_t *count) {
    return hc_match_prepare_grenade_sites_for_variant(table, rules, HC_MODE_SLAYER, sites, capacity, count);
}

HC_SIM_COLD HcStatus hc_match_prepare_weapon_sites_for_variant(const HcMapPickupTable *table, const HcMatchRules *rules,
                                                   HcMatchVariant variant, HcMatchWeaponSite *sites,
                                                   size_t capacity, size_t *count) {
    size_t used = 0;
    if (!table || !rules || !sites || !count || !rules->tick_hz || (unsigned)variant >= HC_MODE_COUNT)
        return HC_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < table->count; ++i) {
        HcMapPickup pickup;
        HcMapItem item;
        HcStatus status = hc_map_pickup_at(table, i, &pickup);
        uint8_t kind = HC_MATCH_NO_SLOT, weapon = HC_MATCH_NO_SLOT;
        uint8_t alt_kind = HC_MATCH_NO_SLOT, alt_weapon = HC_MATCH_NO_SLOT;
        uint32_t primary_weight = 0, alt_weight = 0;
        if (status != HC_OK) return status;
        if (!pickup_matches_variant(&pickup, variant) || !pickup.items) continue;
        for (uint32_t j = 0; j < pickup.items; ++j) {
            uint8_t k, w;
            status = hc_map_item_at(table, pickup.first_item + j, &item);
            if (status != HC_OK) return status;
            resolve_pickup_item(rules, &item, &k, &w);
            if (k == HC_MATCH_NO_SLOT) continue;
            if (kind == HC_MATCH_NO_SLOT) {
                kind = k;
                weapon = w;
                primary_weight = item.weight_f32;
            } else if (alt_kind == HC_MATCH_NO_SLOT && (k != kind || w != weapon) && item.weight_f32) {
                alt_kind = k;
                alt_weapon = w;
                alt_weight = item.weight_f32;
            }
        }
        if (kind == HC_MATCH_NO_SLOT) continue;
        if (used == capacity || pickup.source_index > UINT16_MAX) return HC_CAPACITY;
        int seconds = pickup.spawn_time ? pickup.spawn_time : pickup.collection_spawn_time;
        if (seconds < 0 || !primary_weight) return HC_INTEGRITY;
        if (!seconds) seconds = 30;
        uint8_t has_alt = (uint8_t)(alt_kind != HC_MATCH_NO_SLOT);
        uint8_t site_flags = (uint8_t)(has_alt | ((pickup.flags & 1u) ? HC_SITE_FLAG_LEVITATE : 0u));
        sites[used++] = (HcMatchWeaponSite){
            {pickup.position[0], pickup.position[1], pickup.position[2]},
            (uint32_t)seconds * rules->tick_hz, (uint16_t)pickup.source_index, kind, weapon,
            has_alt ? alt_kind : 0, has_alt ? alt_weapon : 0,
            has_alt ? f32_alt_weight_q8(primary_weight, alt_weight) : 0, site_flags
        };
    }
    *count = used;
    return HC_OK;
}

HcStatus hc_match_prepare_weapon_sites(const HcMapPickupTable *table, const HcMatchRules *rules,
                                       HcMatchWeaponSite *sites, size_t capacity, size_t *count) {
    return hc_match_prepare_weapon_sites_for_variant(table, rules, HC_MODE_SLAYER, sites, capacity, count);
}

static HC_SIM_COLD HcStatus snap_point_to_floor(const HcCollisionWireView *collision, HcSweepScratch *scratch,
                                                HcCollisionPoint *pos, int32_t up_margin, int32_t down_range) {
    HcCollisionPoint top, bot;
    HcSweepHit hit;
    HcStatus status;
    if (!point_add(*pos, (HcCollisionPoint){0, 0, up_margin}, &top) ||
        !point_add(*pos, (HcCollisionPoint){0, 0, -down_range}, &bot))
        return HC_OK;
    status = hc_collision_sweep(collision, top, bot, (HcSweepBody){0, 0}, scratch, &hit);
    if (status != HC_OK) return status;
    if (hit.hit && hit.fraction > 0u) {
        const uint64_t span = (uint64_t)(uint32_t)up_margin + (uint64_t)(uint32_t)down_range;
        const uint32_t frac = hit.fraction - 1u;
        pos->z = top.z - (int32_t)((span * frac) >> 16);
    }
    return HC_OK;
}

HC_SIM_COLD HcStatus hc_match_snap_pickups_to_floor(const HcCollisionWireView *collision,
                                                    HcSweepScratch *scratch,
                                                    HcMatchWeaponSite *weapons, size_t weapon_count,
                                                    HcMatchGrenadeSite *grenades, size_t grenade_count) {
    if (!collision || !scratch || (weapon_count && !weapons) || (grenade_count && !grenades))
        return HC_INVALID_ARGUMENT;
    for (size_t i = 0; i < weapon_count; ++i) {
        if (weapons[i].has_alt & HC_SITE_FLAG_LEVITATE) continue;
        HcStatus status = snap_point_to_floor(collision, scratch, &weapons[i].position, 3277, 131072);
        if (status != HC_OK) return status;
    }
    for (size_t i = 0; i < grenade_count; ++i) {
        if (grenades[i].levitate) continue;
        HcStatus status = snap_point_to_floor(collision, scratch, &grenades[i].position, 3277, 131072);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

void hc_match_weapon_site_current(const HcMatch *match, size_t index, uint8_t *kind, uint8_t *weapon) {
    if (!match || index >= match->config.weapon_site_count) {
        if (kind) *kind = HC_MATCH_NO_SLOT;
        if (weapon) *weapon = HC_MATCH_NO_SLOT;
        return;
    }
    const HcMatchWeaponSite *site = &match->config.weapon_sites[index];
    const int use_alt = (site->has_alt & HC_SITE_FLAG_HAS_ALT) &&
        ((match->weapon_site_alt[index >> 3] & (uint8_t)(1u << (index & 7u))) != 0);
    if (kind) *kind = use_alt ? site->alt_kind : site->kind;
    if (weapon) *weapon = use_alt ? site->alt_weapon : site->weapon;
}

static int64_t hill_turn(HcCollisionPoint a, HcCollisionPoint b, HcCollisionPoint p) {
    return (int64_t)(b.x - a.x) * (p.y - a.y) - (int64_t)(b.y - a.y) * (p.x - a.x);
}

/* The scenario stores unordered hill flags. Wrap the primary set once
   during loading, retaining only its counterclockwise boundary in map RAM. */
HC_SIM_COLD HcStatus hc_match_read_objectives(const HcMapTable *flags,
        HcCollisionPoint hill[HC_MATCH_HILL_LIMIT], HcMatchObjectives *out) {
    enum { BALL_SPAWN = 2, HILL_FLAG = 8 };
    HcCollisionPoint points[HC_MATCH_HILL_LIMIT];
    HcMatchObjectives result = {0};
    unsigned n = 0, start = 0;
    int64_t x = 0, y = 0, z = 0;
    if (!flags || !hill || !out) return HC_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < flags->count; ++i) {
        HcMapFlag row;
        HcStatus status = hc_map_flag_at(flags, i, &row);
        if (status != HC_OK) return status;
        if (row.usage_id || (row.type != BALL_SPAWN && row.type != HILL_FLAG)) continue;
        HcCollisionPoint p = {row.position[0], row.position[1], row.position[2]};
        if (!in_world(p)) return HC_INTEGRITY;
        if (row.type == BALL_SPAWN) {
            if (!result.has_ball) result.ball = p;
            result.has_ball = 1;
            continue;
        }
        if (n == HC_MATCH_HILL_LIMIT) return HC_CAPACITY;
        if (!n || p.z < result.low_z) result.low_z = p.z;
        if (!n || p.z > result.high_z) result.high_z = p.z;
        if (!n || p.x < points[start].x || (p.x == points[start].x && p.y < points[start].y)) start = n;
        x += p.x;
        y += p.y;
        z += p.z;
        points[n++] = p;
    }
    if (n >= 3) {
        result.center = (HcCollisionPoint){(int32_t)sim_sdiv64(x, n), (int32_t)sim_sdiv64(y, n),
                                           (int32_t)sim_sdiv64(z, n)};
        unsigned at = start;
        do {
            if (result.count == n) return HC_INTEGRITY;
            hill[result.count++] = points[at];
            unsigned next = at;
            for (unsigned j = 0; j < n; ++j) {
                int64_t side = hill_turn(points[at], points[next], points[j]);
                if (side < 0 || (!side &&
                    (match_magnitude(points[j].x - points[at].x) > match_magnitude(points[next].x - points[at].x) ||
                     match_magnitude(points[j].y - points[at].y) > match_magnitude(points[next].y - points[at].y))))
                    next = j;
            }
            at = next;
        } while (at != start);
        if (result.count >= 3) result.vertices = hill;
        else result.count = 0;
    }
    *out = result;
    return HC_OK;
}

static int floor_height_at(const HcMatch *, int32_t, int32_t, int32_t, int32_t, int32_t *);

HC_SIM_COLD HcStatus hc_match_begin(HcMatch *match, const HcMatchConfig *config) {
    HcRosterLayout layout;
#ifndef __sh__
    HcMatch next = {0};
    HcMatch *m = &next;
#else
    HcMatch *m = match;
#endif
    HcMatchVariant variant;
    HcStatus status;
    if (!match || !config || !config->rules || !config->spawns || !config->spawn_count ||
        config->spawn_count > UINT16_MAX || !config->collision || !config->collision_scratch ||
        (unsigned)config->mode > HC_GAME_CTF || config->variant >= HC_MODE_COUNT ||
        (config->mode == HC_GAME_CTF && (config->roster.humans + config->roster.bots < 2 ||
            !config->ctf_bases || !config->source_spawns.records || !config->source_spawns.count ||
            config->source_spawns.count > UINT16_MAX || config->source_spawns.stride != HC_MAP_SPAWN_BYTES ||
            config->time_limit_ticks > UINT32_MAX - CTF_RESPAWN_TICKS - CTF_SUICIDE_TICKS)) ||
        config->teleporter_count >= UINT16_MAX || (config->teleporter_count && !config->teleporters) ||
        config->classic_ladders > 1 || config->ladders.count > HC_MAP_LADDER_LIMIT ||
        (config->ladders.count && (!config->ladders.records || config->ladders.stride != HC_MAP_LADDER_BYTES)) ||
        config->grenade_site_count > HC_MATCH_GRENADE_SITES || (config->grenade_site_count && !config->grenade_sites) ||
        config->weapon_site_count > HC_MATCH_WEAPON_SITES || (config->weapon_site_count && !config->weapon_sites) ||
        config->hill_radius < 0 || config->hill_radius > MATCH_WORLD_BOUND ||
        (config->source_spawns.count && (!config->source_spawns.records ||
            config->source_spawns.stride != HC_MAP_SPAWN_BYTES || config->source_spawns.count > UINT16_MAX)) ||
        config->has_min_walkable_z > 1 || config->has_void_kill_z > 1 || config->void_ledge_guard > 1 ||
        (config->has_min_walkable_z && match_magnitude(config->min_walkable_z) > MATCH_WORLD_BOUND) ||
        (config->has_void_kill_z && match_magnitude(config->void_kill_z) > MATCH_WORLD_BOUND) ||
        config->weapon_primary >= HC_WEAPONS || config->weapon_secondary < -1 ||
        config->weapon_secondary >= HC_WEAPONS || config->weapon_secondary == config->weapon_primary ||
        !config->time_limit_ticks || !config->score_limit || config->pistol_auto > 1 ||
        config->suicide_penalty > 1 || config->bots_enabled > 1 || config->bot_difficulty >= HC_SKILL_COUNT ||
        config->plasma_preview > 1 || config->test_weapon_mask >= (1u<<HC_WEAPONS) ||
        !config->rules->tick_hz || !config->rules->respawn_ticks ||
        config->time_limit_ticks > UINT32_MAX - config->rules->respawn_ticks - config->rules->suicide_penalty_ticks)
        return HC_INVALID_ARGUMENT;
    variant = resolved_variant(config);
    if (variant == HC_MODE_CTF || variant == HC_MODE_ODDBALL) {
        if (!config->rules->objective_melee || !config->rules->pickup_radius) return HC_MISSING_SOURCE;
        const HcMatchObjectiveMelee *bash = &config->rules->objective_melee[variant == HC_MODE_ODDBALL];
        if (!bash->melee_ticks || bash->melee_key >= bash->melee_ticks ||
            !valid_damage(&bash->melee_damage)) return HC_INTEGRITY;
    }
    if (is_team_variant(variant) && config->roster.humans + config->roster.bots < 2)
        return HC_INVALID_ARGUMENT;
    if (variant == HC_MODE_CTF && (!config->ctf_bases ||
        config->time_limit_ticks > UINT32_MAX - CTF_RESPAWN_TICKS - CTF_SUICIDE_TICKS))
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
    if (config->rules->plasma_aim && !valid_aim(config->rules->plasma_aim)) return HC_INTEGRITY;
    if (config->rules->needler_aim && !valid_aim(config->rules->needler_aim)) return HC_INTEGRITY;
    if (config->rules->needler) {
        const HcMatchNeedleRules *n = config->rules->needler;
        if (!n->fuse_ticks || !n->supercombine_count || n->guidance_turn > 16384 ||
            !valid_damage(&n->attached_damage) || !valid_blast(&n->supercombine_blast))
            return HC_INTEGRITY;
    }
    if (config->rules->plasma_stun) {
        const HcMatchStunRules *s = config->rules->plasma_stun;
        if (!s->stun_ticks || s->turn_scale_q16 < 0 || s->turn_scale_q16 > MATCH_ONE ||
            s->move_scale_q16 < 0 || s->move_scale_q16 > MATCH_ONE)
            return HC_INTEGRITY;
    }
    if (config->rules->flamethrower_burn) {
        const HcMatchBurnRules *b = config->rules->flamethrower_burn;
        if (!b->duration_ticks || !b->tick_interval || b->radius < 0 || b->radius > 16 * MATCH_ONE ||
            !valid_damage(&b->tick_damage))
            return HC_INTEGRITY;
    }
    if (config->rules->powerups) {
        const HcMatchPowerupRules *p = config->rules->powerups;
        if (p->overshield_amount < 0 || p->overshield_amount > MATCH_WORLD_BOUND ||
            p->health_pack_amount < 0 || p->health_pack_amount > MATCH_WORLD_BOUND)
            return HC_INTEGRITY;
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
        ((config->grenade_site_count || config->weapon_site_count) && !config->rules->pickup_radius))
        return HC_INTEGRITY;
    for (unsigned type = 0; type < HC_GRENADES; ++type) {
        const HcMatchGrenadeRules *grenade = &config->rules->grenades[type];
        if (grenade->initial > grenade->maximum || grenade->radius < 0 || grenade->radius > 16 * MATCH_ONE)
            return HC_INTEGRITY;
    }
    for (size_t i = 0; i < config->grenade_site_count; ++i) {
        const HcMatchGrenadeSite *site = &config->grenade_sites[i];
        if (site->grenade >= HC_GRENADES || !config->rules->grenades[site->grenade].maximum ||
            !site->respawn_period || !in_world(site->position) || site->levitate > 1) return HC_INTEGRITY;
    }
    for (size_t i = 0; i < config->weapon_site_count; ++i) {
        const HcMatchWeaponSite *site = &config->weapon_sites[i];
        if (site->kind > HC_PICKUP_CAMO || !site->respawn_period || !in_world(site->position) ||
            (site->has_alt & ~(HC_SITE_FLAG_HAS_ALT | HC_SITE_FLAG_LEVITATE)))
            return HC_INTEGRITY;
        if (site->kind == HC_PICKUP_WEAPON &&
            (site->weapon >= HC_WEAPONS || !weapon_available(config, site->weapon)))
            return HC_INTEGRITY;
        if (site->kind != HC_PICKUP_WEAPON && !config->rules->powerups)
            return HC_MISSING_SOURCE;
        if (site->has_alt & HC_SITE_FLAG_HAS_ALT) {
            if (site->alt_kind > HC_PICKUP_CAMO) return HC_INTEGRITY;
            if (site->alt_kind == HC_PICKUP_WEAPON &&
                (site->alt_weapon >= HC_WEAPONS || !weapon_available(config, site->alt_weapon)))
                return HC_INTEGRITY;
            if (site->alt_kind != HC_PICKUP_WEAPON && !config->rules->powerups)
                return HC_MISSING_SOURCE;
        }
    }
    if (variant == HC_MODE_CTF) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) {
            const HcMapFlag *row = &config->ctf_bases[team];
            HcCollisionPoint base = {row->position[0],row->position[1],row->position[2]};
            if (row->usage_id != (int16_t)team || row->type != HC_MAP_FLAG_CTF || !in_world(base)) return HC_INTEGRITY;
        }
    } else if (variant == HC_MODE_ODDBALL) {
        if (!config->objectives || !config->objectives->has_ball)
            return HC_MISSING_SOURCE;
        if (!in_world(config->objectives->ball)) return HC_INTEGRITY;
    } else if (variant == HC_MODE_KOTH) {
        const HcMatchObjectives *o = config->objectives;
        if (!o && !config->hill_radius) return HC_MISSING_SOURCE;
        if (o && (!o->vertices || o->count < 3 || o->count > HC_MATCH_HILL_LIMIT)) return HC_MISSING_SOURCE;
        if (o) {
            if (!in_world(o->center) || o->low_z > o->high_z) return HC_INTEGRITY;
            for (unsigned i = 0; i < o->count; ++i)
                if (!in_world(o->vertices[i])) return HC_INTEGRITY;
        } else if (!in_world(config->hill_position)) return HC_INTEGRITY;
    }
#ifdef __sh__
    memset(m, 0, sizeof(*m));
#endif
    m->config = *config;
    if (variant == HC_MODE_KOTH && config->objectives) {
        /* A hill can straddle a void. Use an authored boundary point for
           guidance when the mean of its markers has no supporting floor. */
        const HcMatchObjectives *o = config->objectives;
        const int32_t height = config->rules->biped.height[0];
        HcCollisionPoint goal = o->center;
        for (unsigned i = 0; !floor_height_at(m, goal.x, goal.y, goal.z + height, goal.z - height, NULL); ++i) {
            if (i == o->count) return HC_MISSING_SOURCE;
            goal = o->vertices[i];
        }
        m->config.hill_position = goal;
    }
    m->random = config->seed;
    m->phase = HC_MATCH_RUNNING;
    m->winner = HC_MATCH_NO_SLOT;
    m->winning_team = HC_MATCH_NO_SLOT;
    if (variant == HC_MODE_CTF) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) {
            const HcMapFlag *row = &config->ctf_bases[team];
            HcCollisionPoint base = {row->position[0],row->position[1],row->position[2]};
            m->flags[team] = (HcMatchFlag){base,base,0,HC_FLAG_AT_BASE,HC_MATCH_NO_SLOT,0,0};
        }
    } else if (variant == HC_MODE_ODDBALL) {
        HcCollisionPoint base = config->objectives->ball;
        m->flags[0] = (HcMatchFlag){base,base,0,HC_FLAG_AT_BASE,HC_MATCH_NO_SLOT,0,0};
    }
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        if (layout.actors[i] == HC_EMPTY) continue;
        status = respawn(m, i, layout.actors[i]);
        if (status != HC_OK) return status;
    }
#ifndef __sh__
    *match = next;
#endif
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
    HcCollisionPoint eye;
    if (!match || !out || actor >= HC_ACTORS) return HC_INVALID_ARGUMENT;
    selected = &match->actors[actor];
    if (match->phase == HC_MATCH_IDLE || selected->kind == HC_EMPTY) return HC_NOT_READY;
    height = stance_value(match->config.rules->biped.eye_height, selected->stance);
    if (!point_add(selected->position, (HcCollisionPoint){0, 0, height}, &eye)) return HC_CAPACITY;
    if (!selected->alive) {
        /* Pull dead camera ~1.6 wu behind and ~0.55 wu above the fallen body,
           swept against world geometry so it never clips through walls. */
        const int32_t cy = match_cosine(selected->yaw);
        const int32_t sy = match_sine(selected->yaw);
        const int32_t back = (MATCH_ONE * 8) / 5;
        const int32_t lift = (MATCH_ONE * 11) / 20;
        const HcCollisionPoint offset = {
            (int32_t)(-(int64_t)cy * back / 32768),
            (int32_t)(-(int64_t)sy * back / 32768),
            lift
        };
        HcCollisionPoint desired;
        if (point_add(eye, offset, &desired)) {
            if (match->config.collision && match->config.collision_scratch) {
                HcSweepHit hit;
                if (hc_collision_sweep(match->config.collision, eye, desired, (HcSweepBody){0, 0},
                                       match->config.collision_scratch, &hit) == HC_OK) {
                    if (hit.hit) {
                        const uint32_t frac = hit.fraction > 128u ? hit.fraction - 128u : 0u;
                        HcCollisionPoint safe;
                        desired = point_add(eye, step_fraction(offset, frac), &safe) ? safe : eye;
                    }
                    *out = desired;
                    return HC_OK;
                }
            } else {
                *out = desired;
                return HC_OK;
            }
        }
    }
    *out = eye;
    return HC_OK;
}

static HcCollisionPoint view_direction_angles(uint16_t yaw, int16_t pitch_signed) {
    uint16_t pitch = (uint16_t)pitch_signed;
    int32_t horizontal = match_cosine(pitch) * 2;
    return (HcCollisionPoint){
        (int32_t)((int64_t)horizontal * match_cosine(yaw) / 32768),
        (int32_t)((int64_t)horizontal * match_sine(yaw) / 32768),
        match_sine(pitch) * 2
    };
}

HcStatus hc_match_view_direction(const HcMatch *match, uint8_t actor, HcCollisionPoint *out) {
    if (!match || !out || actor >= HC_ACTORS) return HC_INVALID_ARGUMENT;
    const HcMatchActor *selected = &match->actors[actor];
    if (match->phase == HC_MATCH_IDLE || selected->kind == HC_EMPTY) return HC_NOT_READY;
    *out = view_direction_angles(selected->yaw, selected->pitch);
    return HC_OK;
}

HcStatus hc_match_zoom_factor_q8(const HcMatch *match, uint8_t actor, uint16_t *out_q8) {
    if (!match || !out_q8 || actor >= HC_ACTORS) return HC_INVALID_ARGUMENT;
    const HcMatchActor *selected = &match->actors[actor];
    if (match->phase == HC_MATCH_IDLE || selected->kind == HC_EMPTY) return HC_NOT_READY;
    if (!selected->alive || !selected->zoom_level) {
        *out_q8 = 256;
        return HC_OK;
    }
    uint8_t id = selected->weapons[selected->active_weapon].id;
    if (id >= HC_WEAPONS) {
        *out_q8 = 256;
        return HC_OK;
    }
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[id];
    if (!weapon->zoom_levels || selected->zoom_level > weapon->zoom_levels) {
        *out_q8 = 256;
        return HC_OK;
    }
    if (weapon->zoom_levels == 1) {
        *out_q8 = weapon->zoom_min_q8;
    } else {
        *out_q8 = (uint16_t)(weapon->zoom_min_q8 +
            ((uint32_t)(weapon->zoom_max_q8 - weapon->zoom_min_q8) *
             (selected->zoom_level - 1u)) / (weapon->zoom_levels - 1u));
    }
    return HC_OK;
}

static int32_t slide_push_axis(uint64_t push, int32_t axis_normal) {
    if (axis_normal > 0)
        return (int32_t)((push * (uint32_t)axis_normal + (uint64_t)(MATCH_NORMAL_ONE - 1)) >> 30);
    if (axis_normal < 0)
        return -(int32_t)((push * (uint32_t)(-(int64_t)axis_normal) + (uint64_t)(MATCH_NORMAL_ONE - 1)) >> 30);
    return 0;
}

static HcCollisionPoint slide(HcCollisionPoint delta, const int32_t normal[3]) {
    int64_t dot_raw = (int64_t)delta.x * normal[0] + (int64_t)delta.y * normal[1] +
        (int64_t)delta.z * normal[2];
    if (dot_raw >= 0) return delta;
    /* Round outward away from the plane so fixed-point truncation never leaves
       the slid vector pointing back into the same BSP half-space. */
    uint64_t push = ((uint64_t)(-dot_raw) + (uint64_t)(MATCH_NORMAL_ONE - 1)) >> 30;
    delta.x += slide_push_axis(push, normal[0]);
    delta.y += slide_push_axis(push, normal[1]);
    delta.z += slide_push_axis(push, normal[2]);
    dot_raw = (int64_t)delta.x * normal[0] + (int64_t)delta.y * normal[1] +
        (int64_t)delta.z * normal[2];
    if (dot_raw < 0) {
        if (normal[0] > 0) ++delta.x; else if (normal[0] < 0) --delta.x;
        if (normal[1] > 0) ++delta.y; else if (normal[1] < 0) --delta.y;
        if (normal[2] > 0) ++delta.z; else if (normal[2] < 0) --delta.z;
    }
    return delta;
}

static HcStatus step_near_floor(const HcMatch *match, HcCollisionPoint from, HcCollisionPoint flat,
                                HcSweepBody body, uint32_t block_plane, int block_normal_valid,
                                HcCollisionPoint *out) {
    const HcCollisionWireView *collision = match->config.collision;
    HcSweepScratch *scratch = match->config.collision_scratch;
    const int32_t slope_min = match->config.rules->biped.slope_normal;
    HcSweepHit hit;
    HcCollisionPoint max_up_pt;
    int32_t max_lift = body.radius;
    if (!point_add(from, (HcCollisionPoint){0, 0, max_lift}, &max_up_pt)) return HC_CAPACITY;
    HcStatus status = hc_collision_sweep(collision, from, max_up_pt, body, scratch, &hit);
    if (status != HC_OK) return status;
    if (hit.hit) {
        uint32_t frac = hit.fraction ? hit.fraction - 1u : 0u;
        max_lift = (int32_t)(((uint64_t)(uint32_t)max_lift * frac) >> 16);
        if (max_lift <= 0) return HC_NOT_READY;
    }
    /* Probe max_lift first (clears outdoor ramps/creek banks in 1 sweep and proves
       early wall rejection when the same non-ceiling plane blocks at full lift).
       Fall back to lower heights for low-ceiling archways and basement ramps. */
    const int32_t heights[4] = { max_lift, max_lift / 2, max_lift / 4, (max_lift * 3) / 4 };
    int32_t tried[4] = { 0, 0, 0, 0 };
    unsigned tried_count = 0;
    for (unsigned h = 0; h < 4; ++h) {
        int32_t lift_z = heights[h];
        HcCollisionPoint lift, across, down, landing;
        int dup = lift_z <= 0;
        for (unsigned prev = 0; !dup && prev < tried_count; ++prev)
            if (tried[prev] == lift_z) dup = 1;
        if (dup) continue;
        tried[tried_count++] = lift_z;
        if (!point_add(from, (HcCollisionPoint){0, 0, lift_z}, &lift) ||
            !point_add(flat, (HcCollisionPoint){0, 0, lift_z}, &across) ||
            !point_add(flat, (HcCollisionPoint){0, 0, -body.radius}, &down)) return HC_CAPACITY;
        status = hc_collision_sweep(collision, lift, across, body, scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) {
            /* By half-space convexity, if the exact same non-ceiling plane blocks
               both flat (z) and full lift (z + max_lift), no smaller lift can clear it. */
            if (h == 0 && block_normal_valid && hit.normal_valid &&
                hit.plane == block_plane && hit.normal[2] >= 0)
                return HC_NOT_READY;
            continue;
        }
        status = hc_collision_sweep(collision, across, down, body, scratch, &hit);
        if (status != HC_OK) return status;
        if (!hit.hit || !hit.normal_valid || hit.normal[2] < slope_min) {
            /* If full-lift across->down cleared the top (fraction > 0 or miss) and found
               no walkable surface under (flat.x, flat.y), no lower height can succeed. */
            if (h == 0 && (!hit.hit || hit.fraction > 0u))
                return HC_NOT_READY;
            continue;
        }
        landing = across;
        {
            uint64_t span = (uint64_t)(uint32_t)lift_z + (uint64_t)(uint32_t)body.radius;
            uint32_t frac = hit.fraction ? hit.fraction - 1u : 0u;
            landing.z -= (int32_t)((span * frac) >> 16);
        }
        if (landing.z != across.z) {
            status = hc_collision_sweep(collision, landing, landing, body, scratch, &hit);
            if (status != HC_OK) return status;
            if (hit.hit) continue;
        }
        *out = landing;
        return HC_OK;
    }
    return HC_NOT_READY;
}

static HcStatus snap_to_floor(const HcMatch *match, HcCollisionPoint from, int32_t max_drop,
                              HcSweepBody body, HcCollisionPoint *out, unsigned *grounded) {
    const HcCollisionWireView *collision = match->config.collision;
    HcSweepScratch *scratch = match->config.collision_scratch;
    HcCollisionPoint down, landing;
    HcSweepHit hit, check;
    HcStatus status;
    if (!point_add(from, (HcCollisionPoint){0, 0, -max_drop}, &down)) return HC_CAPACITY;
    status = hc_collision_sweep(collision, from, down, body, scratch, &hit);
    if (status != HC_OK) return status;
    if (!hit.hit || !hit.normal_valid || hit.normal[2] < match->config.rules->biped.slope_normal)
        return HC_NOT_READY;
    landing = from;
    {
        uint32_t frac = hit.fraction ? hit.fraction - 1u : 0u;
        landing.z -= (int32_t)(((uint64_t)(uint32_t)max_drop * frac) >> 16);
    }
    if (landing.z != from.z) {
        status = hc_collision_sweep(collision, landing, landing, body, scratch, &check);
        if (status != HC_OK) return status;
        if (check.hit) landing = from;
    }
    *out = landing;
    *grounded = 1;
    return HC_OK;
}

static HC_SIM_COLD int floor_height_at(const HcMatch *match, int32_t x, int32_t y,
                                       int32_t top_z, int32_t bot_z, int32_t *out_z) {
    HcCollisionPoint start = {x, y, top_z};
    HcCollisionPoint end = {x, y, bot_z};
    HcSweepHit hit;
    if (top_z <= bot_z || !in_world(start) || !in_world(end)) return 0;
    if (hc_collision_sweep(match->config.collision, start, end, (HcSweepBody){0, 0},
                           match->config.collision_scratch, &hit) != HC_OK || !hit.hit)
        return 0;
    if (out_z) {
        const uint64_t span = (uint64_t)((int64_t)top_z - (int64_t)bot_z);
        *out_z = top_z - (int32_t)((span * hit.fraction) >> 16);
    }
    return 1;
}

static HC_SIM_COLD HcStatus try_grounded_axis_step(const HcMatch *match, HcCollisionPoint from,
                                                   HcSweepBody body, int32_t dx, int32_t dy,
                                                   HcCollisionPoint *out) {
    HcCollisionPoint flat, landing;
    HcSweepHit hit;
    HcStatus status;
    unsigned grounded = 0;
    if (!dx && !dy) return HC_NOT_READY;
    if (!point_add(from, (HcCollisionPoint){dx, dy, 0}, &flat)) return HC_CAPACITY;
    status = hc_collision_sweep(match->config.collision, from, flat, body,
                                match->config.collision_scratch, &hit);
    if (status != HC_OK) return status;
    if (!hit.hit) {
        status = snap_to_floor(match, flat, body.radius, body, &landing, &grounded);
        if (status == HC_OK) *out = landing;
        return status;
    }
    if (!hit.normal_valid) return HC_NOT_READY;
    return step_near_floor(match, from, flat, body, hit.plane, hit.normal_valid, out);
}

static HC_SIM_COLD HcStatus clamp_grounded_shoreline(const HcMatch *match, HcMatchActor *actor,
                                                     HcSweepBody body, HcCollisionPoint *landing,
                                                     int32_t rem_x, int32_t rem_y) {
    const HcMatchConfig *config = &match->config;
    if (!config->has_min_walkable_z || landing->z >= config->min_walkable_z ||
        landing->z >= actor->position.z)
        return HC_OK;
    if (rem_x) {
        HcCollisionPoint alt;
        HcStatus status = try_grounded_axis_step(match, actor->position, body, rem_x, 0, &alt);
        if (status != HC_OK && status != HC_NOT_READY) return status;
        if (status == HC_OK && (alt.z >= config->min_walkable_z || alt.z >= actor->position.z)) {
            *landing = alt;
            actor->velocity.y = 0;
            return HC_OK;
        }
    }
    if (rem_y) {
        HcCollisionPoint alt;
        HcStatus status = try_grounded_axis_step(match, actor->position, body, 0, rem_y, &alt);
        if (status != HC_OK && status != HC_NOT_READY) return status;
        if (status == HC_OK && (alt.z >= config->min_walkable_z || alt.z >= actor->position.z)) {
            *landing = alt;
            actor->velocity.x = 0;
            return HC_OK;
        }
    }
    *landing = actor->position;
    actor->velocity.x = 0;
    actor->velocity.y = 0;
    return HC_OK;
}

/* Returns handled == 1 if actor was kept grounded/clamped at a void ledge or shoreline drop. */
static HC_SIM_COLD HcStatus guard_grounded_ledge(const HcMatch *match, HcMatchActor *actor,
                                                 HcSweepBody body, HcCollisionPoint dest,
                                                 int32_t rem_x, int32_t rem_y, int *handled) {
    const HcMatchConfig *config = &match->config;
    *handled = 0;
    if (config->void_ledge_guard && config->has_void_kill_z) {
        if (!floor_height_at(match, dest.x, dest.y, dest.z + body.radius, config->void_kill_z, NULL) &&
            floor_height_at(match, actor->position.x, actor->position.y,
                            actor->position.z + body.radius, config->void_kill_z, NULL)) {
            const int32_t axes[2][2] = {{rem_x, 0}, {0, rem_y}};
            for (unsigned a = 0; a < 2u; ++a) {
                HcCollisionPoint alt;
                HcStatus status;
                if (!axes[a][0] && !axes[a][1]) continue;
                status = try_grounded_axis_step(match, actor->position, body, axes[a][0], axes[a][1], &alt);
                if (status != HC_OK && status != HC_NOT_READY) return status;
                if (status == HC_OK &&
                    floor_height_at(match, alt.x, alt.y, alt.z + body.radius, config->void_kill_z, NULL)) {
                    actor->position = alt;
                    if (a == 0u) actor->velocity.y = 0;
                    else actor->velocity.x = 0;
                    actor->velocity.z = 0;
                    actor->grounded = 1;
                    *handled = 1;
                    return HC_OK;
                }
            }
            actor->velocity = (HcCollisionPoint){0, 0, 0};
            actor->grounded = 1;
            *handled = 1;
            return HC_OK;
        }
    }
    if (config->has_min_walkable_z && dest.z < config->min_walkable_z + 2 * MATCH_ONE) {
        const int32_t probe_bot = config->min_walkable_z - 8 * MATCH_ONE;
        int32_t fz = 0;
        int has_f = floor_height_at(match, dest.x, dest.y, dest.z + body.radius, probe_bot, &fz);
        if (!has_f || (fz < config->min_walkable_z && fz < actor->position.z)) {
            HcCollisionPoint landing = actor->position;
            if (has_f) {
                landing.z = fz;
                HcStatus status = clamp_grounded_shoreline(match, actor, body, &landing, rem_x, rem_y);
                if (status != HC_OK) return status;
            } else {
                /* Unsupported drop outside shallow shoreline: slide along X/Y or hold current position
                   without fabricating an elevated landing Z above actor->position.z. */
                landing.z = actor->position.z - 1;
                HcStatus status = clamp_grounded_shoreline(match, actor, body, &landing, rem_x, rem_y);
                if (status != HC_OK) return status;
                if (landing.x == actor->position.x && landing.y == actor->position.y)
                    landing = actor->position;
            }
            actor->position = landing;
            actor->velocity.z = 0;
            actor->grounded = 1;
            *handled = 1;
            return HC_OK;
        }
    }
    return HC_OK;
}

static HC_SIM_COLD int clamp_airborne_bounds(const HcMatch *match, HcMatchActor *actor,
                                             HcSweepBody body, HcCollisionPoint target,
                                             HcCollisionPoint *remaining) {
    const HcMatchConfig *config = &match->config;
    if (config->void_ledge_guard && config->has_void_kill_z) {
        if (!floor_height_at(match, target.x, target.y, target.z + body.radius, config->void_kill_z, NULL) &&
            floor_height_at(match, actor->position.x, actor->position.y,
                            actor->position.z + body.radius, config->void_kill_z, NULL)) {
            HcCollisionPoint tx, ty;
            if (remaining->x &&
                point_add(actor->position, (HcCollisionPoint){remaining->x, 0, remaining->z}, &tx) &&
                floor_height_at(match, tx.x, tx.y, tx.z + body.radius, config->void_kill_z, NULL)) {
                remaining->y = 0;
                actor->velocity.y = 0;
                return 1;
            }
            if (remaining->y &&
                point_add(actor->position, (HcCollisionPoint){0, remaining->y, remaining->z}, &ty) &&
                floor_height_at(match, ty.x, ty.y, ty.z + body.radius, config->void_kill_z, NULL)) {
                remaining->x = 0;
                actor->velocity.x = 0;
                return 1;
            }
            remaining->x = 0;
            remaining->y = 0;
            actor->velocity.x = 0;
            actor->velocity.y = 0;
            return 1;
        }
    }
    if (config->has_min_walkable_z && target.z < config->min_walkable_z + 2 * MATCH_ONE) {
        const int32_t probe_bot = config->min_walkable_z - 8 * MATCH_ONE;
        int32_t end_fz = 0, cur_fz = 0;
        const int end_has = floor_height_at(match, target.x, target.y,
                                            target.z + body.radius, probe_bot, &end_fz);
        if (!end_has || end_fz < config->min_walkable_z) {
            const int cur_has = floor_height_at(match, actor->position.x, actor->position.y,
                                                actor->position.z + body.radius, probe_bot, &cur_fz);
            const int deeper = (!end_has && cur_has) || (end_has && (!cur_has || end_fz < cur_fz));
            if (deeper) {
                HcCollisionPoint tx, ty;
                int32_t fz = 0;
                if (remaining->x &&
                    point_add(actor->position, (HcCollisionPoint){remaining->x, 0, remaining->z}, &tx) &&
                    floor_height_at(match, tx.x, tx.y, tx.z + body.radius, probe_bot, &fz) &&
                    (fz >= config->min_walkable_z || (cur_has && fz >= cur_fz))) {
                    remaining->y = 0;
                    actor->velocity.y = 0;
                    return 1;
                }
                if (remaining->y &&
                    point_add(actor->position, (HcCollisionPoint){0, remaining->y, remaining->z}, &ty) &&
                    floor_height_at(match, ty.x, ty.y, ty.z + body.radius, probe_bot, &fz) &&
                    (fz >= config->min_walkable_z || (cur_has && fz >= cur_fz))) {
                    remaining->x = 0;
                    actor->velocity.x = 0;
                    return 1;
                }
                remaining->x = 0;
                remaining->y = 0;
                actor->velocity.x = 0;
                actor->velocity.y = 0;
                return 1;
            }
        }
    }
    return 0;
}

static HcStatus move_capsule(HcMatch *match, HcMatchActor *actor) {
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    HcSweepBody body = body_for(match, actor);
    HcCollisionPoint remaining = actor->velocity;
    const unsigned was_grounded = actor->grounded;
    const unsigned jumping = was_grounded && actor->velocity.z > 0;
    unsigned grounded = 0;
    unsigned recovered = 0;
    unsigned bounds_clamped = 0;

    if (was_grounded && !jumping && (remaining.x || remaining.y)) {
        /* Horizontal-first grounded traversal: move flat or step adaptively up
           walkable slopes/lips before gravity can pin the capsule at a crease,
           then snap gently downward to stay glued to downward slopes. */
        HcCollisionPoint flat, landing;
        HcSweepHit flat_hit;
        HcStatus status;
        if (!point_add(actor->position, (HcCollisionPoint){remaining.x, remaining.y, 0}, &flat))
            return HC_CAPACITY;
        status = hc_collision_sweep(match->config.collision, actor->position, flat, body,
            match->config.collision_scratch, &flat_hit);
        if (status != HC_OK) return status;
        if (flat_hit.hit && !flat_hit.normal_valid) {
            HcCollisionPoint clear;
            status = hc_collision_recover(match->config.collision, actor->position, body, 64,
                match->config.collision_scratch, &clear);
            if (status == HC_NOT_READY) {
                status = hc_collision_recover(match->config.collision, actor->position, body,
                    body.radius, match->config.collision_scratch, &clear);
            }
            recovered = 1;
            if (status == HC_OK) {
                actor->position = clear;
                if (!point_add(actor->position, (HcCollisionPoint){remaining.x, remaining.y, 0}, &flat))
                    return HC_CAPACITY;
                status = hc_collision_sweep(match->config.collision, actor->position, flat, body,
                    match->config.collision_scratch, &flat_hit);
                if (status != HC_OK) return status;
            } else if (status == HC_NOT_READY) {
                /* Capsule already overlaps solid at actor->position and cannot clear within body.radius;
                   avoid redundant step_near_floor and duplicate recovery sweeps in the slide loop. */
                actor->grounded = (uint8_t)(was_grounded && !jumping && remaining.z <= 0);
                actor->velocity = (HcCollisionPoint){0, 0, 0};
                return HC_OK;
            } else {
                return status;
            }
        }
        if (!flat_hit.hit) {
            status = snap_to_floor(match, flat, body.radius, body, &landing, &grounded);
            if (status == HC_OK) {
                if (match->config.void_ledge_guard && match->config.has_void_kill_z &&
                    !floor_height_at(match, landing.x, landing.y, landing.z + body.radius,
                                     match->config.void_kill_z, NULL) &&
                    floor_height_at(match, actor->position.x, actor->position.y,
                                    actor->position.z + body.radius, match->config.void_kill_z, NULL)) {
                    int handled = 0;
                    status = guard_grounded_ledge(match, actor, body, landing, remaining.x, remaining.y, &handled);
                    if (status != HC_OK) return status;
                    if (handled) return HC_OK;
                }
                status = clamp_grounded_shoreline(match, actor, body, &landing, remaining.x, remaining.y);
                if (status != HC_OK) return status;
                actor->position = landing;
                actor->velocity.z = 0;
                actor->grounded = 1;
                return HC_OK;
            }
            if (status != HC_NOT_READY) return status;
            {
                int handled = 0;
                status = guard_grounded_ledge(match, actor, body, flat, remaining.x, remaining.y, &handled);
                if (status != HC_OK) return status;
                if (handled) return HC_OK;
            }
            /* Walked off a ledge or steep drop: accept horizontal progress and
               let gravity apply in the slide loop below. */
            actor->position = flat;
            remaining.x = 0;
            remaining.y = 0;
        } else {
            /* Fast direct tangent-slope climb when flat_hit already identified a walkable
               incline: avoids lifting to max_lift and checking 4 heights on smooth hills/ramps. */
            if (flat_hit.normal_valid && flat_hit.normal[2] >= rules->slope_normal) {
                int64_t hdot = -((int64_t)remaining.x * flat_hit.normal[0] +
                                 (int64_t)remaining.y * flat_hit.normal[1]);
                if (hdot > 0) {
                    int32_t dz = (int32_t)sim_udiv64((uint64_t)hdot + (uint32_t)flat_hit.normal[2] - 1u,
                                                     (uint32_t)flat_hit.normal[2]) + 16;
                    if (dz > 0 && dz <= body.radius) {
                        HcCollisionPoint slope_end;
                        HcSweepHit slope_hit;
                        if (point_add(flat, (HcCollisionPoint){0, 0, dz}, &slope_end)) {
                            status = hc_collision_sweep(match->config.collision, actor->position,
                                slope_end, body, match->config.collision_scratch, &slope_hit);
                            if (status != HC_OK) return status;
                            if (!slope_hit.hit) {
                                status = snap_to_floor(match, slope_end, body.radius, body, &landing, &grounded);
                                if (status == HC_OK) {
                                    status = clamp_grounded_shoreline(match, actor, body, &landing,
                                                                      remaining.x, remaining.y);
                                    if (status != HC_OK) return status;
                                    actor->position = landing;
                                    actor->velocity.z = 0;
                                    actor->grounded = 1;
                                    return HC_OK;
                                }
                                if (status != HC_NOT_READY) return status;
                            }
                        }
                    }
                }
            }
            status = step_near_floor(match, actor->position, flat, body,
                flat_hit.plane, flat_hit.normal_valid, &landing);
            if (status == HC_OK) {
                status = clamp_grounded_shoreline(match, actor, body, &landing, remaining.x, remaining.y);
                if (status != HC_OK) return status;
                actor->position = landing;
                actor->velocity.z = 0;
                actor->grounded = 1;
                return HC_OK;
            }
            if (status != HC_NOT_READY) return status;
            /* Reuse flat_hit directly for purely vertical-wall sliding instead of
               re-sweeping the same wall and hitting the flat floor inside the slide loop. */
            if (flat_hit.normal_valid && flat_hit.normal[2] == 0) {
                HcCollisionPoint hrem = {remaining.x, remaining.y, 0};
                HcCollisionPoint adv = step_fraction(hrem, flat_hit.fraction ? flat_hit.fraction - 1u : 0u);
                if (adv.x || adv.y) {
                    HcCollisionPoint contact;
                    HcSweepHit check;
                    if (!point_add(actor->position, adv, &contact)) return HC_CAPACITY;
                    status = hc_collision_sweep(match->config.collision, contact, contact, body,
                        match->config.collision_scratch, &check);
                    if (status != HC_OK) return status;
                    if (!check.hit) {
                        actor->position = contact;
                        hrem.x -= adv.x;
                        hrem.y -= adv.y;
                    }
                }
                hrem = slide(hrem, flat_hit.normal);
                actor->velocity = slide(actor->velocity, flat_hit.normal);
                if (hrem.x || hrem.y) {
                    HcCollisionPoint slid_end;
                    HcSweepHit slid_hit;
                    if (!point_add(actor->position, hrem, &slid_end)) return HC_CAPACITY;
                    status = hc_collision_sweep(match->config.collision, actor->position, slid_end,
                        body, match->config.collision_scratch, &slid_hit);
                    if (status != HC_OK) return status;
                    if (!slid_hit.hit) {
                        status = snap_to_floor(match, slid_end, body.radius, body, &landing, &grounded);
                        if (status == HC_OK) {
                            if (match->config.void_ledge_guard && match->config.has_void_kill_z &&
                                !floor_height_at(match, landing.x, landing.y, landing.z + body.radius,
                                                 match->config.void_kill_z, NULL) &&
                                floor_height_at(match, actor->position.x, actor->position.y,
                                                actor->position.z + body.radius, match->config.void_kill_z, NULL)) {
                                int handled = 0;
                                status = guard_grounded_ledge(match, actor, body, landing, hrem.x, hrem.y, &handled);
                                if (status != HC_OK) return status;
                                if (handled) return HC_OK;
                            }
                            status = clamp_grounded_shoreline(match, actor, body, &landing, hrem.x, hrem.y);
                            if (status != HC_OK) return status;
                            actor->position = landing;
                            actor->velocity.z = 0;
                            actor->grounded = 1;
                            return HC_OK;
                        }
                        if (status != HC_NOT_READY) return status;
                        {
                            int handled = 0;
                            status = guard_grounded_ledge(match, actor, body, slid_end, hrem.x, hrem.y, &handled);
                            if (status != HC_OK) return status;
                            if (handled) return HC_OK;
                        }
                        actor->position = slid_end;
                        remaining.x = 0;
                        remaining.y = 0;
                    } else {
                        remaining.x = hrem.x;
                        remaining.y = hrem.y;
                    }
                } else {
                    remaining.x = 0;
                    remaining.y = 0;
                }
            }
        }
    }

    for (unsigned i = 0; i < MATCH_SLIDE_STEPS; ++i) {
        HcCollisionPoint end, advanced, contact;
        HcSweepHit hit;
        HcStatus status;
        if (!remaining.x && !remaining.y && !remaining.z) break;
        if (!point_add(actor->position, remaining, &end)) return HC_CAPACITY;
        status = hc_collision_sweep(match->config.collision, actor->position, end, body,
            match->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (!hit.hit) {
            if (!bounds_clamped && (remaining.x || remaining.y) &&
                clamp_airborne_bounds(match, actor, body, end, &remaining)) {
                bounds_clamped = 1;
                if (!remaining.x && !remaining.y && !remaining.z) break;
                if (!point_add(actor->position, remaining, &end)) return HC_CAPACITY;
                status = hc_collision_sweep(match->config.collision, actor->position, end, body,
                    match->config.collision_scratch, &hit);
                if (status != HC_OK) return status;
                if (!hit.hit) {
                    actor->position = end;
                    break;
                }
            } else {
                actor->position = end;
                break;
            }
        }
        if (!hit.normal_valid) {
            if (!recovered) {
                /* Recover a capsule overlap at a crease, rounded edge, or overhang. */
                HcCollisionPoint clear;
                status = hc_collision_recover(match->config.collision, actor->position, body, 64,
                    match->config.collision_scratch, &clear);
                if (status == HC_NOT_READY) {
                    status = hc_collision_recover(match->config.collision, actor->position, body,
                        body.radius, match->config.collision_scratch, &clear);
                }
                recovered = 1;
                if (status == HC_OK && (clear.x != actor->position.x ||
                    clear.y != actor->position.y || clear.z != actor->position.z)) {
                    actor->position = clear;
                    continue;
                }
                if (status != HC_OK && status != HC_NOT_READY) return status;
            }
            grounded |= was_grounded && !jumping && remaining.z <= 0;
            actor->velocity = (HcCollisionPoint){0, 0, 0};
            break;
        }
        if (!jumping && (grounded || was_grounded) && (remaining.x || remaining.y) &&
            hit.normal[2] >= rules->slope_normal &&
            (int64_t)remaining.x * hit.normal[0] + (int64_t)remaining.y * hit.normal[1] < 0) {
            /* After sliding off a side wall, step cleanly up an adjacent uphill ramp. */
            HcCollisionPoint flat = {end.x, end.y, actor->position.z}, landing;
            status = step_near_floor(match, actor->position, flat, body, UINT32_MAX, 0, &landing);
            if (status == HC_OK) {
                status = clamp_grounded_shoreline(match, actor, body, &landing, remaining.x, remaining.y);
                if (status != HC_OK) return status;
                actor->position = landing;
                actor->velocity.z = 0;
                grounded = 1;
                break;
            }
            if (status != HC_NOT_READY) return status;
        }
        advanced = step_fraction(remaining, hit.fraction ? hit.fraction - 1u : 0u);
        if (advanced.x || advanced.y || advanced.z) {
            HcSweepHit check;
            if (!point_add(actor->position, advanced, &contact)) return HC_CAPACITY;
            if (!bounds_clamped && (advanced.x || advanced.y) &&
                clamp_airborne_bounds(match, actor, body, contact, &remaining)) {
                bounds_clamped = 1;
                continue;
            }
            status = hc_collision_sweep(match->config.collision, contact, contact, body,
                match->config.collision_scratch, &check);
            if (status != HC_OK) return status;
            if (check.hit) advanced = (HcCollisionPoint){0, 0, 0};
            else actor->position = contact;
        }
        remaining.x -= advanced.x;
        remaining.y -= advanced.y;
        remaining.z -= advanced.z;
        if (!jumping && hit.normal[2] >= rules->slope_normal &&
            (remaining.z <= 0 || was_grounded || grounded)) {
            grounded = 1;
            if (!remaining.x && !remaining.y) {
                /* Support on a walkable slope cancels gravity at rest. */
                actor->velocity.z = 0;
                break;
            }
        }
        remaining = slide(remaining, hit.normal);
        actor->velocity = slide(actor->velocity, hit.normal);
    }
    if (!grounded && was_grounded && !jumping && actor->velocity.z <= 0) {
        HcCollisionPoint landing;
        HcStatus status = snap_to_floor(match, actor->position, body.radius / 2, body, &landing, &grounded);
        if (status == HC_OK) actor->position = landing;
        else if (status != HC_NOT_READY) return status;
    }
    if (grounded && !jumping) actor->velocity.z = 0;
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

static HcStatus apply_damage(HcMatch *match, uint8_t target, uint8_t attacker, uint8_t weapon_id, uint8_t grenade,
                             HcMatchDamage rules, int32_t scale, int emp, HcMatchEvents *events);

static HcStatus move_actor(HcMatch *match, uint8_t slot, HcMatchActor *actor, const HcActions *actions,
                           uint32_t pressed, HcMatchEvents *events) {
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    int32_t target_x = 0, target_y = 0, forward, strafe, cosine = 0, sine = 0, dx, dy, acceleration;
    HcMapLadder face = {0};
    uint16_t ladder = UINT16_MAX, turn_yaw = rules->turn_yaw, turn_pitch = rules->turn_pitch, zoom_q8 = 256;
    if (actions->look_x || actions->look_y) {
        if (actor->zoom_level && hc_match_zoom_factor_q8(match, slot, &zoom_q8) == HC_OK && zoom_q8 > 256) {
            uint32_t ty = ((uint32_t)turn_yaw * 256u + zoom_q8 / 2u) / zoom_q8;
            uint32_t tp = ((uint32_t)turn_pitch * 256u + zoom_q8 / 2u) / zoom_q8;
            turn_yaw = (uint16_t)(ty ? ty : 1u);
            turn_pitch = (uint16_t)(tp ? tp : 1u);
        }
        if (actor->stun_wait && match->config.rules->plasma_stun) {
            const HcMatchStunRules *stun = match->config.rules->plasma_stun;
            turn_yaw = (uint16_t)scale_q16(turn_yaw, stun->turn_scale_q16);
            turn_pitch = (uint16_t)scale_q16(turn_pitch, stun->turn_scale_q16);
        }
        if (actions->look_x)
            actor->yaw = (uint16_t)(actor->yaw - scale_axis(actions->look_x, turn_yaw));
        if (actions->look_y)
            actor->pitch = (int16_t)clamp_pitch(actor->pitch + scale_axis(actions->look_y, turn_pitch));
    }
    if ((actions->held & HC_ACTION_BIT(HC_CROUCH)) || actor->stance) {
        const uint32_t stance_step = (UINT16_MAX + (uint32_t)rules->crouch_ticks - 1) / rules->crouch_ticks;
        const uint16_t old_stance = actor->stance;
        const int airborne_tuck = !actor->grounded || (pressed & HC_ACTION_BIT(HC_JUMP)) != 0;
        if (actions->held & HC_ACTION_BIT(HC_CROUCH)) {
            uint32_t stance = actor->stance + stance_step;
            actor->stance = stance > UINT16_MAX ? UINT16_MAX : (uint16_t)stance;
            if (airborne_tuck && actor->stance != old_stance) {
                /* Mid-air crouch-jump leg tuck: raise feet by the capsule height
                   reduction without changing vertical velocity so ledges clear cleanly. */
                const int32_t tuck = stance_value(rules->height, old_stance) -
                                     stance_value(rules->height, actor->stance);
                if (tuck > 0 && actor->position.z <= INT32_MAX - tuck) {
                    HcCollisionPoint lifted = actor->position;
                    HcSweepHit hit;
                    lifted.z += tuck;
                    HcStatus status = hc_collision_sweep(match->config.collision, actor->position, lifted,
                        body_for(match, actor), match->config.collision_scratch, &hit);
                    if (status != HC_OK) return status;
                    if (hit.hit) {
                        const uint32_t fraction = hit.fraction ? hit.fraction - 1u : 0u;
                        actor->position.z += (int32_t)((int64_t)tuck * fraction / MATCH_ONE);
                    } else {
                        actor->position = lifted;
                    }
                }
            }
        } else {
            uint16_t stance = stance_step >= actor->stance ? 0 : (uint16_t)(actor->stance - stance_step);
            HcSweepBody body = {rules->radius, stance_value(rules->height, stance)};
            HcSweepHit hit;
            if (!actor->grounded) {
                /* Mid-air uncrouch extends legs downward first while keeping head height steady;
                   if a ledge sits under the tucked feet, fall back to extending upward. */
                const int32_t drop = stance_value(rules->height, stance) -
                                     stance_value(rules->height, old_stance);
                if (drop > 0 && actor->position.z >= INT32_MIN + drop) {
                    HcCollisionPoint lowered = actor->position;
                    lowered.z -= drop;
                    HcStatus status = hc_collision_sweep(match->config.collision, actor->position, lowered,
                        body, match->config.collision_scratch, &hit);
                    if (status != HC_OK) return status;
                    if (!hit.hit) {
                        actor->position = lowered;
                        actor->stance = stance;
                    } else {
                        status = hc_collision_sweep(match->config.collision, actor->position, actor->position,
                            body, match->config.collision_scratch, &hit);
                        if (status != HC_OK) return status;
                        if (!hit.hit) actor->stance = stance;
                    }
                }
            } else {
                HcStatus status = hc_collision_sweep(match->config.collision, actor->position, actor->position,
                    body, match->config.collision_scratch, &hit);
                if (status != HC_OK) return status;
                if (!hit.hit) actor->stance = stance;
            }
        }
    }
    forward = actions->move_y ? scale_axis(actions->move_y,
        stance_value(actions->move_y < 0 ? rules->backward_speed : rules->forward_speed, actor->stance)) : 0;
    strafe = actions->move_x ? scale_axis(actions->move_x,
        stance_value(rules->strafe_speed, actor->stance)) : 0;
    if (actor->stun_wait && match->config.rules->plasma_stun && (forward || strafe)) {
        int32_t move_scale = match->config.rules->plasma_stun->move_scale_q16;
        forward = scale_q16(forward, move_scale);
        strafe = scale_q16(strafe, move_scale);
    }
    if (match->config.ladders.count) ladder = ladder_contact(match, actor, &face);
    if (forward || strafe || (ladder != UINT16_MAX && match->config.classic_ladders)) {
        cosine = match_cosine(actor->yaw);
        sine = match_sine(actor->yaw);
        if (ladder != UINT16_MAX && match->config.classic_ladders &&
            (int64_t)cosine * face.normal_x + (int64_t)sine * face.normal_y > INT64_C(32768) * 8192)
            ladder = UINT16_MAX;
        if (forward || strafe) {
            target_x = (int32_t)(((int64_t)cosine * forward + (int64_t)sine * strafe) / 32768);
            target_y = (int32_t)(((int64_t)sine * forward - (int64_t)cosine * strafe) / 32768);
        }
    }
    if (ladder != UINT16_MAX || actions->move_x || actions->move_y)
        actor->ladder_exit_x = actor->ladder_exit_y = 0;
    dx = target_x - actor->velocity.x;
    dy = target_y - actor->velocity.y;
    if (dx || dy) {
        acceleration = actor->grounded ? stance_value(rules->acceleration, actor->stance) : rules->air_acceleration;
        if (!actor->grounded && ladder != UINT16_MAX && !match->config.classic_ladders)
            acceleration = (int32_t)(UINT32_C(288000) /
                ((uint32_t)match->config.rules->tick_hz * match->config.rules->tick_hz));
        {
            const uint64_t sq = (uint64_t)((int64_t)dx * dx) + (uint64_t)((int64_t)dy * dy);
            const uint64_t bound = (uint64_t)acceleration + 1u;
            if (sq >= bound * bound) {
                const uint32_t length = match_sqrt(sq);
                dx = (int32_t)sim_sdiv64((int64_t)dx * acceleration, (int64_t)length);
                dy = (int32_t)sim_sdiv64((int64_t)dy * acceleration, (int64_t)length);
            }
        }
        actor->velocity.x += dx;
        actor->velocity.y += dy;
    }
    if (ladder != UINT16_MAX) {
        if (match->config.classic_ladders)
            actor->velocity.z = actions->move_y > 0 ? rules->forward_speed[0] :
                                actions->move_y < 0 ? -rules->backward_speed[0] : 0;
        else {
            int32_t lift_speed = (2 * MATCH_ONE + match->config.rules->tick_hz / 2) / match->config.rules->tick_hz;
            actor->velocity.z += (lift_speed - actor->velocity.z) / 4;
        }
        if (actor->velocity.z > 0 && actor->position.z + actor->velocity.z >= face.top - MATCH_ONE / 64) {
            HcCollisionPoint exit = {0, 0, 0};
            HcStatus step = ladder_step_off(match, actor, &face, &exit);
            if (step != HC_OK && step != HC_NOT_READY) return step;
            if (step == HC_OK) {
                actor->ladder_exit_x = (int16_t)exit.x;
                actor->ladder_exit_y = (int16_t)exit.y;
                if (actor->kind == HC_BOT) {
                    HcMatchBot *bot = &match->bots[slot];
                    if (bot->traversal_kind == BOT_TRAVERSAL_LADDER) {
                        bot_clear_traversal(bot);
                        bot->waypoint = UINT16_MAX;
                    }
                }
            }
        }
        if (actor->kind == HC_BOT && match->bots[slot].traversal_kind == BOT_TRAVERSAL_LADDER &&
            actor->position.z >= face.top - rules->radius) {
            bot_clear_traversal(&match->bots[slot]);
        }
        actor->grounded = 0;
    } else if (actor->grounded && (pressed & HC_ACTION_BIT(HC_JUMP))) {
        /* Apply gravity on the first airborne step to match Halo CE's exact
           0.6517 wu standing peak, 0.8517 wu crouch-jump peak, and 2.85 wu flat distance. */
        actor->velocity.z = rules->jump_velocity - rules->gravity;
    } else if (actor->velocity.z < INT32_MIN + rules->gravity) return HC_CAPACITY;
    else actor->velocity.z -= rules->gravity;
    actor->ladder = ladder;
    if (actor->ladder_exit_x || actor->ladder_exit_y) {
        actor->velocity.x = (int32_t)((int64_t)rules->forward_speed[0] * actor->ladder_exit_x / 16384);
        actor->velocity.y = (int32_t)((int64_t)rules->forward_speed[0] * actor->ladder_exit_y / 16384);
    }
    const uint8_t was_grounded = actor->grounded;
    const int32_t impact_vz = actor->velocity.z;
    HcStatus status = move_capsule(match, actor);
    if (status == HC_OK && match->config.has_void_kill_z &&
        actor->position.z < match->config.void_kill_z && events) {
        int32_t lethal = actor->shields + actor->vitality;
        if (lethal <= 0) lethal = MATCH_ONE;
        const HcMatchDamage void_rules = {
            .minimum = lethal, .maximum = lethal,
            .flesh_modifier = MATCH_ONE, .shield_modifier = MATCH_ONE, .base = lethal
        };
        return apply_damage(match, slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT,
                            HC_MATCH_NO_SLOT, void_rules, MATCH_ONE, 0, events);
    }
    if (actor->grounded) {
        actor->airborne_ticks = 0;
        actor->ladder_exit_x = actor->ladder_exit_y = 0;
        if (status == HC_OK && !was_grounded && impact_vz < 0 &&
            actor->ladder == UINT16_MAX && rules->gravity > 0 && events) {
            /* Kinematic drop height h = vz^2 / (2 * g) in Q16.16 world units.
               Drops over 3.5 wu deal proportional falling damage up to lethal at 9.5 wu. */
            const int64_t drop_q16 = (int64_t)sim_udiv64(
                (uint64_t)((int64_t)impact_vz * (int64_t)impact_vz),
                (uint64_t)(2 * (int64_t)rules->gravity));
            const int64_t min_drop = (int64_t)MATCH_ONE * 7 / 2;
            const int64_t max_drop = (int64_t)MATCH_ONE * 19 / 2;
            if (drop_q16 > min_drop) {
                int64_t frac = (int64_t)sim_udiv64(
                    (uint64_t)(drop_q16 - min_drop) * MATCH_ONE,
                    (uint64_t)(max_drop - min_drop));
                if (frac > MATCH_ONE) frac = MATCH_ONE;
                const int64_t total_hp = (int64_t)rules->shields + rules->vitality;
                const int32_t fall_dmg = (int32_t)(total_hp * frac / MATCH_ONE);
                if (fall_dmg > 0) {
                    const HcMatchDamage fall_rules = {
                        .minimum = fall_dmg, .maximum = fall_dmg,
                        .flesh_modifier = MATCH_ONE, .shield_modifier = MATCH_ONE, .base = fall_dmg
                    };
                    status = apply_damage(match, slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT,
                                          HC_MATCH_NO_SLOT, fall_rules, MATCH_ONE, 0, events);
                }
            }
        }
    }
    else if (actor->airborne_ticks != UINT16_MAX) ++actor->airborne_ticks;
    return status;
}

static HcMatchEvent hc_sim_discard_event;

static int event_is_critical(HcMatchEventKind kind) {
    switch (kind) {
    case HC_MATCH_DIED:
    case HC_MATCH_SPAWNED:
    case HC_MATCH_TELEPORTED:
    case HC_MATCH_TELEFRAGGED:
    case HC_MATCH_FLAG_TAKEN:
    case HC_MATCH_FLAG_DROPPED:
    case HC_MATCH_FLAG_RETURNED:
    case HC_MATCH_FLAG_CAPTURED:
    case HC_MATCH_GRENADE_PICKUP:
    case HC_MATCH_WEAPON_PICKUP:
    case HC_MATCH_WEAPON_DROPPED:
    case HC_MATCH_POWERUP_PICKUP:
    case HC_MATCH_SUPERCOMBINE:
        return 1;
    default:
        return 0;
    }
}

static HcStatus emit_event_out(HcMatchEvents *events, HcMatchEventKind kind, HcCollisionPoint position,
                               uint8_t actor, uint8_t target, uint8_t weapon, HcMatchEvent **out) {
    const HcMatchEvent entry = {.kind=kind,.position=position,.actor=actor,
        .target=target,.weapon=weapon,.grenade=HC_MATCH_NO_SLOT,.material=HC_MATCH_NO_SLOT,
        .weapon_slot=HC_MATCH_NO_SLOT,.team=HC_MATCH_NO_SLOT};
    if (events->items == &hc_sim_discard_event) {
        hc_sim_discard_event = entry;
        events->count = 1;
        if (out) *out = &hc_sim_discard_event;
        return HC_OK;
    }
    if (events->count < events->capacity) {
        HcMatchEvent *dst = &events->items[events->count++];
        *dst = entry;
        if (out) *out = dst;
        return HC_OK;
    }
    if (events->capacity < HC_MATCH_EVENT_CAPACITY) return HC_CAPACITY;
    if (event_is_critical(kind)) {
        for (size_t i = events->count; i > 0; --i) {
            if (!event_is_critical(events->items[i - 1].kind)) {
                HcMatchEvent *dst = &events->items[i - 1];
                *dst = entry;
                if (out) *out = dst;
                return HC_OK;
            }
        }
    }
    hc_sim_discard_event = entry;
    if (out) *out = &hc_sim_discard_event;
    return HC_OK;
}

static HcStatus emit_event(HcMatchEvents *events, HcMatchEventKind kind, HcCollisionPoint position,
                           uint8_t actor, uint8_t target, uint8_t weapon) {
    return emit_event_out(events, kind, position, actor, target, weapon, NULL);
}

static HcStatus set_actor_zoom(HcMatch *match, uint8_t slot, uint8_t level, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    if (actor->zoom_level == level) return HC_OK;
    actor->zoom_level = level;
    if (!events) return HC_OK;
    HcMatchEvent *ev = NULL;
    HcStatus status = emit_event_out(events, HC_MATCH_ZOOM_CHANGED, actor->position, slot,
                                     HC_MATCH_NO_SLOT, actor->weapons[actor->active_weapon].id, &ev);
    if (status == HC_OK) ev->effect_variant = level;
    return status;
}

static unsigned carried_flag(const HcMatch *match, uint8_t slot) {
    HcMatchVariant variant = resolved_variant(&match->config);
    if (variant == HC_MODE_CTF) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team)
            if (match->flags[team].state == HC_FLAG_CARRIED && match->flags[team].carrier == slot) return team;
    } else if (variant == HC_MODE_ODDBALL) {
        if (match->flags[0].state == HC_FLAG_CARRIED && match->flags[0].carrier == slot) return 0;
    }
    return HC_CTF_TEAMS;
}

static HcStatus flag_event(HcMatchEvents *events, HcMatchEventKind kind, HcCollisionPoint position,
                           uint8_t actor, uint8_t team) {
    HcMatchEvent *ev = NULL;
    HcStatus status = emit_event_out(events,kind,position,actor,HC_MATCH_NO_SLOT,HC_MATCH_NO_SLOT,&ev);
    if (status == HC_OK) ev->team = team;
    return status;
}

static void reset_flag(HcMatchFlag *flag) {
    flag->position = flag->base;
    flag->state = HC_FLAG_AT_BASE;
    flag->carrier = HC_MATCH_NO_SLOT;
    flag->dropped_at = 0;
    flag->release_mask = flag->falling = 0;
}

static int flag_in_reach(HcCollisionPoint actor, HcCollisionPoint position, int32_t radius) {
    int64_t x = (int64_t)actor.x - position.x, y = (int64_t)actor.y - position.y, z = (int64_t)actor.z - position.z;
    return x*x + y*y + z*z < (int64_t)radius*radius;
}

static int pickup_reachable(const HcMatch *, HcCollisionPoint, HcCollisionPoint, int32_t);

static HcStatus drop_objective(HcMatch *match, uint8_t slot, unsigned index, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    HcMatchFlag *flag = &match->flags[index];
    flag->state = HC_FLAG_DROPPED;
    flag->carrier = HC_MATCH_NO_SLOT;
    flag->position = actor->position;
    flag->dropped_at = match->tick;
    flag->falling = 1;
    /* A voluntary release must not immediately trigger walk-over pickup.
       Other players remain eligible, including a teammate taking a pass. */
    flag->release_mask = actor->alive ? (uint8_t)(1u << slot) : 0;
    actor->melee_wait = 0;
    actor->hill_ticks = 0;
    return flag_event(events, HC_MATCH_FLAG_DROPPED, actor->position, slot,
        resolved_variant(&match->config) == HC_MODE_CTF ? (uint8_t)index : HC_MATCH_NO_SLOT);
}

static void take_objective(HcMatch *match, uint8_t slot, HcMatchFlag *flag) {
    HcMatchActor *actor = &match->actors[slot];
    flag->state = HC_FLAG_CARRIED;
    flag->carrier = slot;
    flag->position = actor->position;
    flag->dropped_at = 0;
    flag->release_mask = flag->falling = 0;
    actor->hill_ticks = actor->melee_wait = actor->switch_wait = 0;
    match->bots[slot].waypoint = UINT16_MAX;
    match->bots[slot].refresh_tick = 0;
}

static HcStatus update_flags(HcMatch *match, uint8_t slot, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    unsigned carried = carried_flag(match,slot);
    if (carried < HC_CTF_TEAMS) {
        HcMatchFlag *flag = &match->flags[carried];
        flag->position = actor->position;
        if (pickup_reachable(match, actor->position, match->flags[actor->team].base, MATCH_ONE)) {
            actor->melee_wait = 0;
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
        if (flag->state == HC_FLAG_CARRIED || (flag->release_mask & (1u << slot)) ||
            (team == actor->team && flag->state == HC_FLAG_AT_BASE) ||
            !pickup_reachable(match, actor->position, flag->position, radius)) continue;
        if (team == actor->team) {
            reset_flag(flag);
            HcStatus status = flag_event(events,HC_MATCH_FLAG_RETURNED,flag->position,slot,(uint8_t)team);
            if (status != HC_OK) return status;
        } else {
            take_objective(match, slot, flag);
            return flag_event(events,HC_MATCH_FLAG_TAKEN,actor->position,slot,actor->team);
        }
    }
    return HC_OK;
}

static HcStatus update_oddball(HcMatch *match, uint8_t slot, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    HcMatchFlag *ball = &match->flags[0];
    if (ball->state == HC_FLAG_CARRIED && ball->carrier == slot) {
        ball->position = actor->position;
        if (++actor->hill_ticks >= match->config.rules->tick_hz) {
            actor->hill_ticks = 0;
            if (actor->score != UINT16_MAX) ++actor->score;
        }
        return HC_OK;
    }
    if (ball->state != HC_FLAG_CARRIED) {
        int32_t radius = match->config.rules->pickup_radius;
        if (!(ball->release_mask & (1u << slot)) &&
            pickup_reachable(match, actor->position, ball->position, radius)) {
            take_objective(match, slot, ball);
            return flag_event(events, HC_MATCH_FLAG_TAKEN, actor->position, slot, HC_MATCH_NO_SLOT);
        }
    }
    return HC_OK;
}

int hc_match_in_hill(const HcMatchConfig *config, HcCollisionPoint position) {
    const HcMatchObjectives *o = config->objectives;
    if (!o) return flag_in_reach(position, config->hill_position, config->hill_radius);
    /* Admit the standing body at the marker elevation, including slopes,
       without counting players on another floor above or below it. */
    const int32_t height = config->rules->biped.height[0];
    if (!o->count || (int64_t)position.z + height < o->low_z || (int64_t)position.z - height > o->high_z) return 0;
    for (unsigned i = 0, j = o->count - 1u; i < o->count; j = i++)
        if (hill_turn(o->vertices[j], o->vertices[i], position) < 0) return 0;
    return 1;
}

static void update_koth(HcMatch *match) {
    uint8_t occupant = HC_MATCH_NO_SLOT;
    unsigned count = 0;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        if (!match->actors[i].alive) continue;
        if (hc_match_in_hill(&match->config, match->actors[i].position)) {
            occupant = (uint8_t)i;
            ++count;
        }
    }
    if (count == 1 && occupant < HC_ACTORS) {
        HcMatchActor *actor = &match->actors[occupant];
        if (++actor->hill_ticks >= match->config.rules->tick_hz) {
            actor->hill_ticks = 0;
            if (actor->score != UINT16_MAX) ++actor->score;
        }
    }
}

HcStatus hc_match_cycle_test_weapon(HcMatch *match, uint8_t slot_index, HcMatchEvents *events) {
    if (!match || !events || (events->capacity && !events->items) || events->count > events->capacity)
        return HC_INVALID_ARGUMENT;
    if (match->phase != HC_MATCH_RUNNING || !match->config.test_weapon_mask ||
        slot_index >= match->config.roster.humans || !match->actors[slot_index].alive ||
        carried_flag(match, slot_index) < HC_CTF_TEAMS)
        return HC_NOT_READY;
#ifdef HC_MATCH_WARTHOGS
    if (hc_match_warthog_driver(match,slot_index)) return HC_NOT_READY;
#endif
    HcMatchActor *actor = &match->actors[slot_index];
    unsigned slot = actor->active_weapon;
    unsigned id = actor->weapons[slot].id;
    for (unsigned attempt = 0; attempt < HC_WEAPONS; ++attempt) {
        id = (id+1u)%HC_WEAPONS;
        if (!(match->config.test_weapon_mask & (1u<<id)) || !weapon_available(&match->config,id)) continue;
        HcStatus status = set_actor_zoom(match, slot_index, 0, events);
        if (status != HC_OK) return status;
        status = emit_event(events,HC_MATCH_WEAPON_SELECTED,actor->position,slot_index,HC_MATCH_NO_SLOT,(uint8_t)id);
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

typedef struct {
    uint8_t decisions_per_second;
    uint16_t turn_limit;
    uint16_t sway_yaw;
    uint16_t sway_pitch;
    uint16_t shot_spread_min;
    uint16_t shot_spread_max;
    uint16_t reaction_ms;
    uint16_t reaction_jitter_ms;
    uint8_t burst_min;
    uint8_t burst_max;
    uint16_t cooldown_min_ms;
    uint16_t cooldown_max_ms;
    uint16_t fire_slop;
} BotSkillProfile;

static const BotSkillProfile *bot_skill_profile(uint8_t difficulty) {
    /* Port-authored autonomous input pacing. All weapon/vehicle physics stay tag-derived.
       Angles use 65536 = 360 deg (~182 units/deg). Even Legendary keeps bounded non-zero
       angular dispersion and turn caps so bots stay fair rather than laser aimbots. */
    static const BotSkillProfile profiles[HC_SKILL_COUNT] = {
        [HC_SKILL_EASY] = {
            .decisions_per_second = 3,
            .turn_limit = (uint16_t)(HC_AXIS_ONE * 26 / 100),
            .sway_yaw = 2200, .sway_pitch = 1400,
            .shot_spread_min = 1092, .shot_spread_max = 2730,
            .reaction_ms = 550, .reaction_jitter_ms = 200,
            .burst_min = 2, .burst_max = 4,
            .cooldown_min_ms = 750, .cooldown_max_ms = 1300,
            .fire_slop = 1092
        },
        [HC_SKILL_NORMAL] = {
            .decisions_per_second = 4,
            .turn_limit = (uint16_t)(HC_AXIS_ONE * 42 / 100),
            .sway_yaw = 1456, .sway_pitch = 910,
            .shot_spread_min = 728, .shot_spread_max = 1820,
            .reaction_ms = 380, .reaction_jitter_ms = 160,
            .burst_min = 2, .burst_max = 5,
            .cooldown_min_ms = 520, .cooldown_max_ms = 900,
            .fire_slop = 728
        },
        [HC_SKILL_HEROIC] = {
            .decisions_per_second = 6,
            .turn_limit = (uint16_t)(HC_AXIS_ONE * 64 / 100),
            .sway_yaw = 819, .sway_pitch = 546,
            .shot_spread_min = 364, .shot_spread_max = 1092,
            .reaction_ms = 230, .reaction_jitter_ms = 110,
            .burst_min = 3, .burst_max = 6,
            .cooldown_min_ms = 320, .cooldown_max_ms = 550,
            .fire_slop = 455
        },
        [HC_SKILL_LEGENDARY] = {
            .decisions_per_second = 8,
            .turn_limit = (uint16_t)(HC_AXIS_ONE * 82 / 100),
            .sway_yaw = 364, .sway_pitch = 255,
            .shot_spread_min = 164, .shot_spread_max = 546,
            .reaction_ms = 120, .reaction_jitter_ms = 70,
            .burst_min = 4, .burst_max = 8,
            .cooldown_min_ms = 150, .cooldown_max_ms = 280,
            .fire_slop = 218
        }
    };
    return &profiles[difficulty < HC_SKILL_COUNT ? difficulty : HC_SKILL_NORMAL];
}

static uint16_t bot_ms_to_ticks(uint16_t tick_hz, uint16_t ms) {
    uint32_t ticks = ((uint32_t)tick_hz * ms + 500u) / 1000u;
    if (!ticks && ms) ticks = 1;
    if (ticks > UINT16_MAX) ticks = UINT16_MAX;
    return (uint16_t)ticks;
}

static uint16_t bot_random_range(HcMatch *match, uint16_t lo, uint16_t hi) {
    if (hi <= lo) return lo;
    return (uint16_t)(lo + (uint32_t)(random_word(match) >> 16) % ((uint32_t)hi - lo + 1u));
}

static int16_t bot_random_sway(HcMatch *match, uint16_t limit) {
    if (!limit) return 0;
    uint32_t span = (uint32_t)limit * 2u + 1u;
    return (int16_t)((int32_t)((random_word(match) >> 16) % span) - (int32_t)limit);
}

static void bot_sample_jitter(HcMatch *match, uint16_t spread_min, uint16_t spread_max,
                              int32_t *yaw_out, int32_t *pitch_out) {
    uint32_t radius = spread_min;
    uint16_t theta;
    if (spread_max > spread_min)
        radius += (uint32_t)div_u64_65535((uint64_t)(spread_max - spread_min) * (random_word(match) >> 16));
    theta = (uint16_t)(random_word(match) >> 16);
    *yaw_out = (int32_t)((int64_t)match_cosine(theta) * (int32_t)radius / 32768);
    *pitch_out = (int32_t)((int64_t)match_sine(theta) * (int32_t)radius / 32768);
}

static HcStatus muzzle_angles(HcMatch *match, uint16_t base_yaw, int16_t base_pitch,
                              const HcMatchWeaponRules *weapon, uint16_t *yaw, int16_t *pitch) {
    int32_t x, y;
    int32_t spread = weapon->spread_min;
    if (weapon->spread_max != weapon->spread_min)
        spread += (int32_t)div_u64_65535((uint64_t)(weapon->spread_max - weapon->spread_min) *
                                         (random_word(match) >> 16));
    *yaw = base_yaw;
    *pitch = base_pitch;
    if (!spread) return HC_OK;
    for (unsigned i = 0; i < 16; ++i) {
        x = (int32_t)(random_word(match) >> 16) - 32768;
        y = (int32_t)(random_word(match) >> 16) - 32768;
        if ((int64_t)x*x + (int64_t)y*y > INT64_C(1073741824)) continue;
        *yaw = (uint16_t)(base_yaw + x * spread / 32768);
        *pitch = (int16_t)clamp_pitch((int32_t)base_pitch + y * spread / 32768);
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

static HcStatus acquire_guided_target(HcMatch *match, uint8_t owner, const HcMatchWeaponAim *aim,
                                       HcCollisionPoint origin, HcCollisionPoint *direction, uint8_t *target_slot);

static uint32_t weapon_fire_interval(const HcMatchWeaponRules *weapon, uint32_t fire_rate_q24) {
    if (weapon->interval_min_q16 && weapon->interval_max_q16) {
        uint32_t span = weapon->interval_max_q16 - weapon->interval_min_q16;
        uint32_t drop = (uint32_t)(((uint64_t)span * fire_rate_q24) >> 24);
        return weapon->interval_max_q16 - drop;
    }
    return weapon->interval_q16;
}

static int sim_proj_is_explosive(const HcMatch *match, const HcMatchProjectile *proj) {
    if (proj->visual_kind == HC_PROJ_OVERRIDE_TANK_SHELL ||
        proj->visual_kind == HC_PROJ_OVERRIDE_BANSHEE_ROD)
        return 1;
    if (proj->vehicle_weapon == HC_VEH_WEP_ROCKET_WARTHOG ||
        proj->vehicle_weapon == HC_VEH_WEP_SCORPION_CANNON ||
        proj->vehicle_weapon == HC_VEH_WEP_BANSHEE_FUEL_ROD)
        return 1;
    if (proj->weapon < HC_WEAPONS) {
        const HcMatchWeaponRules *wr = &match->config.rules->weapons[proj->weapon];
        if (wr->terminal_ready || wr->fuel_rod_ready) return 1;
    }
    return 0;
}

static int alloc_sim_projectile(HcMatch *match, const uint32_t fresh[3], uint32_t *advanced) {
    int recycle = -1;
    int32_t oldest_range = INT32_MAX;
    for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
        const HcMatchProjectile *proj = &match->projectiles[i];
        if (!proj->active) { recycle = (int)i; break; }
        if (fresh && (fresh[i >> 5] & (UINT32_C(1) << (i & 31u)))) continue;
        if (!sim_proj_is_explosive(match, proj) && proj->range_left < oldest_range) {
            oldest_range = proj->range_left;
            recycle = (int)i;
        }
    }
    /* A new projectile in a reused slot still needs its first step. */
    if (advanced && recycle >= 0)
        advanced[(unsigned)recycle >> 5] &= ~(UINT32_C(1) << (recycle & 31));
    return recycle;
}

static HcStatus fire_weapon(HcMatch *match, uint8_t slot, HcMatchEvents *events,
                            uint32_t carry, uint32_t *advanced) {
    HcMatchActor *actor = &match->actors[slot];
    HcMatchWeapon *active = &actor->weapons[actor->active_weapon];
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[active->id];
    HcCollisionPoint origin;
    HcStatus status;
    uint32_t fresh[3] = {0, 0, 0};
    uint16_t aim_yaw = actor->yaw;
    int16_t aim_pitch = actor->pitch;
    int battery = weapon->ammo_kind == HC_WEAP_AMMO_BATTERY;
    uint32_t interval;
    if (battery) {
        if (active->age >= MATCH_FIRE_RATE_ONE) return HC_NOT_READY;
    } else if (active->loaded < weapon->rounds_per_shot) {
        return HC_NOT_READY;
    }
    status = hc_match_camera(match, slot, &origin);
    if (status != HC_OK) return status;
    if (actor->kind == HC_BOT && match->config.bots_enabled) {
        const BotSkillProfile *skill = bot_skill_profile(match->config.bot_difficulty);
        int32_t jyaw, jpitch;
        bot_sample_jitter(match, skill->shot_spread_min, skill->shot_spread_max, &jyaw, &jpitch);
        aim_yaw = (uint16_t)(aim_yaw + jyaw);
        aim_pitch = (int16_t)clamp_pitch((int32_t)aim_pitch + jpitch);
    }
    for (unsigned pellet = 0; pellet < weapon->pellets; ++pellet) {
        int slot_idx = alloc_sim_projectile(match, fresh, advanced);
        if (slot_idx < 0) break;
        HcMatchProjectile *projectile = &match->projectiles[slot_idx];
        uint16_t yaw;
        int16_t pitch;
        uint8_t guided = 0;
        status = muzzle_angles(match, aim_yaw, aim_pitch, weapon, &yaw, &pitch);
        if (status != HC_OK) return status;
        if (weapon->needle_ready && match->config.rules->needler_aim) {
            HcCollisionPoint dir = view_direction_angles(yaw, pitch);
            status = acquire_guided_target(match, slot, match->config.rules->needler_aim,
                                           origin, &dir, &guided);
            if (status != HC_OK) return status;
            projectile->velocity = (HcCollisionPoint){
                scale_q16(dir.x, weapon->velocity),
                scale_q16(dir.y, weapon->velocity),
                scale_q16(dir.z, weapon->velocity)
            };
        } else {
            int32_t horizontal = (int32_t)((int64_t)weapon->velocity * match_cosine((uint16_t)pitch) / 32768);
            projectile->velocity.x = (int32_t)((int64_t)horizontal * match_cosine(yaw) / 32768);
            projectile->velocity.y = (int32_t)((int64_t)horizontal * match_sine(yaw) / 32768);
            projectile->velocity.z = (int32_t)((int64_t)weapon->velocity * match_sine((uint16_t)pitch) / 32768);
            if (weapon->burn_ready) {
                /* Owned PC flame.proj sets ProjectileFlags bit 4 (0x10):
                   combine_initial_velocity_with_parent_velocity. */
                projectile->velocity.x += actor->velocity.x;
                projectile->velocity.y += actor->velocity.y;
                projectile->velocity.z += actor->velocity.z;
            }
        }
        projectile->position = origin;
        projectile->range_left = weapon->range;
        projectile->owner = slot;
        projectile->owner_generation = actor->generation;
        projectile->deceleration_remainder = 0;
        projectile->vehicle_weapon = HC_VEH_WEP_NONE;
        projectile->lifetime_left = weapon->projectile_lifetime_ticks;
        projectile->weapon = active->id;
        projectile->bolt = HC_BOLT_NONE;
        projectile->visual_kind = HC_PROJ_OVERRIDE_NONE;
        projectile->guidance_slot = guided;
        projectile->guidance_generation = guided ? match->actors[guided - 1].generation : 0;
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
        fresh[(unsigned)slot_idx >> 5] |= UINT32_C(1) << ((unsigned)slot_idx & 31u);
    }
    if (!battery) active->loaded -= weapon->rounds_per_shot;
    if (match->config.rules->weapon_thermal) {
        const HcMatchWeaponThermal *thermal = &match->config.rules->weapon_thermal[active->id];
        uint32_t heat_limit = actor->kind == HC_HUMAN ? MATCH_FIRE_RATE_ONE : thermal->overheat;
        add_weapon_heat(actor, active, heat_limit, thermal->shot_heat, thermal->shot_age);
    }
    interval = weapon_fire_interval(weapon, active->fire_rate_q24);
    active->fire_wait = interval > carry ? interval - carry : 0;
    active->chamber_wait = weapon->chamber_ticks;
    active->reload_wait = 0;
    active->reload_phase = HC_RELOAD_NONE;
    return emit_event(events, HC_MATCH_FIRED, origin, slot, HC_MATCH_NO_SLOT, active->id);
}

static HcStatus reload_phase(HcMatchActor *actor, uint8_t slot, HcMatchWeapon *active,
                             HcMatchReloadPhase phase, uint16_t ticks, HcMatchEvents *events) {
    HcMatchEvent *ev = NULL;
    HcStatus status = emit_event_out(events, HC_MATCH_RELOAD, actor->position, slot, HC_MATCH_NO_SLOT, active->id, &ev);
    if (status != HC_OK) return status;
    active->reload_phase = (uint8_t)phase;
    active->reload_wait = ticks;
    ev->effect_variant = (uint8_t)phase;
    ev->reload_partial = active->loaded != 0;
    return HC_OK;
}

enum {
    WEAP_RELOAD_EMPTY_BIT = 0x01u,
    WEAP_FIRE_BUF_SHIFT = 1u,
    WEAP_FIRE_BUF_MASK = 0x0Eu,
    WEAP_MELEE_BUF_SHIFT = 4u,
    WEAP_MELEE_BUF_MASK = 0x70u,
    WEAP_INPUT_BUF_LOAD = 4u
};

static unsigned weapon_fire_buffer(const HcMatchWeapon *w) {
    return (unsigned)((w->reload_started_empty & WEAP_FIRE_BUF_MASK) >> WEAP_FIRE_BUF_SHIFT);
}

static void set_weapon_fire_buffer(HcMatchWeapon *w, unsigned ticks) {
    if (ticks > WEAP_INPUT_BUF_LOAD) ticks = WEAP_INPUT_BUF_LOAD;
    w->reload_started_empty = (uint8_t)((w->reload_started_empty & ~WEAP_FIRE_BUF_MASK) |
                                        (ticks << WEAP_FIRE_BUF_SHIFT));
}

static unsigned weapon_melee_buffer(const HcMatchWeapon *w) {
    return (unsigned)((w->reload_started_empty & WEAP_MELEE_BUF_MASK) >> WEAP_MELEE_BUF_SHIFT);
}

static void set_weapon_melee_buffer(HcMatchWeapon *w, unsigned ticks) {
    if (ticks > WEAP_INPUT_BUF_LOAD) ticks = WEAP_INPUT_BUF_LOAD;
    w->reload_started_empty = (uint8_t)((w->reload_started_empty & ~WEAP_MELEE_BUF_MASK) |
                                        (ticks << WEAP_MELEE_BUF_SHIFT));
}

static HcStatus start_reload(HcMatchActor *actor, uint8_t slot, HcMatchWeapon *active,
                              const HcMatchWeaponRules *weapon, HcMatchEvents *events) {
    if (!active->reserve || active->loaded >= weapon->magazine || active->reload_wait) return HC_OK;
    if (!weapon->reload_ticks) return HC_MISSING_SOURCE;
    active->reload_started_empty = (uint8_t)((active->reload_started_empty & ~WEAP_RELOAD_EMPTY_BIT) |
                                             (!active->loaded ? WEAP_RELOAD_EMPTY_BIT : 0u));
    return reload_phase(actor, slot, active, weapon->reload_enter_ticks ? HC_RELOAD_ENTER : HC_RELOAD_INSERT,
                        weapon->reload_enter_ticks ? weapon->reload_enter_ticks : weapon->reload_ticks, events);
}

static HcStatus exit_reload(HcMatchActor *actor, uint8_t slot, HcMatchWeapon *active,
                             const HcMatchWeaponRules *weapon, HcMatchEvents *events) {
    return (active->reload_started_empty & WEAP_RELOAD_EMPTY_BIT) ?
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
    return (int32_t)sim_udiv64((uint64_t)(limit - value) * MATCH_ONE, (uint64_t)(limit - limit / 2));
}

static HcCollisionPoint aim_capsule(const HcMatch *match, const HcMatchActor *target,
                                    HcCollisionPoint origin, HcCollisionPoint dir, int32_t width) {
    HcSweepBody body = body_for(match, target);
    HcCollisionPoint delta = difference(target->position, origin);
    int64_t horizontal = (int64_t)dir.x*dir.x + (int64_t)dir.y*dir.y;
    int64_t height = body.radius;
    if (horizontal) {
        int64_t along = (int64_t)delta.x*dir.x + (int64_t)delta.y*dir.y;
        height = sim_sdiv64(along * dir.z, horizontal) - delta.z;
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

static HcStatus acquire_guided_target(HcMatch *match, uint8_t owner, const HcMatchWeaponAim *aim,
                                       HcCollisionPoint origin, HcCollisionPoint *direction, uint8_t *target_slot) {
    uint32_t best_distance = UINT32_MAX;
    int32_t best_auto = 0, best_magnet = 0;
    uint16_t best_angle = UINT16_MAX;
    HcCollisionPoint best_direction = *direction;
    uint32_t range = aim->autoaim_range > aim->magnetism_range ?
        (uint32_t)aim->autoaim_range : (uint32_t)aim->magnetism_range;
    const HcMatchVariant variant = resolved_variant(&match->config);
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *actor = &match->actors[i];
        HcCollisionPoint delta, normalized, target;
        HcSweepHit hit;
        HcStatus status;
        if (i == owner || !actor->alive) continue;
        if (is_team_variant(variant) && actor->team == match->actors[owner].team) continue;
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
                            HcMatchEvents *events, uint32_t *advanced) {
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
        uint32_t chance = (uint32_t)sim_udiv64(
            (uint64_t)(active->age - trigger->misfire_start) * trigger->misfire_chance,
            (uint64_t)(MATCH_FIRE_RATE_ONE - trigger->misfire_start));
        if ((random_word(match) >> 8) < chance) kind = HC_MATCH_MISFIRE;
    }
    if (kind == HC_MATCH_FIRED) {
        int slot_idx = alloc_sim_projectile(match, NULL, advanced);
        if (slot_idx >= 0) {
            uint8_t target = 0;
            status = hc_match_view_direction(match, slot, &direction);
            if (status != HC_OK) return status;
            if (actor->kind == HC_BOT && match->config.bots_enabled) {
                const BotSkillProfile *skill = bot_skill_profile(match->config.bot_difficulty);
                int32_t jyaw, jpitch;
                bot_sample_jitter(match, skill->shot_spread_min, skill->shot_spread_max, &jyaw, &jpitch);
                direction = view_direction_angles((uint16_t)(actor->yaw + jyaw),
                    (int16_t)clamp_pitch((int32_t)actor->pitch + jpitch));
            }
            if (charged && match->config.rules->plasma_aim) {
                status = acquire_guided_target(match, slot, match->config.rules->plasma_aim,
                                               origin, &direction, &target);
                if (status != HC_OK) return status;
            }
            match->projectiles[slot_idx] = (HcMatchProjectile){
                .position = origin, .range_left = bolt->range, .owner_generation = actor->generation,
                .velocity = {scale_q16(direction.x, bolt->speed), scale_q16(direction.y, bolt->speed),
                             scale_q16(direction.z, bolt->speed)},
                .active = 1, .owner = slot, .weapon = HC_PLASMA_PISTOL, .bolt = (uint8_t)type,
                .guidance_slot = target, .guidance_generation = target ? match->actors[target - 1].generation : 0
            };
        }
    }
    uint32_t previous_heat = active->heat;
    add_weapon_heat(actor, active, actor->kind == HC_HUMAN ? MATCH_FIRE_RATE_ONE : thermal->overheat,
                    charged ? trigger->charged_heat : thermal->shot_heat,
                    charged ? trigger->charged_age : thermal->shot_age);
    if (previous_heat < thermal->overheat && active->heat >= thermal->overheat)
        active->overheat_variant = (uint8_t)charged;
    {
        HcMatchEvent *ev = NULL;
        status = emit_event_out(events, kind, origin, slot, HC_MATCH_NO_SLOT, HC_PLASMA_PISTOL, &ev);
        if (status == HC_OK) ev->effect_variant = (uint8_t)charged;
    }
    return status;
}

static HcStatus plasma_controls(HcMatch *match, uint8_t slot, HcMatchWeapon *active,
                               uint32_t pressed, uint32_t released, HcMatchEvents *events, uint32_t *advanced) {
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
        return fire_plasma(match, slot, active, charged, events, advanced);
    }
    return HC_OK;
}

static HcStatus weapon_controls(HcMatch *match, uint8_t slot, uint32_t pressed, uint32_t released, uint32_t held,
                                 HcMatchEvents *events, uint32_t *carry, uint32_t *advanced) {
    HcMatchActor *actor = &match->actors[slot];
    HcMatchWeapon *active = &actor->weapons[actor->active_weapon];
    const HcMatchWeaponRules *weapon;
    unsigned automatic, trigger, buffered_fire;
    HcStatus status;
    if (actor->melee_wait) {
        if (pressed & HC_ACTION_BIT(HC_MELEE)) set_weapon_melee_buffer(active, WEAP_INPUT_BUF_LOAD);
        if ((pressed & HC_ACTION_BIT(HC_FIRE)) &&
            !(active->id == HC_PLASMA_PISTOL && plasma_pistol_active(&match->config)))
            set_weapon_fire_buffer(active, WEAP_INPUT_BUF_LOAD);
        return HC_OK;
    }
    if ((pressed & HC_ACTION_BIT(HC_SWITCH_WEAPON)) && !actor->switch_wait &&
        actor->weapons[1 - actor->active_weapon].id != HC_MATCH_NO_SLOT) {
        status = set_actor_zoom(match, slot, 0, events);
        if (status != HC_OK) return status;
        active->reload_wait = 0;
        active->reload_phase = HC_RELOAD_NONE;
        active->charge_ticks = 0;
        set_weapon_fire_buffer(active, 0);
        set_weapon_melee_buffer(active, 0);
        actor->active_weapon ^= 1;
        actor->switch_wait = match->config.rules->biped.swap_ticks;
        *carry = 0;
        status = emit_event(events, HC_MATCH_WEAPON_SELECTED, actor->position,
            slot, HC_MATCH_NO_SLOT, actor->weapons[actor->active_weapon].id);
        if (status != HC_OK) return status;
        active = &actor->weapons[actor->active_weapon];
    }
    weapon = &match->config.rules->weapons[active->id];
    if (((pressed & HC_ACTION_BIT(HC_MELEE)) || weapon_melee_buffer(active)) && weapon->melee_ticks) {
        set_weapon_melee_buffer(active, 0);
        set_weapon_fire_buffer(active, 0);
        status = set_actor_zoom(match, slot, 0, events);
        if (status != HC_OK) return status;
        actor->switch_wait = 0;
        actor->melee_wait = weapon->melee_ticks;
        active->reload_wait = 0;
        active->reload_phase = HC_RELOAD_NONE;
        active->charge_ticks = 0;
        return emit_event(events, HC_MATCH_MELEE, actor->position, slot, HC_MATCH_NO_SLOT, active->id);
    }
    if (actor->switch_wait) {
        if ((pressed & HC_ACTION_BIT(HC_FIRE)) &&
            !(active->id == HC_PLASMA_PISTOL && plasma_pistol_active(&match->config)))
            set_weapon_fire_buffer(active, WEAP_INPUT_BUF_LOAD);
        return HC_OK;
    }
    if (active->id == HC_PLASMA_PISTOL && plasma_pistol_active(&match->config)) {
        if (actor->kind == HC_BOT) released |= pressed & HC_ACTION_BIT(HC_FIRE);
        return plasma_controls(match, slot, active, pressed, released, events, advanced);
    }
    if ((pressed & HC_ACTION_BIT(HC_ZOOM)) && weapon->zoom_levels && !active->reload_wait) {
        uint8_t next_zoom = (uint8_t)((actor->zoom_level + 1u) % (weapon->zoom_levels + 1u));
        status = set_actor_zoom(match, slot, next_zoom, events);
        if (status != HC_OK) return status;
    }
    if (weapon->ammo_kind != HC_WEAP_AMMO_BATTERY && (pressed & HC_ACTION_BIT(HC_RELOAD))) {
        if (active->reserve && active->loaded < weapon->magazine && !active->reload_wait) {
            status = set_actor_zoom(match, slot, 0, events);
            if (status != HC_OK) return status;
        }
        status = start_reload(actor, slot, active, weapon, events);
        if (status != HC_OK) return status;
    }
    automatic = active->id == HC_PISTOL ? match->config.pistol_auto : !weapon->semi_automatic;
    buffered_fire = weapon_fire_buffer(active) != 0;
    trigger = (pressed & HC_ACTION_BIT(HC_FIRE)) != 0 || buffered_fire ||
              (automatic && (held & HC_ACTION_BIT(HC_FIRE)));
    if (!trigger) return HC_OK;
    if (active->overheated) {
        set_weapon_fire_buffer(active, 0);
        return HC_OK;
    }
    if (active->fire_wait || active->chamber_wait) {
        if (pressed & HC_ACTION_BIT(HC_FIRE)) set_weapon_fire_buffer(active, WEAP_INPUT_BUF_LOAD);
        return HC_OK;
    }
    if (weapon->ammo_kind == HC_WEAP_AMMO_BATTERY) {
        set_weapon_fire_buffer(active, 0);
        if (active->age >= MATCH_FIRE_RATE_ONE) {
            if (!(pressed & HC_ACTION_BIT(HC_FIRE)) && !buffered_fire) return HC_OK;
            return emit_event(events, HC_MATCH_DRY, actor->position, slot, HC_MATCH_NO_SLOT, active->id);
        }
        status = fire_weapon(match, slot, events, *carry, advanced);
        *carry = 0;
        return status;
    }
    if (active->reload_wait && weapon->reload_enter_ticks) {
        if (active->loaded >= weapon->rounds_per_shot && active->reload_phase <= HC_RELOAD_INSERT) {
            set_weapon_fire_buffer(active, 0);
            return exit_reload(actor, slot, active, weapon, events);
        }
        if (pressed & HC_ACTION_BIT(HC_FIRE)) set_weapon_fire_buffer(active, WEAP_INPUT_BUF_LOAD);
        return HC_OK;
    }
    if (active->reload_wait && (weapon->rounds_reloaded >= weapon->magazine ||
        active->loaded < weapon->rounds_per_shot)) {
        if (pressed & HC_ACTION_BIT(HC_FIRE)) set_weapon_fire_buffer(active, WEAP_INPUT_BUF_LOAD);
        return HC_OK;
    }
    set_weapon_fire_buffer(active, 0);
    if (active->loaded < weapon->rounds_per_shot) {
        if (active->reserve) {
            status = set_actor_zoom(match, slot, 0, events);
            if (status != HC_OK) return status;
            return start_reload(actor, slot, active, weapon, events);
        }
        if (!(pressed & HC_ACTION_BIT(HC_FIRE)) && !buffered_fire) return HC_OK;
        return emit_event(events, HC_MATCH_DRY, actor->position, slot, HC_MATCH_NO_SLOT, active->id);
    }
    status = fire_weapon(match, slot, events, *carry, advanced);
    *carry = 0;
    return status;
}

static HcStatus weapon_heat_event(HcMatchEvents *events, HcMatchEventKind kind,
                                  const HcMatchActor *actor, uint8_t slot, unsigned weapon_slot) {
    const HcMatchWeapon *weapon = &actor->weapons[weapon_slot];
    HcMatchEvent *event = NULL;
    HcStatus status = emit_event_out(events,kind,actor->position,slot,HC_MATCH_NO_SLOT,weapon->id,&event);
    if (status == HC_OK) {
        event->weapon_slot = (uint8_t)weapon_slot;
        event->effect_variant = weapon->overheat_variant;
        event->weapon_presented = actor->active_weapon == weapon_slot;
    }
    return status;
}

static HcStatus update_weapons(HcMatch *match, uint8_t slot, const HcMatchInput *input,
                               HcMatchEvents *events, uint32_t *advanced) {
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
        {
            unsigned fb = weapon_fire_buffer(active);
            unsigned mb = weapon_melee_buffer(active);
            if (fb) set_weapon_fire_buffer(active, fb - 1u);
            if (mb) set_weapon_melee_buffer(active, mb - 1u);
        }
        if (active->reload_wait && --active->reload_wait == 0) {
            const int repeat = i == actor->active_weapon && !(action->held & HC_ACTION_BIT(HC_FIRE));
            status = finish_reload_phase(actor, slot, active, weapon, repeat, events);
            if (status != HC_OK) return status;
        }
    }
    if (input->transition_counts[slot]) {
        uint32_t seen_pressed = 0, seen_released = 0;
        for (unsigned i = 0; i < input->transition_counts[slot]; ++i) {
            const HcActions *edge = &input->transitions[slot][i];
            if (edge->cancelled) {
                HcMatchWeapon *cur = &actor->weapons[actor->active_weapon];
                cur->charge_ticks = 0;
                set_weapon_fire_buffer(cur, 0);
                set_weapon_melee_buffer(cur, 0);
            }
            seen_pressed |= edge->pressed;
            seen_released |= edge->released;
            status = weapon_controls(match, slot, edge->pressed, edge->released, 0, events, &carry, advanced);
            if (status != HC_OK) return status;
        }
        if (action->cancelled) {
            HcMatchWeapon *cur = &actor->weapons[actor->active_weapon];
            cur->charge_ticks = 0;
            set_weapon_fire_buffer(cur, 0);
            set_weapon_melee_buffer(cur, 0);
        }
        status = weapon_controls(match, slot, action->pressed & ~seen_pressed,
                                 action->released & ~seen_released, action->held, events, &carry, advanced);
    } else {
        if (action->cancelled) {
            HcMatchWeapon *cur = &actor->weapons[actor->active_weapon];
            cur->charge_ticks = 0;
            set_weapon_fire_buffer(cur, 0);
            set_weapon_melee_buffer(cur, 0);
        }
        status = weapon_controls(match, slot, action->pressed, action->released, action->held, events, &carry, advanced);
    }
    if (status != HC_OK) return status;
    if (!(action->held & HC_ACTION_BIT(HC_FIRE))) {
        HcMatchWeapon *cur = &actor->weapons[actor->active_weapon];
        if (!action->cancelled && cur->charge_ticks &&
            cur->id == HC_PLASMA_PISTOL && plasma_pistol_active(&match->config)) {
            status = plasma_controls(match, slot, cur, 0, HC_ACTION_BIT(HC_FIRE), events, advanced);
            if (status != HC_OK) return status;
        }
        cur->charge_ticks = 0;
    }
    {
        HcMatchWeapon *cur = &actor->weapons[actor->active_weapon];
        if (cur->id != HC_MATCH_NO_SLOT && !actor->melee_wait && !actor->switch_wait && !actor->throw_frame) {
            const HcMatchWeaponRules *cw = &match->config.rules->weapons[cur->id];
            const int is_plasma = cur->id == HC_PLASMA_PISTOL && plasma_pistol_active(&match->config);
            if (!is_plasma && cw->ammo_kind != HC_WEAP_AMMO_BATTERY && cw->reload_ticks &&
                !cur->overheated && !cur->fire_wait && !cur->chamber_wait && !cur->reload_wait &&
                cur->loaded < cw->rounds_per_shot && cur->reserve > 0) {
                status = set_actor_zoom(match, slot, 0, events);
                if (status != HC_OK) return status;
                status = start_reload(actor, slot, cur, cw, events);
                if (status != HC_OK) return status;
            }
        }
    }

    for (unsigned i = 0; i < 2; ++i) {
        HcMatchWeapon *active = &actor->weapons[i];
        if (active->id == HC_MATCH_NO_SLOT) continue;
        const HcMatchWeaponRules *weapon = &match->config.rules->weapons[active->id];
        int has_ramp = weapon->interval_min_q16 && weapon->interval_max_q16;
        if ((!weapon->has_contrail || !weapon->rounds_between_tracers) && !has_ramp) continue;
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

static HcStatus spawn_dropped_weapon(HcMatch *match, HcCollisionPoint position,
                                     HcMatchWeapon dropped, uint8_t actor_slot,
                                     HcMatchEvents *events) {
    unsigned index = HC_MATCH_DROPPED_WEAPONS;
    uint32_t oldest = UINT32_MAX;
    uint32_t lifetime = (uint32_t)30u * match->config.rules->tick_hz;
    if (dropped.id >= HC_WEAPONS) return HC_OK;
    for (unsigned i = 0; i < HC_MATCH_DROPPED_WEAPONS; ++i) {
        if (!match->dropped_weapons[i].active) { index = i; break; }
        if (match->dropped_weapons[i].despawn_at < oldest) {
            oldest = match->dropped_weapons[i].despawn_at;
            index = i;
        }
    }
    if (index >= HC_MATCH_DROPPED_WEAPONS) return HC_OK;
    /* Release from the same stance-dependent origin as a live shot. The
       camera has already switched to its chase offset after a death. */
    const int32_t height = stance_value(match->config.rules->biped.eye_height,
                                        match->actors[actor_slot].stance);
    if (!point_add(position, (HcCollisionPoint){0, 0, height}, &position)) return HC_CAPACITY;
    dropped.fire_wait = 0;
    dropped.reload_wait = 0;
    dropped.reload_phase = HC_RELOAD_NONE;
    dropped.chamber_wait = 0;
    dropped.charge_ticks = 0;
    dropped.fire_rate_q24 = 0;
    dropped.reload_started_empty = 0;
    match->dropped_weapons[index] = (HcMatchDroppedWeapon){
        .position = position,
        .despawn_at = match->tick > UINT32_MAX - lifetime ? UINT32_MAX : match->tick + lifetime,
        .weapon = dropped,
        .active = 1, .fall_tick = 1
    };
    return emit_event(events, HC_MATCH_WEAPON_DROPPED, position, actor_slot, HC_MATCH_NO_SLOT, dropped.id);
}

/* Dropped weapons, flags and skulls share the same swept gravity step.
   HC_NOT_READY indicates an item fell out of the playable world. */
static HC_SIM_COLD HcStatus fall_item(const HcMatchConfig *config, HcCollisionPoint *position,
                                      uint32_t tick, int *landed) {
    const int32_t lower = config->has_void_kill_z ? config->void_kill_z : -MATCH_WORLD_BOUND;
    if (position->z <= lower) return HC_NOT_READY;
    const uint32_t speed = (uint32_t)config->rules->biped.gravity * tick;
    const uint32_t remaining = (uint32_t)(position->z - lower);
    HcCollisionPoint end = *position;
    end.z -= (int32_t)(speed < remaining ? speed : remaining);
    HcSweepHit hit;
    HcStatus status = hc_collision_sweep(config->collision, *position, end,
                                         (HcSweepBody){0, 0}, config->collision_scratch, &hit);
    if (status != HC_OK) return status;
    *landed = hit.hit;
    if (hit.hit) {
        if (hit.fraction)
            position->z -= scale_q16(position->z - end.z, (int32_t)hit.fraction - 1);
    } else if (speed >= remaining) return HC_NOT_READY;
    else *position = end;
    return HC_OK;
}

/* Advance once per match tick, even if no actors are alive. */
static HC_SIM_COLD HcStatus update_dropped_weapons(HcMatch *match) {
    const HcMatchConfig *config = &match->config;
    const int32_t lower = config->has_void_kill_z ? config->void_kill_z : -MATCH_WORLD_BOUND;
    for (unsigned i = 0; i < HC_MATCH_DROPPED_WEAPONS; ++i) {
        HcMatchDroppedWeapon *drop = &match->dropped_weapons[i];
        if (!drop->active) continue;
        if (match->tick >= drop->despawn_at || drop->position.z < lower) {
            drop->active = 0;
            continue;
        }
        if (!drop->fall_tick) continue;
        int landed;
        HcStatus status = fall_item(config, &drop->position, drop->fall_tick, &landed);
        if (status == HC_NOT_READY) drop->active = 0;
        else if (status != HC_OK) return status;
        else if (landed) drop->fall_tick = 0;
        else ++drop->fall_tick;
    }
    return HC_OK;
}

static HC_SIM_COLD HcStatus update_dropped_objectives(HcMatch *match, HcMatchVariant variant,
                                                      HcMatchEvents *events) {
    const HcMatchConfig *config = &match->config;
    const unsigned count = variant == HC_MODE_CTF ? HC_CTF_TEAMS : 1;
    for (unsigned team = 0; team < count; ++team) {
        HcMatchFlag *item = &match->flags[team];
        if (item->state != HC_FLAG_DROPPED) continue;
        const uint32_t age = match->tick - item->dropped_at;
        int expired = age > (uint32_t)CTF_RETURN_SECONDS * config->rules->tick_hz;
        if (!expired && age && item->falling) {
            int landed;
            HcStatus status = fall_item(config, &item->position, age, &landed);
            if (status == HC_NOT_READY) expired = 1;
            else if (status != HC_OK) return status;
            else if (landed) item->falling = 0;
        }
        if (expired) {
            reset_flag(item);
            HcStatus status = flag_event(events, HC_MATCH_FLAG_RETURNED, item->position, HC_MATCH_NO_SLOT,
                variant == HC_MODE_CTF ? (uint8_t)team : HC_MATCH_NO_SLOT);
            if (status != HC_OK) return status;
        } else if (item->release_mask) {
            for (unsigned slot = 0; slot < HC_ACTORS; ++slot) {
                if (!(item->release_mask & (1u << slot))) continue;
                const HcMatchActor *actor = &match->actors[slot];
                if (!actor->alive || !flag_in_reach(actor->position, item->position, config->rules->pickup_radius))
                    item->release_mask = 0;
            }
        }
    }
    return HC_OK;
}

/* Run before any live actor can cause a death this tick. While dead,
   airborne_ticks measures pose age independently of respawn penalties.
   Keep inertia and BSP collision only, with no input or landing damage. */
static HC_SIM_COLD HcStatus update_fallen_actors(HcMatch *match) {
    const HcMatchConfig *config = &match->config;
    const int32_t lower = config->has_void_kill_z ? config->void_kill_z : -MATCH_WORLD_BOUND;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        HcMatchActor *actor = &match->actors[i];
        if (actor->kind == HC_EMPTY || actor->alive) continue;
        if (actor->airborne_ticks < UINT16_MAX) ++actor->airborne_ticks;
        if (actor->grounded || actor->position.z <= lower) continue;
        const int32_t gravity = config->rules->biped.gravity;
        const int32_t down = lower - actor->position.z;
        actor->velocity.z = actor->velocity.z < down + gravity ? down : actor->velocity.z - gravity;
        HcCollisionPoint end;
        if (!point_add(actor->position, actor->velocity, &end)) {
            actor->velocity.x = actor->velocity.y = 0;
            if (actor->velocity.z > 0) actor->velocity.z = 0;
        }
        HcStatus status = move_capsule(match, actor);
        if (status != HC_OK) return status;
        if (actor->grounded || actor->position.z <= lower)
            actor->velocity = (HcCollisionPoint){0};
    }
    return HC_OK;
}

static HcStatus kill_actor(HcMatch *match, uint8_t target, uint8_t attacker, uint8_t weapon,
                           uint8_t grenade, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[target];
    HcMatchVariant variant = resolved_variant(&match->config);
    HcMatchWeapon active_copy = actor->weapons[actor->active_weapon];
    actor->alive = 0;
    actor->vitality = 0;
    actor->airborne_ticks = 0;
    if (actor->grounded) actor->velocity = (HcCollisionPoint){0};
    actor->zoom_level = 0;
    actor->stun_wait = 0;
    actor->burn_ticks = 0;
    actor->burn_interval_wait = 0;
    actor->overshield_ticks = 0;
    actor->camo_ticks = 0;
    actor->hill_ticks = 0;
    clear_actor_needles(match, target);
    actor->respawn_at = match->tick + match->config.rules->respawn_ticks;
    if (variant == HC_MODE_CTF) actor->respawn_at = match->tick + CTF_RESPAWN_TICKS;
    if (actor->deaths != UINT16_MAX) ++actor->deaths;
    if (attacker < HC_ACTORS && attacker != target) {
        HcMatchActor *scorer = &match->actors[attacker];
        if (variant == HC_MODE_SLAYER && scorer->score != UINT16_MAX) ++scorer->score;
        else if (variant == HC_MODE_TEAM_SLAYER) {
            if (scorer->team != actor->team && scorer->team < HC_CTF_TEAMS) {
                if (scorer->score != UINT16_MAX) ++scorer->score;
                if (match->team_score[scorer->team] != UINT16_MAX) ++match->team_score[scorer->team];
            } else if (match->config.suicide_penalty) {
                actor->respawn_at += match->config.rules->suicide_penalty_ticks;
            }
        }
        if (variant == HC_MODE_CTF && scorer->team == actor->team && match->config.suicide_penalty)
            actor->respawn_at += CTF_SUICIDE_TICKS;
    } else if (match->config.suicide_penalty) {
        actor->respawn_at += variant == HC_MODE_CTF ?
            CTF_SUICIDE_TICKS : match->config.rules->suicide_penalty_ticks;
    }
    HcMatchEvent *ev = NULL;
    HcStatus status = emit_event_out(events, HC_MATCH_DIED, actor->position, attacker, target, weapon, &ev);
    if (status == HC_OK) {
        ev->grenade = grenade;
        unsigned carried = carried_flag(match,target);
        if (carried < HC_CTF_TEAMS) status = drop_objective(match, target, carried, events);
    }
    if (status == HC_OK && match->config.rules->pickup_radius > 0 && active_copy.id < HC_WEAPONS)
        status = spawn_dropped_weapon(match, actor->position, active_copy, target, events);
    return status;
}

#ifdef HC_MATCH_WARTHOGS
static HcStatus vehicle_step(HcMatch *match, unsigned slot, const HcActions *actions,
                             HcVehicleStepResult *result, bool *consumed, HcMatchEvents *events) {
    HcStatus status = hc_match_vehicle_motion_step(match, slot, actions, result, consumed);
    if (status != HC_OK || !result->splattered_mask) return status;
    for (unsigned v = 0; v < HC_ACTORS; ++v) {
        if (!(result->splattered_mask & (1u << v))) continue;
        match->actors[v].shields = 0;
        status = kill_actor(match, (uint8_t)v, (uint8_t)slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT, events);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

HcStatus hc_match_vehicle_step(HcMatch *match, unsigned slot, const HcActions *actions,
                               HcVehicleStepResult *result, bool *consumed) {
    HcVehicleStepResult local;
    HcMatchEvents discard = {&hc_sim_discard_event, 1, 0};
    return vehicle_step(match, slot, actions, result ? result : &local, consumed, &discard);
}
#endif

static HcStatus apply_damage(HcMatch *match, uint8_t target, uint8_t attacker, uint8_t weapon_id, uint8_t grenade,
                             HcMatchDamage rules, int32_t scale, int emp, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[target];
    int32_t damage = rules.minimum;
    int32_t shields_before = actor->shields;
    int32_t vitality_before = actor->vitality;
    HcStatus status;
    if (rules.maximum != rules.minimum)
        damage += (int32_t)div_u64_65535((uint64_t)(rules.maximum - rules.minimum) *
                                         (random_word(match) >> 16));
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
    HcMatchEvent *event = NULL;
    status = emit_event_out(events, HC_MATCH_DAMAGED, actor->position, attacker, target, weapon_id, &event);
    if (status != HC_OK) return status;
    event->grenade = grenade;
    if (actor->shields < shields_before) {
        event->damage_flags = HC_MATCH_SHIELD_HIT;
        if (!actor->shields) event->damage_flags |= HC_MATCH_SHIELD_DEPLETED;
    }
    if (!actor->shields && actor->vitality < vitality_before) {
        event->damage_flags |= HC_MATCH_FLESH_HIT;
    }
    if (!actor->vitality) return kill_actor(match, target, attacker, weapon_id, grenade, events);
    return set_actor_zoom(match, target, 0, events);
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

static uint16_t nearest_teleporter(const HcMatchConfig *config, HcCollisionPoint position,
                                   int32_t radius, uint16_t skip) {
    uint16_t best = UINT16_MAX;
    uint64_t best_dist = UINT64_MAX;
    for (size_t i = 0; i < config->teleporter_count; ++i) {
        const HcMapTeleporter *link = &config->teleporters[i];
        if ((uint16_t)i == skip || !teleporter_near(link, position, radius)) continue;
        int64_t x = (int64_t)link->entrance[0] - position.x;
        int64_t y = (int64_t)link->entrance[1] - position.y;
        int64_t z = (int64_t)link->entrance[2] - position.z;
        uint64_t d = (uint64_t)(x * x) + (uint64_t)(y * y) + (uint64_t)(z * z);
        if (d < best_dist) {
            best_dist = d;
            best = (uint16_t)i;
        }
    }
    return best;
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
    uint16_t entrance = nearest_teleporter(config, actor->position, MATCH_ONE / 2, actor->teleporter_lock);
    if (entrance == UINT16_MAX) return HC_OK;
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
    actor->teleporter_lock = nearest_teleporter(config, landing, MATCH_ONE, UINT16_MAX);
    if (actor->kind == HC_BOT) {
        HcMatchBot *bot = &match->bots[slot];
        uint32_t cd = (uint32_t)3u * config->rules->tick_hz;
        bot->waypoint = UINT16_MAX;
        bot_clear_traversal(bot);
        bot->enemy = HC_MATCH_NO_SLOT;
        bot->aim_yaw_offset = bot->aim_pitch_offset = 0;
        bot->reaction_wait = 0;
        bot->portal_cooldown = cd > UINT16_MAX ? UINT16_MAX : (uint16_t)cd;
        {
            unsigned stagger = 1u + (slot % 3u);
            bot->refresh_tick = match->tick <= UINT32_MAX - stagger ? match->tick + stagger : UINT32_MAX;
        }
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

static HcStatus grenade_event_out(HcMatchEvents *events, HcMatchEventKind kind, HcCollisionPoint position,
                                  uint8_t owner, uint8_t target, uint8_t grenade, uint8_t material,
                                  HcMatchEvent **out) {
    HcMatchEvent *ev = NULL;
    HcStatus status = emit_event_out(events, kind, position, owner, target, HC_MATCH_NO_SLOT, &ev);
    if (status == HC_OK) {
        ev->grenade = grenade;
        ev->material = material;
        if (out) *out = ev;
    }
    return status;
}

static HcStatus grenade_event(HcMatchEvents *events, HcMatchEventKind kind, HcCollisionPoint position,
                             uint8_t owner, uint8_t target, uint8_t grenade, uint8_t material) {
    return grenade_event_out(events, kind, position, owner, target, grenade, material, NULL);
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

static HcStatus process_grenade_press(HcMatch *match, uint8_t slot, uint32_t pressed,
                                      const HcGrenadePhysics *physics, HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    if ((pressed & HC_ACTION_BIT(HC_SWITCH_GRENADE)) && actor->grenades[actor->selected_grenade ^ 1u])
        actor->selected_grenade ^= 1u;
    if (physics && !actor->throw_frame && (pressed & HC_ACTION_BIT(HC_THROW_GRENADE))) {
        if (!actor->grenades[actor->selected_grenade] && actor->grenades[actor->selected_grenade ^ 1u])
            actor->selected_grenade ^= 1u;
        if (actor->grenades[actor->selected_grenade]) {
            HcMatchWeapon *active = &actor->weapons[actor->active_weapon];
            HcStatus status = set_actor_zoom(match, slot, 0, events);
            if (status != HC_OK) return status;
            active->reload_wait = 0;
            active->reload_phase = HC_RELOAD_NONE;
            active->charge_ticks = 0;
            set_weapon_fire_buffer(active, 0);
            set_weapon_melee_buffer(active, 0);
            actor->throw_type = actor->selected_grenade;
            actor->throw_frame = 1;
        }
    }
    return HC_OK;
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
        HcCollisionPoint from_los = actor->position, to_los = site->position;
        const int32_t lift = config->rules->biped.radius / 2;
        if (lift > 0) {
            (void)point_add(from_los, (HcCollisionPoint){0, 0, lift}, &from_los);
            (void)point_add(to_los, (HcCollisionPoint){0, 0, lift}, &to_los);
        }
        HcStatus status = hc_collision_sweep(config->collision, from_los, to_los,
            (HcSweepBody){0, 0}, config->collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        ++actor->grenades[site->grenade];
        if (!actor->grenades[actor->selected_grenade]) actor->selected_grenade = site->grenade;
        uint32_t delay = site->respawn_period - match->tick % site->respawn_period;
        match->grenade_available_at[i] = delay > UINT32_MAX - match->tick ? UINT32_MAX : match->tick + delay;
        HcMatchEvent *ev = NULL;
        status = emit_event_out(events, HC_MATCH_GRENADE_PICKUP, site->position, slot, HC_MATCH_NO_SLOT,
                                HC_MATCH_NO_SLOT, &ev);
        if (status != HC_OK) return status;
        ev->grenade = site->grenade;
    }
    const HcGrenadePhysics *physics = config->contact_materials ? config->rules->grenade_physics : NULL;
    if (physics && actor->throw_frame && ++actor->throw_frame >= physics->duration) actor->throw_frame = 0;
    if (input->transition_counts[slot]) {
        uint32_t seen_pressed = 0;
        for (unsigned i = 0; i < input->transition_counts[slot]; ++i) {
            uint32_t p = input->transitions[slot][i].pressed;
            seen_pressed |= p;
            HcStatus status = process_grenade_press(match, slot, p, physics, events);
            if (status != HC_OK) return status;
        }
        uint32_t extra_pressed = input->actors[slot].pressed & ~seen_pressed;
        if (extra_pressed) {
            HcStatus status = process_grenade_press(match, slot, extra_pressed, physics, events);
            if (status != HC_OK) return status;
        }
    } else {
        HcStatus status = process_grenade_press(match, slot, input->actors[slot].pressed, physics, events);
        if (status != HC_OK) return status;
    }
    if (physics && actor->throw_frame == physics->release_frame) return launch_grenade(match, slot, events);
    return HC_OK;
}

static int pickup_in_range(HcCollisionPoint from, HcCollisionPoint to, int32_t radius) {
    int32_t x = to.x - from.x, y = to.y - from.y, z = to.z - from.z;
    if (x < -radius || x > radius || y < -radius || y > radius || z < -radius || z > radius) return 0;
    return (int64_t)x * x + (int64_t)y * y + (int64_t)z * z <= (int64_t)radius * radius;
}

static int pickup_reachable(const HcMatch *match, HcCollisionPoint from, HcCollisionPoint to, int32_t radius) {
    HcSweepHit hit;
    if (!pickup_in_range(from, to, radius)) return 0;
    const int32_t lift = match->config.rules ? (match->config.rules->biped.radius / 2) : 0;
    if (lift > 0) {
        (void)point_add(from, (HcCollisionPoint){0, 0, lift}, &from);
        (void)point_add(to, (HcCollisionPoint){0, 0, lift}, &to);
    }
    return hc_collision_sweep(match->config.collision, from, to, (HcSweepBody){0, 0},
                              match->config.collision_scratch, &hit) == HC_OK && !hit.hit;
}

int hc_match_weapon_use(const HcMatch *match, uint8_t slot) {
    if (!match || match->phase != HC_MATCH_RUNNING || slot >= HC_ACTORS ||
        !match->actors[slot].alive || !match->config.rules || !match->config.rules->pickup_radius ||
        carried_flag(match, slot) < HC_CTF_TEAMS)
        return 0;
    const HcMatchActor *actor = &match->actors[slot];
    if (actor->weapons[1].id == HC_MATCH_NO_SLOT) return 0;
    const int32_t radius = match->config.rules->pickup_radius;
    for (size_t i = 0; i < match->config.weapon_site_count; ++i) {
        const HcMatchWeaponSite *site = &match->config.weapon_sites[i];
        uint8_t cur_kind, cur_weapon;
        if (match->weapon_available_at[i] > match->tick) continue;
        hc_match_weapon_site_current(match, i, &cur_kind, &cur_weapon);
        if (cur_kind != HC_PICKUP_WEAPON) continue;
        if (cur_weapon == actor->weapons[0].id || cur_weapon == actor->weapons[1].id) continue;
        if (pickup_reachable(match, actor->position, site->position, radius)) return 1;
    }
    for (unsigned d = 0; d < HC_MATCH_DROPPED_WEAPONS; ++d) {
        const HcMatchDroppedWeapon *drop = &match->dropped_weapons[d];
        if (!drop->active || drop->fall_tick || match->tick >= drop->despawn_at) continue;
        if (drop->weapon.id == actor->weapons[0].id || drop->weapon.id == actor->weapons[1].id) continue;
        if (pickup_reachable(match, actor->position, drop->position, radius)) return 1;
    }
    return 0;
}

static uint32_t next_site_respawn(uint32_t tick, uint32_t period) {
    uint32_t delay = period - tick % period;
    return delay > UINT32_MAX - tick ? UINT32_MAX : tick + delay;
}

static void advance_weapon_site(HcMatch *match, size_t index, const HcMatchWeaponSite *site) {
    match->weapon_available_at[index] = next_site_respawn(match->tick, site->respawn_period);
    if (site->has_alt & HC_SITE_FLAG_HAS_ALT) {
        uint8_t mask = (uint8_t)(1u << (index & 7u));
        if (site->alt_weight_q8 == 128u) {
            match->weapon_site_alt[index >> 3] ^= mask;
        } else {
            if ((random_word(match) & 255u) < site->alt_weight_q8)
                match->weapon_site_alt[index >> 3] |= mask;
            else
                match->weapon_site_alt[index >> 3] &= (uint8_t)~mask;
        }
    }
}

static HcStatus update_weapon_pickups(HcMatch *match, uint8_t slot, const HcMatchInput *input,
                                      HcMatchEvents *events) {
    const HcMatchConfig *config = &match->config;
    const HcMatchRules *rules = config->rules;
    HcMatchActor *actor = &match->actors[slot];
    int32_t radius = rules->pickup_radius;
    uint32_t pressed = input->actors[slot].pressed;
    int use_pressed;
    if (!radius) return HC_OK;
    for (unsigned j = 0; j < input->transition_counts[slot]; ++j)
        pressed |= input->transitions[slot][j].pressed;
    use_pressed = (pressed & HC_ACTION_BIT(HC_USE)) != 0;

    for (size_t i = 0; i < config->weapon_site_count; ++i) {
        const HcMatchWeaponSite *site = &config->weapon_sites[i];
        uint8_t cur_kind, cur_weapon;
        if (match->weapon_available_at[i] > match->tick) continue;
        if (!pickup_in_range(actor->position, site->position, radius)) continue;
        hc_match_weapon_site_current(match, i, &cur_kind, &cur_weapon);
        if (cur_kind == HC_PICKUP_HEALTH) {
            if (!rules->powerups || !rules->powerups->health_pack_amount ||
                actor->vitality >= rules->biped.vitality) continue;
            if (!pickup_reachable(match, actor->position, site->position, radius)) continue;
            int64_t v = (int64_t)actor->vitality + rules->powerups->health_pack_amount;
            actor->vitality = v > rules->biped.vitality ? rules->biped.vitality : (int32_t)v;
            advance_weapon_site(match, i, site);
            HcMatchEvent *ev = NULL;
            HcStatus status = emit_event_out(events, HC_MATCH_POWERUP_PICKUP, site->position,
                                             slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT, &ev);
            if (status != HC_OK) return status;
            ev->pickup_kind = HC_PICKUP_HEALTH;
            ev->effect_variant = HC_PICKUP_HEALTH;
        } else if (cur_kind == HC_PICKUP_OVERSHIELD) {
            if (!rules->powerups || !rules->powerups->overshield_amount) continue;
            if (!pickup_reachable(match, actor->position, site->position, radius)) continue;
            int64_t s = (int64_t)rules->biped.shields + rules->powerups->overshield_amount;
            actor->shields = s > MATCH_WORLD_BOUND ? MATCH_WORLD_BOUND : (int32_t)s;
            actor->overshield_ticks = rules->powerups->overshield_ticks;
            advance_weapon_site(match, i, site);
            HcMatchEvent *ev = NULL;
            HcStatus status = emit_event_out(events, HC_MATCH_POWERUP_PICKUP, site->position,
                                             slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT, &ev);
            if (status != HC_OK) return status;
            ev->pickup_kind = HC_PICKUP_OVERSHIELD;
            ev->effect_variant = HC_PICKUP_OVERSHIELD;
        } else if (cur_kind == HC_PICKUP_CAMO) {
            if (!rules->powerups || !rules->powerups->camo_ticks) continue;
            if (!pickup_reachable(match, actor->position, site->position, radius)) continue;
            actor->camo_ticks = rules->powerups->camo_ticks;
            advance_weapon_site(match, i, site);
            HcMatchEvent *ev = NULL;
            HcStatus status = emit_event_out(events, HC_MATCH_POWERUP_PICKUP, site->position,
                                             slot, HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT, &ev);
            if (status != HC_OK) return status;
            ev->pickup_kind = HC_PICKUP_CAMO;
            ev->effect_variant = HC_PICKUP_CAMO;
        } else if (cur_kind == HC_PICKUP_WEAPON) {
            const HcMatchWeaponRules *wr = &rules->weapons[cur_weapon];
            unsigned match_slot = 2;
            for (unsigned s = 0; s < 2; ++s)
                if (actor->weapons[s].id == cur_weapon) { match_slot = s; break; }
            if (match_slot < 2) {
                HcMatchWeapon *carried = &actor->weapons[match_slot];
                if (wr->ammo_kind != HC_WEAP_AMMO_BATTERY && carried->reserve < wr->reserve_maximum &&
                    pickup_reachable(match, actor->position, site->position, radius)) {
                    uint32_t added = (uint32_t)carried->reserve + wr->initial_ammo;
                    carried->reserve = added > wr->reserve_maximum ? wr->reserve_maximum : (uint16_t)added;
                    advance_weapon_site(match, i, site);
                    HcMatchEvent *ev = NULL;
                    HcStatus status = emit_event_out(events, HC_MATCH_WEAPON_PICKUP, site->position,
                                                     slot, HC_MATCH_NO_SLOT, cur_weapon, &ev);
                    if (status != HC_OK) return status;
                    ev->weapon_slot = (uint8_t)match_slot;
                    ev->pickup_kind = HC_PICKUP_WEAPON;
                }
            } else if (actor->weapons[1].id == HC_MATCH_NO_SLOT) {
                if (!pickup_reachable(match, actor->position, site->position, radius)) continue;
                actor->weapons[1] = load_weapon(rules, cur_weapon);
                advance_weapon_site(match, i, site);
                HcMatchEvent *ev = NULL;
                HcStatus status = emit_event_out(events, HC_MATCH_WEAPON_PICKUP, site->position,
                                                 slot, HC_MATCH_NO_SLOT, cur_weapon, &ev);
                if (status != HC_OK) return status;
                ev->weapon_slot = 1;
                ev->pickup_kind = HC_PICKUP_WEAPON;
            } else if (use_pressed) {
                if (!pickup_reachable(match, actor->position, site->position, radius)) continue;
                HcMatchWeapon old_w = actor->weapons[actor->active_weapon];
                HcStatus status = set_actor_zoom(match, slot, 0, events);
                if (status != HC_OK) return status;
                status = spawn_dropped_weapon(match, actor->position, old_w, slot, events);
                if (status != HC_OK) return status;
                actor->weapons[actor->active_weapon] = load_weapon(rules, cur_weapon);
                actor->switch_wait = rules->biped.swap_ticks;
                advance_weapon_site(match, i, site);
                HcMatchEvent *ev = NULL;
                status = emit_event_out(events, HC_MATCH_WEAPON_PICKUP, site->position,
                                        slot, HC_MATCH_NO_SLOT, cur_weapon, &ev);
                if (status != HC_OK) return status;
                ev->weapon_slot = actor->active_weapon;
                ev->pickup_kind = HC_PICKUP_WEAPON;
                use_pressed = 0;
            }
        }
    }

    for (unsigned d = 0; d < HC_MATCH_DROPPED_WEAPONS; ++d) {
        HcMatchDroppedWeapon *drop = &match->dropped_weapons[d];
        if (!drop->active || drop->fall_tick) continue;
        if (!pickup_in_range(actor->position, drop->position, radius)) continue;
        const HcMatchWeaponRules *wr = &rules->weapons[drop->weapon.id];
        unsigned match_slot = 2;
        for (unsigned s = 0; s < 2; ++s)
            if (actor->weapons[s].id == drop->weapon.id) { match_slot = s; break; }
        if (match_slot < 2) {
            HcMatchWeapon *carried = &actor->weapons[match_slot];
            uint32_t avail = (uint32_t)drop->weapon.loaded + drop->weapon.reserve;
            if (wr->ammo_kind != HC_WEAP_AMMO_BATTERY && avail > 0 && carried->reserve < wr->reserve_maximum &&
                pickup_reachable(match, actor->position, drop->position, radius)) {
                uint32_t need = wr->reserve_maximum - carried->reserve;
                uint32_t take = avail < need ? avail : need;
                carried->reserve = (uint16_t)(carried->reserve + take);
                if (take <= drop->weapon.reserve) {
                    drop->weapon.reserve = (uint16_t)(drop->weapon.reserve - take);
                } else {
                    uint32_t rem = take - drop->weapon.reserve;
                    drop->weapon.reserve = 0;
                    drop->weapon.loaded = (uint16_t)(drop->weapon.loaded - rem);
                }
                if (!drop->weapon.loaded && !drop->weapon.reserve) drop->active = 0;
                HcMatchEvent *ev = NULL;
                HcStatus status = emit_event_out(events, HC_MATCH_WEAPON_PICKUP, drop->position,
                                                 slot, HC_MATCH_NO_SLOT, drop->weapon.id, &ev);
                if (status != HC_OK) return status;
                ev->weapon_slot = (uint8_t)match_slot;
                ev->pickup_kind = HC_PICKUP_WEAPON;
            }
        } else if (actor->weapons[1].id == HC_MATCH_NO_SLOT) {
            if (!pickup_reachable(match, actor->position, drop->position, radius)) continue;
            HcMatchWeapon taken = drop->weapon;
            drop->active = 0;
            actor->weapons[1] = taken;
            HcMatchEvent *ev = NULL;
            HcStatus status = emit_event_out(events, HC_MATCH_WEAPON_PICKUP, drop->position,
                                             slot, HC_MATCH_NO_SLOT, taken.id, &ev);
            if (status != HC_OK) return status;
            ev->weapon_slot = 1;
            ev->pickup_kind = HC_PICKUP_WEAPON;
        } else if (use_pressed) {
            if (!pickup_reachable(match, actor->position, drop->position, radius)) continue;
            HcMatchWeapon old_w = actor->weapons[actor->active_weapon];
            HcMatchWeapon taken = drop->weapon;
            HcCollisionPoint drop_pos = drop->position;
            HcStatus status = set_actor_zoom(match, slot, 0, events);
            if (status != HC_OK) return status;
            drop->active = 0;
            actor->weapons[actor->active_weapon] = taken;
            actor->switch_wait = rules->biped.swap_ticks;
            status = spawn_dropped_weapon(match, actor->position, old_w, slot, events);
            if (status != HC_OK) return status;
            HcMatchEvent *ev = NULL;
            status = emit_event_out(events, HC_MATCH_WEAPON_PICKUP, drop_pos,
                                    slot, HC_MATCH_NO_SLOT, taken.id, &ev);
            if (status != HC_OK) return status;
            ev->weapon_slot = actor->active_weapon;
            ev->pickup_kind = HC_PICKUP_WEAPON;
            use_pressed = 0;
        }
    }
    return HC_OK;
}

/* Direct kills follow the normal shield, objective drop and scoring path.
   Both live pools, including boosted shields, are bounded by MATCH_WORLD_BOUND. */
static HcStatus lethal_direct_hit(HcMatch *match, uint8_t target, uint8_t owner,
                                  uint8_t weapon, HcMatchEvents *events) {
    const HcMatchActor *actor = &match->actors[target];
    int32_t lethal = actor->shields + actor->vitality;
    HcMatchDamage damage = {
        .minimum = lethal, .maximum = lethal, .base = lethal,
        .flesh_modifier = MATCH_ONE, .shield_modifier = MATCH_ONE
    };
    return apply_damage(match, target, owner, weapon, HC_MATCH_NO_SLOT, damage, MATCH_ONE, 0, events);
}

static int melee_from_behind(const HcMatchActor *attacker, const HcMatchActor *victim) {
    /* Use the existing half-cosine cutoff on the horizontal approach at
       impact. The edge of the melee fan can graze a flank even when both
       players face nearly the same way. Coincident centers fail closed. */
    const int32_t dx = victim->position.x - attacker->position.x;
    const int32_t dy = victim->position.y - attacker->position.y;
    const int64_t rear = (int64_t)dx * match_cosine(victim->yaw) +
                         (int64_t)dy * match_sine(victim->yaw);
    return rear > 0 && rear > (int64_t)16384 * match_length(dx, dy, 0);
}

static HcStatus update_melee(HcMatch *match, uint8_t slot, const HcMatchObjectiveMelee *bash,
                              HcMatchEvents *events) {
    HcMatchActor *actor = &match->actors[slot];
    uint8_t id = actor->weapons[actor->active_weapon].id, target = HC_MATCH_NO_SLOT;
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[id];
    HcCollisionPoint origin, forward, left, up;
    uint32_t best = MATCH_ONE + 1;
    int32_t cosine, sine, pitch_cosine, pitch_sine, velocity, scale;
    HcStatus status;
    if (!actor->melee_wait) return HC_OK;
    const unsigned hit_frame = bash ? bash->melee_ticks - bash->melee_key : weapon->melee_ticks - weapon->melee_key;
    if (actor->melee_wait-- != hit_frame) return HC_OK;
    const HcMatchDamage *damage = bash ? &bash->melee_damage : &weapon->melee_damage;
    status = hc_match_camera(match, slot, &origin);
    if (status != HC_OK) return status;
    cosine = match_cosine(actor->yaw);
    sine = match_sine(actor->yaw);
    pitch_cosine = match_cosine((uint16_t)actor->pitch);
    pitch_sine = match_sine((uint16_t)actor->pitch);
    forward = (HcCollisionPoint){cosine * pitch_cosine / 32768, sine * pitch_cosine / 32768, pitch_sine};
    left = (HcCollisionPoint){-sine, cosine, 0};
    up = (HcCollisionPoint){-cosine * pitch_sine / 32768, -sine * pitch_sine / 32768, pitch_cosine};
    /* Fast reach pre-check: skip all 25 melee rays if no other living actor is nearby. */
    {
        const int32_t reach = 3 * MATCH_ONE;
        int any_near = 0;
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            const HcMatchActor *other = &match->actors[i];
            if (i == slot || !other->alive) continue;
            if (match_magnitude((int64_t)other->position.x - origin.x) <= (uint32_t)reach &&
                match_magnitude((int64_t)other->position.y - origin.y) <= (uint32_t)reach &&
                match_magnitude((int64_t)other->position.z - origin.z) <= (uint32_t)reach) {
                any_near = 1;
                break;
            }
        }
        if (!any_near) return HC_OK;
    }
    /* Retail first-person melee fans five rays across each camera-plane axis.
       Test actor capsules in integer math first and only sweep BSP when a ray
       actually beats best, avoiding 21-25 wasted BSP sweeps per melee swing. */
    for (int u = -2; u <= 2; ++u) {
        for (int v = -2; v <= 2; ++v) {
            HcCollisionPoint end, ray = {
                (8 * forward.x + u * left.x + v * up.x) / 5,
                (8 * forward.y + u * left.y + v * up.y) / 5,
                (8 * forward.z + u * left.z + v * up.z) / 5};
            uint32_t ray_best = best;
            uint8_t ray_target = HC_MATCH_NO_SLOT;
            if (!point_add(origin, ray, &end)) continue;
            for (unsigned i = 0; i < HC_ACTORS; ++i) {
                HcMatchActor *other = &match->actors[i];
                uint32_t fraction;
                if (i == slot || !other->alive) continue;
                fraction = actor_hit_fraction(origin, end, other, body_for(match, other), 0);
                if (fraction < ray_best) {
                    ray_best = fraction;
                    ray_target = (uint8_t)i;
                }
            }
            if (ray_target != HC_MATCH_NO_SLOT) {
                HcSweepHit world;
                status = hc_collision_sweep(match->config.collision, origin, end, (HcSweepBody){0, 0},
                    match->config.collision_scratch, &world);
                if (status != HC_OK) return status;
                if (!world.hit || ray_best < world.fraction) {
                    best = ray_best;
                    target = ray_target;
                }
            }
        }
    }
    if (target == HC_MATCH_NO_SLOT) return HC_OK;
    const HcMatchActor *victim = &match->actors[target];
    if (damage->maximum > 0 && damage->flesh_modifier > 0 &&
        (!victim->shields || damage->shield_modifier > 0) && melee_from_behind(actor, victim)) {
        /* Source melee side effect 2, lethal to the unsuspecting. */
        return lethal_direct_hit(match, target, slot, id, events);
    }
    velocity = (int32_t)(((int64_t)actor->velocity.x * cosine + (int64_t)actor->velocity.y * sine) / 32768);
    scale = match->config.rules->biped.forward_speed[0];
    if (actor->airborne_ticks > 15) scale = MATCH_ONE + MATCH_ONE / 2;
    else if (velocity <= 0) scale = 0;
    else if (velocity >= scale) scale = MATCH_ONE;
    else scale = (int32_t)sim_udiv64((uint64_t)(uint32_t)velocity * MATCH_ONE, (uint64_t)(uint32_t)scale);
    return apply_damage(match, target, slot, id, HC_MATCH_NO_SLOT, *damage, scale, 0, events);
}

static HcStatus blast_visible(HcMatch *match, HcCollisionPoint origin, HcCollisionPoint center,
                              HcCollisionPoint delta, uint32_t distance, int32_t core, int *visible) {
    HcSweepHit hit;
    HcStatus status;
    /* Direct center ray resolves unobstructed blasts in 1 BSP sweep instead of up to 8. */
    status = hc_collision_sweep(match->config.collision, origin, center, (HcSweepBody){0, 0},
        match->config.collision_scratch, &hit);
    if (status != HC_OK) return status;
    if (!hit.hit) {
        *visible = 1;
        return HC_OK;
    }
    if (!core || !distance) {
        *visible = 0;
        return HC_OK;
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
        if (!hit.hit) {
            *visible = 1;
            return HC_OK;
        }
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
            (int32_t)sim_udiv64((uint64_t)(blast->outer - (int32_t)distance) * MATCH_ONE,
                                (uint64_t)(blast->outer - blast->inner));
        status = apply_damage(match, (uint8_t)i, owner, weapon, grenade, blast->damage, scale, 0, events);
        if (status != HC_OK) return status;
        if (!actor->alive) continue;
        {
            const int32_t scaled_impulse = scale_q16(blast->impulse, scale);
            if (scaled_impulse <= 0) continue;
            delta = scaled_direction(delta, distance, MATCH_ONE);
            delta.z += 29491; /* Retail instantaneous damage impulse adds 0.45 up. */
            length = match_length(delta.x, delta.y, delta.z);
            impulse = scaled_direction(delta, length, scaled_impulse);
            actor->velocity.x += impulse.x;
            actor->velocity.y += impulse.y;
            actor->velocity.z += impulse.z;
            {
                const int32_t max_vz = (match->config.rules->biped.jump_velocity * 3) / 2;
                if (actor->velocity.z > max_vz) actor->velocity.z = max_vz;
            }
        }
    }
    return HC_OK;
}

static HcStatus detonate_blast(HcMatch *match, HcMatchProjectile *p,
                               const HcMatchBlast *blast, HcMatchEvents *events) {
    HcMatchEvent *ev = NULL;
    HcStatus status = emit_event_out(events, HC_MATCH_DETONATED, p->position, p->owner,
        HC_MATCH_NO_SLOT, p->weapon, &ev);
    if (status == HC_OK) {
        ev->vehicle_weapon = p->vehicle_weapon;
        status = apply_blast(match, p->position, p->owner, p->weapon, HC_MATCH_NO_SLOT, blast, events);
    }
    if (status == HC_OK) p->active = 0;
    return status;
}

static HcStatus detonate_projectile(HcMatch *match, HcMatchProjectile *p,
                                    const HcMatchWeaponRules *weapon, HcMatchEvents *events) {
    const HcMatchBlast blast = {{weapon->damage_min, weapon->damage_max, weapon->flesh_modifier,
        weapon->shield_modifier, weapon->damage_base}, weapon->blast_inner, weapon->blast_outer,
        weapon->blast_core, weapon->blast_impulse};
    return detonate_blast(match, p, &blast, events);
}

#if defined(HC_RELIEF) && defined(HC_RENDER_PROBE_WEAPON_IMPACTS)
/* A spawn overlap reports the center of the sphere, not a surface.
   Gate this light on a confirmed forward contact. Keep the simulated
   detonation center so the struck plane receives incident light. */
static bool flame_spawn_overlap(const HcMatch *match, const HcMatchProjectile *p,
                                const HcSweepHit *hit) {
    return hit->hit && !hit->fraction && !p->vehicle_weapon &&
           p->weapon == HC_FLAMETHROWER && match->config.contact_materials &&
           match->config.rules->weapons[HC_FLAMETHROWER].burn_ready &&
           (uint32_t)p->lifetime_left + 1u ==
               match->config.rules->weapons[HC_FLAMETHROWER].projectile_lifetime_ticks;
}
#endif

static HcStatus emit_world_impact(HcMatch *match, const HcMatchProjectile *projectile,
                                  HcCollisionPoint end, const HcSweepHit *hit, int32_t radius,
                                  HcMatchEvents *events) {
    HcPointContact point;
    uint8_t material;
    HcCollisionPoint start = projectile->position;
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
    const bool flame = projectile->weapon == HC_FLAMETHROWER && !projectile->vehicle_weapon;
    HcSweepHit ray;
#ifdef HC_RELIEF
    const bool resolve_light = flame && flame_spawn_overlap(match, projectile, hit);
#endif
    if (flame && !hit->fraction) {
        /* An initial sphere overlap has no point contact. Locate only a surface
           within the original radius in the firing direction. Never advance
           the projectile, apply more damage or reach behind the first wall. */
        const HcCollisionPoint v = projectile->velocity;
        const uint32_t speed = match_length(v.x, v.y, v.z);
        if (!speed || !point_add(start, scaled_direction(v, speed, radius), &end) ||
            hc_collision_sweep(match->config.collision, start, end, (HcSweepBody){0,0},
                match->config.collision_scratch, &ray) != HC_OK || !ray.hit)
            return HC_OK;
        hit = &ray;
        radius = 0;
    }
#endif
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
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
    if (flame) {
        if (status == HC_OK) {
            hc_saturn_weapon_flame_contact(projectile->owner, match->tick, point.position, material);
#ifdef HC_RELIEF
            if (resolve_light)
                hc_relief_projectile(projectile, projectile->position, match->tick, true);
#endif
        }
        return HC_OK;
    }
#endif
    if (status == HC_NOT_READY || status == HC_MISSING_SOURCE) return HC_OK;
    if (status != HC_OK) return status;
    HcMatchEvent *event = NULL;
    status = emit_event_out(events, HC_MATCH_WORLD_IMPACT, point.position, projectile->owner,
                            HC_MATCH_NO_SLOT, projectile->weapon, &event);
    if (status == HC_OK) {
        event->material = material;
        event->effect_variant = projectile->bolt == HC_BOLT_PLASMA_CHARGED;
        event->vehicle_weapon = projectile->vehicle_weapon;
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
            MATCH_ONE - (uint32_t)sim_udiv64((uint64_t)(uint32_t)remaining * MATCH_ONE, speed);
        uint32_t deceleration = (uint32_t)((uint64_t)deceleration_q24 * drag_time >> 16) +
            p->deceleration_remainder;
        uint32_t step = deceleration >> 8;
        uint32_t loss = speed - (uint32_t)final_speed;
        uint32_t slowing_time = drag_time;
        if (loss < step) slowing_time = (uint32_t)sim_udiv64((uint64_t)drag_time * loss, step);
        else loss = step;
        p->deceleration_remainder = (uint8_t)(deceleration & 255u);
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
    return (int32_t)sim_udiv64((uint64_t)(speed - (uint32_t)final) * MATCH_ONE, (uint64_t)(initial - final));
}

static HcCollisionPoint rotate_attachment(HcCollisionPoint offset, uint16_t yaw);

static HcCollisionPoint steer_guided(HcMatch *match, HcMatchProjectile *shot,
                                     uint16_t base_turn, const HcMatchWeaponAim *aim,
                                     HcCollisionPoint velocity) {
    unsigned index = shot->guidance_slot - 1u;
    if (index >= HC_ACTORS || !match->actors[index].alive ||
        match->actors[index].generation != shot->guidance_generation) {
        shot->guidance_slot = 0;
        return velocity;
    }
    const HcMatchActor *target = &match->actors[index];
    HcCollisionPoint chest = target->position;
    chest.z += body_for(match, target).height / 2;
    /* Periodically verify BSP LOS so guided shots drop lock if target slips behind geometry. */
    if (((match->tick + (unsigned)(shot - match->projectiles)) & 1u) == 0u && in_world(chest)) {
        HcSweepHit los;
        if (hc_collision_sweep(match->config.collision, shot->position, chest,
                               (HcSweepBody){0, 0}, match->config.collision_scratch, &los) == HC_OK &&
            los.hit) {
            shot->guidance_slot = 0;
            return velocity;
        }
    }
    HcCollisionPoint delta = difference(chest, shot->position);
    uint16_t turn = base_turn;
    if (target->kind == HC_HUMAN && aim)
        turn = (uint16_t)scale_q16(turn, aim->player_guidance);
    uint32_t speed = match_length(velocity.x, velocity.y, velocity.z);
    HcCollisionPoint from = scaled_direction(velocity, speed, MATCH_ONE);
    HcCollisionPoint steered = turn_toward(from, unit_direction(delta), turn, 0);
    if (steered.x == from.x && steered.y == from.y && steered.z == from.z) return velocity;
    return scaled_direction(steered, MATCH_ONE, (int32_t)speed);
}

static void ignite_actor(HcMatch *match, uint8_t target, uint8_t owner, uint32_t owner_gen) {
    const HcMatchBurnRules *burn = match->config.rules->flamethrower_burn;
    HcMatchActor *actor = &match->actors[target];
    if (!burn || !actor->alive) return;
    actor->burn_ticks = burn->duration_ticks;
    if (!actor->burn_interval_wait) actor->burn_interval_wait = burn->tick_interval;
    actor->burn_attacker = owner;
    actor->burn_attacker_generation = owner_gen;
}

static HcStatus ignite_burn_radius(HcMatch *match, HcCollisionPoint position,
                                   uint8_t owner, uint32_t owner_gen) {
    const HcMatchBurnRules *burn = match->config.rules->flamethrower_burn;
    if (!burn || !burn->radius) return HC_OK;
    for (unsigned j = 0; j < HC_ACTORS; ++j) {
        HcMatchActor *actor = &match->actors[j];
        HcCollisionPoint center, delta;
        uint32_t dist;
        int visible = 0;
        if (!actor->alive || (j == owner && actor->generation == owner_gen)) continue;
        if (!point_add(actor->position, (HcCollisionPoint){0, 0, body_for(match, actor).height / 2}, &center))
            continue;
        delta = difference(center, position);
        dist = match_length(delta.x, delta.y, delta.z);
        if (dist >= (uint32_t)burn->radius) continue;
        HcStatus status = blast_visible(match, position, center, delta, dist, 0, &visible);
        if (status != HC_OK) return status;
        if (visible) ignite_actor(match, (uint8_t)j, owner, owner_gen);
    }
    return HC_OK;
}

static HcStatus embed_needle(HcMatch *match, const HcMatchProjectile *projectile,
                             HcCollisionPoint hit_pos, uint8_t target, HcMatchEvents *events) {
    const HcMatchNeedleRules *nr = match->config.rules->needler;
    HcMatchActor *actor = &match->actors[target];
    HcStatus status;
    if (!nr || !actor->alive) return HC_OK;
    for (unsigned n = 0; n < HC_MATCH_EMBEDDED_NEEDLES; ++n) {
        if (match->needles[n].active) continue;
        HcCollisionPoint offset = difference(hit_pos, actor->position);
        match->needles[n] = (HcMatchEmbeddedNeedle){
            .attachment = rotate_attachment(offset, (uint16_t)-actor->yaw),
            .owner_generation = projectile->owner_generation,
            .target_generation = actor->generation,
            .fuse = nr->fuse_ticks,
            .active = 1,
            .owner = projectile->owner,
            .target = target
        };
        if (actor->embedded_needles != UINT8_MAX) ++actor->embedded_needles;
        status = emit_event(events, HC_MATCH_NEEDLE_STUCK, hit_pos,
                            projectile->owner, target, projectile->weapon);
        if (status != HC_OK) return status;
        if (actor->embedded_needles >= nr->supercombine_count) {
            HcCollisionPoint center;
            clear_actor_needles(match, target);
            if (!point_add(actor->position, (HcCollisionPoint){0, 0, body_for(match, actor).height / 2}, &center))
                center = actor->position;
            status = emit_event(events, HC_MATCH_SUPERCOMBINE, center,
                                projectile->owner, target, projectile->weapon);
            if (status != HC_OK) return status;
            /* The complete stack consumes its host immediately. The regular
               area pass skips dead actors and retains the authored blast for
               everyone else, including the shooter. */
            status = lethal_direct_hit(match, target, projectile->owner, projectile->weapon, events);
            if (status != HC_OK) return status;
            return apply_blast(match, center, projectile->owner, projectile->weapon,
                               HC_MATCH_NO_SLOT, &nr->supercombine_blast, events);
        }
        return HC_OK;
    }
    return HC_OK;
}

static HcStatus update_embedded_needles(HcMatch *match, HcMatchEvents *events) {
    const HcMatchNeedleRules *nr = match->config.rules->needler;
    if (!nr) return HC_OK;
    for (unsigned i = 0; i < HC_MATCH_EMBEDDED_NEEDLES; ++i) {
        HcMatchEmbeddedNeedle *n = &match->needles[i];
        HcMatchActor *actor;
        HcCollisionPoint pos;
        if (!n->active) continue;
        actor = &match->actors[n->target];
        if (!actor->alive || actor->generation != n->target_generation) {
            n->active = 0;
            continue;
        }
        if (n->fuse && --n->fuse > 0) continue;
        n->active = 0;
        if (actor->embedded_needles) --actor->embedded_needles;
        if (!point_add(actor->position, rotate_attachment(n->attachment, actor->yaw), &pos))
            pos = actor->position;
        HcStatus status = emit_event(events, HC_MATCH_NEEDLE_DETONATED, pos,
                                     n->owner, n->target, HC_NEEDLER);
        if (status != HC_OK) return status;
        status = apply_damage(match, n->target, n->owner, HC_NEEDLER, HC_MATCH_NO_SLOT,
                              nr->attached_damage, MATCH_ONE, 0, events);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

enum { PROJECTILE_WORDS = (HC_MATCH_PROJECTILES + 31u) / 32u };

/* Collect stacks that can finish this tick, even from zero. Guidance
   changes next tick's velocity. The normal projectile step still verifies
   range, world contact and the actual hit before any victim loses input. */
static int incoming_needles(const HcMatch *match, unsigned threshold, uint32_t *stepped) {
    uint32_t candidates[HC_ACTORS][PROJECTILE_WORDS] = {{0}};
    unsigned count[HC_ACTORS] = {0};
    int found = 0;
    for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
        const HcMatchProjectile *p = &match->projectiles[i];
        HcCollisionPoint end;
        if (!p->active || p->vehicle_weapon != HC_VEH_WEP_NONE ||
            !match->config.rules->weapons[p->weapon].needle_ready ||
            !point_add(p->position, p->velocity, &end)) continue;
        unsigned target = HC_MATCH_NO_SLOT;
        uint32_t best = MATCH_ONE + 1;
        for (unsigned j = 0; j < HC_ACTORS; ++j) {
            const HcMatchActor *actor = &match->actors[j];
            if (!actor->alive || (j == p->owner && actor->generation == p->owner_generation)) continue;
            uint32_t hit = actor_hit_fraction(p->position, end, actor, body_for(match, actor),
                                              match->config.rules->weapons[p->weapon].radius);
            if (hit < best) {
                best = hit;
                target = j;
            }
        }
        if (target == HC_MATCH_NO_SLOT) continue;
        candidates[target][i >> 5] |= UINT32_C(1) << (i & 31u);
        ++count[target];
    }
    for (unsigned j = 0; j < HC_ACTORS; ++j) {
        if (!count[j] || match->actors[j].embedded_needles + count[j] < threshold) continue;
        if (!found) memset(stepped, 0, PROJECTILE_WORDS * sizeof *stepped);
        for (unsigned k = 0; k < PROJECTILE_WORDS; ++k) stepped[k] |= candidates[j][k];
        found = 1;
    }
    return found;
}

static HcStatus update_projectiles(HcMatch *match, HcMatchEvents *events,
                                   uint32_t *advanced, int incoming) {
    for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
        HcMatchProjectile *projectile = &match->projectiles[i];
        const HcMatchWeaponRules *weapon;
        const HcMatchBoltRules *bolt = NULL;
#ifdef HC_MATCH_WARTHOGS
        const HcVehicleWeaponRules *veh_weapon = NULL;
#endif
        HcCollisionPoint end, delta, next_velocity, trace_end;
        HcSweepHit world;
        uint32_t distance, best;
        int32_t radius, proj_gravity;
        int is_explosive;
        uint8_t target = HC_MATCH_NO_SLOT;
        int expired = 0;
        HcStatus status;
        if (advanced) {
            uint32_t bit = UINT32_C(1) << (i & 31u);
            if (((advanced[i >> 5] & bit) != 0) != incoming) continue;
        }
        if (projectile->trace_segment) projectile->trace_segment = 0;
        if (!projectile->active) continue;
        weapon = &match->config.rules->weapons[projectile->weapon];
#ifdef HC_MATCH_WARTHOGS
        if (projectile->vehicle_weapon != HC_VEH_WEP_NONE)
            veh_weapon = hc_match_vehicle_weapon_rules(match, projectile->vehicle_weapon);
#endif
        if (projectile->bolt != HC_BOLT_NONE) {
            if (projectile->bolt >= HC_BOLT_COUNT || projectile->weapon != HC_PLASMA_PISTOL ||
                !match->config.rules->plasma_bolts) return HC_INTEGRITY;
            bolt = &match->config.rules->plasma_bolts[projectile->bolt];
        }
        if (projectile->lifetime_left && --projectile->lifetime_left == 0) expired = 1;
#ifdef HC_MATCH_WARTHOGS
        if (veh_weapon) {
            radius = veh_weapon->radius;
            proj_gravity = veh_weapon->gravity;
            is_explosive = veh_weapon->explosive != 0;
        } else
#endif
        {
            radius = bolt ? bolt->radius : weapon->radius;
            proj_gravity = weapon->gravity;
            is_explosive = !bolt && (weapon->terminal_ready || weapon->fuel_rod_ready);
        }
        delta = projectile->velocity;
        distance = match_length(delta.x, delta.y, delta.z);
        next_velocity = delta;
#ifdef HC_MATCH_WARTHOGS
        if (veh_weapon) {
            /* Vehicle projectiles follow their tag-derived velocity and air gravity directly. */
        } else
#endif
        if (bolt) {
            step_projectile_drag(projectile, bolt->range, bolt->drag_start, bolt->final_speed,
                                 (uint32_t)bolt->deceleration_q24, bolt->gravity, distance, &delta, &next_velocity);
            if (projectile->guidance_slot && bolt->guidance_turn && match->config.rules->plasma_aim)
                next_velocity = steer_guided(match, projectile, bolt->guidance_turn,
                                             match->config.rules->plasma_aim, next_velocity);
            distance = match_length(delta.x, delta.y, delta.z);
        } else if (weapon->direct_ready && weapon->deceleration_q24) {
            step_projectile_drag(projectile, weapon->range, weapon->drag_start, weapon->terminal_speed,
                                 (uint32_t)weapon->deceleration_q24, weapon->gravity, distance, &delta, &next_velocity);
            distance = match_length(delta.x, delta.y, delta.z);
        } else if ((weapon->terminal_ready || weapon->fuel_rod_ready) &&
                   weapon->deceleration_q24 && distance > (uint32_t)weapon->terminal_speed) {
            uint32_t deceleration = (uint32_t)weapon->deceleration_q24 + projectile->deceleration_remainder;
            uint32_t step = deceleration >> 8;
            uint32_t speed = distance - (uint32_t)weapon->terminal_speed <= step ?
                (uint32_t)weapon->terminal_speed : distance - step;
            projectile->deceleration_remainder = (uint8_t)(deceleration & 255);
            next_velocity = scaled_direction(delta, distance, (int32_t)speed);
            delta = scaled_direction(delta, distance, (int32_t)((distance + speed) / 2));
            distance = match_length(delta.x, delta.y, delta.z);
        } else if (weapon->needle_ready && projectile->guidance_slot &&
                   match->config.rules->needler && match->config.rules->needler->guidance_turn) {
            next_velocity = steer_guided(match, projectile, match->config.rules->needler->guidance_turn,
                                         match->config.rules->needler_aim, next_velocity);
        }
        if (distance > (uint32_t)projectile->range_left) {
            uint32_t fraction = (uint32_t)sim_udiv64((uint64_t)(uint32_t)projectile->range_left * MATCH_ONE, distance);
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
            HcSweepBody tbody;
            uint32_t fraction;
            if (!actor->alive || (j == projectile->owner && actor->generation == projectile->owner_generation))
                continue;
            tbody = body_for(match, actor);
            fraction = actor_hit_fraction(projectile->position, end, actor, tbody, radius);
            if (fraction < best) {
                if (world.hit) {
                    /* Reject thin-wall capsule protrusion when world contact lies within
                       (body.radius + extra_radius) of the hit point and center-line LOS
                       to the actor chest is blocked by solid BSP geometry. */
                    const uint32_t world_gap = world.fraction > fraction ? world.fraction - fraction : 0u;
                    const uint64_t gap_dist = (uint64_t)distance * world_gap / MATCH_ONE;
                    const uint64_t margin = (uint64_t)tbody.radius + (uint64_t)radius;
                    if (gap_dist <= margin) {
                        HcCollisionPoint chest = actor->position;
                        HcSweepHit los;
                        chest.z += tbody.height / 2;
                        status = hc_collision_sweep(match->config.collision, projectile->position, chest,
                            (HcSweepBody){0, 0}, match->config.collision_scratch, &los);
                        if (status != HC_OK) return status;
                        if (los.hit) continue;
                    }
                }
                best = fraction;
                target = (uint8_t)j;
            }
        }
        trace_end = end;
        if (projectile->tracer || bolt) {
            if (best <= MATCH_ONE &&
                !point_add(projectile->position, step_fraction(delta, best), &trace_end)) return HC_CAPACITY;
        }
#ifdef HC_RELIEF
        /* Observe existing contact positions without consuming a gameplay event slot. */
        if (projectile->vehicle_weapon >= HC_VEH_WEP_GHOST_PLASMA ||
            (!projectile->vehicle_weapon && (bolt || weapon->plasma_rifle_ready ||
                                             weapon->burn_ready || weapon->fuel_rod_ready))) {
            const bool terminal = world.hit || target != HC_MATCH_NO_SLOT || expired ||
                                  !distance || distance >= (uint32_t)projectile->range_left;
            if (projectile->vehicle_weapon || !weapon->burn_ready || terminal) {
                HcCollisionPoint at = end;
                if (best <= MATCH_ONE)
                    (void)point_add(projectile->position, step_fraction(delta, best), &at);
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
                if (target != HC_MATCH_NO_SLOT || !flame_spawn_overlap(match, projectile, &world))
#endif
                    hc_relief_projectile(projectile, at, match->tick, terminal);
            }
        }
#endif
        if (projectile->tracer) {
            projectile->trace_start = projectile->position;
            projectile->trace_segment = trace_end.x != projectile->trace_start.x ||
                trace_end.y != projectile->trace_start.y || trace_end.z != projectile->trace_start.z;
        }
        if (world.hit && target == HC_MATCH_NO_SLOT &&
                (!radius || bolt || is_explosive
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
                    || (!projectile->vehicle_weapon && weapon->burn_ready)
#endif
                ) && match->config.contact_materials) {
            status = emit_world_impact(match, projectile, end, &world, radius, events);
            if (status != HC_OK) return status;
        }
        if (is_explosive &&
            (best <= MATCH_ONE || expired || distance >= (uint32_t)projectile->range_left)) {
            uint32_t fraction = best > MATCH_ONE ? MATCH_ONE : best;
            if (!point_add(projectile->position, step_fraction(delta, fraction ? fraction - 1 : 0),
                &projectile->position)) return HC_CAPACITY;
#ifdef HC_MATCH_WARTHOGS
            if (veh_weapon) {
                const HcMatchBlast vblast = {
                    {veh_weapon->damage_min, veh_weapon->damage_max, veh_weapon->flesh_modifier,
                     veh_weapon->shield_modifier, veh_weapon->damage_base},
                    veh_weapon->blast_inner, veh_weapon->blast_outer,
                    veh_weapon->blast_core, veh_weapon->blast_impulse
                };
                status = detonate_blast(match, projectile, &vblast, events);
            } else
#endif
            {
                status = detonate_projectile(match, projectile, weapon, events);
            }
            if (status != HC_OK) return status;
        } else if (target != HC_MATCH_NO_SLOT) {
            HcMatchDamage damage;
            int32_t scale = MATCH_ONE;
            HcCollisionPoint hit_pos = end;
            if (best <= MATCH_ONE)
                (void)point_add(projectile->position, step_fraction(delta, best), &hit_pos);
#ifdef HC_MATCH_WARTHOGS
            if (veh_weapon) {
                damage = (HcMatchDamage){veh_weapon->damage_min, veh_weapon->damage_max,
                    veh_weapon->flesh_modifier, veh_weapon->shield_modifier, veh_weapon->damage_base};
            } else
#endif
            {
                damage = (HcMatchDamage){weapon->damage_min, weapon->damage_max,
                    weapon->flesh_modifier, weapon->shield_modifier, weapon->damage_base};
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
                if (!bolt && weapon->headshot && !match->actors[target].shields) {
                    const HcSweepBody tbody = body_for(match, &match->actors[target]);
                    if (hit_pos.z >= match->actors[target].position.z + (tbody.height * 3) / 4) {
                        const int32_t lethal = match->config.rules->biped.vitality;
                        damage = (HcMatchDamage){
                            .minimum = lethal, .maximum = lethal,
                            .flesh_modifier = MATCH_ONE, .shield_modifier = MATCH_ONE, .base = lethal
                        };
                        scale = MATCH_ONE;
                    }
                }
            }
            if (damage.maximum > 0) {
                status = apply_damage(match, target, projectile->owner, projectile->weapon, HC_MATCH_NO_SLOT,
                                      damage, scale, bolt && bolt->emp, events);
                if (status != HC_OK) return status;
            }
            if (match->actors[target].alive
#ifdef HC_MATCH_WARTHOGS
                && !veh_weapon
#endif
            ) {
                if (weapon->plasma_rifle_ready && match->config.rules->plasma_stun)
                    match->actors[target].stun_wait = match->config.rules->plasma_stun->stun_ticks;
                if (weapon->burn_ready)
                    ignite_actor(match, target, projectile->owner, projectile->owner_generation);
                if (weapon->needle_ready) {
                    status = embed_needle(match, projectile, hit_pos, target, events);
                    if (status != HC_OK) return status;
                }
            }
            projectile->active = 0;
        } else if (world.hit || expired || !distance || distance >= (uint32_t)projectile->range_left) {
            if (
#ifdef HC_MATCH_WARTHOGS
                !veh_weapon &&
#endif
                weapon->burn_ready) {
                HcCollisionPoint impact_pos = end;
                if (best <= MATCH_ONE)
                    (void)point_add(projectile->position, step_fraction(delta, best ? best - 1 : 0), &impact_pos);
                status = ignite_burn_radius(match, impact_pos, projectile->owner, projectile->owner_generation);
                if (status != HC_OK) return status;
            }
            projectile->active = 0;
        } else {
            projectile->position = end;
            projectile->range_left -= (int32_t)distance;
#ifdef HC_MATCH_WARTHOGS
            if (veh_weapon) {
                if (next_velocity.z < INT32_MIN + proj_gravity) return HC_CAPACITY;
                next_velocity.z -= proj_gravity;
            } else
#endif
            if (!bolt && !(weapon->direct_ready && weapon->deceleration_q24)) {
                if (next_velocity.z < INT32_MIN + proj_gravity) return HC_CAPACITY;
                next_velocity.z -= proj_gravity;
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
    HcMatchEvent *event = NULL;
    HcStatus status = grenade_event_out(events, HC_MATCH_GRENADE_DETONATED, p->position, p->owner,
                                       target, p->type, p->material, &event);
    if (status == HC_OK && p->state == HC_GRENADE_REST && p->target == HC_MATCH_NO_SLOT) {
        event->impact_normal[0] = (int16_t)p->attachment.x;
        event->impact_normal[1] = (int16_t)p->attachment.y;
        event->impact_normal[2] = (int16_t)p->attachment.z;
    }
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
            /* Never vaporize a live grenade on a BSP corner/crease or micro-bounce
               where point_contact returns HC_NOT_READY: reuse prior bounce material
               or fall back to default world material 0 when authored. */
            if (material >= HC_MATCH_MATERIAL_TYPES) {
                if (p->material < HC_MATCH_MATERIAL_TYPES) material = p->material;
                else if (rules->materials[0].response != GRENADE_DISAPPEAR)
                    material = 0;
            }
        }
        if (!point_add(p->position,step_fraction(delta,hit ? hit-1 : 0),&p->position)) return HC_CAPACITY;
        uint32_t elapsed = (uint32_t)((uint64_t)remaining*hit/MATCH_ONE);
        p->velocity.z -= scale_q16(rules->gravity,(int32_t)elapsed);
        remaining -= elapsed ? elapsed : 1;
        HcMatchEvent *contact_ev = NULL;
        status = grenade_event_out(events,HC_MATCH_GRENADE_CONTACT,p->position,p->owner,target,p->type,material,&contact_ev);
        if (status != HC_OK) return status;
        if (material >= HC_MATCH_MATERIAL_TYPES) {
            p->state = HC_GRENADE_FREE;
            return HC_OK;
        }
        if (target == HC_MATCH_NO_SLOT && !world.normal_valid) {
            p->material = material;
            p->fuse_started = 1;
            p->state = HC_GRENADE_REST;
            return HC_OK;
        }
        if (target == HC_MATCH_NO_SLOT) normal = (HcCollisionPoint){world.normal[0],world.normal[1],world.normal[2]};
        else normal = actor_contact_normal(match,&match->actors[target],p->position,p->velocity);
        int32_t dot = (int32_t)(((int64_t)p->velocity.x*normal.x + (int64_t)p->velocity.y*normal.y +
                                  (int64_t)p->velocity.z*normal.z)/(1 << 30));
        const HcGrenadeMaterialRule *rule = &rules->materials[material];
        p->material = material;
        unsigned response = grenade_response(match,rule,target != HC_MATCH_NO_SLOT,-dot,
            match_length(p->velocity.x,p->velocity.y,p->velocity.z),&contact_ev->effect_variant);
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
                else if (!elapsed && attempt >= 2) break;
            }
        }
        /* A resting world contact has no actor attachment. Retain its support
           normal for presentation without changing the point sweep or damage. */
        if (p->state == HC_GRENADE_REST && target == HC_MATCH_NO_SLOT)
            p->attachment = scaled_direction(normal, 1u << 30, INT16_MAX);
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
    if (is_team_variant(resolved_variant(&match->config))) {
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
    if (!y) return x < 0 ? 32768u : 0u;
    if (!x) return y < 0 ? 49152u : 16384u;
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

static int bot_seek_enemy_zone(const HcMatch *match, unsigned slot, HcCollisionPoint *out) {
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchVariant variant = resolved_variant(&match->config);
    uint64_t best = UINT64_MAX;
    int found = 0;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        const HcMatchActor *other = &match->actors[i];
        if (i == slot || !other->alive || other->camo_ticks ||
            (is_team_variant(variant) && other->team == actor->team)) continue;
        uint64_t d = squared_length(difference(other->position, actor->position));
        if (d < best) {
            best = d;
            *out = other->position;
            found = 1;
        }
    }
    return found;
}

static uint32_t fast_dist3(HcCollisionPoint a) {
    uint32_t x = match_magnitude(a.x), y = match_magnitude(a.y), z = match_magnitude(a.z);
    if (x < y) { uint32_t t = x; x = y; y = t; }
    if (x < z) { uint32_t t = x; x = z; z = t; }
    return x + ((y + z) >> 2);
}

static HC_SIM_COLD uint16_t bot_find_waypoint(HcMatch *match, unsigned slot, HcCollisionPoint camera,
                                  int have_seek, HcCollisionPoint seek_pos) {
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchBot *bot = &match->bots[slot];
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    size_t count = match->config.spawn_count;
    unsigned start = bot->waypoint < count ? (unsigned)bot->waypoint + 1u :
        (unsigned)(actor->generation + slot);
    unsigned probes = count < 16 ? (unsigned)count : 16;
    size_t stride = count > probes ? count / probes : 1;
    const uint32_t max_dz = (uint32_t)(3 * rules->height[0]);
    const uint64_t min_d2 = (uint64_t)rules->height[0] * rules->height[0];
    uint16_t cand_idx[16];
    uint64_t cand_score[16];
    unsigned cand_count = 0;
    const uint32_t bot_to_seek = have_seek ?
        fast_dist3(difference(seek_pos, actor->position)) : 0u;
    for (unsigned step = 0; step < probes; ++step) {
        uint16_t index = (uint16_t)((start + step * stride + bot->patrol_step) % count);
        HcCollisionPoint destination = match->config.spawns[index].position;
        HcCollisionPoint delta = difference(destination, actor->position);
        uint64_t d2, score;
        if (index == bot->waypoint || match_magnitude(delta.z) > max_dz) continue;
        if (match->config.has_min_walkable_z && destination.z < match->config.min_walkable_z) continue;
        d2 = squared_length(delta);
        if (d2 < min_d2) continue;
        HcCollisionPoint probe = destination;
        probe.z += rules->eye_height[0];
        if (!in_world(probe)) continue;
        if (!have_seek || bot->stalled >= 2) {
            score = d2;
        } else {
            uint32_t d_bot = fast_dist3(delta);
            uint32_t d_seek = fast_dist3(difference(destination, seek_pos));
            /* Prefer waypoints strictly closer to seek_pos ranked by A* heuristic
               dist(bot, wp) + dist(wp, seek_pos); fall back to nearest clear doorway/exit. */
            score = d_seek < bot_to_seek ?
                ((uint64_t)d_bot + (uint64_t)d_seek) :
                ((UINT64_C(1) << 40) + (uint64_t)d_bot + ((uint64_t)d_seek >> 1));
        }
        unsigned pos = cand_count++;
        while (pos > 0 && score < cand_score[pos - 1]) {
            cand_score[pos] = cand_score[pos - 1];
            cand_idx[pos] = cand_idx[pos - 1];
            --pos;
        }
        cand_score[pos] = score;
        cand_idx[pos] = index;
    }
    const unsigned max_checks = cand_count < 6u ? cand_count : 6u;
    for (unsigned k = 0; k < max_checks; ++k) {
        const HcCollisionPoint dest = match->config.spawns[cand_idx[k]].position;
        HcCollisionPoint probe = dest;
        probe.z += rules->eye_height[0];
        if (!bot_clear(match, camera, probe, (HcSweepBody){0, 0})) continue;
        if (match->config.has_void_kill_z) {
            const int32_t mid_x = (actor->position.x + dest.x) / 2;
            const int32_t mid_y = (actor->position.y + dest.y) / 2;
            const int32_t mid_z = (actor->position.z + dest.z) / 2;
            if (!floor_height_at(match, mid_x, mid_y, mid_z + rules->radius,
                                 match->config.void_kill_z, NULL))
                continue;
        }
        return cand_idx[k];
    }
    return UINT16_MAX;
}

static HC_SIM_COLD uint16_t bot_open_heading(HcMatch *match, unsigned slot,
                                             uint16_t desired, int flank) {
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchBot *bot = &match->bots[slot];
    HcSweepBody body = body_for(match, actor);
    HcCollisionPoint chest;
    /* Follow one side of an obstruction long enough to round a corner.
       Reverse periodically so a dead end cannot pin the bot indefinitely. */
    const int sign = flank ? ((slot + match->tick / (match->config.rules->tick_hz * 8u)) & 1u ? 1 : -1) :
        bot_strafe_dir(bot) ? -1 : 1;
    const int offsets[8] = {
        0, 6144 * sign, -6144 * sign, 12288 * sign, -12288 * sign,
        16384 * sign, -16384 * sign, 32768
    };
    const int32_t distance = 4 * body.radius;
    const int32_t safe_drop = 3 * body.height;
    const int check_bounds = match->config.has_void_kill_z || match->config.has_min_walkable_z;
    const int32_t floor_top_z = actor->position.z + body.height;
    uint16_t fallback = (uint16_t)(desired + 16384u);
    int have_fallback = 0;
    if (!point_add(actor->position, (HcCollisionPoint){0, 0, body.height / 2}, &chest))
        return desired;
    /* Probe chest-height forward clearance + downward floor support from head height (so thin
       uphill ramps are never shot under); check midpoint & ocean floor on bounded maps. */
    for (unsigned i = 0; i < 8u; ++i) {
        uint16_t heading = (uint16_t)(desired + (flank ? (int)i * sign * 8192 : offsets[i]));
        HcCollisionPoint end, mid_pt, far_pt;
        int32_t mid_fz = 0, far_fz = 0;
        HcCollisionPoint step = {(int32_t)((int64_t)match_cosine(heading) * distance / 32768),
            (int32_t)((int64_t)match_sine(heading) * distance / 32768), body.radius};
        if (!point_add(chest, step, &end)) continue;
        if (!bot_clear(match, chest, end, (HcSweepBody){0, 0})) continue;
        if (!point_add(actor->position, (HcCollisionPoint){step.x, step.y, 0}, &far_pt))
            continue;
        if (check_bounds) {
            if (!point_add(actor->position, (HcCollisionPoint){step.x / 2, step.y / 2, 0}, &mid_pt))
                continue;
            if (!floor_height_at(match, mid_pt.x, mid_pt.y, floor_top_z,
                                 actor->position.z - safe_drop, &mid_fz))
                continue;
            if (match->config.has_min_walkable_z && mid_fz < match->config.min_walkable_z &&
                mid_fz <= actor->position.z)
                continue;
        }
        if (!floor_height_at(match, far_pt.x, far_pt.y, floor_top_z,
                             actor->position.z - safe_drop, &far_fz))
            continue;
        if (match->config.has_min_walkable_z && far_fz < match->config.min_walkable_z &&
            far_fz <= actor->position.z)
            continue;
        if (i > 0u) return heading;
        if (!have_fallback) {
            fallback = heading;
            have_fallback = 1;
        }
        {
            const HcCollisionPoint lat = {-step.y / 4, step.x / 4, 0};
            HcCollisionPoint l_start, l_end, r_start, r_end;
            if (point_add(chest, lat, &l_start) && point_add(end, lat, &l_end) &&
                point_add(chest, (HcCollisionPoint){-lat.x, -lat.y, 0}, &r_start) &&
                point_add(end, (HcCollisionPoint){-lat.x, -lat.y, 0}, &r_end) &&
                bot_clear(match, l_start, l_end, (HcSweepBody){0, 0}) &&
                bot_clear(match, r_start, r_end, (HcSweepBody){0, 0}))
                return heading;
        }
    }
    return fallback;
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

static int bot_find_pickup(HcMatch *match, unsigned slot, HcCollisionPoint eye, HcCollisionPoint *out) {
    const HcMatchConfig *config = &match->config;
    const HcMatchRules *rules = config->rules;
    const HcMatchActor *actor = &match->actors[slot];
    const int32_t max_r = 6 * MATCH_ONE;
    const uint32_t max_dz = (uint32_t)(2 * rules->biped.height[0]);
    const uint64_t limit = (uint64_t)max_r * (uint64_t)max_r;
    HcCollisionPoint top_pos[2] = {{0}, {0}};
    uint64_t top_d[2] = {limit, limit};
    unsigned count = 0;
    for (size_t i = 0; i < config->weapon_site_count; ++i) {
        const HcMatchWeaponSite *site = &config->weapon_sites[i];
        uint8_t cur_kind, cur_weapon;
        int useful = 0;
        if (match->weapon_available_at[i] > match->tick) continue;
        if (config->has_min_walkable_z && site->position.z < config->min_walkable_z) continue;
        hc_match_weapon_site_current(match, i, &cur_kind, &cur_weapon);
        if (cur_kind == HC_PICKUP_HEALTH)
            useful = actor->vitality < rules->biped.vitality;
        else if (cur_kind == HC_PICKUP_OVERSHIELD)
            useful = rules->powerups && rules->powerups->overshield_amount > 0 && !actor->overshield_ticks;
        else if (cur_kind == HC_PICKUP_CAMO)
            useful = rules->powerups && rules->powerups->camo_ticks > 0 && !actor->camo_ticks;
        else if (cur_kind == HC_PICKUP_WEAPON) {
            const HcMatchWeaponRules *wr = &rules->weapons[cur_weapon];
            for (unsigned s = 0; s < 2; ++s) {
                if (actor->weapons[s].id == cur_weapon && wr->ammo_kind != HC_WEAP_AMMO_BATTERY &&
                    actor->weapons[s].reserve < wr->reserve_maximum) useful = 1;
            }
            if (actor->weapons[1].id == HC_MATCH_NO_SLOT) useful = 1;
        }
        if (!useful) continue;
        HcCollisionPoint delta = difference(site->position, actor->position);
        if (delta.x <= -max_r || delta.x >= max_r || delta.y <= -max_r || delta.y >= max_r ||
            match_magnitude(delta.z) > max_dz) continue;
        uint64_t d = squared_length(delta);
        if (d >= top_d[1]) continue;
        HcCollisionPoint probe = site->position;
        probe.z += rules->biped.eye_height[0] / 2;
        if (!in_world(probe)) continue;
        if (d < top_d[0]) {
            top_d[1] = top_d[0];
            top_pos[1] = top_pos[0];
            top_d[0] = d;
            top_pos[0] = site->position;
        } else {
            top_d[1] = d;
            top_pos[1] = site->position;
        }
        if (count < 2) ++count;
    }
    for (size_t i = 0; i < config->grenade_site_count; ++i) {
        const HcMatchGrenadeSite *site = &config->grenade_sites[i];
        if (match->grenade_available_at[i] > match->tick ||
            actor->grenades[site->grenade] >= rules->grenades[site->grenade].maximum) continue;
        if (config->has_min_walkable_z && site->position.z < config->min_walkable_z) continue;
        HcCollisionPoint delta = difference(site->position, actor->position);
        if (delta.x <= -max_r || delta.x >= max_r || delta.y <= -max_r || delta.y >= max_r ||
            match_magnitude(delta.z) > max_dz) continue;
        uint64_t d = squared_length(delta);
        if (d >= top_d[1]) continue;
        HcCollisionPoint probe = site->position;
        probe.z += rules->biped.eye_height[0] / 2;
        if (!in_world(probe)) continue;
        if (d < top_d[0]) {
            top_d[1] = top_d[0];
            top_pos[1] = top_pos[0];
            top_d[0] = d;
            top_pos[0] = site->position;
        } else {
            top_d[1] = d;
            top_pos[1] = site->position;
        }
        if (count < 2) ++count;
    }
    for (unsigned k = 0; k < count; ++k) {
        HcCollisionPoint probe = top_pos[k];
        probe.z += rules->biped.eye_height[0] / 2;
        if (!bot_clear(match, eye, probe, (HcSweepBody){0, 0})) continue;
        if (config->has_min_walkable_z) {
            int32_t fz = 0;
            if (!floor_height_at(match, top_pos[k].x, top_pos[k].y,
                                 top_pos[k].z + rules->biped.radius,
                                 config->min_walkable_z - 8 * MATCH_ONE, &fz) ||
                fz < config->min_walkable_z)
                continue;
        }
        *out = top_pos[k];
        return 1;
    }
    return 0;
}

static HC_SIM_COLD void bot_find_traversal(HcMatch *match, unsigned slot, HcCollisionPoint eye,
                               int have_seek, HcCollisionPoint seek_pos) {
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchConfig *config = &match->config;
    const HcMatchBipedRules *rules = &config->rules->biped;
    HcMatchBot *bot = &match->bots[slot];
    const int32_t portal_r = 16 * MATCH_ONE;
    const uint64_t distance_limit = (uint64_t)portal_r * (uint64_t)portal_r;
    uint16_t index = UINT16_MAX;
    uint8_t kind = BOT_TRAVERSAL_NONE;
    const uint16_t rejected = bot->traversal;
    const uint8_t rejected_kind = bot->traversal_kind;
    if (!bot->portal_cooldown && config->teleporter_count) {
        uint16_t top_idx[2] = {UINT16_MAX, UINT16_MAX};
        uint64_t top_score[2] = {UINT64_MAX, UINT64_MAX};
        HcCollisionPoint top_probe[2] = {{0}, {0}};
        const uint32_t max_dz = (uint32_t)(2 * rules->height[0]);
        for (uint16_t i = 0; i < config->teleporter_count; ++i) {
            const HcMapTeleporter *link = &config->teleporters[i];
            if (i == actor->teleporter_lock || (i == rejected && rejected_kind == BOT_TRAVERSAL_PORTAL))
                continue;
            HcCollisionPoint point = {link->entrance[0],link->entrance[1],link->entrance[2]};
            HcCollisionPoint delta = difference(point, actor->position);
            if (delta.x <= -portal_r || delta.x >= portal_r || delta.y <= -portal_r || delta.y >= portal_r ||
                match_magnitude(delta.z) > max_dz) continue;
            uint64_t distance = squared_length(delta);
            if (distance >= distance_limit) continue;
            HcCollisionPoint probe = point;
            probe.z += rules->eye_height[0];
            if (!in_world(probe)) continue;
            HcCollisionPoint exit = {link->exit[0],link->exit[1],link->exit[2]};
            uint64_t score = have_seek ? squared_length(difference(exit, seek_pos)) : distance;
            if (score < top_score[0]) {
                top_score[1] = top_score[0];
                top_idx[1] = top_idx[0];
                top_probe[1] = top_probe[0];
                top_score[0] = score;
                top_idx[0] = i;
                top_probe[0] = probe;
            } else if (score < top_score[1]) {
                top_score[1] = score;
                top_idx[1] = i;
                top_probe[1] = probe;
            }
        }
        for (unsigned k = 0; k < 2 && top_idx[k] != UINT16_MAX; ++k) {
            if (bot_clear(match, eye, top_probe[k], (HcSweepBody){0, 0})) {
                index = top_idx[k];
                kind = BOT_TRAVERSAL_PORTAL;
                break;
            }
        }
    }
    if (kind == BOT_TRAVERSAL_NONE && config->ladders.count) {
        const int32_t ladder_r = 10 * MATCH_ONE;
        const uint64_t ladder_limit = (uint64_t)ladder_r * (uint64_t)ladder_r;
        uint16_t top_idx[2] = {UINT16_MAX, UINT16_MAX};
        uint64_t top_d[2] = {ladder_limit, ladder_limit};
        HcCollisionPoint top_probe[2] = {{0}, {0}};
        for (uint16_t i = 0; i < config->ladders.count; ++i) {
            HcMapLadder face;
            if ((i == rejected && rejected_kind == BOT_TRAVERSAL_LADDER) ||
                hc_map_ladder_at(&config->ladders,i,&face) != HC_OK ||
                face.top - actor->position.z < rules->height[0]) continue;
            HcCollisionPoint point = bot_ladder_foot(&face, rules->radius);
            HcCollisionPoint delta = difference(point, actor->position);
            if (delta.x <= -ladder_r || delta.x >= ladder_r || delta.y <= -ladder_r || delta.y >= ladder_r ||
                match_magnitude(delta.z) > (uint32_t)rules->height[0]) continue;
            uint64_t distance = squared_length(delta);
            if (distance >= top_d[1]) continue;
            HcCollisionPoint probe = point;
            probe.z += rules->eye_height[0];
            if (!in_world(probe)) continue;
            if (distance < top_d[0]) {
                top_d[1] = top_d[0];
                top_idx[1] = top_idx[0];
                top_probe[1] = top_probe[0];
                top_d[0] = distance;
                top_idx[0] = i;
                top_probe[0] = probe;
            } else {
                top_d[1] = distance;
                top_idx[1] = i;
                top_probe[1] = probe;
            }
        }
        for (unsigned k = 0; k < 2 && top_idx[k] != UINT16_MAX; ++k) {
            if (bot_clear(match, eye, top_probe[k], (HcSweepBody){0, 0})) {
                index = top_idx[k];
                kind = BOT_TRAVERSAL_LADDER;
                break;
            }
        }
    }
    bot->traversal_kind = kind;
    bot->traversal = index;
    bot_set_trav_age(bot, 0u);
}

/* Return a jump request only for a blocked objective approach. */
static HC_SIM_COLD int bot_refresh(HcMatch *match, unsigned slot, HcCollisionPoint eye) {
    const BotSkillProfile *skill = bot_skill_profile(match->config.bot_difficulty);
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[actor->weapons[actor->active_weapon].id];
    HcMatchBot *bot = &match->bots[slot];
    const unsigned id = actor->weapons[actor->active_weapon].id;
    const int32_t range = id == HC_PLASMA_PISTOL && plasma_pistol_active(&match->config) ?
        match->config.rules->plasma_bolts[HC_BOLT_PLASMA_TAP].range : weapon->range;
    const HcMatchVariant variant = resolved_variant(&match->config);
    uint64_t distance_limit = (uint64_t)range * range;
    unsigned rate = skill->decisions_per_second;
    uint32_t interval = ((uint32_t)match->config.rules->tick_hz + rate - 1) / rate;
    uint16_t desired = bot->heading;
    uint8_t previous_enemy = bot->enemy;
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
    /* Pre-rank in-range living enemies by squared distance so the closest
       visible enemy is found on the first clear BSP ray (skipping farther rays). */
    {
        uint8_t cand_slot[HC_ACTORS];
        uint64_t cand_dist[HC_ACTORS];
        HcCollisionPoint cand_target[HC_ACTORS];
        unsigned cand_count = 0;
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            HcCollisionPoint target, delta;
            uint64_t distance, limit_i = distance_limit;
            if (i == slot || !match->actors[i].alive ||
                (is_team_variant(variant) && match->actors[i].team == actor->team)) continue;
            if (match->actors[i].camo_ticks) {
                uint64_t camo_limit = (uint64_t)(range / 4) * (uint64_t)(range / 4);
                if (camo_limit < limit_i) limit_i = camo_limit;
            }
            target = bot_target(match, i);
            delta = difference(target, eye);
            if (delta.x <= -range || delta.x >= range || delta.y <= -range || delta.y >= range) continue;
            distance = squared_length(delta);
            if (distance >= limit_i) continue;
            unsigned pos = cand_count++;
            while (pos > 0 && distance < cand_dist[pos - 1]) {
                cand_dist[pos] = cand_dist[pos - 1];
                cand_slot[pos] = cand_slot[pos - 1];
                cand_target[pos] = cand_target[pos - 1];
                --pos;
            }
            cand_dist[pos] = distance;
            cand_slot[pos] = (uint8_t)i;
            cand_target[pos] = target;
        }
        for (unsigned k = 0; k < cand_count; ++k) {
            if (bot_clear(match, eye, cand_target[k], (HcSweepBody){0, 0})) {
                bot->enemy = cand_slot[k];
                break;
            }
        }
    }
    /* Keep aim on visible opponents while routing movement to the objective. */
    HcCollisionPoint seek_pos = {0};
    int objective = 0;
    if (variant == HC_MODE_CTF) {
        const HcMatchFlag *enemy = &match->flags[actor->team ^ 1u];
        const HcMatchFlag *home = &match->flags[actor->team];
        seek_pos = enemy->carrier == slot ? home->base :
            home->state == HC_FLAG_DROPPED ||
            (home->state == HC_FLAG_CARRIED && enemy->state == HC_FLAG_CARRIED) ?
            home->position : enemy->position;
        objective = 1;
    } else if (variant == HC_MODE_KOTH) {
        seek_pos = match->config.hill_position;
        objective = 1;
    } else if (variant == HC_MODE_ODDBALL && match->flags[0].carrier != slot) {
        seek_pos = match->flags[0].position;
        objective = 1;
    }
    if (bot->enemy != HC_MATCH_NO_SLOT) {
        HcCollisionPoint delta = difference(bot_target(match, bot->enemy), eye);
        uint64_t dist_sq = squared_length(delta);
        int32_t close = body_for(match, actor).height * 4;
        if (bot->enemy != previous_enemy) {
            uint16_t base = bot_ms_to_ticks(match->config.rules->tick_hz, skill->reaction_ms);
            uint16_t extra = bot_ms_to_ticks(match->config.rules->tick_hz, skill->reaction_jitter_ms);
            bot->aim_yaw_offset = bot_random_sway(match, skill->sway_yaw);
            bot->aim_pitch_offset = bot_random_sway(match, skill->sway_pitch);
            bot->reaction_wait = bot_random_range(match, base, (uint16_t)(base + extra));
            bot->burst_remaining = (uint8_t)bot_random_range(match, skill->burst_min, skill->burst_max);
            bot_set_strafe_dir(bot, random_word(match) & 1u);
        } else {
            int32_t next_yaw = bot_random_sway(match, skill->sway_yaw);
            int32_t next_pitch = bot_random_sway(match, skill->sway_pitch);
            bot->aim_yaw_offset = (int16_t)((bot->aim_yaw_offset + next_yaw) / 2);
            bot->aim_pitch_offset = (int16_t)((bot->aim_pitch_offset + next_pitch) / 2);
            if ((random_word(match) % 3u) == 0) bot_flip_strafe_dir(bot);
        }
        HcCollisionPoint pickup_pos = {0};
        if (!objective && actor->vitality < match->config.rules->biped.vitality / 2 &&
            bot_find_pickup(match, slot, eye, &pickup_pos)) {
            HcCollisionPoint pdelta = difference(pickup_pos, actor->position);
            desired = bearing(pdelta.x, pdelta.y);
        } else if (!objective) {
            const int sdir = bot_strafe_dir(bot);
            desired = bearing(delta.x, delta.y);
            if (dist_sq < (uint64_t)(close / 2) * (close / 2))
                desired = (uint16_t)(desired + (sdir ? 20480u : (uint16_t)-20480));
            else if (dist_sq < (uint64_t)close * close)
                desired = (uint16_t)(desired + (sdir ? 16384u : (uint16_t)-16384));
            else
                desired = (uint16_t)(desired + (sdir ? 3072u : (uint16_t)-3072));
        }
    } else {
        bot->aim_yaw_offset = 0;
        bot->aim_pitch_offset = 0;
        bot->reaction_wait = 0;
    }
    if (objective || bot->enemy == HC_MATCH_NO_SLOT) {
        HcCollisionPoint target = seek_pos;
        if (objective) {
            HcCollisionPoint delta = difference(target, actor->position);

            /* Approach around cover without requiring sight of the marker.
               Keep the ladder/portal search for stalls and nearby floor changes. */
            if (bot->traversal_kind == BOT_TRAVERSAL_NONE && bot->stalled < 3 &&
                (match_magnitude(delta.z) <= (uint32_t)body_for(match, actor).height * 3u ||
                 fast_dist3(delta) > 8u * MATCH_ONE)) {
                desired = bearing(delta.x, delta.y);
                bot->heading = bot_open_heading(match, slot, desired, 1);
                bot->waypoint = UINT16_MAX;
                return bot->heading != desired || bot->stalled;
            }
        }
        HcCollisionPoint pickup_pos = {0};
        const int have_seek = objective || bot_seek_enemy_zone(match, slot, &seek_pos);
        const int urgent_pickup = actor->vitality < match->config.rules->biped.vitality / 2;
        if (!objective && (urgent_pickup || (((match->tick >> 3) + slot) & 1u) == 0u) &&
            bot_find_pickup(match, slot, eye, &pickup_pos)) {
            HcCollisionPoint delta = difference(pickup_pos, actor->position);
            desired = bearing(delta.x, delta.y);
            bot->heading = bot_open_heading(match, slot, desired, 0);
            return 0;
        }
        if (bot->waypoint != UINT16_MAX) {
            HcCollisionPoint delta = difference(match->config.spawns[bot->waypoint].position, actor->position);
            if (squared_length(delta) < (uint64_t)body_for(match, actor).height * body_for(match, actor).height) {
                ++bot->patrol_step;
                bot->waypoint = bot_find_waypoint(match, slot, eye, have_seek, seek_pos);
            }
        } else bot->waypoint = bot_find_waypoint(match, slot, eye, have_seek, seek_pos);
        /* Clear stale ladder traversal once the bot reaches the top, stays in traversal
           too long, or is already on the target's Z level. */
        if (bot->traversal_kind == BOT_TRAVERSAL_LADDER) {
            HcMapLadder face;
            const HcMatchBipedRules *brules = &match->config.rules->biped;
            int done = hc_map_ladder_at(&match->config.ladders, bot->traversal, &face) != HC_OK ||
                actor->position.z >= face.top - brules->radius ||
                bot_trav_age(bot) >= BOT_TRAV_MAX_HALF_TICKS ||
                (have_seek && match_magnitude((int64_t)seek_pos.z - actor->position.z) < (uint32_t)brules->height[0]);
            if (done) bot_clear_traversal(bot);
        } else if (bot->traversal_kind != BOT_TRAVERSAL_NONE && bot_trav_age(bot) >= BOT_TRAV_MAX_HALF_TICKS) {
            bot_clear_traversal(bot);
        }
        /* Proactively use portals/ladders on multi-room maps (Chiron, Rat Race, Sidewinder)
           whenever stalled, out of waypoints, or a portal brings the bot closer to active enemies. */
        int want_traversal = bot->stalled >= 3 ||
            (bot->waypoint == UINT16_MAX && bot->traversal_kind == BOT_TRAVERSAL_NONE);
        if (!want_traversal && have_seek && !bot->portal_cooldown &&
            match->config.teleporter_count && bot->traversal_kind == BOT_TRAVERSAL_NONE) {
            uint64_t cur_d = squared_length(difference(seek_pos, actor->position));
            uint64_t wp_d = bot->waypoint != UINT16_MAX ?
                squared_length(difference(seek_pos, match->config.spawns[bot->waypoint].position)) : cur_d;
            if (wp_d >= cur_d || (bot->patrol_step & 1u)) want_traversal = 1;
        }
        if (want_traversal) bot_find_traversal(match, slot, eye, have_seek, seek_pos);
        if (bot_traversal_point(match, bot, &target)) {
            HcCollisionPoint delta = difference(target,actor->position);
            desired = bearing(delta.x, delta.y);
        } else if (bot->waypoint != UINT16_MAX) {
            HcCollisionPoint delta = difference(match->config.spawns[bot->waypoint].position, actor->position);
            desired = bearing(delta.x, delta.y);
        } else if (have_seek) {
            HcCollisionPoint delta = difference(seek_pos, actor->position);
            desired = bearing(delta.x, delta.y);
        } else {
            ++bot->patrol_step;
            if (!actor->velocity.x && !actor->velocity.y) desired = (uint16_t)(desired + 8192);
        }
    }
    bot->heading = bot_open_heading(match, slot, desired, 0);
    return 0;
}

static HcActions bot_actions(HcMatch *match, unsigned slot, uint8_t *bot_refreshed) {
    const BotSkillProfile *skill = bot_skill_profile(match->config.bot_difficulty);
    const HcMatchActor *actor = &match->actors[slot];
    const HcMatchBipedRules *rules = &match->config.rules->biped;
    const HcMatchWeapon *active = &actor->weapons[actor->active_weapon];
    const HcMatchWeaponRules *weapon = &match->config.rules->weapons[active->id];
    HcMatchBot *bot = &match->bots[slot];
    HcActions action = {0};
    HcCollisionPoint eye;
    uint16_t desired, pitch = 0;
    int32_t yaw_error, pitch_error, tolerance = 0;
    unsigned limit = skill->turn_limit;
    if (bot->traversal_kind != BOT_TRAVERSAL_NONE) {
        if ((match->tick & 1u) == 0u) {
            unsigned age = bot_trav_age(bot) + 1u;
            bot_set_trav_age(bot, age);
            if (age >= BOT_TRAV_MAX_HALF_TICKS) {
                bot_clear_traversal(bot);
                bot->waypoint = UINT16_MAX;
            }
        }
    }
    if (actor->ladder != UINT16_MAX) {
        HcMapLadder face;
        if (hc_map_ladder_at(&match->config.ladders,actor->ladder,&face) == HC_OK) {
            if (bot->traversal_kind == BOT_TRAVERSAL_LADDER && actor->position.z >= face.top - rules->radius)
                bot_clear_traversal(bot);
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
        if (((match->tick + slot) & 3u) == 0u)
            bot->heading = bot_open_heading(match, slot, away, 0);
        uint16_t direction = (uint16_t)(bot->heading - actor->yaw);
        action.move_y = (int16_t)(match_cosine(direction) * HC_AXIS_ONE / 32768);
        action.move_x = (int16_t)(-match_sine(direction) * HC_AXIS_ONE / 32768);
        return action;
    }
    if (hc_match_camera(match, (uint8_t)slot, &eye) != HC_OK) return action;
    if (bot->enemy < HC_ACTORS && !match->actors[bot->enemy].alive) {
        unsigned stagger = 1u + ((slot - match->config.roster.humans) % 3u);
        bot->enemy = HC_MATCH_NO_SLOT;
        bot->reaction_wait = 0;
        bot->aim_yaw_offset = bot->aim_pitch_offset = 0;
        bot->refresh_tick = match->tick <= UINT32_MAX - stagger ? match->tick + stagger : UINT32_MAX;
    }
    if (bot->reaction_wait) --bot->reaction_wait;
    if (bot->fire_cooldown) --bot->fire_cooldown;
    if (bot->portal_cooldown) --bot->portal_cooldown;
    if (bot->grenade_cooldown) --bot->grenade_cooldown;
    int deciding = !bot->refresh_tick || match->tick >= bot->refresh_tick;
    if (deciding && bot_refreshed && *bot_refreshed) {
        /* Cap full bot_refresh to 1 bot per tick to eliminate multi-bot decision spikes. */
        bot->refresh_tick = match->tick < UINT32_MAX ? match->tick + 1u : UINT32_MAX;
        deciding = 0;
    }
    if (deciding) {
        if (bot_refreshed) *bot_refreshed = 1;
        if (bot_refresh(match, slot, eye) && actor->grounded) action.pressed |= HC_ACTION_BIT(HC_JUMP);
    }
    desired = bot->heading;
    uint32_t enemy_horizontal = 0;
    uint64_t enemy_dist_sq = UINT64_MAX;
    HcCollisionPoint target_chest = {0};
    int have_enemy = bot->enemy < HC_ACTORS && match->actors[bot->enemy].alive;
    int enemy_los = 0;
    if (have_enemy) {
        const HcMatchActor *target = &match->actors[bot->enemy];
        target_chest = bot_target(match, bot->enemy);
        HcCollisionPoint delta = difference(target_chest, eye);
        uint32_t horizontal = match_length(delta.x, delta.y, 0);
        uint16_t true_yaw = bearing(delta.x, delta.y);
        int16_t true_pitch = (int16_t)bearing((int32_t)horizontal, delta.z);
        enemy_horizontal = horizontal;
        enemy_dist_sq = squared_length(delta);
        desired = (uint16_t)(true_yaw + (uint16_t)bot->aim_yaw_offset);
        pitch = (uint16_t)(int16_t)clamp_pitch((int32_t)true_pitch + bot->aim_pitch_offset);
        tolerance = (int32_t)bearing((int32_t)horizontal, body_for(match, target).radius) + skill->fire_slop;
        if (tolerance < 64) tolerance = 64;
    }
    yaw_error = turn_delta(desired, actor->yaw);
    pitch_error = turn_delta(pitch, (uint16_t)actor->pitch);
    action.look_x = bot_axis(-yaw_error, rules->turn_yaw, limit);
    action.look_y = bot_axis(pitch_error, rules->turn_pitch, limit);
    const int plasma = active->id == HC_PLASMA_PISTOL && plasma_pistol_active(&match->config);
    const int battery = weapon->ammo_kind == HC_WEAP_AMMO_BATTERY;
    const int carrying = carried_flag(match, (uint8_t)slot) < HC_CTF_TEAMS;
    const int can_shoot = !carrying && !actor->switch_wait && !actor->melee_wait &&
                          !bot->reaction_wait && !bot->fire_cooldown;
    const int ready = plasma ?
        deciding && !active->overheated && active->age < MATCH_FIRE_RATE_ONE :
        battery ?
        !active->overheated && !active->chamber_wait && active->age < MATCH_FIRE_RATE_ONE &&
        active->fire_wait <= MATCH_ONE :
        !active->overheated && !active->chamber_wait &&
        (!active->reload_wait || (weapon->reload_enter_ticks && active->loaded >= weapon->rounds_per_shot)) &&
        active->loaded >= weapon->rounds_per_shot && active->fire_wait <= MATCH_ONE;
    const uint64_t melee_reach = (uint64_t)(MATCH_ONE * 13 / 10) * (MATCH_ONE * 13 / 10);
    const int want_melee = have_enemy && tolerance && !actor->switch_wait && !actor->melee_wait &&
        !bot->reaction_wait && (carrying || weapon->melee_ticks) && enemy_dist_sq < melee_reach &&
        match_magnitude(yaw_error) < 6000u;
    const int want_fire = have_enemy && !want_melee && tolerance && can_shoot && ready &&
        match_magnitude(yaw_error + (int32_t)action.look_x * rules->turn_yaw / HC_AXIS_ONE) <= (uint32_t)tolerance &&
        match_magnitude(pitch_error - (int32_t)action.look_y * rules->turn_pitch / HC_AXIS_ONE) <= (uint32_t)tolerance;
    if (have_enemy) {
        /* Always verify live BSP LOS before firing or meleeing so bots NEVER attack
           through walls; stagger passive tracking LOS checks 1-in-3 ticks. */
        if (deciding) {
            enemy_los = 1;
        } else if (want_melee || want_fire || ((match->tick + slot) % 3u) == 0u) {
            enemy_los = bot_clear(match, eye, target_chest, (HcSweepBody){0, 0});
            if (!enemy_los) {
                desired = bot->heading;
                pitch = 0;
                tolerance = 0;
                yaw_error = turn_delta(desired, actor->yaw);
                pitch_error = turn_delta(pitch, (uint16_t)actor->pitch);
                action.look_x = bot_axis(-yaw_error, rules->turn_yaw, limit);
                action.look_y = bot_axis(pitch_error, rules->turn_pitch, limit);
            }
        } else {
            enemy_los = 1;
        }
    }
    int did_combat_special = 0;
    if (enemy_los && tolerance && !actor->switch_wait && !actor->melee_wait && !bot->reaction_wait) {
        if (want_melee) {
            action.pressed |= HC_ACTION_BIT(HC_MELEE);
            did_combat_special = 1;
        } else if (!carrying && deciding && !bot->grenade_cooldown && !actor->throw_frame &&
                   match->config.rules->grenade_physics && match->config.contact_materials &&
                   actor->grenades[HC_FRAG] &&
                   enemy_horizontal >= (uint32_t)(4 * MATCH_ONE) &&
                   enemy_horizontal <= (uint32_t)(10 * MATCH_ONE) &&
                   match_magnitude(yaw_error) < 4096u &&
                   (random_word(match) & 7u) == 0u) {
            if (actor->selected_grenade != HC_FRAG) {
                action.pressed |= HC_ACTION_BIT(HC_SWITCH_GRENADE);
            } else {
                action.pressed |= HC_ACTION_BIT(HC_THROW_GRENADE);
                uint16_t cd_min = bot_ms_to_ticks(match->config.rules->tick_hz, 8000u);
                uint16_t cd_max = bot_ms_to_ticks(match->config.rules->tick_hz, 12000u);
                bot->grenade_cooldown = bot_random_range(match, cd_min, cd_max);
                did_combat_special = 1;
            }
        }
    }
    if (!did_combat_special && enemy_los && want_fire) {
        action.pressed |= HC_ACTION_BIT(HC_FIRE);
        if (!bot->burst_remaining || --bot->burst_remaining == 0) {
            uint16_t cd_min = bot_ms_to_ticks(match->config.rules->tick_hz, skill->cooldown_min_ms);
            uint16_t cd_max = bot_ms_to_ticks(match->config.rules->tick_hz, skill->cooldown_max_ms);
            bot->fire_cooldown = bot_random_range(match, cd_min, cd_max);
            bot->burst_remaining = (uint8_t)bot_random_range(match, skill->burst_min, skill->burst_max);
        }
    }
    if (tolerance && deciding && actor->grounded && (random_word(match) & 15u) == 0u)
        action.pressed |= HC_ACTION_BIT(HC_JUMP);
    if (plasma) action.released |= action.pressed & HC_ACTION_BIT(HC_FIRE);
    if (!carrying) {
        const HcMatchWeapon *other = &actor->weapons[actor->active_weapon ^ 1u];
        int other_ready = 0;
        if (other->id < HC_WEAPONS) {
            const HcMatchWeaponRules *ow = &match->config.rules->weapons[other->id];
            if (ow->ammo_kind == HC_WEAP_AMMO_BATTERY ||
                (other->id == HC_PLASMA_PISTOL && plasma_pistol_active(&match->config)))
                other_ready = !other->overheated && other->age < MATCH_FIRE_RATE_ONE;
            else
                other_ready = other->loaded >= ow->rounds_per_shot || other->reserve > 0;
        }
        if ((plasma || battery) && (active->overheated || active->age >= MATCH_FIRE_RATE_ONE)) {
            if (other_ready) action.pressed |= HC_ACTION_BIT(HC_SWITCH_WEAPON);
        } else if (!plasma && !battery && active->loaded < weapon->rounds_per_shot) {
            if (active->reserve) action.pressed |= HC_ACTION_BIT(HC_RELOAD);
            else if (other_ready) action.pressed |= HC_ACTION_BIT(HC_SWITCH_WEAPON);
        }
    }
    {
        if (match->config.variant == HC_MODE_KOTH && hc_match_in_hill(&match->config, actor->position))
            return action;
        uint16_t yaw = (uint16_t)(actor->yaw - (int32_t)action.look_x * rules->turn_yaw / HC_AXIS_ONE);
        uint16_t direction = (uint16_t)(bot->heading - yaw);
        int32_t speed = tolerance ? HC_AXIS_ONE / 2 : HC_AXIS_ONE * 3 / 4;
        action.move_y = (int16_t)(match_cosine(direction) * speed / 32768);
        action.move_x = (int16_t)(-match_sine(direction) * speed / 32768);
        if ((match->config.has_void_kill_z || match->config.has_min_walkable_z) &&
            actor->grounded && (action.move_x || action.move_y)) {
            const HcSweepBody body = body_for(match, actor);
            const int32_t ahead = (MATCH_ONE * 3) / 5;
            const int32_t safe_drop = 3 * body.height;
            const HcCollisionPoint offset = {
                (int32_t)((int64_t)match_cosine(bot->heading) * ahead / 32768),
                (int32_t)((int64_t)match_sine(bot->heading) * ahead / 32768),
                0
            };
            HcCollisionPoint probe;
            int32_t hit_z = 0;
            if (point_add(actor->position, offset, &probe)) {
                int has_floor = floor_height_at(match, probe.x, probe.y,
                    actor->position.z + body.height, actor->position.z - safe_drop, &hit_z);
                if (!has_floor || (match->config.has_min_walkable_z &&
                    hit_z < match->config.min_walkable_z && hit_z <= actor->position.z)) {
                    action.pressed &= ~HC_ACTION_BIT(HC_JUMP);
                    action.move_x = 0;
                    action.move_y = 0;
                    bot_flip_strafe_dir(bot);
                    if (bot->refresh_tick > match->tick + 4u)
                        bot->refresh_tick = match->tick + 4u;
                }
            }
        }
    }
    return action;
}

HcStatus hc_match_tick_inputs(HcMatch *match, const HcMatchInput *input, HcMatchEvents *events) {
#ifdef __sh__
    HcMatch *m = match;
    HcMatchEvents pending;
#else
    HcMatch next;
    HcMatch *m = &next;
    HcMatchEvent pending_items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents pending = {pending_items, HC_MATCH_EVENT_CAPACITY, 0};
#endif
    HcMatchInput resolved;
    HcActions resolved_actions[HC_ACTORS];
    HcStatus status;
#ifdef HC_MATCH_WARTHOGS
    bool vehicle_handled[HC_ACTORS] = {false};
#endif
    if (!match || !input || !input->actors || (events && events->capacity && !events->items))
        return HC_INVALID_ARGUMENT;
    if (match->phase != HC_MATCH_RUNNING) return HC_NOT_READY;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        if ((input->transition_counts[i] && !input->transitions[i]) ||
            input->transition_counts[i] > HC_INPUT_QUEUE) return HC_INVALID_ARGUMENT;
    }
#ifdef __sh__
    if (events) {
        pending = (HcMatchEvents){events->items, events->capacity, 0};
    } else {
        pending = (HcMatchEvents){&hc_sim_discard_event, 1, 0};
    }
#else
    next = *match;
#endif
    ++m->tick;
    status = update_fallen_actors(m);
    if (status != HC_OK) return status;
    status = update_dropped_weapons(m);
    if (status != HC_OK) return status;
    if (m->config.bots_enabled && m->config.roster.bots) {
        uint8_t bot_refreshed = 0;
        resolved = *input;
        memcpy(resolved_actions, input->actors, sizeof(resolved_actions));
        resolved.actors = resolved_actions;
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            if (m->actors[i].kind != HC_BOT) continue;
            resolved_actions[i] = m->actors[i].alive ? bot_actions(m, i, &bot_refreshed) : (HcActions){0};
            resolved.transition_counts[i] = 0;
        }
        input = &resolved;
    }
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        HcMatchActor *actor = &m->actors[i];
        const HcActions *actions = &input->actors[i];
        const HcMatchBipedRules *rules = &m->config.rules->biped;
        uint32_t pressed = actions->pressed;
        if (actor->kind == HC_EMPTY) continue;
        if (!actor->alive) {
            if (m->tick < actor->respawn_at) continue;
            status = respawn(m, i, (HcActorKind)actor->kind);
            if (status == HC_NOT_READY) continue;
            if (status != HC_OK) return status;
            status = emit_event(&pending, HC_MATCH_SPAWNED, actor->position, (uint8_t)i,
                HC_MATCH_NO_SLOT, HC_MATCH_NO_SLOT);
            if (status != HC_OK) return status;
            continue;
        }
        if (actor->stun_wait) --actor->stun_wait;
        if (actor->camo_ticks) --actor->camo_ticks;
        if (actor->overshield_ticks) {
            if (actor->shields > rules->shields) {
                int32_t excess = actor->shields - rules->shields;
                int32_t drain = (excess + (int32_t)actor->overshield_ticks - 1) / (int32_t)actor->overshield_ticks;
                actor->shields -= drain;
                if (actor->shields < rules->shields) actor->shields = rules->shields;
            }
            --actor->overshield_ticks;
        }
        if (actor->shield_wait) --actor->shield_wait;
        else if (actor->shields < rules->shields) {
            int64_t shields = (int64_t)actor->shields + rules->shield_recharge;
            actor->shields = shields >= rules->shields ? rules->shields : (int32_t)shields;
        }
        if (actor->burn_ticks && m->config.rules->flamethrower_burn) {
            --actor->burn_ticks;
            if (actor->burn_interval_wait && --actor->burn_interval_wait == 0) {
                const HcMatchBurnRules *burn = m->config.rules->flamethrower_burn;
                uint8_t attacker = actor->burn_attacker < HC_ACTORS &&
                    m->actors[actor->burn_attacker].generation == actor->burn_attacker_generation ?
                    actor->burn_attacker : HC_MATCH_NO_SLOT;
                actor->burn_interval_wait = burn->tick_interval;
                status = apply_damage(m, (uint8_t)i, attacker, HC_FLAMETHROWER,
                                      HC_MATCH_NO_SLOT, burn->tick_damage, MATCH_ONE, 0, &pending);
                if (status != HC_OK) return status;
                if (!actor->alive) continue;
            }
        }
        for (unsigned j = 0; j < input->transition_counts[i]; ++j) pressed |= input->transitions[i][j].pressed;
#ifdef HC_MATCH_WARTHOGS
        {
            HcActions vactions = *actions;
            HcVehicleStepResult vresult = {0};
            vactions.pressed = pressed;
            if (vactions.look_x == INT16_MIN || vactions.move_x == INT16_MIN)
                return HC_INVALID_ARGUMENT;
            status = vehicle_step(m, i, &vactions, &vresult, &vehicle_handled[i], &pending);
            if (status != HC_OK) return status;
            if (vresult.fired_primary || vresult.fired_secondary) {
                const HcMatchWarthog *vcar = hc_match_vehicle_occupant(m, i, NULL);
                if (vresult.fired_primary) {
                    const uint8_t pwid = (vcar && vcar->source && vcar->source->primary_weapon)
                        ? vcar->source->primary_weapon->weapon_id : vresult.weapon_id;
                    HcMatchEvent *ev = NULL;
                    status = emit_event_out(&pending, HC_MATCH_FIRED, vresult.primary_origin, (uint8_t)i,
                                            HC_MATCH_NO_SLOT, pwid, &ev);
                    if (status != HC_OK) return status;
                    ev->vehicle_weapon = (uint8_t)hc_match_vehicle_weapon_id(vcar, false);
                }
                if (vresult.fired_secondary) {
                    const uint8_t swid = (vcar && vcar->source && vcar->source->secondary_weapon)
                        ? vcar->source->secondary_weapon->weapon_id : vresult.weapon_id;
                    HcMatchEvent *ev = NULL;
                    status = emit_event_out(&pending, HC_MATCH_FIRED, vresult.secondary_origin, (uint8_t)i,
                                            HC_MATCH_NO_SLOT, swid, &ev);
                    if (status != HC_OK) return status;
                    ev->vehicle_weapon = (uint8_t)hc_match_vehicle_weapon_id(vcar, true);
                }
            }
            if (vehicle_handled[i]) continue;
        }
#endif
        status = move_actor(m, (uint8_t)i, actor, actions, pressed, &pending);
        if (status != HC_OK) return status;
    }
    if (m->config.teleporter_count) {
        uint8_t blocked = 0;
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            if (!m->actors[i].alive) continue;
#ifdef HC_MATCH_WARTHOGS
            if (vehicle_handled[i]) continue;
#endif
            status = update_teleporter(m, (uint8_t)i, &blocked, &pending);
            if (status != HC_OK) return status;
        }
        status = update_telefrag(m, blocked, &pending);
        if (status != HC_OK) return status;
    }
    {
        const HcMatchVariant variant = resolved_variant(&m->config);
        uint32_t stepped[PROJECTILE_WORDS], *advanced = NULL;
        const HcMatchNeedleRules *nr = m->config.rules->needler;
        /* At the final stack, resolve needles already in flight against the
           moved bodies before accepting another hand weapon shot. A miss
           never cancels input. The second pass handles all fresh shots. */
        if (nr && incoming_needles(m, nr->supercombine_count, stepped)) {
            advanced = stepped;
            status = update_projectiles(m, &pending, advanced, 1);
            if (status != HC_OK) return status;
        }
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            int in_passenger = 0;
            int carrying_obj = 0;
            if (!m->actors[i].alive) continue;
#ifdef HC_MATCH_WARTHOGS
            if (vehicle_handled[i]) {
                HcVehicleSeat seat = HC_VSEAT_NONE;
                if (!hc_match_vehicle_occupant(m, i, &seat) || seat != HC_VSEAT_PASSENGER)
                    continue;
                in_passenger = 1;
            }
#endif
            uint32_t objective_pressed = input->actors[i].pressed;
            if (variant == HC_MODE_CTF || variant == HC_MODE_ODDBALL) {
                for (unsigned j = 0; j < input->transition_counts[i]; ++j)
                    objective_pressed |= input->transitions[i][j].pressed;
                if (m->actors[i].kind == HC_HUMAN && (objective_pressed & HC_ACTION_BIT(HC_SWITCH_WEAPON))) {
                    unsigned held = carried_flag(m, (uint8_t)i);
                    if (held < HC_CTF_TEAMS) {
                        status = drop_objective(m, (uint8_t)i, held, &pending);
                        if (status != HC_OK) return status;
                        continue;
                    }
                }
            }
            if (variant == HC_MODE_CTF) {
                status = update_flags(m,(uint8_t)i,&pending);
                if (status != HC_OK) return status;
                carrying_obj = carried_flag(m,(uint8_t)i) < HC_CTF_TEAMS;
            } else if (variant == HC_MODE_ODDBALL) {
                status = update_oddball(m, (uint8_t)i, &pending);
                if (status != HC_OK) return status;
                carrying_obj = carried_flag(m, (uint8_t)i) < HC_CTF_TEAMS;
            }
            if (carrying_obj) {
                /* Flag/Oddball carriers cannot fire guns or throw grenades,
                   but can perform melee bash attacks. Clear buffered weapon
                   inputs while update_weapons() is skipped. */
                status = set_actor_zoom(m, (uint8_t)i, 0, &pending);
                if (status != HC_OK) return status;
                m->actors[i].throw_frame = 0;
                for (unsigned w = 0; w < 2u; ++w) {
                    m->actors[i].weapons[w].charge_ticks = 0;
                    set_weapon_fire_buffer(&m->actors[i].weapons[w], 0);
                    set_weapon_melee_buffer(&m->actors[i].weapons[w], 0);
                }
                if (!in_passenger) {
                    HcMatchActor *carrier = &m->actors[i];
                    const HcMatchObjectiveMelee *bash = &m->config.rules->objective_melee[variant == HC_MODE_ODDBALL];
                    if ((objective_pressed & HC_ACTION_BIT(HC_MELEE)) && !carrier->melee_wait) {
                        const uint8_t wid = carrier->weapons[carrier->active_weapon].id;
                        carrier->melee_wait = bash->melee_ticks;
                        status = emit_event(&pending, HC_MATCH_MELEE, carrier->position,
                                            (uint8_t)i, HC_MATCH_NO_SLOT, wid);
                        if (status != HC_OK) return status;
                    }
                    status = update_melee(m, (uint8_t)i, bash, &pending);
                    if (status != HC_OK) return status;
                }
                continue;
            }
            if (!in_passenger && m->config.rules->pickup_radius) {
                status = update_weapon_pickups(m, (uint8_t)i, input, &pending);
                if (status != HC_OK) return status;
            }
            if (m->config.rules->pickup_radius || m->config.rules->grenade_physics) {
                status = update_grenades(m, (uint8_t)i, input, &pending);
                if (status != HC_OK) return status;
            }
            if (!in_passenger) {
                status = update_melee(m, (uint8_t)i, NULL, &pending);
                if (status != HC_OK) return status;
            }
            status = update_weapons(m, (uint8_t)i, input, &pending, advanced);
            if (status != HC_OK) return status;
        }
        status = update_projectiles(m, &pending, advanced, 0);
        if (status != HC_OK) return status;
        status = update_embedded_needles(m, &pending);
        if (status != HC_OK) return status;
        if (m->config.rules->grenade_physics && m->config.contact_materials) {
            status = update_thrown_grenades(m,&pending);
            if (status != HC_OK) return status;
        }
        if (variant == HC_MODE_CTF || variant == HC_MODE_ODDBALL) {
            status = update_dropped_objectives(m, variant, &pending);
            if (status != HC_OK) return status;
        } else if (variant == HC_MODE_KOTH) {
            update_koth(m);
        }
    }
#ifdef HC_MATCH_WARTHOGS
    hc_match_warthog_detach_dead(m);
#endif
    settle_result(m);
#ifndef __sh__
    if (events && pending.count > events->capacity) return HC_CAPACITY;
    *match = next;
    if (events) {
        if (pending.count) memcpy(events->items, pending_items, pending.count * sizeof(*pending_items));
        events->count = pending.count;
    }
#else
    if (events) events->count = pending.count;
#endif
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

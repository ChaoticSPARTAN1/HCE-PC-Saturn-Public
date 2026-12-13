#ifndef HC_SIM_H
#define HC_SIM_H
#include "hc/core.h"
#include "hc/input.h"
#include "hc/collision_materials.h"
#include "hc/map_bank.h"
#ifdef HC_MATCH_WARTHOGS
#include "hc/match_warthog.h"
#endif

enum { HC_MATCH_PROJECTILES = 96, HC_MATCH_EVENT_CAPACITY = 128, HC_MATCH_NO_SLOT = 255,
       HC_MATCH_GRENADE_SITES = 64, HC_MATCH_GRENADE_PROJECTILES = 32, HC_MATCH_MATERIAL_TYPES = 33,
       HC_MATCH_WEAPON_SITES = 112, HC_MATCH_DROPPED_WEAPONS = 8,
       HC_MATCH_EMBEDDED_NEEDLES = 32 };
typedef enum { HC_MATCH_IDLE, HC_MATCH_RUNNING, HC_MATCH_FINISHED } HcMatchPhase;
typedef enum { HC_MATCH_NO_END, HC_MATCH_SCORE, HC_MATCH_TIME, HC_MATCH_QUIT } HcMatchEnd;
typedef enum {
    HC_SKILL_EASY,
    HC_SKILL_NORMAL,
    HC_SKILL_HEROIC,
    HC_SKILL_LEGENDARY,
    HC_SKILL_COUNT
} HcBotSkill;
typedef enum { HC_WEAP_AMMO_MAGAZINE = 0, HC_WEAP_AMMO_BATTERY = 1 } HcWeaponAmmoKind;
typedef enum { HC_PICKUP_WEAPON, HC_PICKUP_HEALTH, HC_PICKUP_OVERSHIELD, HC_PICKUP_CAMO } HcMatchPickupKind;
typedef enum {
    HC_MODE_DEFAULT = 0,
    HC_MODE_SLAYER = 1,
    HC_MODE_TEAM_SLAYER = 2,
    HC_MODE_CTF = 3,
    HC_MODE_KOTH = 4,
    HC_MODE_ODDBALL = 5,
    HC_MODE_COUNT = 6
} HcMatchVariant;
typedef enum { HC_MATCH_FIRED, HC_MATCH_RELOAD, HC_MATCH_DRY, HC_MATCH_DAMAGED,
    HC_MATCH_DIED, HC_MATCH_SPAWNED, HC_MATCH_WEAPON_SELECTED, HC_MATCH_MELEE,
    HC_MATCH_DETONATED, HC_MATCH_TELEPORTED, HC_MATCH_GRENADE_PICKUP, HC_MATCH_WORLD_IMPACT,
    HC_MATCH_GRENADE_THROWN, HC_MATCH_GRENADE_CONTACT, HC_MATCH_GRENADE_STUCK, HC_MATCH_GRENADE_DETONATED,
    HC_MATCH_MISFIRE, HC_MATCH_WEAPON_OVERHEATED, HC_MATCH_WEAPON_RECOVERED,
    HC_MATCH_TELEPORT_BLOCKED, HC_MATCH_TELEFRAGGED, HC_MATCH_FLAG_TAKEN, HC_MATCH_FLAG_DROPPED,
    HC_MATCH_FLAG_RETURNED, HC_MATCH_FLAG_CAPTURED, HC_MATCH_NEEDLE_STUCK, HC_MATCH_NEEDLE_DETONATED,
    HC_MATCH_SUPERCOMBINE, HC_MATCH_ZOOM_CHANGED, HC_MATCH_WEAPON_PICKUP, HC_MATCH_WEAPON_DROPPED,
    HC_MATCH_POWERUP_PICKUP } HcMatchEventKind;

typedef struct {
    HcCollisionPoint position;
    uint32_t source_index;
    uint16_t yaw;
} HcMatchSpawn;

enum { HC_CTF_TEAMS = 2 };
typedef enum { HC_FLAG_AT_BASE, HC_FLAG_CARRIED, HC_FLAG_DROPPED } HcMatchFlagState;
typedef struct {
    HcCollisionPoint base, position;
    uint32_t dropped_at;
    uint8_t state, carrier, release_mask, falling;
} HcMatchFlag;

/* Largest primary hill in the 19 scenario tables has 34 markers. */
enum { HC_MATCH_HILL_LIMIT = 34 };
typedef struct {
    HcCollisionPoint ball, center;
    const HcCollisionPoint *vertices;
    int32_t low_z, high_z;
    uint8_t has_ball, count;
} HcMatchObjectives;

/* Source units Q16.16. Velocities and acceleration are per simulation tick.
   Angles are a full turn per 65536. Slope normal threshold is Q1.30. */
typedef struct {
    int32_t forward_speed[2], backward_speed[2], strafe_speed[2], acceleration[2];
    int32_t air_acceleration, gravity, jump_velocity, radius, height[2], eye_height[2];
    int32_t slope_normal, vitality, shields, shield_recharge;
    uint16_t turn_yaw, turn_pitch, shield_delay, crouch_ticks, swap_ticks;
} HcMatchBipedRules;

typedef struct { int32_t minimum, maximum, flesh_modifier, shield_modifier, base; } HcMatchDamage;

typedef struct {
    uint16_t melee_ticks, melee_key;
    HcMatchDamage melee_damage;
} HcMatchObjectiveMelee;

/* A converted trigger row. direct_ready requires a source-backed direct
   projectile without material response, detonation, battery or charge gates. */
typedef struct {
    uint16_t magazine, initial_ammo, reserve_maximum, rounds_per_shot, rounds_reloaded;
    uint16_t reload_ticks, chamber_ticks, pellets, spread_min, spread_max;
    uint32_t interval_q16;
    int32_t velocity, range, gravity, radius, damage_min, damage_max;
    int32_t flesh_modifier, shield_modifier;
    uint8_t direct_ready, semi_automatic, headshot;
    uint16_t melee_ticks, melee_key;
    HcMatchDamage melee_damage;
    int32_t terminal_speed, deceleration_q24, blast_inner, blast_outer, blast_core, blast_impulse, damage_base;
    uint8_t terminal_ready;
    uint8_t has_contrail;
    uint16_t rounds_between_tracers;
    uint32_t fire_rate_rise_q24, fire_rate_fall_q24;
    int32_t drag_start;
    uint16_t reload_enter_ticks, reload_exit_empty_ticks, reload_exit_full_ticks;
    uint8_t ammo_kind;
    uint32_t interval_min_q16, interval_max_q16;
    uint8_t zoom_levels;
    uint16_t zoom_min_q8, zoom_max_q8;
    uint16_t projectile_lifetime_ticks;
    uint8_t burn_ready, needle_ready, plasma_rifle_ready, fuel_rod_ready;
    uint32_t weapon_datum;
} HcMatchWeaponRules;

/* Fractions in Q8.24. Age is the fraction of battery spent.
   Cooling is per simulation tick. */
typedef struct {
    uint32_t overheat, recovery, cooling, age_cooling_penalty;
    uint32_t shot_heat, shot_age;
} HcMatchWeaponThermal;

typedef enum { HC_BOLT_NONE, HC_BOLT_PLASMA_TAP, HC_BOLT_PLASMA_CHARGED, HC_BOLT_COUNT } HcMatchBolt;

/* Q16.16 distance and speed, Q8.24 deceleration per tick, binary-turn guidance per tick. */
typedef struct {
    HcMatchDamage impact;
    int32_t speed, final_speed, range, drag_start, deceleration_q24, gravity, radius;
    uint16_t guidance_turn;
    uint8_t emp;
} HcMatchBoltRules;

typedef struct {
    uint32_t charged_heat, charged_age, misfire_start, misfire_chance;
    uint16_t charge_ticks, charged_ticks;
    uint16_t charge_fade_ticks;
} HcMatchPlasmaTrigger;

typedef struct {
    int32_t autoaim_range, magnetism_range, target_width, player_guidance;
    uint16_t autoaim_turn, magnetism_turn, deviation_turn;
} HcMatchPlasmaAim;
typedef HcMatchPlasmaAim HcMatchWeaponAim;

typedef struct { uint32_t equipment_datum; int32_t radius; uint8_t maximum, initial; } HcMatchGrenadeRules;
typedef struct { HcMatchDamage damage; int32_t inner, outer, core, impulse; } HcMatchBlast;

typedef struct {
    uint16_t fuse_ticks, supercombine_count, guidance_turn;
    HcMatchDamage attached_damage;
    HcMatchBlast supercombine_blast;
} HcMatchNeedleRules;

typedef struct {
    uint16_t stun_ticks;
    int32_t turn_scale_q16, move_scale_q16;
} HcMatchStunRules;

typedef struct {
    uint16_t duration_ticks, tick_interval;
    HcMatchDamage tick_damage;
    int32_t radius;
} HcMatchBurnRules;

typedef struct {
    uint16_t overshield_ticks, camo_ticks;
    int32_t overshield_amount, health_pack_amount;
    uint32_t health_datum, overshield_datum, camo_datum;
} HcMatchPowerupRules;

typedef struct {
    int32_t normal_keep, tangent_keep, angle_min, angle_max, speed_min, speed_max;
    uint16_t skip;
    uint8_t response, alternative, units_only;
} HcGrenadeMaterialRule;

typedef struct {
    HcMatchBlast blast;
    HcMatchDamage attached_damage;
    HcGrenadeMaterialRule materials[HC_MATCH_MATERIAL_TYPES];
    int32_t gravity;
    uint16_t arm_ticks, fuse_ticks;
    uint8_t timer_mode;
} HcGrenadeProjectileRule;

typedef struct {
    HcGrenadeProjectileRule projectiles[HC_GRENADES];
    int32_t velocity, origin[3];
    uint16_t release_frame, duration;
    uint8_t body_material, shield_material;
} HcGrenadePhysics;

typedef struct {
    HcMatchBipedRules biped;
    HcMatchWeaponRules weapons[HC_WEAPONS];
    uint16_t tick_hz, respawn_ticks, suicide_penalty_ticks;
    int32_t pickup_radius;
    HcMatchGrenadeRules grenades[HC_GRENADES];
    const HcGrenadePhysics *grenade_physics;
    const HcMatchWeaponThermal *weapon_thermal; /* HC_WEAPONS entries, optional. */
    const HcMatchBoltRules *plasma_bolts; /* HC_BOLT_COUNT entries, optional. */
    const HcMatchPlasmaTrigger *plasma_trigger;
    const HcMatchPlasmaAim *plasma_aim;
    const HcMatchWeaponAim *needler_aim;
    const HcMatchNeedleRules *needler;
    const HcMatchStunRules *plasma_stun;
    const HcMatchBurnRules *flamethrower_burn;
    const HcMatchPowerupRules *powerups;
    const HcMatchObjectiveMelee *objective_melee; /* Multiplayer flag and ball, in that order. */
} HcMatchRules;

typedef struct { HcCollisionPoint position; uint8_t available; } HcMatchPortalLanding;
enum { HC_SITE_FLAG_HAS_ALT = 1u, HC_SITE_FLAG_LEVITATE = 2u };
typedef struct {
    HcCollisionPoint position;
    uint32_t respawn_period;
    uint16_t source_index;
    uint8_t grenade, levitate;
} HcMatchGrenadeSite;
typedef struct {
    HcCollisionPoint position;
    uint32_t respawn_period;
    uint16_t source_index;
    uint8_t kind, weapon;
    uint8_t alt_kind, alt_weapon, alt_weight_q8, has_alt;
} HcMatchWeaponSite;

typedef struct {
    const HcMatchRules *rules;
    const HcMatchSpawn *spawns;
    size_t spawn_count;
    HcGameMode mode;
    HcMapTable source_spawns;
    const HcMapFlag *ctf_bases;
    const HcCollisionWireView *collision;
    HcSweepScratch *collision_scratch;
    HcRoster roster;
    uint32_t time_limit_ticks, seed;
    uint16_t score_limit;
    uint8_t weapon_primary, pistol_auto, suicide_penalty;
    int8_t weapon_secondary;
    /* Optional port-authored autonomous input for the HC_BOT slots. */
    uint8_t bots_enabled, bot_difficulty;
    const HcMapTeleporter *teleporters;
    size_t teleporter_count;
    /* Optional standing-capsule landings prepared before the match. */
    const HcMatchPortalLanding *teleporter_landings;
    HcMapTable ladders;
    uint8_t classic_ladders;
    const HcMatchGrenadeSite *grenade_sites;
    size_t grenade_site_count;
    const HcCollisionMaterials *contact_materials;
    uint16_t test_weapon_mask; /* Opt-in weapon cycle with resident presentation. */
    uint8_t plasma_preview; /* Diagnostic admission while presentation is pending. */
    uint8_t variant; /* Optional HcMatchVariant override; 0 inherits config.mode. */
    const HcMatchWeaponSite *weapon_sites;
    size_t weapon_site_count;
    HcCollisionPoint hill_position;
    int32_t hill_radius;
    int32_t min_walkable_z, void_kill_z;
    uint8_t has_min_walkable_z, has_void_kill_z, void_ledge_guard;
    const HcMatchObjectives *objectives;
} HcMatchConfig;

enum { HC_MATCH_SHIELD_HIT = 1, HC_MATCH_SHIELD_DEPLETED = 2, HC_MATCH_FLESH_HIT = 4 };
typedef enum {
    HC_RELOAD_NONE, HC_RELOAD_ENTER, HC_RELOAD_INSERT, HC_RELOAD_EXIT_EMPTY, HC_RELOAD_EXIT_FULL
} HcMatchReloadPhase;
typedef enum {
    HC_VEH_WEP_NONE = 0,
    HC_VEH_WEP_WARTHOG_CHAINGUN = 1,
    HC_VEH_WEP_ROCKET_WARTHOG = 2,
    HC_VEH_WEP_SCORPION_CANNON = 3,
    HC_VEH_WEP_SCORPION_COAX = 4,
    HC_VEH_WEP_GHOST_PLASMA = 5,
    HC_VEH_WEP_BANSHEE_PLASMA = 6,
    HC_VEH_WEP_BANSHEE_FUEL_ROD = 7,
    HC_VEH_WEP_SHADE_TURRET = 8,
    HC_VEH_WEP_COUNT = 8
} HcVehicleWeaponId;

typedef struct {
    HcMatchEventKind kind;
    HcCollisionPoint position;
    uint8_t actor, target, weapon, grenade, material, effect_variant, weapon_slot, damage_flags;
    /* World impact normal faces the approach side and is scaled by 32767. */
    int16_t impact_normal[3];
    uint8_t weapon_presented, team, pickup_kind, vehicle_weapon, reload_partial;
} HcMatchEvent;

typedef struct { HcMatchEvent *items; size_t capacity, count; } HcMatchEvents;
typedef struct {
    const HcActions *actors;
    const HcActions *transitions[HC_ACTORS];
    uint8_t transition_counts[HC_ACTORS];
} HcMatchInput;

typedef struct {
    uint32_t fire_wait, fire_rate_q24;
    uint32_t heat, age;
    uint16_t loaded, reserve, reload_wait, chamber_wait, non_tracer_rounds, charge_ticks;
    uint8_t id, overheated, overheat_variant, reload_phase, reload_started_empty;
} HcMatchWeapon;

typedef struct {
    HcCollisionPoint position, velocity;
    HcMatchWeapon weapons[2];
    uint32_t source_spawn, generation, respawn_at;
    int32_t vitality, shields;
    int16_t pitch;
    uint16_t yaw, deaths, score, shield_wait, stance, switch_wait;
    uint16_t melee_wait, airborne_ticks;
    uint16_t teleporter_lock, telefrag_ticks, telefrag_exit, ladder;
    int16_t ladder_exit_x, ladder_exit_y;
    uint8_t kind, alive, grounded, active_weapon, team;
    uint8_t grenades[HC_GRENADES], selected_grenade, throw_type;
    uint16_t throw_frame;
    uint8_t zoom_level;
    uint16_t stun_wait, burn_ticks, burn_interval_wait;
    uint8_t burn_attacker;
    uint32_t burn_attacker_generation;
    uint8_t embedded_needles;
    uint16_t overshield_ticks, camo_ticks, hill_ticks;
} HcMatchActor;

enum {
    HC_PROJ_OVERRIDE_NONE = 0,
    HC_PROJ_OVERRIDE_TANK_SHELL = 1,
    HC_PROJ_OVERRIDE_GUN_TURRET = 2,
    HC_PROJ_OVERRIDE_BANSHEE_ROD = 3
};

typedef struct {
    HcCollisionPoint position, velocity, trace_start;
    int32_t range_left;
    uint32_t owner_generation, guidance_generation;
    uint16_t lifetime_left;
    uint8_t deceleration_remainder, vehicle_weapon;
    /* On a committed tick, trace_segment spans trace_start to position.
       The last segment remains available on the tick a projectile retires. */
    uint8_t active, owner, weapon, tracer, trace_segment, bolt, guidance_slot, visual_kind;
} HcMatchProjectile;

typedef struct {
    HcCollisionPoint attachment;
    uint32_t owner_generation, target_generation;
    uint16_t fuse;
    uint8_t active, owner, target;
} HcMatchEmbeddedNeedle;

typedef struct {
    HcCollisionPoint position;
    uint32_t despawn_at;
    HcMatchWeapon weapon;
    uint8_t active;
    uint16_t fall_tick; /* Next gravity step from rest. Zero once settled. */
} HcMatchDroppedWeapon;

typedef enum { HC_GRENADE_FREE, HC_GRENADE_FLIGHT, HC_GRENADE_REST, HC_GRENADE_ATTACHED } HcGrenadeState;
typedef struct {
    HcCollisionPoint position, velocity, attachment;
    uint32_t owner_generation, target_generation;
    uint16_t age, fuse;
    uint8_t state, type, owner, target, fuse_started, ignore_actor, material;
} HcMatchGrenadeProjectile;

typedef struct {
    HcCollisionPoint checkpoint;
    uint32_t refresh_tick;
    uint16_t heading, waypoint, traversal;
    int16_t aim_yaw_offset, aim_pitch_offset;
    uint16_t reaction_wait, fire_cooldown, portal_cooldown;
    uint8_t enemy, patrol_step, stalled, traversal_kind;
    uint8_t burst_remaining, strafe_dir;
    uint16_t grenade_cooldown;
} HcMatchBot;

/* Caller owns the state and keeps immutable config inputs alive for a match.
   The visible fields are the read-only snapshot. Input and event storage must
   be disjoint from match state and scratch. Pause by withholding ticks. */
typedef struct HcMatch {
    HcMatchConfig config;
    HcMatchActor actors[HC_ACTORS];
    HcMatchProjectile projectiles[HC_MATCH_PROJECTILES];
    HcMatchGrenadeProjectile thrown[HC_MATCH_GRENADE_PROJECTILES];
    HcMatchEmbeddedNeedle needles[HC_MATCH_EMBEDDED_NEEDLES];
    HcMatchBot bots[HC_ACTORS];
    uint32_t grenade_available_at[HC_MATCH_GRENADE_SITES];
    uint32_t weapon_available_at[HC_MATCH_WEAPON_SITES];
    HcMatchDroppedWeapon dropped_weapons[HC_MATCH_DROPPED_WEAPONS];
    HcMatchFlag flags[HC_CTF_TEAMS];
    uint16_t team_score[HC_CTF_TEAMS];
    uint32_t tick, random;
    uint8_t weapon_site_alt[(HC_MATCH_WEAPON_SITES + 7) / 8];
    uint8_t teleport_notice_wait;
    uint8_t phase, end_reason, winner, winning_team;
#ifdef HC_MATCH_WARTHOGS
    uint8_t warthog_count;
    HcMatchWarthog warthogs[HC_MATCH_WARTHOG_LIMIT];
#endif
} HcMatch;

/* Resolve supported authored grenade sites. Only count is committed on success;
   the caller discards the destination on any failure. */
HcStatus hc_match_prepare_grenade_sites(const HcMapPickupTable *, const HcMatchRules *,
    HcMatchGrenadeSite *, size_t capacity, size_t *count);
HcStatus hc_match_prepare_grenade_sites_for_variant(const HcMapPickupTable *, const HcMatchRules *,
    HcMatchVariant variant, HcMatchGrenadeSite *, size_t capacity, size_t *count);
/* Resolve authored weapon and powerup pickup sites from map pickup tables. */
HcStatus hc_match_prepare_weapon_sites(const HcMapPickupTable *, const HcMatchRules *,
    HcMatchWeaponSite *, size_t capacity, size_t *count);
HcStatus hc_match_prepare_weapon_sites_for_variant(const HcMapPickupTable *, const HcMatchRules *,
    HcMatchVariant variant, HcMatchWeaponSite *, size_t capacity, size_t *count);
/* Snap non-levitating pickup sites down onto the collision floor. */
HcStatus hc_match_snap_pickups_to_floor(const HcCollisionWireView *collision,
    HcSweepScratch *scratch, HcMatchWeaponSite *weapons, size_t weapon_count,
    HcMatchGrenadeSite *grenades, size_t grenade_count);
/* Query the active permutation (primary or alternate) at a weapon/powerup site. */
void hc_match_weapon_site_current(const HcMatch *match, size_t index, uint8_t *kind, uint8_t *weapon);
HcStatus hc_match_read_objectives(const HcMapTable *, HcCollisionPoint [HC_MATCH_HILL_LIMIT], HcMatchObjectives *);
int hc_match_in_hill(const HcMatchConfig *, HcCollisionPoint);
HcStatus hc_match_begin(HcMatch *match, const HcMatchConfig *config);
HcStatus hc_match_tick(HcMatch *match, const HcActions actions[HC_ACTORS], HcMatchEvents *events);
HcStatus hc_match_tick_inputs(HcMatch *match, const HcMatchInput *input, HcMatchEvents *events);
HcStatus hc_match_end(HcMatch *match);
HcStatus hc_match_cycle_test_weapon(HcMatch *, uint8_t actor, HcMatchEvents *);
/* Nonzero when actor stands over a swappable ground or dropped weapon site. */
int hc_match_weapon_use(const HcMatch *match, uint8_t actor);
/* Camera origin uses the current source stance and keeps source coordinates. */
HcStatus hc_match_camera(const HcMatch *match, uint8_t actor, HcCollisionPoint *out);
/* Aim vector in the same source Q16.16 basis as the camera. */
HcStatus hc_match_view_direction(const HcMatch *, uint8_t actor, HcCollisionPoint *);
/* Active zoom magnification in Q8.8 (256 = 1x, 512 = 2x, 2560 = 10x). */
HcStatus hc_match_zoom_factor_q8(const HcMatch *match, uint8_t actor, uint16_t *out_q8);
#ifdef HC_MATCH_WARTHOGS
/* Motion reports impacts. The simulation applies normal death and objective rules. */
HcStatus hc_match_vehicle_motion_step(HcMatch *, unsigned, const HcActions *, HcVehicleStepResult *, bool *);
HcVehicleWeaponId hc_match_vehicle_weapon_id(const HcMatchWarthog *car, bool secondary);
const HcVehicleWeaponRules *hc_match_vehicle_weapon_rules(const HcMatch *match, uint8_t vehicle_weapon);
#endif

typedef struct { const HcActions *inputs; size_t input_count; uint64_t tick; HcHandle subject, target; HcWeaponId weapon; HcGrenadeId grenade; HcVehicleId vehicle; HcBuffer events; } HcSimRequest;
/* Unimplemented operations leave all caller outputs and runtime state unchanged. */
HcStatus hc_sim_start_match(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_fixed_tick(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_move_actor(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_update_health(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_damage(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_death_respawn(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_weapon_update(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_projectile_update(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_grenade_update(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_melee(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_equipment_update(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_vehicle_update(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_bot_navigate(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_bot_decide(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_score_match(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_snapshot(HcRuntime *, const HcSimRequest *);
HcStatus hc_sim_replay(HcRuntime *, const HcSimRequest *);
#endif

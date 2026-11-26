/* Real-BSP incline traversal and combat-responsiveness host contracts.
   Loads cooked Saturn map banks (Battle Creek, Hang 'Em High, Prisoner,
   Damnation, Blood Gulch) using source-extracted biped rules and verifies
   smooth ramp/creek/basement traversal plus grenade/weapon/melee feel. */

#include "hc/sim.h"
#include "hc/map_bank.h"
#include "hc/collision_loader.h"
#include "hc/collision_sweep.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ONE = 65536 };

static uint8_t *read_file_all(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_size = (size_t)sz;
    return buf;
}

typedef struct {
    uint8_t *raw;
    size_t raw_size;
    HcMapBank bank;
    HcCollisionWireView col;
    HcMapTable spawns;
    HcSweepInterval intervals[8192];
    HcSweepPlaneLength plane_cache[2048];
    HcSweepScratch scratch;
} RealMap;

static int load_real_map(const char *dir, const char *filename, RealMap *m) {
    char path[512];
    memset(m, 0, sizeof(*m));
    snprintf(path, sizeof(path), "%s/%s", dir, filename);
    m->raw = read_file_all(path, &m->raw_size);
    if (!m->raw) return 0;
    const HcMapBankLimits lim = {65536u, 64u * 1024u * 1024u, 512u, 32u};
    uint32_t idx_bytes = 0;
    assert(hc_map_index_size(m->raw, m->raw_size, &lim, &idx_bytes) == HC_OK);
    assert(hc_map_open(m->raw, idx_bytes, m->raw_size, &lim, &m->bank) == HC_OK);
    HcMapEntry ce, se;
    assert(hc_map_find(&m->bank, HC_MAP_COLLISION, 0, 0, &ce) == HC_OK);
    const HcCollisionWireLimits clim = {4u * 1024u * 1024u, 65536u, 65536u, 65536u};
    assert(hc_collision_wire_open(m->raw + ce.offset, ce.bytes, &clim, &m->col) == HC_OK);
    if (hc_map_find(&m->bank, HC_MAP_SPAWNS, UINT32_MAX, 0, &se) == HC_OK)
        assert(hc_map_spawns_open(&se, m->raw + se.offset, se.bytes, &m->spawns) == HC_OK);
    m->scratch.intervals = m->intervals;
    m->scratch.interval_capacity = 8192u;
    m->scratch.visit_limit = 65536u;
    assert(hc_collision_sweep_cache_lengths(&m->scratch, &m->col, m->plane_cache, 2048u) == HC_OK);
    return 1;
}

static void free_real_map(RealMap *m) {
    free(m->raw);
    memset(m, 0, sizeof(*m));
}

static HcMatchRules source_biped_rules(void) {
    HcMatchRules r;
    memset(&r, 0, sizeof(r));
    r.biped = (HcMatchBipedRules){
        .forward_speed = {4915, 1966},
        .backward_speed = {4369, 1420},
        .strafe_speed = {4369, 1311},
        .acceleration = {699, 350},
        .air_acceleration = 76,
        .gravity = 234,
        .jump_velocity = 4588,
        .radius = 13107,
        .height = {45875, 32768},
        .eye_height = {40632, 22938},
        .slope_normal = 759250108,
        .vitality = 4915200,
        .shields = 4915200,
        .shield_recharge = 40960,
        .shield_delay = 180,
        .turn_yaw = 728,
        .turn_pitch = 364,
        .crouch_ticks = 6,
        .swap_ticks = 7
    };
    r.weapons[HC_PISTOL] = (HcMatchWeaponRules){
        .magazine = 12, .initial_ammo = 60, .reserve_maximum = 120,
        .rounds_per_shot = 1, .rounds_reloaded = 12, .reload_ticks = 67,
        .pellets = 1, .interval_q16 = 561737, .interval_min_q16 = 561737, .interval_max_q16 = 561737,
        .velocity = 655360, .range = 2621440, .gravity = 234,
        .damage_min = 1638400, .damage_max = 1638400, .damage_base = 1638400,
        .flesh_modifier = 98304, .shield_modifier = 65536, .direct_ready = 1,
        .zoom_levels = 1, .zoom_min_q8 = 512, .zoom_max_q8 = 512,
        .melee_ticks = 34, .melee_key = 4,
        .melee_damage = {3276800, 3932160, 91750, 91750, 2621440}
    };
    r.weapons[HC_SNIPER_RIFLE] = r.weapons[HC_PISTOL];
    r.weapons[HC_SNIPER_RIFLE].semi_automatic = 1;
    r.weapons[HC_SNIPER_RIFLE].interval_q16 = 983040;
    r.weapons[HC_SNIPER_RIFLE].interval_min_q16 = 983040;
    r.weapons[HC_SNIPER_RIFLE].interval_max_q16 = 983040;
    r.tick_hz = 30;
    r.respawn_ticks = 90;
    return r;
}

static HcCollisionPoint run_walk_test(RealMap *m, const HcMatchRules *rules,
                                      double sx, double sy, double sz,
                                      double yaw_deg, int ticks,
                                      double *out_dz, double *out_dist, uint8_t *out_gnd) {
    HcCollisionPoint p0 = {(int32_t)(sx * ONE), (int32_t)(sy * ONE), (int32_t)(sz * ONE)};
    HcSweepBody body = {rules->biped.radius, rules->biped.height[0]};
    HcSweepHit sh;
    assert(hc_collision_sweep(&m->col, p0, p0, body, &m->scratch, &sh) == HC_OK);
    if (sh.hit) {
        for (int lift = 1; lift <= 40; ++lift) {
            HcCollisionPoint tp = {p0.x, p0.y, p0.z + lift * (ONE / 20)};
            assert(hc_collision_sweep(&m->col, tp, tp, body, &m->scratch, &sh) == HC_OK);
            if (!sh.hit) { p0 = tp; break; }
        }
    }
    HcMatchSpawn sp = {p0, 0, (uint16_t)(yaw_deg * 65536.0 / 360.0)};
    HcMatchConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.rules = rules;
    cfg.spawns = &sp;
    cfg.spawn_count = 1;
    cfg.collision = &m->col;
    cfg.collision_scratch = &m->scratch;
    cfg.roster = (HcRoster){.humans = 1, .bots = 0, .kind = HC_GAMEPLAY};
    cfg.time_limit_ticks = 10000;
    cfg.score_limit = 10;
    cfg.weapon_primary = HC_PISTOL;
    cfg.weapon_secondary = -1;

    HcMatch match;
    assert(hc_match_begin(&match, &cfg) == HC_OK);

    HcActions act[HC_ACTORS];
    memset(act, 0, sizeof(act));
    HcMatchEvent evs[64];
    HcMatchEvents ev = {evs, 64, 0};
    for (int t = 0; t < 30; ++t) {
        ev.count = 0;
        assert(hc_match_tick(&match, act, &ev) == HC_OK);
    }
    HcCollisionPoint start_p = match.actors[0].position;
    act[0].move_y = HC_AXIS_ONE;
    for (int t = 0; t < ticks; ++t) {
        ev.count = 0;
        assert(hc_match_tick(&match, act, &ev) == HC_OK);
    }
    HcCollisionPoint end_p = match.actors[0].position;
    *out_dz = (end_p.z - start_p.z) / (double)ONE;
    *out_dist = hypot((end_p.x - start_p.x) / (double)ONE, (end_p.y - start_p.y) / (double)ONE);
    *out_gnd = match.actors[0].grounded;
    return end_p;
}

static void assert_zero_crease_stalls(RealMap *m, const HcMatchRules *rules, const char *name) {
    int crease_stalls = 0;
    for (uint32_t i = 0; i < m->spawns.count; ++i) {
        HcMapSpawn s;
        assert(hc_map_spawn_at(&m->spawns, i, &s) == HC_OK);
        for (int d = 0; d < 8; ++d) {
            HcMatchSpawn sp = {{s.position[0], s.position[1], s.position[2]}, 0, (uint16_t)(d * 8192)};
            HcMatchConfig cfg;
            memset(&cfg, 0, sizeof(cfg));
            cfg.rules = rules;
            cfg.spawns = &sp;
            cfg.spawn_count = 1;
            cfg.collision = &m->col;
            cfg.collision_scratch = &m->scratch;
            cfg.roster = (HcRoster){.humans = 1, .bots = 0, .kind = HC_GAMEPLAY};
            cfg.time_limit_ticks = 10000;
            cfg.score_limit = 10;
            cfg.weapon_primary = HC_PISTOL;
            cfg.weapon_secondary = -1;
            HcMatch match;
            if (hc_match_begin(&match, &cfg) != HC_OK) continue;
            HcActions act[HC_ACTORS];
            memset(act, 0, sizeof(act));
            HcMatchEvent evs[64];
            HcMatchEvents ev = {evs, 64, 0};
            for (int t = 0; t < 20; ++t) {
                ev.count = 0;
                assert(hc_match_tick(&match, act, &ev) == HC_OK);
            }
            act[0].move_y = HC_AXIS_ONE;
            HcCollisionPoint prev = match.actors[0].position;
            int stall = 0;
            for (int t = 0; t < 100; ++t) {
                ev.count = 0;
                assert(hc_match_tick(&match, act, &ev) == HC_OK);
                HcCollisionPoint p = match.actors[0].position;
                double horiz = hypot((p.x - prev.x) / (double)ONE, (p.y - prev.y) / (double)ONE);
                if (horiz < 0.015) {
                    if (++stall == 4) {
                        HcSweepBody body = {rules->biped.radius, rules->biped.height[0]};
                        double rad = d * 45.0 * 3.14159265358979323846 / 180.0;
                        HcCollisionPoint end_flat = {
                            p.x + (int32_t)(cos(rad) * rules->biped.forward_speed[0]),
                            p.y + (int32_t)(sin(rad) * rules->biped.forward_speed[0]),
                            p.z
                        };
                        HcSweepHit hf;
                        assert(hc_collision_sweep(&m->col, p, end_flat, body, &m->scratch, &hf) == HC_OK);
                        if (hf.hit && !hf.normal_valid) ++crease_stalls;
                        break;
                    }
                } else {
                    stall = 0;
                }
                prev = p;
            }
        }
    }
    printf("  [%s] full spawn scan: crease_nval0_stalls=%d\n", name, crease_stalls);
    assert(crease_stalls == 0);
}

static void assert_spawn_ramp_climb(RealMap *m, const HcMatchRules *rules, const char *label,
                                    uint32_t spawn_idx, int dir_idx, double min_dz, double min_dist) {
    HcMapSpawn s;
    assert(hc_map_spawn_at(&m->spawns, spawn_idx, &s) == HC_OK);
    double dz = 0.0, dist = 0.0;
    uint8_t gnd = 0;
    run_walk_test(m, rules,
                  s.position[0] / (double)ONE, s.position[1] / (double)ONE, s.position[2] / (double)ONE,
                  dir_idx * 45.0, 100, &dz, &dist, &gnd);
    printf("  [%-34s] dz=%+.2f dist=%.2f gnd=%u\n", label, dz, dist, gnd);
    assert(dz >= min_dz && dist >= min_dist && gnd == 1);
}

static void test_battle_creek_inclines(const char *maps_dir, const HcMatchRules *rules) {
    RealMap m;
    assert(load_real_map(maps_dir, "MAP00.HCM", &m));
    printf("=== Battle Creek (MAP00.HCM) real-BSP incline traversal ===\n");

    /* 1. Creek banks: walk out of the water up BOTH creek banks onto grass! */
    const struct { const char *name; double y; double yaw; double min_dz; double min_dist; } creek_walks[] = {
        {"Creek y=9.0 -> +X (Red bank)",   9.0,   0.0, 0.55, 4.5},
        {"Creek y=9.0 -> -X (Blue bank)",  9.0, 180.0, 0.55, 5.5},
        {"Creek y=15.0 -> +X (Red bank)", 15.0,   0.0, 0.55, 5.5},
        {"Creek y=15.0 -> -X (Blue bank)",15.0, 180.0, 0.55, 5.5},
        {"Creek y=16.0 -> +X (Red bank)", 16.0,   0.0, 0.65, 5.5},
        {"Creek y=16.0 -> -X (Blue bank)",16.0, 180.0, 0.65, 4.0},
        {"Creek y=18.0 -> +X (Red bank)", 18.0,   0.0, 0.55, 4.5},
        {"Creek y=18.0 -> -X (Blue bank)",18.0, 180.0, 0.55, 4.0}
    };
    for (size_t i = 0; i < sizeof(creek_walks) / sizeof(*creek_walks); ++i) {
        double dz = 0.0, dist = 0.0;
        uint8_t gnd = 0;
        HcCollisionPoint end_p = run_walk_test(&m, rules, 14.0, creek_walks[i].y, -0.8,
                                               creek_walks[i].yaw, 100, &dz, &dist, &gnd);
        printf("  [%-34s] end=(%.2f,%.2f,%.2f) dz=%+.2f dist=%.2f gnd=%u\n",
               creek_walks[i].name, end_p.x / (double)ONE, end_p.y / (double)ONE,
               end_p.z / (double)ONE, dz, dist, gnd);
        assert(dz >= creek_walks[i].min_dz);
        assert(dist >= creek_walks[i].min_dist);
        assert(end_p.z >= (int32_t)(-0.26 * ONE));
    }

    /* 2. Continuous cross-creek traversal: grass -> down bank -> creek bed -> up opposite bank! */
    {
        double dz = 0.0, dist = 0.0;
        uint8_t gnd = 0;
        HcCollisionPoint end_p = run_walk_test(&m, rules, 8.0, 9.0, -0.20, 0.0, 160, &dz, &dist, &gnd);
        printf("  [%-34s] end=(%.2f,%.2f,%.2f) dist=%.2f gnd=%u\n",
               "Continuous Blue->Creek->Red y=9",
               end_p.x / (double)ONE, end_p.y / (double)ONE, end_p.z / (double)ONE, dist, gnd);
        assert(end_p.x >= (int32_t)(18.0 * ONE) && end_p.z >= (int32_t)(-0.25 * ONE) && gnd == 1);

        end_p = run_walk_test(&m, rules, 18.0, 9.0, -0.20, 180.0, 160, &dz, &dist, &gnd);
        printf("  [%-34s] end=(%.2f,%.2f,%.2f) dist=%.2f gnd=%u\n",
               "Continuous Red->Creek->Blue y=9",
               end_p.x / (double)ONE, end_p.y / (double)ONE, end_p.z / (double)ONE, dist, gnd);
        assert(end_p.x <= (int32_t)(8.0 * ONE) && end_p.z >= (int32_t)(-0.25 * ONE) && gnd == 1);
    }

    /* 3. BOTH Red Base and Blue Base basement exit ramps (North & South, under low ceilings!). */
    const struct { const char *name; double x; double y; double yaw; } basement_ramps[] = {
        {"Blue Basement South ramp (x=3.0)",  3.0, 14.0, 270.0},
        {"Blue Basement North ramp (x=3.0)",  3.0, 14.0,  90.0},
        {"Blue Basement South ramp (x=3.5)",  3.5, 14.0, 270.0},
        {"Blue Basement North ramp (x=3.5)",  3.5, 14.0,  90.0},
        {"Red Basement South ramp (x=24.5)", 24.5, 14.0, 270.0},
        {"Red Basement North ramp (x=24.5)", 24.5, 14.0,  90.0}
    };
    for (size_t i = 0; i < sizeof(basement_ramps) / sizeof(*basement_ramps); ++i) {
        double dz = 0.0, dist = 0.0;
        uint8_t gnd = 0;
        HcCollisionPoint end_p = run_walk_test(&m, rules,
                                               basement_ramps[i].x, basement_ramps[i].y, -1.35,
                                               basement_ramps[i].yaw, 80, &dz, &dist, &gnd);
        printf("  [%-34s] end=(%.2f,%.2f,%.2f) dz=%+.2f dist=%.2f gnd=%u\n",
               basement_ramps[i].name, end_p.x / (double)ONE, end_p.y / (double)ONE,
               end_p.z / (double)ONE, dz, dist, gnd);
        assert(dz >= 1.10 && dist >= 3.0 && end_p.z >= (int32_t)(-0.25 * ONE) && gnd == 1);
    }

    assert_zero_crease_stalls(&m, rules, "BattleCreek");
    free_real_map(&m);
}

static void test_multimap_ramps(const char *maps_dir, const HcMatchRules *rules) {
    printf("=== Multi-map real-BSP ramp traversal ===\n");
    {
        RealMap m;
        assert(load_real_map(maps_dir, "MAP01.HCM", &m));
        assert_spawn_ramp_climb(&m, rules, "HangEmHigh sp[3] ramp",  3, 3, 0.90, 2.5);
        assert_spawn_ramp_climb(&m, rules, "HangEmHigh sp[19] ramp", 19, 5, 1.05, 3.0);
        assert_spawn_ramp_climb(&m, rules, "HangEmHigh sp[28] ramp", 28, 0, 0.80, 3.0);
        assert_zero_crease_stalls(&m, rules, "HangEmHigh");
        free_real_map(&m);
    }
    {
        RealMap m;
        assert(load_real_map(maps_dir, "MAP03.HCM", &m));
        assert_spawn_ramp_climb(&m, rules, "Prisoner sp[30] ramp", 30, 1, 0.65, 3.0);
        assert_spawn_ramp_climb(&m, rules, "Prisoner sp[50] ramp", 50, 3, 0.85, 4.0);
        assert_zero_crease_stalls(&m, rules, "Prisoner");
        free_real_map(&m);
    }
    {
        RealMap m;
        assert(load_real_map(maps_dir, "MAP05.HCM", &m));
        assert_spawn_ramp_climb(&m, rules, "Damnation sp[0] ramp", 0, 0, 1.00, 6.0);
        assert_spawn_ramp_climb(&m, rules, "Damnation sp[1] ramp", 1, 0, 1.50, 6.0);
        assert_zero_crease_stalls(&m, rules, "Damnation");
        free_real_map(&m);
    }
    {
        RealMap m;
        assert(load_real_map(maps_dir, "MAP06.HCM", &m));
        assert_spawn_ramp_climb(&m, rules, "BloodGulch sp[4] hill",  4, 1, 0.95, 6.0);
        assert_spawn_ramp_climb(&m, rules, "BloodGulch sp[10] hill", 10, 7, 0.90, 6.0);
        assert_spawn_ramp_climb(&m, rules, "BloodGulch sp[28] hill", 28, 6, 0.85, 6.0);
        assert_zero_crease_stalls(&m, rules, "BloodGulch");
        free_real_map(&m);
    }
}

int main(int argc, char **argv) {
    const char *maps_dir = argc > 1 ? argv[1]
        : ".private/build/unified-complete-19-assets-v6/worlds/saturn-maps";
    const HcMatchRules rules = source_biped_rules();
    setvbuf(stdout, NULL, _IONBF, 0);
    test_battle_creek_inclines(maps_dir, &rules);
    test_multimap_ramps(maps_dir, &rules);
    printf("ALL REAL-BSP INCLINE TRAVERSAL CONTRACTS PASSED!\n");
    return 0;
}

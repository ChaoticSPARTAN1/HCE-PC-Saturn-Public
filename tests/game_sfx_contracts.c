#include "hc/game_sfx.h"
#include "hc/map_bank.h"
#include <assert.h>
#include <string.h>

enum { SECTOR = HC_GAME_SFX_SECTOR, ROW = 44 };
static void put32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)(value>>24);
    p[1] = (uint8_t)(value>>16);
    p[2] = (uint8_t)(value>>8);
    p[3] = (uint8_t)value;
}

static void checksum(uint8_t *index, const uint8_t *page) {
    put32(index+44,hc_map_crc32(page,3*ROW));
}

int main(void) {
    uint8_t index[SECTOR] = {0}, page[SECTOR] = {0};
    HcGameSfxIndex parsed;
    HcGameSfxMap map;
    HcGameSfxBinding binding;
    uint32_t first, count;
    const HcGameSfxEvent events[] = {HC_SFX_FIRE,HC_SFX_CHARGE_START,HC_SFX_CHARGE_LOOP};
    memcpy(index,"HCSF",4);
    put32(index+4,5);
    put32(index+8,SECTOR);
    put32(index+12,3*SECTOR);
    put32(index+16,HC_MAPS);
    put32(index+20,2*SECTOR);
    for (unsigned i = 0; i < HC_MAPS; ++i) put32(index+32+i*16,i ? 2*SECTOR : SECTOR);
    put32(index+36,3*ROW);
    put32(index+40,3);
    for (unsigned i = 0; i < 3; ++i) {
        uint8_t *row = page+i*ROW;
        put32(row,HC_PLASMA_PISTOL);
        put32(row+4,events[i]);
        put32(row+28,2*SECTOR);
        put32(row+32,34);
    }
    checksum(index,page);
    uint32_t crc = hc_map_crc32_update(UINT32_MAX,page,ROW);
    crc = hc_map_crc32_update(crc,page+ROW,2*ROW);
    assert(~crc == hc_map_crc32(page,3*ROW));
    assert(hc_game_sfx_index_open(index,sizeof(index),3*SECTOR,&parsed) == HC_OK);
    assert(hc_game_sfx_map_open(&parsed,0,page,sizeof(page),&map) == HC_OK);
    for (unsigned i = 0; i < 3; ++i) {
        assert(hc_game_sfx_range(&map,HC_PLASMA_PISTOL,events[i],&first,&count) == HC_OK);
        assert(first == i && count == 1);
        assert(hc_game_sfx_binding_at(&map,first,&binding) == HC_OK);
        assert(binding.weapon == HC_PLASMA_PISTOL && binding.event == (uint32_t)events[i]);
    }
    assert(hc_game_sfx_range(&map,HC_PISTOL,HC_SFX_CHARGE_LOOP,&first,&count) == HC_INVALID_ARGUMENT);
    put32(index+4,4);
    assert(hc_game_sfx_index_open(index,sizeof(index),3*SECTOR,&parsed) == HC_OK);
    assert(hc_game_sfx_map_open(&parsed,0,page,sizeof(page),&map) == HC_INTEGRITY);
    put32(page+ROW+4,HC_SFX_DRY);
    put32(page+2*ROW+4,HC_SFX_MISFIRE);
    checksum(index,page);
    assert(hc_game_sfx_index_open(index,sizeof(index),3*SECTOR,&parsed) == HC_OK);
    assert(hc_game_sfx_map_open(&parsed,0,page,sizeof(page),&map) == HC_OK);
    assert(hc_game_sfx_range(&map,HC_PLASMA_PISTOL,HC_SFX_DRY,&first,&count) == HC_OK && count == 1);
    assert(hc_game_sfx_range(&map,HC_PLASMA_PISTOL,HC_SFX_CHARGE_LOOP,&first,&count) == HC_OK && count == 0);
    put32(page+2*ROW+4,HC_SFX_OVERHEAT_RECOIL);
    checksum(index,page);
    put32(index+4,5);
    assert(hc_game_sfx_index_open(index,sizeof(index),3*SECTOR,&parsed) == HC_OK);
    assert(hc_game_sfx_map_open(&parsed,0,page,sizeof(page),&map) == HC_INTEGRITY);
    put32(index+4,6);
    assert(hc_game_sfx_index_open(index,sizeof(index),3*SECTOR,&parsed) == HC_OK);
    assert(hc_game_sfx_map_open(&parsed,0,page,sizeof(page),&map) == HC_OK);
    assert(hc_game_sfx_range(&map,HC_PLASMA_PISTOL,HC_SFX_OVERHEAT_RECOIL,&first,&count) == HC_OK);
    assert(first == 2 && count == 1);
    put32(page+2*ROW+40,1);
    checksum(index,page);
    assert(hc_game_sfx_map_open(&parsed,0,page,sizeof(page),&map) == HC_INTEGRITY);
    put32(page+2*ROW+40,0);
    put32(index+4,5);
    put32(page+2*ROW+4,HC_SFX_CHARGE_LOOP);
    put32(page+2*ROW,HC_ASSAULT_RIFLE);
    checksum(index,page);
    assert(hc_game_sfx_index_open(index,sizeof(index),3*SECTOR,&parsed) == HC_OK);
    assert(hc_game_sfx_map_open(&parsed,0,page,sizeof(page),&map) == HC_INTEGRITY);

    /* Verify streaming 7-tap binomial half-rate decimation bit-for-bit against
       reference full-buffer evaluation across lengths, polarities and chunking. */
    {
        static const uint32_t lengths[] = {1, 2, 3, 4, 5, 7, 8, 15, 16, 63, 64, 513, 1024, 2049};
        static const uint32_t chunks[] = {1, 2, 3, 7, 13, 1008, 1024, 2049};
        static uint8_t raw[2049 * 2];
        static uint8_t expected[1025 * 2];
        static uint8_t streamed[1025 * 2];
        HcGameSfxHalfRate st;
        uint32_t written = 0;

        assert(hc_game_sfx_half_rate_frames(0) == 0);
        assert(hc_game_sfx_half_rate_frames(1) == 1);
        assert(hc_game_sfx_half_rate_frames(2) == 1);
        assert(hc_game_sfx_half_rate_frames(3) == 2);
        assert(hc_game_sfx_half_rate_frames(38656) == 19328);
        assert(hc_game_sfx_half_rate_init(NULL, 8) == HC_INVALID_ARGUMENT);
        assert(hc_game_sfx_half_rate_init(&st, 0) == HC_INVALID_ARGUMENT);
        assert(hc_game_sfx_half_rate_init(&st, 4) == HC_OK);
        assert(hc_game_sfx_half_rate_finish(&st, streamed, 4, &written) == HC_NOT_READY);
        assert(hc_game_sfx_half_rate_step(&st, raw, 5, streamed, 4, &written) == HC_INTEGRITY);
        assert(hc_game_sfx_half_rate_step(&st, raw, 4, streamed, 0, &written) == HC_CAPACITY);

        for (unsigned li = 0; li < sizeof(lengths) / sizeof(*lengths); ++li) {
            uint32_t n = lengths[li];
            uint32_t out_n = hc_game_sfx_half_rate_frames(n);
            for (uint32_t i = 0; i < n; ++i) {
                int16_t s;
                if (i == 0) s = INT16_MIN;
                else if (i == 1) s = INT16_MAX;
                else if (i == 2) s = -1;
                else if (i == 3) s = 1;
                else s = (int16_t)(((int32_t)((i * 25173u + 13849u) & 0xffffu)) - 32768);
                uint16_t u = (uint16_t)s;
                raw[i * 2u] = (uint8_t)(u >> 8);
                raw[i * 2u + 1u] = (uint8_t)u;
            }
            for (uint32_t k = 0; k < out_n; ++k) {
                int32_t c = (int32_t)(k * 2u);
                static const int32_t w[7] = {1, 6, 15, 20, 15, 6, 1};
                int32_t acc = 0;
                for (int32_t t = -3; t <= 3; ++t) {
                    int32_t idx = c + t;
                    if (idx < 0) idx = 0;
                    if (idx >= (int32_t)n) idx = (int32_t)n - 1;
                    uint16_t u = (uint16_t)((uint16_t)raw[idx * 2] << 8 | raw[idx * 2 + 1]);
                    int16_t s = u <= INT16_MAX ? (int16_t)u : (int16_t)(-1 - (int32_t)(UINT16_MAX - u));
                    acc += w[t + 3] * (int32_t)s;
                }
                int32_t num = acc + 32;
                int32_t q = num >= 0 ? num / 64 : -((-num + 63) / 64);
                uint16_t u = (uint16_t)(int16_t)q;
                expected[k * 2u] = (uint8_t)(u >> 8);
                expected[k * 2u + 1u] = (uint8_t)u;
            }
            for (unsigned ci = 0; ci < sizeof(chunks) / sizeof(*chunks); ++ci) {
                uint32_t step = chunks[ci], fed = 0, got = 0;
                memset(streamed, 0xaa, sizeof(streamed));
                assert(hc_game_sfx_half_rate_init(&st, n) == HC_OK);
                while (fed < n) {
                    uint32_t take = n - fed < step ? n - fed : step;
                    assert(hc_game_sfx_half_rate_step(&st, raw + fed * 2u, take,
                                                      streamed + got * 2u, out_n - got, &written) == HC_OK);
                    fed += take;
                    got += written;
                }
                assert(hc_game_sfx_half_rate_finish(&st, streamed + got * 2u, out_n - got, &written) == HC_OK);
                got += written;
                assert(got == out_n);
                assert(memcmp(streamed, expected, out_n * 2u) == 0);
            }
        }
    }

    /* Verify deterministic SCSP arena budget planning against exact source clip
       footprints for Plasma Pistol, Shotgun+AR+Pistol, Rocket sharing, and mixed
       multi-weapon loadouts inside the 418,816 B packed gameplay SCSP range. */
    {
        typedef struct {
            uint32_t subj, ev, trig, part, perm, off, bytes;
        } RowDef;
        /* Exact MATCHSFX.HCA clip lengths (32-byte header + PCM) and shared offsets. */
        static const RowDef defs[] = {
            /* Pistol fire (2 parts, shares eject with AR) */
            {HC_PISTOL, HC_SFX_FIRE, 0, 0, 0, 10 * SECTOR, 58912},
            {HC_PISTOL, HC_SFX_FIRE, 0, 1, 0, 40 * SECTOR, 17696},
            /* Assault Rifle fire (2 parts, shares eject with Pistol) */
            {HC_ASSAULT_RIFLE, HC_SFX_FIRE, 0, 64, 0, 50 * SECTOR, 31008},
            {HC_ASSAULT_RIFLE, HC_SFX_FIRE, 0, 65, 0, 40 * SECTOR, 17696},
            /* Sniper fire (already 11,025 Hz in MATCHSFX.HCA) */
            {HC_SNIPER_RIFLE, HC_SFX_FIRE, 0, 0, 0, 70 * SECTOR, 67872},
            /* Rocket fire + detonate (perm 1 is shortest & matches Frag detonate) */
            {HC_ROCKET_LAUNCHER, HC_SFX_FIRE, 0, 0, 0, 110 * SECTOR, 93728},
            {HC_ROCKET_LAUNCHER, HC_SFX_DETONATE, 0, 1, 0, 130 * SECTOR, 61600},
            {HC_ROCKET_LAUNCHER, HC_SFX_DETONATE, 0, 1, 1, 170 * SECTOR, 61088},
            /* Shotgun: real blast fire + 6 extra cues (reload_empty has shorter perm 2) */
            {HC_SHOTGUN, HC_SFX_FIRE, 0, 0, 0, 280 * SECTOR, 72608},
            {HC_SHOTGUN, HC_SFX_DRY, 0, 0, 0, 210 * SECTOR, 6432},
            {HC_SHOTGUN, HC_SFX_RELOAD_EMPTY, 0, 0, 0, 220 * SECTOR, 20512},
            {HC_SHOTGUN, HC_SFX_RELOAD_EMPTY, 0, 0, 2, 235 * SECTOR, 15776},
            {HC_SHOTGUN, HC_SFX_MELEE, 0, 0, 0, 250 * SECTOR, 46752},
            {HC_SHOTGUN, HC_SFX_RELOAD_ENTER, 0, 0, 0, 300 * SECTOR, 23968},
            {HC_SHOTGUN, HC_SFX_RELOAD_EXIT_EMPTY, 0, 0, 0, 320 * SECTOR, 63648},
            {HC_SHOTGUN, HC_SFX_RELOAD_EXIT_FULL, 0, 0, 0, 360 * SECTOR, 32160},
            /* Plasma Pistol: fire(tr=0), charged(tr=1), dry/misfire shared, charge+thermal */
            {HC_PLASMA_PISTOL, HC_SFX_FIRE, 0, 0, 0, 380 * SECTOR, 34208},
            {HC_PLASMA_PISTOL, HC_SFX_FIRE, 1, 0, 0, 400 * SECTOR, 46752},
            {HC_PLASMA_PISTOL, HC_SFX_DRY, 0, 0, 0, 430 * SECTOR, 41888},
            {HC_PLASMA_PISTOL, HC_SFX_MISFIRE, 0, 0, 0, 430 * SECTOR, 41888},
            {HC_PLASMA_PISTOL, HC_SFX_CHARGE_START, 0, 0, 0, 460 * SECTOR, 77344},
            {HC_PLASMA_PISTOL, HC_SFX_CHARGE_LOOP, 0, 0, 0, 500 * SECTOR, 114592},
            {HC_PLASMA_PISTOL, HC_SFX_OVERHEAT_EXIT, 0, 0, 0, 560 * SECTOR, 32672},
            {HC_PLASMA_PISTOL, HC_SFX_OVERHEAT_RECOIL, 0, 0, 0, 580 * SECTOR, 53792},
            /* Grenades: Frag & Plasma share throw; Frag det shares Rocket det */
            {HC_SFX_GRENADE_BASE + HC_FRAG, HC_SFX_GRENADE_THROW, 0, 0, 0, 620 * SECTOR, 23584},
            {HC_SFX_GRENADE_BASE + HC_FRAG, HC_SFX_GRENADE_DETONATE, 0, 0, 0, 170 * SECTOR, 61088},
            {HC_SFX_GRENADE_BASE + HC_PLASMA_GRENADE, HC_SFX_GRENADE_THROW, 0, 0, 0, 620 * SECTOR, 23584},
            {HC_SFX_GRENADE_BASE + HC_PLASMA_GRENADE, HC_SFX_GRENADE_DETONATE, 0, 0, 0, 640 * SECTOR, 71456}
        };
        enum { NDEFS = (unsigned)(sizeof(defs) / sizeof(*defs)), PACKED_GAME_BYTES = 0x67400 - 0x1000 };
        uint8_t idx[SECTOR] = {0}, pg[SECTOR] = {0};
        HcGameSfxIndex p_idx;
        HcGameSfxMap p_map;
        HcGameSfxArenaPlan plan, plan2;

        memcpy(idx, "HCSF", 4);
        put32(idx + 4, 7);
        put32(idx + 8, SECTOR);
        put32(idx + 12, 700 * SECTOR);
        put32(idx + 16, HC_MAPS);
        put32(idx + 20, 2 * SECTOR);
        for (unsigned i = 0; i < HC_MAPS; ++i) put32(idx + 32 + i * 16, i ? 2 * SECTOR : SECTOR);
        put32(idx + 36, NDEFS * ROW);
        put32(idx + 40, NDEFS);
        for (unsigned i = 0; i < NDEFS; ++i) {
            uint8_t *r = pg + i * ROW;
            put32(r, defs[i].subj);
            put32(r + 4, defs[i].ev);
            put32(r + 8, defs[i].trig);
            put32(r + 16, defs[i].part);
            put32(r + 24, defs[i].perm);
            put32(r + 28, defs[i].off);
            put32(r + 32, defs[i].bytes);
        }
        put32(idx + 44, hc_map_crc32(pg, NDEFS * ROW));
        assert(hc_game_sfx_index_open(idx, sizeof(idx), 700 * SECTOR, &p_idx) == HC_OK);
        assert(hc_game_sfx_map_open(&p_idx, 0, pg, sizeof(pg), &p_map) == HC_OK);

        /* 1. Plasma Pistol + Charge/Thermal + Required Grenades: fits packed SCSP with 0 B Work RAM */
        assert(hc_game_sfx_plan_arena(&p_map, (uint16_t)(1u << HC_PLASMA_PISTOL), 1,
                                      PACKED_GAME_BYTES - 139136u - 156032u, &plan) == HC_OK);
        assert(plan.weapon_tier == HC_GAME_SFX_TIER_FULL);
        assert(plan.weapon_bytes_full == 122752u);
        assert(plan.weapon_bytes_selected == 122752u);
        assert(plan.charge_bytes_full == 278272u);
        assert(plan.charge_bytes_half == 139136u);
        assert(plan.grenade_required_bytes == 156032u);
        assert(plan.weapon_bytes_selected + plan.charge_bytes_half + plan.grenade_required_bytes == 417920u);
        assert(417920u <= PACKED_GAME_BYTES);

        /* Repeat-plan determinism */
        assert(hc_game_sfx_plan_arena(&p_map, (uint16_t)(1u << HC_PLASMA_PISTOL), 1,
                                      PACKED_GAME_BYTES - 139136u - 156032u, &plan2) == HC_OK);
        assert(memcmp(&plan, &plan2, sizeof(plan)) == 0);

        /* 2. Shotgun + AR + Pistol + Required Grenades: uses full Shotgun blast (72,608 B) */
        assert(hc_game_sfx_plan_arena(&p_map, (uint16_t)((1u << HC_SHOTGUN) | (1u << HC_ASSAULT_RIFLE) | (1u << HC_PISTOL)),
                                      0, PACKED_GAME_BYTES - 156032u, &plan) == HC_OK);
        assert(plan.weapon_bytes_full == 368640u);
        assert(plan.weapon_bytes_aux_half == 274368u);
        assert(plan.weapon_tier == HC_GAME_SFX_TIER_ALL_HALF);
        assert(plan.weapon_bytes_selected == 184320u);
        assert(plan.weapon_bytes_selected + plan.grenade_required_bytes == 340352u);
        assert(340352u <= PACKED_GAME_BYTES);

        /* 3. Rocket + AR + Pistol: Rocket blast (93,728 B) + Rocket detonate shares Frag detonate */
        assert(hc_game_sfx_plan_arena(&p_map, (uint16_t)((1u << HC_ROCKET_LAUNCHER) | (1u << HC_ASSAULT_RIFLE) | (1u << HC_PISTOL)),
                                      0, PACKED_GAME_BYTES - 94976u, &plan) == HC_OK);
        assert(plan.weapon_tier == HC_GAME_SFX_TIER_FULL);
        assert(plan.weapon_bytes_selected == 262272u);
        assert(plan.grenade_required_bytes == 156032u);
        assert(plan.grenade_required_shared_bytes == 94976u);
        assert(plan.weapon_bytes_selected + plan.grenade_required_shared_bytes == 357248u);

        /* 4. Mixed Plasma Pistol + AR + Pistol + Charge/Thermal + Grenades */
        assert(hc_game_sfx_plan_arena(&p_map, (uint16_t)((1u << HC_PLASMA_PISTOL) | (1u << HC_ASSAULT_RIFLE) | (1u << HC_PISTOL)),
                                      1, PACKED_GAME_BYTES - 139136u - 156032u, &plan) == HC_OK);
        assert(plan.weapon_tier == HC_GAME_SFX_TIER_ALL_HALF);
        assert(plan.weapon_bytes_selected == 115136u);
        assert(plan.weapon_bytes_selected + plan.charge_bytes_half + plan.grenade_required_bytes == 410304u);
        assert(410304u <= PACKED_GAME_BYTES);

        /* 5. All 6 Phase-1 weapons: Sniper stays fixed at 67,840 B (not double-halved) */
        assert(hc_game_sfx_plan_arena(&p_map,
                                      (uint16_t)((1u << HC_PISTOL) | (1u << HC_ASSAULT_RIFLE) | (1u << HC_SNIPER_RIFLE) |
                                                 (1u << HC_ROCKET_LAUNCHER) | (1u << HC_SHOTGUN) | (1u << HC_PLASMA_PISTOL)),
                                      0, PACKED_GAME_BYTES - 47488u, &plan) == HC_OK);
        assert(plan.weapon_tier == HC_GAME_SFX_TIER_ALL_HALF);
        assert(plan.weapon_bytes_all_half == 390912u);
        assert(plan.grenade_required_half_bytes == 47488u);
        assert(plan.weapon_bytes_selected == 390912u);
    }

    /* Verify HCSF v8 Needler supercombine and per-map vehicle weapon/engine bindings
       and fail-closed version gating (rejected on v7, accepted on v8). */
    {
        typedef struct { uint32_t subj, ev, off, bytes; } V8Def;
        static const V8Def v8defs[] = {
            {HC_NEEDLER, HC_SFX_SUPERCOMBINE, 10 * SECTOR, 43296},
            {HC_FLAMETHROWER, HC_SFX_FIRE, 40 * SECTOR, 44132},
            {HC_SFX_VEHICLE, HC_SFX_VEH_CHAINGUN_FIRE, 70 * SECTOR, 22176},
            {HC_SFX_VEHICLE, HC_SFX_VEH_SCORPION_RUMBLE, 90 * SECTOR, 19872},
            {HC_SFX_VEHICLE, HC_SFX_VEH_SCORPION_ENGINE, 110 * SECTOR, 31904},
            {HC_SFX_VEHICLE, HC_SFX_VEH_WARTHOG_ENGINE, 140 * SECTOR, 64544},
            {HC_SFX_VEHICLE, HC_SFX_VEH_GHOST_ENGINE, 180 * SECTOR, 120992},
            {HC_SFX_VEHICLE, HC_SFX_VEH_BANSHEE_ENGINE, 250 * SECTOR, 77728},
            {HC_SFX_VEHICLE, HC_SFX_VEH_TURRET_LOOP, 300 * SECTOR, 57888},
        };
        enum { NV8 = (unsigned)(sizeof(v8defs) / sizeof(*v8defs)) };
        uint8_t v8idx[SECTOR] = {0}, v8pg[SECTOR] = {0};
        HcGameSfxIndex v8parsed;
        HcGameSfxMap v8map;
        memcpy(v8idx, "HCSF", 4);
        put32(v8idx + 4, 8);
        put32(v8idx + 8, SECTOR);
        put32(v8idx + 12, 400 * SECTOR);
        put32(v8idx + 16, HC_MAPS);
        put32(v8idx + 20, 2 * SECTOR);
        for (unsigned i = 0; i < HC_MAPS; ++i) put32(v8idx + 32 + i * 16, i ? 2 * SECTOR : SECTOR);
        put32(v8idx + 36, NV8 * ROW);
        put32(v8idx + 40, NV8);
        for (unsigned i = 0; i < NV8; ++i) {
            uint8_t *r = v8pg + i * ROW;
            put32(r, v8defs[i].subj);
            put32(r + 4, v8defs[i].ev);
            put32(r + 28, v8defs[i].off);
            put32(r + 32, v8defs[i].bytes);
        }
        put32(v8idx + 44, hc_map_crc32(v8pg, NV8 * ROW));
        assert(hc_game_sfx_index_open(v8idx, sizeof(v8idx), 400 * SECTOR, &v8parsed) == HC_OK);
        assert(hc_game_sfx_map_open(&v8parsed, 0, v8pg, sizeof(v8pg), &v8map) == HC_OK);
        for (unsigned i = 0; i < NV8; ++i) {
            assert(hc_game_sfx_range(&v8map, v8defs[i].subj, (HcGameSfxEvent)v8defs[i].ev, &first, &count) == HC_OK);
            assert(first == i && count == 1);
        }
        /* Reject v8 rows when index header claims v7. */
        put32(v8idx + 4, 7);
        assert(hc_game_sfx_index_open(v8idx, sizeof(v8idx), 400 * SECTOR, &v8parsed) == HC_OK);
        assert(hc_game_sfx_map_open(&v8parsed, 0, v8pg, sizeof(v8pg), &v8map) == HC_INTEGRITY);
        /* Reject invalid vehicle event on a handheld weapon subject. */
        assert(hc_game_sfx_range(&v8map, HC_PISTOL, HC_SFX_VEH_CHAINGUN_FIRE, &first, &count) == HC_INVALID_ARGUMENT);
        assert(hc_game_sfx_range(&v8map, HC_SFX_VEHICLE, HC_SFX_FIRE, &first, &count) == HC_INVALID_ARGUMENT);
    }
    return 0;
}

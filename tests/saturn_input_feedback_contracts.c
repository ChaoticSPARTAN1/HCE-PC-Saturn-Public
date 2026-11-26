#ifndef JO_COMPILE_WITH_AUDIO_SUPPORT
#define JO_COMPILE_WITH_AUDIO_SUPPORT
#endif
#include "game_runtime.h"
#include "hc/map_bank.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { ONE = 65536 };

uint8_t hc_host_scsp_ram[512u * 1024u];

static bool mock_playing[JO_SOUND_MAX_CHANNEL];
static unsigned mock_play_calls[JO_SOUND_MAX_CHANNEL];
static uint32_t mock_last_resident[JO_SOUND_MAX_CHANNEL];
static unsigned mock_total_plays;

static void mock_audio_reset(void) {
    memset(mock_playing, 0, sizeof(mock_playing));
    memset(mock_play_calls, 0, sizeof(mock_play_calls));
    memset(mock_last_resident, 0, sizeof(mock_last_resident));
    mock_total_plays = 0;
}

bool jo_audio_is_channel_playing(unsigned char channel) {
    return channel < JO_SOUND_MAX_CHANNEL ? mock_playing[channel] : false;
}

void jo_audio_stop_channel(unsigned char channel) {
    if (channel < JO_SOUND_MAX_CHANNEL) mock_playing[channel] = false;
}

void jo_audio_play_sound_on_channel(jo_sound *sound, unsigned char channel) {
    assert(sound && channel < JO_SOUND_MAX_CHANNEL);
    mock_playing[channel] = true;
    ++mock_play_calls[channel];
    mock_last_resident[channel] = sound->resident;
    sound->current_playing_channel = channel;
    ++mock_total_plays;
}

void jo_audio_play_sound_loop_on_channel(jo_sound *sound, unsigned char channel) {
    jo_audio_play_sound_on_channel(sound, channel);
}

void jo_audio_set_channel_sample_rate(unsigned char channel, unsigned short sample_rate) {
    (void)channel;
    (void)sample_rate;
}

void jo_audio_set_channel_volume(unsigned char channel, unsigned char volume) {
    (void)channel;
    (void)volume;
}

HcStatus hc_saturn_disc_open(HcSaturnDiscFile *file, const char *root_name) {
    (void)file;
    (void)root_name;
    return HC_NOT_IMPLEMENTED;
}

HcStatus hc_saturn_disc_read(void *file, uint32_t offset, uint32_t bytes, HcBuffer *buffer) {
    (void)file;
    (void)offset;
    (void)bytes;
    (void)buffer;
    return HC_NOT_IMPLEMENTED;
}

void hc_saturn_disc_close(HcSaturnDiscFile *file) {
    if (file) memset(file, 0, sizeof(*file));
}

static void put_u32(uint8_t *dst, uint32_t value) {
    dst[0] = (uint8_t)(value >> 24);
    dst[1] = (uint8_t)(value >> 16);
    dst[2] = (uint8_t)(value >> 8);
    dst[3] = (uint8_t)value;
}

static void build_collision(uint8_t data[140], HcCollisionWireView *view) {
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

static void build_contact_materials(HcCollisionMaterials *view) {
    static const uint8_t dummy_proj[3] = {0, 0, 0};
    memset(view, 0, sizeof(*view));
    view->projections = dummy_proj;
    view->plane_count = 3u;
    view->leaf_count = 1u;
}

static HcGrenadePhysics test_grenade_physics = {
    .velocity = ONE / 2,
    .origin = {0, 0, 0},
    .release_frame = 8,
    .duration = 24,
    .body_material = 0,
    .shield_material = 0
};

static HcMatchRules build_rules(void) {
    HcMatchRules rules = {0};
    rules.biped = (HcMatchBipedRules){
        .forward_speed = {ONE / 8, ONE / 16}, .backward_speed = {ONE / 8, ONE / 16},
        .strafe_speed = {ONE / 8, ONE / 16}, .acceleration = {ONE / 8, ONE / 16},
        .air_acceleration = ONE / 16, .gravity = ONE / 64, .jump_velocity = ONE / 8,
        .radius = ONE / 5, .height = {3 * ONE / 4, ONE / 2}, .eye_height = {3 * ONE / 5, ONE / 3},
        .slope_normal = 1 << 29, .vitality = 100 * ONE, .shields = 25 * ONE,
        .shield_recharge = ONE, .turn_yaw = 1024, .turn_pitch = 1024, .shield_delay = 30,
        .crouch_ticks = 3, .swap_ticks = 2
    };
    for (unsigned w = 0; w < HC_WEAPONS; ++w) {
        rules.weapons[w] = (HcMatchWeaponRules){
            .magazine = 32, .initial_ammo = 128, .reserve_maximum = 256, .rounds_per_shot = 1,
            .rounds_reloaded = 32, .reload_ticks = 15, .pellets = 1, .interval_q16 = 2 * ONE,
            .velocity = ONE, .range = 10 * ONE, .damage_min = 10 * ONE, .damage_max = 10 * ONE,
            .flesh_modifier = ONE, .shield_modifier = ONE,
            .melee_ticks = 18, .melee_key = 5, .direct_ready = 1
        };
    }
    rules.grenades[HC_FRAG] = (HcMatchGrenadeRules){
        .equipment_datum = 1u, .radius = 2 * ONE, .maximum = 4, .initial = 2
    };
    rules.grenades[HC_PLASMA_GRENADE] = (HcMatchGrenadeRules){
        .equipment_datum = 2u, .radius = 2 * ONE, .maximum = 4, .initial = 2
    };
    rules.grenade_physics = &test_grenade_physics;
    rules.tick_hz = 30;
    rules.respawn_ticks = 3;
    return rules;
}

static bool has_event(const HcMatchEvents *events, HcMatchEventKind kind) {
    for (size_t i = 0; i < events->count; ++i)
        if (events->items[i].kind == kind) return true;
    return false;
}

static void test_zero_extra_tick_input_latency(void) {
    static HcSaturnGame game;
    static HcMatchRules rules[HC_MAPS];
    static HcSweepInterval intervals[256];
    static HcMatchEvent ev_storage[HC_MATCH_EVENT_CAPACITY];
    HcSweepScratch scratch = {.intervals = intervals, .interval_capacity = 256, .visit_limit = 32768};
    uint8_t col_data[140];
    HcMatchSpawn spawns[2] = {
        {.position = {ONE, ONE, ONE}, .yaw = 0},
        {.position = {2 * ONE, ONE, ONE}, .yaw = 32768}
    };
    HcSaturnRuntimeMap map = {0};
    HcProfile profiles[HC_HUMANS] = {0};
    const HcCalibrationPolicy policy = {12, 3, 3600, 6, 2, 2, 24, 32, 512, 28, 52};
    const HcUseIntent intents[HC_HUMANS] = {HC_INTENT_RELOAD, HC_INTENT_RELOAD};
    HcGameMenuBatch menu;
    HcMatchEvents events = {ev_storage, HC_MATCH_EVENT_CAPACITY, 0};
    HcCapturedPads pads = {0};
    HcSessionAction launch;

    build_collision(col_data, &map.collision);
    build_contact_materials(&map.contact_materials);
    map.spawns = spawns;
    map.spawn_count = 2;
    map.bank.map_index = 0;
    for (unsigned m = 0; m < HC_MAPS; ++m) rules[m] = build_rules();
    for (unsigned p = 0; p < HC_HUMANS; ++p) {
        memcpy(profiles[p].name, "PLAYER", 7);
        assert(hc_input_make_profile(HC_PRESET_3D_PRECISION, &profiles[p].controls) == HC_OK);
    }

    assert(hc_saturn_game_init(&game, profiles, 0, &policy) == HC_OK);
    assert(hc_menu_open(&game.session.menu, HC_QUICK_BATTLE) == HC_OK);
    game.session.menu.options.roster = (HcRoster){1, 0, HC_GAMEPLAY};
    game.session.menu.options.gun1 = HC_ASSAULT_RIFLE;
    game.session.menu.options.gun2 = HC_PISTOL;
    assert(hc_session_action(&game.session, 0, HC_MENU_START, &launch) == HC_OK);
    assert(launch.command == HC_SESSION_LOAD);
    assert(hc_saturn_game_load(&game, &map, rules, &scratch, game.session.launch.generation, 1, 0) == HC_OK);
    assert(game.session.phase == HC_SESSION_PLAYING);

    pads.flags = HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    pads.pads[0] = (HcPadSample){.family = HC_PAD_NIGHTS, .mode = HC_PAD_ANALOG,
                                 .physical_port = 0, .stick_x = 128, .stick_y = 128};
    pads.pads[1] = (HcPadSample){.family = HC_PAD_REGULAR, .mode = HC_PAD_DIGITAL, .physical_port = 1};

    uint64_t now = 0;
    /* Frame 1: device switch boundary; Frame 2: neutral arming -> clock unpaused at t=0. */
    for (unsigned i = 0; i < 2; ++i) {
        now += 16667;
        ++pads.sequence;
        pads.pads[0].sequence = pads.pads[1].sequence = pads.sequence;
        assert(hc_saturn_game_observe(&game, &pads, now, intents, &menu, &events) == HC_OK);
    }
    /* One quiet tick so gameplay clock is cleanly running. */
    now += 16667;
    ++pads.sequence;
    pads.pads[0].sequence = pads.pads[1].sequence = pads.sequence;
    assert(hc_saturn_game_observe(&game, &pads, now, intents, &menu, &events) == HC_OK);
    assert(game.match.tick == 1u);

    /* 1. Hair-trigger analog R pull (44) on the exact tick VBlank fires on THAT VERY CALL! */
    now += 16667; /* odd VBlank */
    ++pads.sequence;
    pads.pads[0].sequence = pads.pads[1].sequence = pads.sequence;
    assert(hc_saturn_game_observe(&game, &pads, now, intents, &menu, &events) == HC_OK);
    assert(game.match.tick == 1u);

    now += 16667; /* exact tick VBlank */
    ++pads.sequence;
    pads.pads[0].sequence = pads.pads[1].sequence = pads.sequence;
    pads.pads[0].trigger_r = 44;
    assert(hc_saturn_game_observe(&game, &pads, now, intents, &menu, &events) == HC_OK);
    assert(game.match.tick == 2u);
    assert(has_event(&events, HC_MATCH_FIRED));

    /* Release R and advance one odd VBlank. */
    pads.pads[0].trigger_r = 0;
    now += 16667;
    ++pads.sequence;
    pads.pads[0].sequence = pads.pads[1].sequence = pads.sequence;
    assert(hc_saturn_game_observe(&game, &pads, now, intents, &menu, &events) == HC_OK);

    /* 2. Hair-trigger analog L pull (44) on the exact tick VBlank starts throw_frame on THAT VERY CALL! */
    now += 16667;
    ++pads.sequence;
    pads.pads[0].sequence = pads.pads[1].sequence = pads.sequence;
    pads.pads[0].trigger_l = 44;
    assert(hc_saturn_game_observe(&game, &pads, now, intents, &menu, &events) == HC_OK);
    assert(game.match.tick == 3u);
    assert(game.match.actors[0].throw_frame == 1u);
    pads.pads[0].trigger_l = 0;

    /* 3. Face button C (Melee) on the exact tick VBlank triggers HC_MATCH_MELEE on THAT VERY CALL! */
    now += 16667;
    ++pads.sequence;
    pads.pads[0].sequence = pads.pads[1].sequence = pads.sequence;
    assert(hc_saturn_game_observe(&game, &pads, now, intents, &menu, &events) == HC_OK);

    now += 16667;
    ++pads.sequence;
    pads.pads[0].sequence = pads.pads[1].sequence = pads.sequence;
    pads.pads[0].buttons = HC_BUTTON_C;
    assert(hc_saturn_game_observe(&game, &pads, now, intents, &menu, &events) == HC_OK);
    assert(game.match.tick == 4u);
    assert(has_event(&events, HC_MATCH_MELEE));
    assert(game.match.actors[0].melee_wait == rules[0].weapons[HC_ASSAULT_RIFLE].melee_ticks);
}

static HcStatus mock_sfx_read(void *ctx, uint32_t first_sector, uint32_t sectors, void *dst) {
    const uint8_t *disc = (const uint8_t *)ctx;
    memcpy(dst, disc + first_sector * HC_GAME_SFX_SECTOR, sectors * HC_GAME_SFX_SECTOR);
    return HC_OK;
}

static void test_melee_and_grenade_audio_all_weapons(void) {
    HcSaturnWeaponAudio audio = {0};
    HcSaturnGrenadeAudio grenade = {0};
    HcMatchEvent item = {0};
    HcMatchEvents events = {&item, 1, 1};

    mock_audio_reset();
    audio.ready = 1;
    audio.clip_count = 1;
    audio.clips[0] = (jo_sound){.data_length = 4096, .resident = 0x2000u, .sample_rate = 11025,
                                .mode = JoSoundMono8Bit, .volume = 110, .pan = 0};
    audio.shotgun[5] = (HcSaturnWeaponCue){.clips = {0, 0}, .parts = 1}; /* SHOTGUN_MELEE */
    audio.shotgun_pump_wait[0] = 7u;

    hc_saturn_sfx_set_listener((HcCollisionPoint){0, 0, 0}, 0, 0, true);

    /* Every single weapon 0..HC_WEAPONS-1 must play the resident melee cue on HC_MATCH_MELEE. */
    for (unsigned w = 0; w < HC_WEAPONS; ++w) {
        const unsigned before = mock_total_plays;
        mock_playing[HC_SATURN_WEAPON_CHANNEL] = false;
        item = (HcMatchEvent){
            .kind = HC_MATCH_MELEE,
            .actor = 0,
            .weapon = (uint8_t)w,
            .vehicle_weapon = HC_VEH_WEP_NONE
        };
        assert(hc_saturn_weapon_audio_events(&audio, &events) == HC_OK);
        assert(mock_total_plays == before + 1u);
        assert(audio.fired[0][w] == 0u);
        assert(audio.missing == 0u);
    }
    assert(audio.shotgun_pump_wait[0] == 0u);

    /* Minimal weapon subset without Shotgun loaded: non-Shotgun melee skips quietly without faulting. */
    audio.shotgun[5].parts = 0;
    mock_audio_reset();
    item = (HcMatchEvent){.kind = HC_MATCH_MELEE, .actor = 0, .weapon = HC_ASSAULT_RIFLE,
                          .vehicle_weapon = HC_VEH_WEP_NONE};
    assert(hc_saturn_weapon_audio_events(&audio, &events) == HC_OK);
    assert(mock_total_plays == 0u && audio.missing == 0u);

    /* Tight-SCSP loadout excluding Shotgun still loads Shotgun melee cue when present on map SFX page. */
    {
        enum { SEC = HC_GAME_SFX_SECTOR, ROW = 44 };
        static uint8_t sfx_disc[4 * SEC];
        static uint8_t scratch[2 * SEC] __attribute__((aligned(32)));
        HcGameSfxIndex sfx_index;
        HcGameSfxMap sfx_map;
        HcSaturnSfxPlayer player = {0};
        HcSaturnWeaponAudio prepared = {0};
        memset(sfx_disc, 0, sizeof(sfx_disc));
        /* Sector 2 & 3: valid 1-frame 11025 Hz mono 16-bit HCSPCM01 clips (34 bytes each). */
        for (unsigned c = 0; c < 2u; ++c) {
            uint8_t *pcm = sfx_disc + (2u + c) * SEC;
            memcpy(pcm, "HCSPCM01", 8);
            put_u32(pcm + 8, 11025u);
            put_u32(pcm + 12, 1u);
            put_u32(pcm + 16, 1u);
            put_u32(pcm + 20, 32u);
            put_u32(pcm + 24, 16u);
            put_u32(pcm + 28, 0u);
        }
        /* Sector 1: map 0 page with Assault Rifle fire + Shotgun melee rows. */
        uint8_t *page = sfx_disc + SEC;
        put_u32(page + 0, HC_ASSAULT_RIFLE);
        put_u32(page + 4, HC_SFX_FIRE);
        put_u32(page + 28, 2u * SEC);
        put_u32(page + 32, 34u);
        put_u32(page + 36, hc_map_crc32(sfx_disc + 2u * SEC, 34u));
        put_u32(page + ROW + 0, HC_SHOTGUN);
        put_u32(page + ROW + 4, HC_SFX_MELEE);
        put_u32(page + ROW + 28, 3u * SEC);
        put_u32(page + ROW + 32, 34u);
        put_u32(page + ROW + 36, hc_map_crc32(sfx_disc + 3u * SEC, 34u));
        /* Sector 0: HCSF index v6. */
        memcpy(sfx_disc, "HCSF", 4);
        put_u32(sfx_disc + 4, 6u);
        put_u32(sfx_disc + 8, SEC);
        put_u32(sfx_disc + 12, 4u * SEC);
        put_u32(sfx_disc + 16, HC_MAPS);
        put_u32(sfx_disc + 20, 2u * SEC);
        for (unsigned m = 0; m < HC_MAPS; ++m)
            put_u32(sfx_disc + 32u + m * 16u, m ? 2u * SEC : SEC);
        put_u32(sfx_disc + 36, 2u * ROW);
        put_u32(sfx_disc + 40, 2u);
        put_u32(sfx_disc + 44, hc_map_crc32(page, 2u * ROW));
        assert(hc_game_sfx_index_open(sfx_disc, SEC, 4u * SEC, &sfx_index) == HC_OK);
        assert(hc_game_sfx_map_open(&sfx_index, 0u, page, SEC, &sfx_map) == HC_OK);
        player.map = &sfx_map;
        player.context = sfx_disc;
        player.read = mock_sfx_read;
        player.scratch = scratch;
        player.scratch_bytes = sizeof(scratch);
        mock_audio_reset();
        assert(hc_saturn_weapon_audio_prepare_range(&prepared, &player, (uint16_t)(1u << HC_ASSAULT_RIFLE),
                                                    HC_SATURN_GAME_PCM_BEGIN,
                                                    HC_SATURN_MATCH_GRENADE_PCM_BEGIN) == HC_OK);
        assert(prepared.shotgun[5].parts == 1u);
        item = (HcMatchEvent){.kind = HC_MATCH_MELEE, .actor = 0, .weapon = HC_ASSAULT_RIFLE,
                              .vehicle_weapon = HC_VEH_WEP_NONE};
        assert(hc_saturn_weapon_audio_events(&prepared, &events) == HC_OK);
        assert(mock_total_plays == 1u && prepared.missing == 0u);
        mock_audio_reset();
    }

    /* Grenade throw audio plays for both Frag and Plasma grenades. */
    grenade.ready = 1;
    grenade.clip_count = 2;
    grenade.clips[0] = (jo_sound){.data_length = 4096, .resident = 0x4000u, .sample_rate = 11025,
                                  .mode = JoSoundMono8Bit, .volume = 110, .pan = 0};
    grenade.clips[1] = (jo_sound){.data_length = 4096, .resident = 0x5000u, .sample_rate = 11025,
                                  .mode = JoSoundMono8Bit, .volume = 110, .pan = 0};
    grenade.launch[HC_FRAG] = 1;
    grenade.launch[HC_PLASMA_GRENADE] = 2;
    for (unsigned g = 0; g < HC_GRENADES; ++g) {
        item = (HcMatchEvent){.kind = HC_MATCH_GRENADE_THROWN, .actor = 0, .grenade = (uint8_t)g};
        assert(hc_saturn_grenade_audio_events(&grenade, &events) == HC_OK);
    }
    assert(grenade.launched == 2u && mock_total_plays == 2u);
}

static void eval_1p_action_kinematics(unsigned melee_wait, unsigned melee_ticks, unsigned melee_key,
                                      unsigned throw_frame, unsigned throw_dur, unsigned throw_rel,
                                      int *out_dx, int *out_dy) {
    int dx = 0, dy = 0;
    if (melee_wait > 0u) {
        const unsigned mmax = melee_ticks ? melee_ticks : 20u;
        const unsigned key = (melee_key && melee_key < mmax) ? melee_key : 5u;
        const unsigned rem = melee_wait < mmax ? melee_wait : mmax;
        const unsigned el = mmax - rem;
        if (el <= key && key > 0u) {
            dx -= 12 + (int)((14u * el) / key);
            dy += 4 + (int)((6u * el) / key);
        } else if (mmax > key) {
            const unsigned tail = mmax - key;
            dx -= (int)((24u * rem) / tail);
            dy += (int)((12u * rem) / tail);
        }
    } else if (throw_frame > 0u) {
        const unsigned gd = throw_dur > 2u ? throw_dur : 24u;
        const unsigned gr = (throw_rel > 0u && throw_rel < gd) ? throw_rel : 8u;
        const unsigned tf = throw_frame < gd ? throw_frame : gd;
        if (tf <= gr) {
            dx += 4 + (int)((10u * tf) / gr);
            dy += 10 + (int)((16u * tf) / gr);
        } else {
            const unsigned rem = gd - tf;
            const unsigned tail = gd - gr;
            dx += (int)((14u * rem) / tail);
            dy += (int)((26u * rem) / tail);
        }
    }
    if (dx < -28) dx = -28;
    if (dx > 16) dx = 16;
    if (dy < 0) dy = 0;
    if (dy > 28) dy = 28;
    *out_dx = dx;
    *out_dy = dy;
}

static void test_1p_melee_and_grenade_kinematics(void) {
    int dx, dy;
    /* Immediate first-tick melee lunge (melee_wait == melee_ticks -> el == 0). */
    eval_1p_action_kinematics(20u, 20u, 5u, 0u, 24u, 8u, &dx, &dy);
    assert(dx == -12 && dy == 4);
    /* Impact peak at el == key (melee_wait == 15). */
    eval_1p_action_kinematics(15u, 20u, 5u, 0u, 24u, 8u, &dx, &dy);
    assert(dx == -26 && dy == 10);
    /* Every tick stays within safe viewport clamp and never detaches bottom edge (dy >= 0). */
    for (unsigned mw = 20u; mw >= 1u; --mw) {
        eval_1p_action_kinematics(mw, 20u, 5u, 0u, 24u, 8u, &dx, &dy);
        assert(dx >= -28 && dx <= 0 && dy >= 0 && dy <= 28);
    }
    /* Grenade throw dips down-right immediately on throw_frame == 1 and peaks at release_frame. */
    eval_1p_action_kinematics(0u, 20u, 5u, 1u, 24u, 8u, &dx, &dy);
    assert(dx >= 5 && dy >= 12);
    eval_1p_action_kinematics(0u, 20u, 5u, 8u, 24u, 8u, &dx, &dy);
    assert(dx == 14 && dy == 26);
    for (unsigned tf = 1u; tf < 24u; ++tf) {
        eval_1p_action_kinematics(0u, 20u, 5u, tf, 24u, 8u, &dx, &dy);
        assert(dx >= 0 && dx <= 16 && dy >= 0 && dy <= 28);
    }
}

static void step_game_frame(HcSaturnGame *game, HcCapturedPads *pads, uint64_t *now,
                            const HcUseIntent intents[HC_HUMANS], HcGameMenuBatch *menu,
                            HcMatchEvents *events) {
    *now += 16667u;
    ++pads->sequence;
    pads->pads[0].sequence = pads->pads[1].sequence = pads->sequence;
    assert(hc_saturn_game_observe(game, pads, *now, intents, menu, events) == HC_OK);
}

static void test_wheel_scoreboard_toggle_and_sandbox(void) {
    static HcSaturnGame game;
    static HcMatchRules rules[HC_MAPS];
    static HcSweepInterval intervals[256];
    static HcMatchEvent ev_storage[HC_MATCH_EVENT_CAPACITY];
    HcSweepScratch scratch = {.intervals = intervals, .interval_capacity = 256, .visit_limit = 32768};
    uint8_t col_data[140];
    HcMatchSpawn spawns[2] = {
        {.position = {ONE, ONE, ONE}, .yaw = 0},
        {.position = {2 * ONE, ONE, ONE}, .yaw = 32768}
    };
    HcSaturnRuntimeMap map = {0};
    HcProfile profiles[HC_HUMANS] = {0};
    const HcCalibrationPolicy policy = {12, 3, 3600, 6, 2, 2, 24, 32, 512, 28, 52};
    const HcUseIntent intents[HC_HUMANS] = {HC_INTENT_RELOAD, HC_INTENT_RELOAD};
    HcGameMenuBatch menu;
    HcMatchEvents events = {ev_storage, HC_MATCH_EVENT_CAPACITY, 0};
    HcCapturedPads pads = {0};
    HcSessionAction launch;

    build_collision(col_data, &map.collision);
    build_contact_materials(&map.contact_materials);
    map.spawns = spawns;
    map.spawn_count = 2;
    map.bank.map_index = 0;
    for (unsigned m = 0; m < HC_MAPS; ++m) rules[m] = build_rules();
    for (unsigned p = 0; p < HC_HUMANS; ++p) {
        memcpy(profiles[p].name, "PLAYER", 7);
        assert(hc_input_make_profile(HC_PRESET_3D_PRECISION, &profiles[p].controls) == HC_OK);
    }

    assert(hc_saturn_game_init(&game, profiles, 0, &policy) == HC_OK);
    assert(hc_menu_open(&game.session.menu, HC_QUICK_BATTLE) == HC_OK);
    game.session.menu.options.roster = (HcRoster){2, 0, HC_GAMEPLAY};
    game.session.menu.options.gun1 = HC_ASSAULT_RIFLE;
    game.session.menu.options.gun2 = HC_PISTOL;
    assert(hc_session_action(&game.session, 0, HC_MENU_START, &launch) == HC_OK);
    assert(hc_saturn_game_load(&game, &map, rules, &scratch, game.session.launch.generation, 1, 0) == HC_OK);

    pads.flags = HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    pads.pads[0] = (HcPadSample){.family = HC_PAD_NIGHTS, .mode = HC_PAD_ANALOG,
                                 .physical_port = 0, .stick_x = 128, .stick_y = 128};
    pads.pads[1] = (HcPadSample){.family = HC_PAD_REGULAR, .mode = HC_PAD_DIGITAL, .physical_port = 1};
    uint64_t now = 0;
    for (unsigned i = 0; i < 4; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(!game.scoreboard_mask && !game.scoreboard_toggle_mask);

    /* 1. Direct START+L hold shows scoreboard while held, clears on release (toggle stays 0). */
    pads.pads[0].buttons = HC_BUTTON_START | HC_BUTTON_L;
    for (unsigned i = 0; i < 4; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.scoreboard_mask == 1u && game.scoreboard_toggle_mask == 0u);
    pads.pads[0].buttons = 0;
    for (unsigned i = 0; i < 2; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.scoreboard_mask == 0u && game.scoreboard_toggle_mask == 0u);

    /* 2. Wheel [DL/L] SCOREBOARD pulse toggles scoreboard ON for P1 only (P2 stays off). */
    pads.pads[0].buttons = HC_BUTTON_START;
    for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.controls.pads[0].wheel_open == 1u);
    pads.pads[0].stick_x = 16; pads.pads[0].stick_y = 240; /* DL = SCOREBOARD */
    step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.controls.pads[0].wheel_slot == HC_WHEEL_SCOREBOARD);
    pads.pads[0].buttons = 0; pads.pads[0].stick_x = 128; pads.pads[0].stick_y = 128;
    for (unsigned i = 0; i < 4; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.scoreboard_toggle_mask == 1u && game.scoreboard_mask == 1u);

    /* 3. P2 independently toggles scoreboard via D-Pad DL on MK-80116! */
    pads.pads[1].buttons = HC_BUTTON_START;
    for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[1].buttons = HC_BUTTON_START | HC_BUTTON_DOWN | HC_BUTTON_LEFT;
    step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.controls.pads[1].wheel_slot == HC_WHEEL_SCOREBOARD);
    pads.pads[1].buttons = 0;
    for (unsigned i = 0; i < 4; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.scoreboard_toggle_mask == 3u && game.scoreboard_mask == 3u);

    /* 4. Direct START+L hold on P1 clears P1's toggle while P2's toggle remains active. */
    pads.pads[0].buttons = HC_BUTTON_START | HC_BUTTON_L;
    for (unsigned i = 0; i < 2; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.scoreboard_toggle_mask == 2u && game.scoreboard_mask == 3u);
    pads.pads[0].buttons = 0;
    for (unsigned i = 0; i < 2; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.scoreboard_toggle_mask == 2u && game.scoreboard_mask == 2u);

    /* 5. Second wheel DL pulse on P2 toggles P2's scoreboard OFF. */
    pads.pads[1].buttons = HC_BUTTON_START;
    for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[1].buttons = HC_BUTTON_START | HC_BUTTON_DOWN | HC_BUTTON_LEFT;
    step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[1].buttons = 0;
    for (unsigned i = 0; i < 2; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.scoreboard_toggle_mask == 0u && game.scoreboard_mask == 0u);

    /* 6. Toggle ON then pause via quick START tap clears scoreboard_toggle_mask and scoreboard_mask! */
    pads.pads[0].buttons = HC_BUTTON_START;
    for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[0].buttons = HC_BUTTON_START | HC_BUTTON_DOWN | HC_BUTTON_LEFT;
    step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[0].buttons = 0;
    for (unsigned i = 0; i < 2; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.scoreboard_toggle_mask == 1u && game.scoreboard_mask == 1u);
    pads.pads[0].buttons = HC_BUTTON_START;
    step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[0].buttons = 0;
    for (unsigned i = 0; i < 2; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.session.phase == HC_SESSION_PAUSED);
    assert(game.scoreboard_toggle_mask == 0u && game.scoreboard_mask == 0u);

    /* 7. Sandbox mode (test_weapon_mask != 0): wheel DL pulse opens HC_SESSION_RADIAL! */
    assert(hc_saturn_game_init(&game, profiles, 0, &policy) == HC_OK);
    assert(hc_menu_open(&game.session.menu, HC_QUICK_BATTLE) == HC_OK);
    game.session.menu.options.roster = (HcRoster){1, 0, HC_GAMEPLAY};
    game.session.menu.options.gun1 = HC_ASSAULT_RIFLE;
    game.session.menu.options.gun2 = HC_PISTOL;
    game.session.menu.options.radial_weapon_cycle = 1;
    game.test_weapon_mask = (uint16_t)((1u << HC_ASSAULT_RIFLE) | (1u << HC_PISTOL));
    assert(hc_session_action(&game.session, 0, HC_MENU_START, &launch) == HC_OK);
    assert(hc_saturn_game_load(&game, &map, rules, &scratch, game.session.launch.generation, 1, 0) == HC_OK);
    memset(&pads, 0, sizeof(pads));
    pads.flags = HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    pads.pads[0] = (HcPadSample){.family = HC_PAD_NIGHTS, .mode = HC_PAD_ANALOG,
                                 .physical_port = 0, .stick_x = 128, .stick_y = 128};
    pads.pads[1] = (HcPadSample){.family = HC_PAD_REGULAR, .mode = HC_PAD_DIGITAL, .physical_port = 1};
    now = 0;
    for (unsigned i = 0; i < 4; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[0].buttons = HC_BUTTON_START;
    for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[0].stick_x = 16; pads.pads[0].stick_y = 240; /* DL = SBOX */
    step_game_frame(&game, &pads, &now, intents, &menu, &events);
    pads.pads[0].buttons = 0; pads.pads[0].stick_x = 128; pads.pads[0].stick_y = 128;
    for (unsigned i = 0; i < 2; ++i) step_game_frame(&game, &pads, &now, intents, &menu, &events);
    assert(game.session.phase == HC_SESSION_RADIAL);
    assert(game.scoreboard_toggle_mask == 0u);
}

int main(void) {
    test_zero_extra_tick_input_latency();
    test_melee_and_grenade_audio_all_weapons();
    test_1p_melee_and_grenade_kinematics();
    test_wheel_scoreboard_toggle_and_sandbox();
    puts("Saturn input latency, melee/grenade audio, wheel toggle/sandbox, and 1P kinematics contracts passed.");
    return 0;
}

#include "game_runtime.h"
#include <string.h>

HcStatus hc_saturn_game_init(HcSaturnGame *game, const HcProfile profiles[HC_HUMANS], uint8_t owner,
                             const HcCalibrationPolicy *policy) {
    HcStatus status;

    if (!game) return HC_INVALID_ARGUMENT;
    memset(game, 0, sizeof(*game));
    status = hc_session_init(&game->session, profiles, owner);
    if (status == HC_OK) status = hc_game_input_init(&game->controls, &game->session, policy);
    game->fault = status;
    return status;
}

HcStatus hc_saturn_game_load_failed(HcSaturnGame *game, uint32_t generation, HcStatus cause) {
    if (!game || cause == HC_OK || cause == HC_NOT_READY) return HC_INVALID_ARGUMENT;
    if (game->fault != HC_OK) return game->fault;
    HcStatus status = hc_session_loaded(&game->session, generation, cause);
    return status == HC_OK ? cause : status;
}

static HcStatus prepare_landings(const HcMatchConfig *config, HcMatchPortalLanding *landings) {
    const HcMatchBipedRules *biped = &config->rules->biped;
    HcSweepBody body = {biped->radius, biped->height[0]};
    if (config->teleporter_count > HC_SATURN_PORTAL_LANDINGS) return HC_CAPACITY;
    for (size_t i = 0; i < config->teleporter_count; ++i) {
        const HcMapTeleporter *link = &config->teleporters[i];
        HcCollisionPoint exit = {link->exit[0], link->exit[1], link->exit[2]};
        HcMatchPortalLanding landing = {0};
        HcStatus status = hc_collision_recover(config->collision, exit, body, 2 * body.radius,
                                              config->collision_scratch, &landing.position);
        if (status != HC_OK && status != HC_NOT_READY) return status;
        landing.available = status == HC_OK;
        landings[i] = landing;
    }
    return HC_OK;
}

HcStatus hc_saturn_game_load(HcSaturnGame *game, const HcSaturnRuntimeMap *map,
                             const HcMatchRules rules[HC_MAPS], HcSweepScratch *scratch,
                             uint32_t generation, uint32_t seed, uint64_t now) {
    HcMatch next;
    HcTickClock clock;
    HcMatchPortalLanding landings[HC_SATURN_PORTAL_LANDINGS];
    HcMatchGrenadeSite grenade_sites[HC_MATCH_GRENADE_SITES];
    HcStatus status, acknowledged;

    if (!game || !map || !rules || !scratch) return HC_INVALID_ARGUMENT;
    if (game->fault != HC_OK) return game->fault;
    if (game->session.phase != HC_SESSION_LOADING || game->session.launch.generation != generation)
        return HC_NOT_READY;
    const HcSessionLaunch *launch = &game->session.launch;
    const HcMatchOptions *options = &launch->options;
    if (options->map >= HC_MAPS || map->bank.map_index != options->map || !map->collision.data)
        return hc_saturn_game_load_failed(game, generation, HC_INTEGRITY);
    if (game->clock.initialized && now < game->clock.last_us) return HC_INVALID_ARGUMENT;

    HcMatchConfig config = {
        .rules = &rules[options->map],
        .spawns = map->spawns,
        .spawn_count = map->spawn_count,
        .mode = options->mode,
        .source_spawns = map->source_spawns,
        .ctf_bases = map->ctf_available ? map->ctf_bases : NULL,
        .collision = &map->collision,
        .collision_scratch = scratch,
        .roster = options->roster,
        .time_limit_ticks = (uint32_t)options->time_limit_seconds * rules[options->map].tick_hz,
        .seed = seed,
        .score_limit = options->score_limit,
        .weapon_primary = (uint8_t)options->gun1,
        .weapon_secondary = options->gun2,
        .pistol_auto = options->pistol_mode == 0,
        .suicide_penalty = options->suicide,
        .bots_enabled = 1,
        .bot_difficulty = options->difficulty,
        .teleporters = map->teleporters,
        .teleporter_count = map->teleporter_count,
        .ladders = map->ladders,
        .classic_ladders = options->ladders,
        .grenade_sites = grenade_sites,
        .contact_materials = map->contact_materials.projections ? &map->contact_materials : NULL,
        .test_weapon_mask = options->radial_solo_diagnostic ? game->test_weapon_mask : 0,
        .plasma_preview = game->plasma_preview
    };
    if (config.mode == HC_GAME_CTF && (!config.ctf_bases || !config.source_spawns.count))
        return hc_saturn_game_load_failed(game,generation,HC_MISSING_SOURCE);
    status = hc_tick_clock_init(&clock, config.rules->tick_hz, 1, now);
    /* Start gameplay time at the first observed input after loading. */
    if (status == HC_OK) status = hc_tick_clock_pause(&clock, now, 1);
    if (status == HC_OK) status = hc_match_prepare_grenade_sites(&map->pickups, config.rules,
        grenade_sites, HC_MATCH_GRENADE_SITES, &config.grenade_site_count);
    if (status == HC_OK) status = hc_match_begin(&next, &config);
    if (status == HC_OK) status = prepare_landings(&config, landings);
    if (status == HC_NOT_READY) status = HC_MISSING_SOURCE;
    acknowledged = hc_session_loaded(&game->session, launch->generation, status);
    if (acknowledged != HC_OK) return acknowledged;
    if (status != HC_OK) return status;
    memcpy(game->grenade_sites, grenade_sites, config.grenade_site_count * sizeof(*grenade_sites));
    next.config.grenade_sites = game->grenade_sites;
    if (config.teleporter_count) {
        memcpy(game->portal_landings, landings, config.teleporter_count * sizeof(*landings));
        next.config.teleporter_landings = game->portal_landings;
    }
    game->match = next;
    game->clock = clock;
    game->scoreboard_mask = 0;
#ifdef HC_SATURN_MATCH_VOICE
    game->voice_state = (HcMatchVoiceState){0};
#endif
#ifdef HC_SATURN_WEAPON_VENT
    game->vent_schedule = (HcVentSchedule){0};
#endif
    if (game->grenade_vfx) hc_grenade_vfx_reset(game->grenade_vfx);
    return HC_OK;
}

static HcStatus play_tick(HcSaturnGame *game, HcMatchEvents *events) {
    HcGameTickInput actions;
    HcMatchInput input = {0};
    HcStatus status;

#ifdef HC_SATURN_WEAPON_VENT
    const int vent_enabled = game->vent_emit && game->vent_periods;
    if (vent_enabled && game->match.config.rules->tick_hz != 30) return HC_NOT_READY;
#endif
    if (game->input_tick == UINT64_MAX) return HC_CAPACITY;
    status = hc_game_input_tick(&game->controls, &game->input_runtime, &game->session,
                                ++game->input_tick, &actions);
    if (status != HC_OK) return status;
    game->scoreboard_mask = 0;
    if (game->match.config.test_weapon_mask && game->match.actors[0].alive &&
        (actions.actors[0].pressed & HC_ACTION_BIT(HC_SCOREBOARD)))
        return hc_session_radial(&game->session,game->session.launch.human_port[0]);
    if (!game->match.config.test_weapon_mask) {
        for (unsigned eye = 0; eye < game->match.config.roster.humans; ++eye) {
            if (actions.actors[eye].held & HC_ACTION_BIT(HC_SCOREBOARD))
                game->scoreboard_mask |= 1u << eye;
        }
    }
    input.actors = actions.actors;
    for (unsigned i = 0; i < HC_HUMANS; ++i) {
        input.transitions[i] = actions.transitions[i];
        input.transition_counts[i] = actions.counts[i];
    }
    status = hc_match_tick_inputs(&game->match, &input, events);
    if (status != HC_OK) return status;
#ifdef HC_SATURN_WEAPON_VENT
    if (vent_enabled) {
        HcVentBatch batch;
        const unsigned map = game->session.launch.options.map;
        hc_weapon_vent_tick(&game->vent_schedule, &game->match, game->vent_periods[map], &batch);
        if (batch.count) game->vent_emit(game->vent_context, &game->match, &batch);
    }
#endif
    if (game->grenade_vfx) {
        status = hc_grenade_vfx_commit(game->grenade_vfx, game->match.tick, events);
        if (status != HC_OK) return status;
    }
#ifdef JO_COMPILE_WITH_AUDIO_SUPPORT
#ifdef HC_SATURN_MATCH_VOICE
    if (game->voice_audio)
        hc_match_voice_tick(&game->voice_state,&game->match,events,
                            hc_saturn_match_voice_emit,game->voice_audio);
#endif
    if (game->grenade_audio) {
        status = hc_saturn_grenade_audio_events(game->grenade_audio, events);
        if (status != HC_OK) return status;
    }
    if (game->weapon_audio) {
        status = hc_saturn_weapon_audio_events(game->weapon_audio, events);
        if (status != HC_OK) return status;
    }
#ifdef HC_SATURN_CHARGE_AUDIO
    if (game->charge_audio) {
        status = hc_saturn_charge_audio_events(game->charge_audio, events);
        if (status != HC_OK) return status;
    }
#endif
#endif
    if (game->match.phase == HC_MATCH_FINISHED) return hc_session_match_finished(&game->session);
    if (actions.pause_port != HC_GAME_NO_PORT) return hc_session_pause(&game->session, actions.pause_port);
    return HC_OK;
}

HcStatus hc_saturn_game_observe(HcSaturnGame *game, const HcCapturedPads *frame, uint64_t now,
                                const HcUseIntent intents[HC_HUMANS], HcGameMenuBatch *menu,
                                HcMatchEvents *events) {
    HcStatus status;

    if (!game || !frame || !intents || !menu || !events || (events->capacity && !events->items))
        return HC_INVALID_ARGUMENT;
    if (game->fault != HC_OK) return game->fault;
    events->count = 0;
    menu->count = 0;
    if (game->controls.last_sequence == UINT64_MAX || frame->sequence != game->controls.last_sequence + 1)
        return game->fault = HC_INTEGRITY;
    if (game->session.phase == HC_SESSION_PLAYING) {
        HcTickClock next = game->clock;
        HcTickBatch batch;
        status = hc_tick_clock_advance(&next, now, 1, &batch);
        if (status != HC_OK) return game->fault = status;
        if (batch.backlog) return game->fault = HC_CAPACITY;
        if (batch.count) {
            status = play_tick(game, events);
            if (status != HC_OK) return game->fault = status;
        }
        game->clock = next;
    }
    if (game->clock.initialized && game->session.phase != HC_SESSION_PLAYING) {
        status = hc_tick_clock_pause(&game->clock, now, 1);
        if (status != HC_OK) return game->fault = status;
    }
    status = hc_game_input_observe(&game->controls, &game->input_runtime, &game->session, frame, intents, menu);
    if (status != HC_OK) return game->fault = status;
    for (size_t i = 0; i < menu->count; ++i) {
        if (menu->events[i].result.command != HC_SESSION_CYCLE_WEAPON) continue;
        status = hc_match_cycle_test_weapon(&game->match,events);
        if (status != HC_OK && status != HC_NOT_READY) return game->fault = status;
    }
    if (game->session.phase == HC_SESSION_PLAYING && game->clock.paused) {
        status = hc_tick_clock_pause(&game->clock, now, 0);
        if (status != HC_OK) return game->fault = status;
    }
#ifdef HC_SATURN_CHARGE_AUDIO
    if (game->charge_audio) {
        status = hc_saturn_charge_audio_update(game->charge_audio,&game->match,
                                               game->session.phase == HC_SESSION_PLAYING);
        if (status != HC_OK) return game->fault = status;
    }
#endif
    return HC_OK;
}

static void release_match(HcSaturnGame *game) {
    game->scoreboard_mask = 0;
    if (game->grenade_vfx) hc_grenade_vfx_reset(game->grenade_vfx);
    game->grenade_vfx = NULL;
#ifdef JO_COMPILE_WITH_AUDIO_SUPPORT
#ifdef HC_SATURN_MATCH_VOICE
    hc_saturn_match_voice_stop(game->voice_audio);
    game->voice_audio = NULL;
#endif
#ifdef HC_SATURN_CHARGE_AUDIO
    hc_saturn_charge_audio_close(game->charge_audio);
    game->charge_audio = NULL;
#endif
    hc_saturn_grenade_audio_stop(game->grenade_audio);
    game->grenade_audio = NULL;
    hc_saturn_weapon_audio_stop(game->weapon_audio);
    game->weapon_audio = NULL;
#endif
    memset(&game->match, 0, sizeof(game->match));
    memset(&game->clock, 0, sizeof(game->clock));
}

HcStatus hc_saturn_game_leave(HcSaturnGame *game, uint8_t port) {
    if (!game) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_session_left(&game->session, port, HC_OK);
    if (status != HC_OK) return status;
    release_match(game);
    return HC_OK;
}

HcStatus hc_saturn_game_abort(HcSaturnGame *game, HcStatus cause) {
    if (!game || cause == HC_OK || cause == HC_NOT_READY || cause > HC_SCOPE_UNRESOLVED)
        return HC_INVALID_ARGUMENT;
    HcSession *session = &game->session;
    HcStatus status;
    if (session->phase == HC_SESSION_LOADING) {
        status = hc_session_loaded(session, session->launch.generation, cause);
    } else {
        status = hc_menu_open(&session->menu, HC_QUICK_BATTLE);
    }
    if (status != HC_OK) return status;
    session->phase = HC_SESSION_MENU;
    session->backend_status = cause;
    session->restarting = session->leaving = 0;
    release_match(game);
    game->fault = HC_OK;
    return HC_OK;
}

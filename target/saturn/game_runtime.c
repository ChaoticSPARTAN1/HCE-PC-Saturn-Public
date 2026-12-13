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

static uint8_t match_variant_from_menu(uint8_t menu_variant, HcGameMode mode) {
    switch (menu_variant) {
    case HC_MENU_GAME_SLAYER:      return HC_MODE_SLAYER;
    case HC_MENU_GAME_CTF:         return HC_MODE_CTF;
    case HC_MENU_GAME_TEAM_SLAYER: return HC_MODE_TEAM_SLAYER;
    case HC_MENU_GAME_KOTH:        return HC_MODE_KOTH;
    case HC_MENU_GAME_ODDBALL:     return HC_MODE_ODDBALL;
    default:                       return mode == HC_GAME_CTF ? HC_MODE_CTF : HC_MODE_SLAYER;
    }
}

HcStatus hc_saturn_game_load(HcSaturnGame *game, const HcSaturnRuntimeMap *map,
                             const HcMatchRules rules[HC_MAPS], HcSweepScratch *scratch,
                             uint32_t generation, uint32_t seed, uint64_t now) {
#ifdef __sh__
    /* On SH-2, construct match tables directly in caller-owned storage to stay
       well inside the 16 KiB master stack budget. */
    HcMatch *next_ptr;
    HcMatchPortalLanding *landings;
    HcMatchGrenadeSite *grenade_sites;
    HcMatchWeaponSite *weapon_sites;
#else
    HcMatch next;
    HcMatch *next_ptr = &next;
    HcMatchPortalLanding landings[HC_SATURN_PORTAL_LANDINGS];
    HcMatchGrenadeSite grenade_sites[HC_MATCH_GRENADE_SITES];
    HcMatchWeaponSite weapon_sites[HC_MATCH_WEAPON_SITES];
#endif
    HcTickClock clock;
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
#ifdef __sh__
    next_ptr = &game->match;
    landings = game->portal_landings;
    grenade_sites = game->grenade_sites;
    weapon_sites = game->weapon_sites;
#endif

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
        .test_weapon_mask = options->radial_weapon_cycle ? game->test_weapon_mask : 0,
        .plasma_preview = game->plasma_preview,
        .variant = match_variant_from_menu(launch->game_variant, options->mode),
        .weapon_sites = weapon_sites
    };
    switch (options->map) {
    case 5: /* damnation */
    case 12: /* boardingaction */
        config.has_void_kill_z = 1;
        config.void_kill_z = -12 * 65536;
        config.void_ledge_guard = 1;
        break;
    case 16: /* gephyrophobia */
        config.has_void_kill_z = 1;
        config.void_kill_z = -30 * 65536;
        config.void_ledge_guard = 1;
        break;
    case 17: /* deathisland */
        config.has_min_walkable_z = 1;
        config.min_walkable_z = 100270;
        break;
    default:
        break;
    }
    if (config.variant == HC_MODE_KOTH || config.variant == HC_MODE_ODDBALL) {
        if (!config.source_spawns.count) return hc_saturn_game_load_failed(game, generation, HC_MISSING_SOURCE);
        config.objectives = &map->objectives;
        config.hill_position = map->objectives.center;
    }
    if (config.variant == HC_MODE_CTF && (!config.ctf_bases || !config.source_spawns.count))
        return hc_saturn_game_load_failed(game,generation,HC_MISSING_SOURCE);
    status = hc_tick_clock_init(&clock, config.rules->tick_hz, 1, now);
    /* Start gameplay time at the first observed input after loading. */
    if (status == HC_OK) status = hc_tick_clock_pause(&clock, now, 1);
    if (status == HC_OK) status = hc_match_prepare_grenade_sites_for_variant(&map->pickups, config.rules,
        config.variant, grenade_sites, HC_MATCH_GRENADE_SITES, &config.grenade_site_count);
    if (status == HC_OK) {
        HcStatus ws = hc_match_prepare_weapon_sites_for_variant(&map->pickups, config.rules,
            config.variant, weapon_sites, HC_MATCH_WEAPON_SITES, &config.weapon_site_count);
        if (ws == HC_MISSING_SOURCE) {
            config.weapon_site_count = 0;
        } else if (ws != HC_OK) {
            status = ws;
        }
    }
    if (status == HC_OK) {
        status = hc_match_snap_pickups_to_floor(config.collision, config.collision_scratch,
            weapon_sites, config.weapon_site_count, grenade_sites, config.grenade_site_count);
    }
    if (status == HC_OK) status = hc_match_begin(next_ptr, &config);
    if (status == HC_OK) status = prepare_landings(&config, landings);
    if (status == HC_NOT_READY) status = HC_MISSING_SOURCE;
    acknowledged = hc_session_loaded(&game->session, launch->generation, status);
    if (acknowledged != HC_OK) return acknowledged;
    if (status != HC_OK) return status;
#ifndef __sh__
    memcpy(game->grenade_sites, grenade_sites, config.grenade_site_count * sizeof(*grenade_sites));
#endif
    next_ptr->config.grenade_sites = game->grenade_sites;
    if (config.weapon_site_count) {
#ifndef __sh__
        memcpy(game->weapon_sites, weapon_sites, config.weapon_site_count * sizeof(*weapon_sites));
#endif
        next_ptr->config.weapon_sites = game->weapon_sites;
    } else {
        next_ptr->config.weapon_sites = NULL;
    }
    if (config.teleporter_count) {
#ifndef __sh__
        memcpy(game->portal_landings, landings, config.teleporter_count * sizeof(*landings));
#endif
        next_ptr->config.teleporter_landings = game->portal_landings;
    }
#ifndef __sh__
    game->match = next;
#endif
    game->clock = clock;
    game->scoreboard_mask = 0;
    game->scoreboard_toggle_mask = 0;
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
    for (unsigned eye = 0; eye < game->match.config.roster.humans; ++eye) {
        const uint8_t bit = (uint8_t)(1u << eye);
        if (game->match.config.test_weapon_mask) {
            if (game->match.actors[eye].alive && (actions.actors[eye].pressed & HC_ACTION_BIT(HC_SCOREBOARD))) {
                game->scoreboard_toggle_mask = 0;
                return hc_session_radial(&game->session,game->session.launch.human_port[eye]);
            }
        } else {
            for (unsigned t = 0; t < actions.counts[eye]; ++t) {
                const HcActions *tr = &actions.transitions[eye][t];
                if ((tr->pressed & tr->released & HC_ACTION_BIT(HC_SCOREBOARD)) != 0u) {
                    game->scoreboard_toggle_mask ^= bit;
                } else if (tr->held & HC_ACTION_BIT(HC_SCOREBOARD)) {
                    game->scoreboard_toggle_mask &= (uint8_t)~bit;
                }
            }
            if (actions.actors[eye].held & HC_ACTION_BIT(HC_SCOREBOARD)) {
                game->scoreboard_toggle_mask &= (uint8_t)~bit;
                game->scoreboard_mask |= bit;
            } else if (game->scoreboard_toggle_mask & bit) {
                game->scoreboard_mask |= bit;
            }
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
    if (game->match.phase == HC_MATCH_FINISHED) {
        game->scoreboard_mask = 0;
        game->scoreboard_toggle_mask = 0;
        return hc_session_match_finished(&game->session);
    }
    if (actions.pause_port != HC_GAME_NO_PORT) {
        game->scoreboard_mask = 0;
        game->scoreboard_toggle_mask = 0;
        return hc_session_pause(&game->session, actions.pause_port);
    }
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
        status = hc_game_input_observe(&game->controls, &game->input_runtime, &game->session, frame, intents, menu);
        if (status != HC_OK) return game->fault = status;
        if (batch.count) {
            status = play_tick(game, events);
            if (status != HC_OK) return game->fault = status;
        }
        game->clock = next;
        if (game->clock.initialized && game->session.phase != HC_SESSION_PLAYING) {
            status = hc_tick_clock_pause(&game->clock, now, 1);
            if (status != HC_OK) return game->fault = status;
        }
        if (game->session.phase == HC_SESSION_PLAYING && game->clock.paused) {
            status = hc_tick_clock_pause(&game->clock, now, 0);
            if (status != HC_OK) return game->fault = status;
        }
    } else {
        game->scoreboard_mask = 0;
        game->scoreboard_toggle_mask = 0;
        if (game->clock.initialized) {
            status = hc_tick_clock_pause(&game->clock, now, 1);
            if (status != HC_OK) return game->fault = status;
        }
        status = hc_game_input_observe(&game->controls, &game->input_runtime, &game->session, frame, intents, menu);
        if (status != HC_OK) return game->fault = status;
        for (size_t i = 0; i < menu->count; ++i) {
            if (menu->events[i].result.command != HC_SESSION_CYCLE_WEAPON) continue;
            const uint8_t actor = menu->events[i].port == game->session.launch.human_port[0] ? 0 : 1;
            status = hc_match_cycle_test_weapon(&game->match,actor,events);
            if (status != HC_OK && status != HC_NOT_READY) return game->fault = status;
        }
        if (game->session.phase == HC_SESSION_PLAYING && game->clock.paused) {
            status = hc_tick_clock_pause(&game->clock, now, 0);
            if (status != HC_OK) return game->fault = status;
        }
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
    game->scoreboard_toggle_mask = 0;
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

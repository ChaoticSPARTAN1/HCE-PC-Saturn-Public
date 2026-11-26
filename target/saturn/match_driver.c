#include "match_driver.h"
#include <string.h>

#ifdef HC_MATCH_WARTHOGS
volatile uint32_t hc_live_warthog[HC_HUMANS][7];
#endif

HcStatus hc_saturn_match_driver_load(HcSaturnMatchDriver *driver, const HcSaturnRuntimeMap *map,
                                    const HcMatchRules rules[HC_MAPS], HcSweepScratch *scratch,
                                    const uint16_t lifetime[HC_GRENADES], uint32_t generation,
                                    uint32_t seed, uint64_t now) {
    if (!driver || !map || !rules || !scratch) return HC_INVALID_ARGUMENT;
    if (driver->game.session.phase != HC_SESSION_LOADING || driver->game.session.launch.generation != generation)
        return HC_NOT_READY;
    HcGrenadeVfx effects;
    HcStatus status = hc_grenade_vfx_init(&effects, lifetime);
    if (status != HC_OK) return hc_saturn_game_load_failed(&driver->game, generation, status);
    status = hc_saturn_game_load(&driver->game, map, rules, scratch, generation, seed, now);
    if (status != HC_OK) return status;
    driver->effects = effects;
    driver->game.grenade_vfx = &driver->effects;
    driver->map = map;
    driver->rules = rules;
    driver->scratch = scratch;
    driver->intent_valid = 0;
    return HC_OK;
}

HcStatus hc_saturn_match_driver_open(HcSaturnMatchDriver *driver, const HcSaturnRuntimeMap *map,
                                    const HcMatchRules rules[HC_MAPS], HcSweepScratch *scratch,
                                    const HcProfile profiles[HC_HUMANS], const HcCalibrationPolicy *policy,
                                    HcRoster roster, const uint16_t lifetime[HC_GRENADES], bool plasma_preview, uint16_t test_weapons,
                                    HcWeaponId primary, int8_t secondary) {
    HcSessionAction launch;
    HcRosterLayout layout;
    if (!driver || !map || !rules || !scratch || map->bank.map_index >= HC_MAPS ||
        (unsigned)primary >= HC_WEAPONS || secondary < -1 || secondary >= HC_WEAPONS ||
        (int)primary == secondary) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_roster_layout(roster, &layout);
    if (status != HC_OK) return status;
    memset(driver,0,sizeof(*driver));
    status = hc_saturn_game_init(&driver->game,profiles,0,policy);
    if (status == HC_OK) status = hc_menu_open(&driver->game.session.menu,HC_QUICK_BATTLE);
    if (status != HC_OK) return status;
    driver->game.session.menu.options.gun1 = primary;
    driver->game.session.menu.options.gun2 = secondary;
    driver->game.session.menu.options.roster = roster;
    status = hc_menu_select_map(&driver->game.session.menu,(uint8_t)map->bank.map_index);
    if (status != HC_OK) return status;
    driver->game.session.menu.options.radial_weapon_cycle = test_weapons != 0;
    driver->game.test_weapon_mask = test_weapons;
    if (plasma_preview) {
        driver->game.plasma_preview = 1;
        driver->game.session.menu.options.gun1 = HC_PLASMA_PISTOL;
        driver->game.session.menu.options.gun2 = -1;
    }
    status = hc_session_action(&driver->game.session,0,HC_MENU_START,&launch);
    if (status != HC_OK) return status;
    if (launch.command != HC_SESSION_LOAD) return HC_NOT_READY;
    return hc_saturn_match_driver_load(driver, map, rules, scratch, lifetime,
                                       driver->game.session.launch.generation, 0, 0);
}

HcStatus hc_saturn_match_driver_observe(HcSaturnMatchDriver *driver, const HcCapturedPads *pads,
                                       HcMatchEvents *events) {
    HcUseIntent intents[HC_HUMANS] = {HC_INTENT_RELOAD,HC_INTENT_RELOAD};
    HcGameMenuBatch menu;
    if (!driver || !pads || !driver->map) return HC_INVALID_ARGUMENT;
    if (!driver->field_ready) {
        driver->first_field = pads->engine_vblank;
        driver->field_ready = 1;
    }
    /* The match probe runs the NTSC capture and scene pipeline (exact 1000000/60 = 50000/3 us). */
    const uint32_t dt = pads->engine_vblank - driver->first_field;
    static const uint16_t rem_us[3] = {0u, 16666u, 33333u};
    uint64_t now = (uint64_t)(dt / 3u) * 50000u + rem_us[dt % 3u];
    if (!driver->intent_valid || driver->intent_tick != driver->game.match.tick) {
        for (unsigned i = 0; i < HC_HUMANS; ++i) {
            uint8_t intent = HC_INTENT_RELOAD;
            if (hc_match_weapon_use(&driver->game.match, (uint8_t)i)) intent = HC_INTENT_USE;
#ifdef HC_MATCH_WARTHOGS
            if (hc_match_warthog_use(&driver->game.match, i)) intent = HC_INTENT_USE;
#endif
            driver->cached_intents[i] = intent;
        }
        driver->intent_tick = driver->game.match.tick;
        driver->intent_valid = 1;
    }
    for (unsigned i = 0; i < HC_HUMANS; ++i)
        intents[i] = (HcUseIntent)driver->cached_intents[i];
    HcStatus status = hc_saturn_game_observe(&driver->game,pads,now,intents,&menu,events);
    if (status != HC_OK) return status;
#ifdef HC_MATCH_WARTHOGS
    for (unsigned i = 0; i < HC_HUMANS; ++i) {
        const HcMatchWarthog *car = hc_match_vehicle_occupant(&driver->game.match,i,NULL);
        volatile uint32_t *row = hc_live_warthog[i];
        row[0] = driver->game.match.tick;
        row[1] = car ? car->site+1u : 0;
        if (!car) continue;
        row[2] = car->motion.position.x;
        row[3] = car->motion.position.y;
        row[4] = car->motion.position.z;
        row[5] = car->motion.yaw;
        row[6] = car->motion.speed;
    }
#endif
#if defined(JO_COMPILE_WITH_AUDIO_SUPPORT) && defined(HC_SATURN_MATCH_VOICE)
    hc_saturn_match_voice_service(driver->game.voice_audio);
#endif
    for (size_t i = 0; i < menu.count; ++i) {
        const HcGameMenuEvent *event = &menu.events[i];
        if (event->result.command == HC_SESSION_LEAVE)
            return hc_saturn_game_leave(&driver->game,event->port);
        if (event->result.command == HC_SESSION_LOAD) {
            uint32_t generation = driver->game.session.launch.generation;
            if (driver->game.session.launch.options.map != driver->map->bank.map_index ||
                driver->game.session.launch.options.roster.humans != driver->game.match.config.roster.humans)
                return hc_saturn_game_load_failed(&driver->game,generation,HC_SCOPE_UNRESOLVED);
            return hc_saturn_game_load(&driver->game,driver->map,driver->rules,driver->scratch,generation,0,now);
        }
    }
    return HC_OK;
}

HcStatus hc_saturn_match_driver_camera(const HcSaturnMatchDriver *driver, uint8_t actor, jo_camera *out) {
    HcCollisionPoint eye, forward;
    if (!driver || !out) return HC_INVALID_ARGUMENT;
    HcStatus status = HC_NOT_READY;
#ifdef HC_MATCH_WARTHOGS
    HcVehicleSeat seat = HC_VSEAT_NONE;
    const HcMatchWarthog *veh = hc_match_vehicle_occupant(&driver->game.match, actor, &seat);
    const bool split_screen = driver->game.match.config.roster.humans > 1u;
    status = hc_match_warthog_camera_ex(&driver->game.match, actor, split_screen, &eye, &forward);
    if (status == HC_OK && veh && veh->source &&
        seat == HC_VSEAT_DRIVER && veh->source->chassis.vehicle_class == HC_VCLASS_WARTHOG) {
        /* Authentic 3P Warthog chase-cam pitch (~5 deg downward) so chassis, spinning tires,
           and road ahead frame cleanly without affecting gunner or passenger reticle aim. */
        forward.x = (int32_t)(((int64_t)forward.x * 65286) >> 16);
        forward.y = (int32_t)(((int64_t)forward.y * 65286) >> 16);
        forward.z = -5712;
    }
#endif
    if (status == HC_NOT_READY) {
        status = hc_match_camera(&driver->game.match,actor,&eye);
        if (status == HC_OK) status = hc_match_view_direction(&driver->game.match,actor,&forward);
    }
    if (status != HC_OK) return status;
    const int64_t native[3] = {(int64_t)eye.x*16,-(int64_t)eye.z*16,(int64_t)eye.y*16};
    const int32_t aim[3] = {forward.x*16,-forward.z*16,forward.y*16};
    jo_camera camera = {.z_angle = 0};
    for (unsigned int i = 0; i < 3; ++i) {
        if (native[i] < INT32_MIN || native[i] > INT32_MAX ||
            native[i]+aim[i] < INT32_MIN || native[i]+aim[i] > INT32_MAX) return HC_CAPACITY;
        camera.viewpoint[i] = (jo_fixed)native[i];
        camera.target[i] = (jo_fixed)(native[i]+aim[i]);
    }
    *out = camera;
    return HC_OK;
}

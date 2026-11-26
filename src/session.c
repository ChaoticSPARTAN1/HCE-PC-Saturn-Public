#include "hc/session.h"

#define SESSION_SIGNATURE UINT32_C(0x48435331)

enum { PAUSE_RESUME, PAUSE_RESTART, PAUSE_CONTROLS, PAUSE_QUIT, PAUSE_ROWS };

static int valid(const HcSession *session) {
    return session && session->signature == SESSION_SIGNATURE &&
        (unsigned)session->phase <= HC_SESSION_RADIAL;
}

HcStatus hc_session_actor_color(const HcSession *session, uint8_t actor, uint8_t *out) {
    if (!valid(session) || !out || actor >= HC_ACTORS) return HC_INVALID_ARGUMENT;
    if (session->phase == HC_SESSION_MENU || actor >= session->launch.options.roster.humans) return HC_NOT_READY;
    if (actor >= HC_HUMANS || session->launch.human_port[actor] >= HC_HUMANS) return HC_INTEGRITY;
    uint8_t color = session->menu.profiles[session->launch.human_port[actor]].color;
    if (color >= HC_MENU_COLORS) return HC_INTEGRITY;
    *out = color;
    return HC_OK;
}

const char *hc_session_pause_label(unsigned row) {
    static const char *const labels[] = {"RESUME", "RESTART", "CONTROLS", "QUIT"};
    return row < PAUSE_ROWS ? labels[row] : NULL;
}

const char *hc_session_radial_label(unsigned choice) {
    static const char *const labels[] = {"CYCLE WEAPON", "PAUSE", "RESUME"};
    return choice <= HC_RADIAL_RESUME ? labels[choice] : NULL;
}

HcStatus hc_session_init(HcSession *session, const HcProfile profiles[HC_HUMANS], uint8_t owner) {
    HcSession next = {0};
    HcStatus status;

    if (!session) return HC_INVALID_ARGUMENT;
    status = hc_menu_defaults(&next.menu, profiles, owner);
    if (status != HC_OK) return status;
    next.signature = SESSION_SIGNATURE;
    *session = next;
    return HC_OK;
}

static HcStatus menu_action(HcSession *session, uint8_t port, HcMenuAction action,
                            HcSessionAction *result) {
    HcMenuState next = session->menu;
    HcStatus status;

    if (next.screen == HC_TITLE && port != next.owner &&
        (action == HC_MENU_START || action == HC_MENU_CONFIRM)) {
        status = hc_menu_set_owner(&next, port);
        if (status != HC_OK) return status;
    }
    status = hc_menu_action(&next, port, action, &result->menu);
    if (status != HC_OK) return status;

    if (result->menu.request == HC_MENU_START_MATCH) {
        if (session->launch.generation == UINT32_MAX || next.revision == UINT32_MAX) return HC_CAPACITY;
        session->launch.options = next.options;
        session->launch.game_variant = next.game_variant;
        session->launch.human_port[0] = next.options.roster.humans == 1 ? port : 0;
        session->launch.human_port[1] = next.options.roster.humans == 2 ? 1 : UINT8_MAX;
        ++session->launch.generation;
        session->phase = HC_SESSION_LOADING;
        session->backend_status = HC_NOT_READY;
        result->command = HC_SESSION_LOAD;
    }
    session->menu = next;
    return HC_OK;
}

static HcStatus paused_action(HcSession *session, HcMenuAction action, HcSessionAction *result) {
    HcStatus status;

    if (action == HC_MENU_UP) {
        session->pause_row = (uint8_t)((session->pause_row + PAUSE_ROWS - 1) % PAUSE_ROWS);
    } else if (action == HC_MENU_DOWN) {
        session->pause_row = (uint8_t)((session->pause_row + 1) % PAUSE_ROWS);
    } else if (action == HC_MENU_START ||
               (action == HC_MENU_CONFIRM && session->pause_row == PAUSE_RESUME)) {
        session->phase = HC_SESSION_PLAYING;
    } else if (action == HC_MENU_CONFIRM) {
        switch (session->pause_row) {
        case PAUSE_RESTART:
            if (session->launch.generation == UINT32_MAX) return HC_CAPACITY;
            ++session->launch.generation;
            session->restarting = 1;
            session->phase = HC_SESSION_LOADING;
            session->backend_status = HC_NOT_READY;
            result->command = HC_SESSION_LOAD;
            break;
        case PAUSE_CONTROLS:
            status = hc_menu_open(&session->menu, HC_CONTROLS);
            if (status != HC_OK) return status;
            session->previous_player = session->menu.player;
            session->previous_controls_return = session->menu.controls_return;
            session->menu.player = session->pause_port;
            session->menu.controls_return = HC_QUICK_BATTLE;
            session->menu.row[HC_CONTROLS] = 0;
            session->phase = HC_SESSION_CONTROLS;
            break;
        case PAUSE_QUIT:
            result->command = HC_SESSION_LEAVE;
            break;
        default:
            return HC_INTEGRITY;
        }
    }
    return HC_OK;
}

static void radial_action(HcSession *session, HcMenuAction action, HcSessionAction *result) {
    if (action == HC_MENU_DOWN || action == HC_MENU_LEFT) session->radial_choice = HC_RADIAL_CYCLE;
    else if (action == HC_MENU_UP) session->radial_choice = HC_RADIAL_PAUSE;
    else if (action == HC_MENU_RIGHT) session->radial_choice = HC_RADIAL_RESUME;
    else if (action == HC_MENU_START || (action == HC_MENU_CONFIRM && session->radial_choice == HC_RADIAL_PAUSE)) {
        session->pause_row = PAUSE_RESUME;
        session->phase = HC_SESSION_PAUSED;
    } else if (action == HC_MENU_BACK || action == HC_MENU_CONFIRM) {
        if (action == HC_MENU_CONFIRM && session->radial_choice == HC_RADIAL_CYCLE)
            result->command = HC_SESSION_CYCLE_WEAPON;
        session->phase = HC_SESSION_PLAYING;
    }
}

HcStatus hc_session_action(HcSession *session, uint8_t port, HcMenuAction action,
                           HcSessionAction *out) {
    HcSessionAction result = {0};
    HcStatus status = HC_OK;
    uintptr_t state_address = (uintptr_t)session;
    uintptr_t output_address = (uintptr_t)out;

    if (!valid(session) || !out || port >= HC_HUMANS || (unsigned)action > HC_MENU_START ||
        state_address > UINTPTR_MAX - sizeof(*session) || output_address > UINTPTR_MAX - sizeof(*out) ||
        (state_address < output_address + sizeof(*out) && output_address < state_address + sizeof(*session)))
        return HC_INVALID_ARGUMENT;
    if (session->leaving) return HC_NOT_READY;

    switch (session->phase) {
    case HC_SESSION_MENU:
        status = menu_action(session, port, action, &result);
        break;
    case HC_SESSION_PAUSED:
        if (port != session->pause_port) return HC_NOT_READY;
        status = paused_action(session, action, &result);
        break;
    case HC_SESSION_CONTROLS:
        if (port != session->pause_port) return HC_NOT_READY;
        status = hc_menu_action(&session->menu, session->menu.owner, action, &result.menu);
        if (status == HC_OK && session->menu.screen == HC_QUICK_BATTLE) {
            session->menu.player = session->previous_player;
            session->menu.controls_return = session->previous_controls_return;
            session->phase = HC_SESSION_PAUSED;
        }
        break;
    case HC_SESSION_RADIAL:
        if (port != session->pause_port) return HC_NOT_READY;
        radial_action(session,action,&result);
        break;
    case HC_SESSION_RESULTS:
        if (port != session->menu.owner) return HC_NOT_READY;
        if (action == HC_MENU_CONFIRM || action == HC_MENU_START) result.command = HC_SESSION_LEAVE;
        break;
    default:
        return HC_NOT_READY;
    }
    if (status != HC_OK) return status;
    if (result.command == HC_SESSION_LEAVE) {
        if (session->menu.revision == UINT32_MAX) return HC_CAPACITY;
        session->leaving = 1;
        session->backend_status = HC_NOT_READY;
    }
    *out = result;
    return status;
}

HcStatus hc_session_loaded(HcSession *session, uint32_t generation, HcStatus result) {
    HcStatus status;

    if (!valid(session) || (unsigned)result > HC_SCOPE_UNRESOLVED) return HC_INVALID_ARGUMENT;
    if (session->phase != HC_SESSION_LOADING || session->launch.generation != generation ||
        result == HC_NOT_READY) return HC_NOT_READY;
    if (!session->restarting) {
        status = hc_menu_clear_request(&session->menu);
        if (status != HC_OK) return status;
    }
    session->backend_status = result;
    if (result == HC_OK) session->phase = HC_SESSION_PLAYING;
    else session->phase = session->restarting ? HC_SESSION_PAUSED : HC_SESSION_MENU;
    session->restarting = 0;
    return HC_OK;
}

HcStatus hc_session_pause(HcSession *session, uint8_t port) {
    if (!valid(session) || port >= HC_HUMANS) return HC_INVALID_ARGUMENT;
    if (session->phase != HC_SESSION_PLAYING ||
        (port != session->launch.human_port[0] && port != session->launch.human_port[1]))
        return HC_NOT_READY;
    session->pause_port = port;
    session->pause_row = PAUSE_RESUME;
    session->phase = HC_SESSION_PAUSED;
    return HC_OK;
}

HcStatus hc_session_radial(HcSession *session, uint8_t port) {
    if (!valid(session) || port >= HC_HUMANS) return HC_INVALID_ARGUMENT;
    if (session->phase != HC_SESSION_PLAYING || !session->launch.options.radial_weapon_cycle ||
        (port != session->launch.human_port[0] && port != session->launch.human_port[1]))
        return HC_NOT_READY;
    session->pause_port = port;
    session->radial_choice = HC_RADIAL_CYCLE;
    session->phase = HC_SESSION_RADIAL;
    return HC_OK;
}

HcStatus hc_session_match_finished(HcSession *session) {
    if (!valid(session)) return HC_INVALID_ARGUMENT;
    if (session->phase != HC_SESSION_PLAYING) return HC_NOT_READY;
    session->phase = HC_SESSION_RESULTS;
    return HC_OK;
}

HcStatus hc_session_left(HcSession *session, uint8_t port, HcStatus result) {
    HcStatus status;

    if (!valid(session) || port >= HC_HUMANS || (unsigned)result > HC_SCOPE_UNRESOLVED)
        return HC_INVALID_ARGUMENT;
    if (!session->leaving || result == HC_NOT_READY ||
        !((session->phase == HC_SESSION_PAUSED && port == session->pause_port) ||
          (session->phase == HC_SESSION_RESULTS && port == session->menu.owner))) return HC_NOT_READY;
    if (result == HC_OK) {
        status = hc_menu_open(&session->menu, HC_MAIN);
        if (status != HC_OK) return status;
        session->phase = HC_SESSION_MENU;
    }
    session->backend_status = result;
    session->leaving = 0;
    return HC_OK;
}

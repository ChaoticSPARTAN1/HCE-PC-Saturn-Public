#ifndef HC_SESSION_H
#define HC_SESSION_H

#include "hc/menu.h"

typedef enum {
    HC_SESSION_MENU, HC_SESSION_LOADING, HC_SESSION_PLAYING,
    HC_SESSION_PAUSED, HC_SESSION_CONTROLS, HC_SESSION_RESULTS, HC_SESSION_RADIAL
} HcSessionPhase;

typedef enum { HC_SESSION_IDLE, HC_SESSION_LOAD, HC_SESSION_LEAVE, HC_SESSION_CYCLE_WEAPON } HcSessionCommand;

typedef enum { HC_RADIAL_CYCLE, HC_RADIAL_PAUSE, HC_RADIAL_RESUME } HcRadialChoice;

typedef struct {
    HcMatchOptions options;
    uint8_t human_port[HC_HUMANS];
    uint32_t generation;
    uint8_t game_variant;
} HcSessionLaunch;

typedef struct {
    HcMenuResult menu;
    HcSessionCommand command;
} HcSessionAction;

typedef struct {
    HcMenuState menu;
    HcSessionLaunch launch;
    HcSessionPhase phase;
    HcStatus backend_status;
    uint32_t signature;
    uint8_t pause_port, pause_row, radial_choice, restarting, leaving, previous_player;
    HcScreen previous_controls_return;
} HcSession;

/* Serialized master-thread lifecycle. A load command exposes a generation and
   immutable launch settings. A failed restart preserves the paused match;
   the backend must stage replacement state until it accepts the new load. */
HcStatus hc_session_init(HcSession *, const HcProfile [HC_HUMANS], uint8_t owner);
HcStatus hc_session_action(HcSession *, uint8_t port, HcMenuAction, HcSessionAction *);
HcStatus hc_session_loaded(HcSession *, uint32_t generation, HcStatus result);
HcStatus hc_session_pause(HcSession *, uint8_t port);
HcStatus hc_session_radial(HcSession *, uint8_t port);
HcStatus hc_session_match_finished(HcSession *);
/* Complete a leave command after the backend has released the match. */
HcStatus hc_session_left(HcSession *, uint8_t port, HcStatus result);
/* Read a local actor's committed profile color through its launch port. */
HcStatus hc_session_actor_color(const HcSession *, uint8_t actor, uint8_t *out);
const char *hc_session_pause_label(unsigned row);
const char *hc_session_radial_label(unsigned choice);

#endif

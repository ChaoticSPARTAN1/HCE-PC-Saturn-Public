#ifndef HC_MATCH_VOICE_H
#define HC_MATCH_VOICE_H

#include "hc/sim.h"

enum { HC_DEATH_VOICE_VARIANTS = 5 };

/* Ordinals in the original multiplayer sound table. Biped dialogue follows it. */
typedef enum {
    HC_VOICE_PLAY_BALL = 0,
    HC_VOICE_GAME_OVER = 1,
    HC_VOICE_ONE_MINUTE_TO_WIN = 2,
    HC_VOICE_THIRTY_SECONDS_TO_WIN = 3,
    HC_VOICE_RED_ONE_MINUTE = 4,
    HC_VOICE_RED_THIRTY_SECONDS = 5,
    HC_VOICE_BLUE_ONE_MINUTE = 6,
    HC_VOICE_BLUE_THIRTY_SECONDS = 7,
    HC_VOICE_BLUE_FLAG_TAKEN = 8,
    HC_VOICE_BLUE_FLAG_RETURNED = 9,
    HC_VOICE_BLUE_FLAG_CAPTURED = 10,
    HC_VOICE_RED_FLAG_TAKEN = 11,
    HC_VOICE_RED_FLAG_RETURNED = 12,
    HC_VOICE_RED_FLAG_CAPTURED = 13,
    HC_VOICE_DOUBLE_KILL = 14,
    HC_VOICE_TRIPLE_KILL = 15,
    HC_VOICE_KILLTACULAR = 16,
    HC_VOICE_RUNNING_RIOT = 17,
    HC_VOICE_KILLING_SPREE = 18,
    HC_VOICE_ODDBALL = 19,
    HC_VOICE_RACE = 20,
    HC_VOICE_SLAYER = 21,
    HC_VOICE_CAPTURE_THE_FLAG = 22,
    HC_VOICE_WARTHOG = 23,
    HC_VOICE_GHOST = 24,
    HC_VOICE_SCORPION = 25,
    HC_VOICE_COUNTDOWN_TIMER = 26,
    HC_VOICE_TELEPORTER_ACTIVATE = 27,
    HC_VOICE_FLAG_FAILURE = 28,
    HC_VOICE_RESPAWN_COUNTDOWN = 29,
    HC_VOICE_HILL_MOVE = 30,
    HC_VOICE_RESPAWN = 31,
    HC_VOICE_TEAM_KOTH = 32,
    HC_VOICE_TEAM_ODDBALL = 33,
    HC_VOICE_TEAM_RACE = 34,
    HC_VOICE_TEAM_SLAYER = 35,
    HC_VOICE_KING_OF_THE_HILL = 36,
    HC_VOICE_BLUE_TEAM_CTF = 37,
    HC_VOICE_RED_TEAM_CTF = 38,
    HC_VOICE_HILL_CONTESTED = 39,
    HC_VOICE_HILL_CONTROLLED = 40,
    HC_VOICE_HILL_OCCUPIED = 41,
    HC_VOICE_COUNTDOWN_TIMER_END = 42,
    HC_VOICE_DEATH_QUIET = 44
} HcMatchVoice;

typedef enum {
    HC_VOICE_PRIO_AMBIENT = 0,
    HC_VOICE_PRIO_STATUS = 1,
    HC_VOICE_PRIO_OBJECTIVE = 2,
    HC_VOICE_PRIO_CRITICAL = 3
} HcMatchVoicePriority;

typedef struct {
    uint32_t last_kill[HC_ACTORS];
    uint16_t streak[HC_ACTORS];
    uint8_t chain[HC_ACTORS];
    uint8_t death_cursor;
    uint8_t time_announced;
    uint8_t hill_owner;
    uint16_t hill_ticks;
    uint16_t flag_ticks[HC_CTF_TEAMS];
    uint16_t previous_score[HC_ACTORS];
    uint8_t pending_returns, spawn_tail;
} HcMatchVoiceState;

typedef struct {
    HcCollisionPoint position;
    uint32_t tick;
    uint8_t cue, listeners, variant, priority;
} HcMatchVoiceEvent;

typedef void (*HcMatchVoiceEmit)(void *, const HcMatchVoiceEvent *);

HcMatchVoicePriority hc_match_voice_priority(HcMatchVoice cue);

/* Consume each successfully committed match tick once. A paused match emits no cues. */
void hc_match_voice_tick(HcMatchVoiceState *, const HcMatch *, const HcMatchEvents *,
                         HcMatchVoiceEmit, void *);

#endif

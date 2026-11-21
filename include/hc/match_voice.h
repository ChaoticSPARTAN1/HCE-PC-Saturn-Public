#ifndef HC_MATCH_VOICE_H
#define HC_MATCH_VOICE_H

#include "hc/sim.h"

/* Ordinals in the original multiplayer sound table. Biped dialogue follows it. */
typedef enum {
    HC_VOICE_GAME_OVER = 1,
    HC_VOICE_BLUE_FLAG_TAKEN = 8, HC_VOICE_BLUE_FLAG_RETURNED, HC_VOICE_BLUE_FLAG_CAPTURED,
    HC_VOICE_RED_FLAG_TAKEN, HC_VOICE_RED_FLAG_RETURNED, HC_VOICE_RED_FLAG_CAPTURED,
    HC_VOICE_DOUBLE_KILL = 14, HC_VOICE_TRIPLE_KILL, HC_VOICE_KILLTACULAR,
    HC_VOICE_RUNNING_RIOT, HC_VOICE_KILLING_SPREE,
    HC_VOICE_SLAYER = 21, HC_VOICE_CAPTURE_THE_FLAG = 22,
    HC_VOICE_RESPAWN_COUNTDOWN = 29, HC_VOICE_RESPAWN = 31,
    HC_VOICE_DEATH_QUIET = 44
} HcMatchVoice;

typedef struct {
    uint32_t last_kill[HC_ACTORS];
    uint16_t streak[HC_ACTORS];
    uint8_t chain[HC_ACTORS];
} HcMatchVoiceState;

typedef struct {
    HcCollisionPoint position;
    uint32_t tick;
    uint8_t cue, listeners;
} HcMatchVoiceEvent;

typedef void (*HcMatchVoiceEmit)(void *, const HcMatchVoiceEvent *);

/* Consume each successfully committed match tick once. A paused match emits no cues. */
void hc_match_voice_tick(HcMatchVoiceState *, const HcMatch *, const HcMatchEvents *,
                         HcMatchVoiceEmit, void *);

#endif

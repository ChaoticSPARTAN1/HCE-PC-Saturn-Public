#include "hc/match_voice.h"

static void emit(HcMatchVoiceEmit output, void *context, uint32_t tick, HcMatchVoice cue,
                 uint8_t listeners, HcCollisionPoint position)
{
    if (listeners) {
        const HcMatchVoiceEvent event = {position, tick, (uint8_t)cue, listeners};
        output(context,&event);
    }
}

void hc_match_voice_tick(HcMatchVoiceState *state, const HcMatch *match,
                         const HcMatchEvents *events, HcMatchVoiceEmit output, void *context)
{
    const uint32_t second = match->config.rules->tick_hz;
    const HcCollisionPoint center = {0};
    uint8_t humans = 0, countdown = 0, respawn = 0;

    for (unsigned slot = 0; slot < HC_ACTORS; ++slot) {
        const HcMatchActor *actor = &match->actors[slot];
        if (actor->kind != HC_HUMAN) continue;
        humans |= 1u << slot;
        if (match->phase != HC_MATCH_RUNNING || actor->alive || actor->respawn_at <= match->tick)
            continue;
        const uint32_t remaining = actor->respawn_at - match->tick;
        if (remaining == 3*second || remaining == 2*second || remaining == second)
            countdown |= 1u << slot;
    }
    if (match->phase == HC_MATCH_RUNNING && match->tick == 2*second)
        emit(output,context,match->tick,match->config.mode == HC_GAME_CTF ?
             HC_VOICE_CAPTURE_THE_FLAG : HC_VOICE_SLAYER,humans,center);
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->team < HC_CTF_TEAMS) {
            unsigned cue = 0;
            if (event->kind == HC_MATCH_FLAG_TAKEN) cue = HC_VOICE_BLUE_FLAG_TAKEN;
            else if (event->kind == HC_MATCH_FLAG_RETURNED) cue = HC_VOICE_BLUE_FLAG_RETURNED;
            else if (event->kind == HC_MATCH_FLAG_CAPTURED) cue = HC_VOICE_BLUE_FLAG_CAPTURED;
            if (cue) {
                if (!event->team) cue += 3;
                emit(output,context,match->tick,(HcMatchVoice)cue,humans,center);
            }
        }
        if (event->kind == HC_MATCH_SPAWNED && event->actor < HC_ACTORS) {
            respawn |= humans & (1u << event->actor);
            continue;
        }
        if (event->kind != HC_MATCH_DIED || event->target >= HC_ACTORS) continue;
        state->chain[event->target] = 0;
        state->streak[event->target] = 0;
        emit(output,context,match->tick,HC_VOICE_DEATH_QUIET,humans,event->position);
        const unsigned killer = event->actor;
        if (killer >= HC_ACTORS || killer == event->target) continue;
        if (match->config.mode == HC_GAME_CTF &&
            match->actors[killer].team == match->actors[event->target].team) continue;
        if (state->chain[killer] && match->tick - state->last_kill[killer] <= 4*second) {
            if (state->chain[killer] < 4) ++state->chain[killer];
        } else {
            state->chain[killer] = 1;
        }
        state->last_kill[killer] = match->tick;
        if (state->streak[killer] < UINT16_MAX) ++state->streak[killer];
        const uint8_t listener = humans & (1u << killer);
        const unsigned chain = state->chain[killer], streak = state->streak[killer];
        if (chain >= 2) emit(output,context,match->tick,HC_VOICE_DOUBLE_KILL+chain-2,listener,center);
        else if (streak == 5) emit(output,context,match->tick,HC_VOICE_KILLING_SPREE,listener,center);
        else if (streak && streak % 5 == 0) emit(output,context,match->tick,HC_VOICE_RUNNING_RIOT,listener,center);
    }
    if (match->phase == HC_MATCH_FINISHED) emit(output,context,match->tick,HC_VOICE_GAME_OVER,humans,center);
    else {
        emit(output,context,match->tick,HC_VOICE_RESPAWN_COUNTDOWN,countdown,center);
        emit(output,context,match->tick,HC_VOICE_RESPAWN,respawn,center);
    }
}

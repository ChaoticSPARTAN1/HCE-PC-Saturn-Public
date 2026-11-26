#include "hc/match_voice.h"

HcMatchVoicePriority hc_match_voice_priority(HcMatchVoice cue)
{
    switch (cue) {
    case HC_VOICE_GAME_OVER:
    case HC_VOICE_BLUE_FLAG_CAPTURED:
    case HC_VOICE_RED_FLAG_CAPTURED:
        return HC_VOICE_PRIO_CRITICAL;
    case HC_VOICE_BLUE_FLAG_TAKEN:
    case HC_VOICE_RED_FLAG_TAKEN:
    case HC_VOICE_DOUBLE_KILL:
    case HC_VOICE_TRIPLE_KILL:
    case HC_VOICE_KILLTACULAR:
    case HC_VOICE_KILLING_SPREE:
    case HC_VOICE_RUNNING_RIOT:
        return HC_VOICE_PRIO_OBJECTIVE;
    case HC_VOICE_FLAG_DROPPED:
    case HC_VOICE_BLUE_FLAG_RETURNED:
    case HC_VOICE_RED_FLAG_RETURNED:
    case HC_VOICE_ONE_MINUTE_TO_WIN:
    case HC_VOICE_THIRTY_SECONDS_TO_WIN:
    case HC_VOICE_RED_ONE_MINUTE:
    case HC_VOICE_RED_THIRTY_SECONDS:
    case HC_VOICE_BLUE_ONE_MINUTE:
    case HC_VOICE_BLUE_THIRTY_SECONDS:
        return HC_VOICE_PRIO_STATUS;
    default:
        return HC_VOICE_PRIO_AMBIENT;
    }
}

static void emit_variant(HcMatchVoiceEmit output, void *context, uint32_t tick, HcMatchVoice cue,
                         uint8_t listeners, uint8_t variant, HcCollisionPoint position)
{
    if (listeners) {
        const HcMatchVoiceEvent event = {
            position, tick, (uint8_t)cue, listeners, variant, (uint8_t)hc_match_voice_priority(cue)
        };
        output(context,&event);
    }
}

static void emit(HcMatchVoiceEmit output, void *context, uint32_t tick, HcMatchVoice cue,
                 uint8_t listeners, HcCollisionPoint position)
{
    emit_variant(output,context,tick,cue,listeners,0,position);
}

static HcMatchVoice start_gametype_cue(const HcMatchConfig *config)
{
    if (config->variant == HC_MODE_CTF ||
        (config->variant == HC_MODE_DEFAULT && config->mode == HC_GAME_CTF))
        return HC_VOICE_CAPTURE_THE_FLAG;
    if (config->variant == HC_MODE_TEAM_SLAYER) return HC_VOICE_TEAM_SLAYER;
    if (config->variant == HC_MODE_KOTH) return HC_VOICE_KING_OF_THE_HILL;
    if (config->variant == HC_MODE_ODDBALL) return HC_VOICE_ODDBALL;
    return HC_VOICE_SLAYER;
}

static int is_team_match(const HcMatchConfig *config)
{
    return config->mode == HC_GAME_CTF ||
           config->variant == HC_MODE_CTF ||
           config->variant == HC_MODE_TEAM_SLAYER;
}

void hc_match_voice_tick(HcMatchVoiceState *state, const HcMatch *match,
                         const HcMatchEvents *events, HcMatchVoiceEmit output, void *context)
{
    const uint32_t second = match->config.rules->tick_hz;
    const HcCollisionPoint center = {0};
    const int team_match = is_team_match(&match->config);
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
    if (match->phase == HC_MATCH_RUNNING && match->tick == 2*second && !(state->time_announced & 0x80u)) {
        state->time_announced |= 0x80u;
        emit(output,context,match->tick,start_gametype_cue(&match->config),humans,center);
    }
    if (match->phase == HC_MATCH_RUNNING && match->config.time_limit_ticks > match->tick) {
        const uint32_t remaining = match->config.time_limit_ticks - match->tick;
        if (remaining == 60u*second && !(state->time_announced & 1u)) {
            HcMatchVoice cue = HC_VOICE_ONE_MINUTE_TO_WIN;
            if (team_match && match->team_score[0] != match->team_score[1])
                cue = match->team_score[0] > match->team_score[1] ?
                    HC_VOICE_RED_ONE_MINUTE : HC_VOICE_BLUE_ONE_MINUTE;
            state->time_announced |= 1u;
            emit(output,context,match->tick,cue,humans,center);
        } else if (remaining == 30u*second && !(state->time_announced & 2u)) {
            HcMatchVoice cue = HC_VOICE_THIRTY_SECONDS_TO_WIN;
            if (team_match && match->team_score[0] != match->team_score[1])
                cue = match->team_score[0] > match->team_score[1] ?
                    HC_VOICE_RED_THIRTY_SECONDS : HC_VOICE_BLUE_THIRTY_SECONDS;
            state->time_announced |= 2u;
            emit(output,context,match->tick,cue,humans,center);
        }
    }
    if (match->phase == HC_MATCH_RUNNING && match->config.variant == HC_MODE_KOTH &&
        match->config.hill_radius > 0) {
        const int64_t r2 = (int64_t)match->config.hill_radius * match->config.hill_radius;
        unsigned inside = 0;
        uint8_t human_inside = 0;
        for (unsigned slot = 0; slot < HC_ACTORS; ++slot) {
            const HcMatchActor *actor = &match->actors[slot];
            if (actor->kind == HC_EMPTY || !actor->alive) continue;
            const int64_t dx = (int64_t)actor->position.x - match->config.hill_position.x;
            const int64_t dy = (int64_t)actor->position.y - match->config.hill_position.y;
            if (dx*dx + dy*dy <= r2) {
                ++inside;
                if (actor->kind == HC_HUMAN) human_inside = 1;
            }
        }
        uint8_t next_hill = !inside ? 0u : (inside > 1u ? 3u : (human_inside ? 1u : 2u));
        if (next_hill && next_hill != state->hill_state) {
            HcMatchVoice cue = next_hill == 3u ? HC_VOICE_HILL_CONTESTED :
                (next_hill == 1u ? HC_VOICE_HILL_CONTROLLED : HC_VOICE_HILL_OCCUPIED);
            emit(output,context,match->tick,cue,humans,center);
        }
        state->hill_state = next_hill;
    }
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->team < HC_CTF_TEAMS) {
            unsigned cue = 0;
            if (event->kind == HC_MATCH_FLAG_TAKEN) cue = HC_VOICE_BLUE_FLAG_TAKEN;
            else if (event->kind == HC_MATCH_FLAG_RETURNED) cue = HC_VOICE_BLUE_FLAG_RETURNED;
            else if (event->kind == HC_MATCH_FLAG_CAPTURED) cue = HC_VOICE_BLUE_FLAG_CAPTURED;
            else if (event->kind == HC_MATCH_FLAG_DROPPED) {
                emit(output,context,match->tick,HC_VOICE_FLAG_DROPPED,humans,center);
            }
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
        if (match->actors[event->target].kind == HC_HUMAN) {
            const uint8_t death_variant = (uint8_t)(state->death_cursor % HC_DEATH_VOICE_VARIANTS);
            state->death_cursor = (uint8_t)((death_variant + 1u + (match->tick & 3u)) % HC_DEATH_VOICE_VARIANTS);
            emit_variant(output,context,match->tick,HC_VOICE_DEATH_QUIET,
                         (uint8_t)(humans & (1u << event->target)),death_variant,event->position);
        }
        const unsigned killer = event->actor;
        if (killer >= HC_ACTORS || killer == event->target) continue;
        if (team_match &&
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
        if (chain >= 2) emit(output,context,match->tick,(HcMatchVoice)(HC_VOICE_DOUBLE_KILL+chain-2),listener,center);
        else if (streak == 5) emit(output,context,match->tick,HC_VOICE_KILLING_SPREE,listener,center);
        else if (streak && streak % 5 == 0) emit(output,context,match->tick,HC_VOICE_RUNNING_RIOT,listener,center);
    }
    if (match->phase == HC_MATCH_FINISHED) emit(output,context,match->tick,HC_VOICE_GAME_OVER,humans,center);
    else {
        emit(output,context,match->tick,HC_VOICE_RESPAWN_COUNTDOWN,countdown,center);
        emit(output,context,match->tick,HC_VOICE_RESPAWN,respawn,center);
    }
}

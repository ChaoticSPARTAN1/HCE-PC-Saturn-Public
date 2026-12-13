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
    case HC_VOICE_FLAG_FAILURE:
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
    if (state->time_announced & 0x40u) return;
    const int team_match = is_team_match(&match->config);
    const int ctf = match->config.variant == HC_MODE_CTF ||
        (match->config.variant == HC_MODE_DEFAULT && match->config.mode == HC_GAME_CTF);
    uint8_t humans = 0, countdown = 0, respawn = 0, protect_spawn = 0;
    /* The longest return in either edition is 49,920 frames. All nineteen
       maps use a 5,120-frame spawn tone. Both play at 22,050 Hz. */
    enum { PCM_HZ = 22050, RETURN_FRAMES = 49920, SPAWN_FRAMES = 5120 };

    for (unsigned slot = 0; slot < HC_ACTORS; ++slot) {
        const HcMatchActor *actor = &match->actors[slot];
        if (actor->kind != HC_HUMAN) continue;
        humans |= 1u << slot;
        if (match->phase != HC_MATCH_RUNNING || actor->alive) continue;
        const uint32_t remaining = actor->respawn_at > match->tick ? actor->respawn_at - match->tick : 0;
        if (ctf && remaining <= 3u*second + (RETURN_FRAMES*second + PCM_HZ-1u)/PCM_HZ)
            protect_spawn = 1;
        if (remaining == 3*second || remaining == 2*second || remaining == second)
            countdown |= 1u << slot;
    }
    if (match->phase == HC_MATCH_RUNNING && match->tick == 2*second && !(state->time_announced & 0x80u)) {
        state->time_announced |= 0x80u;
        emit(output,context,match->tick,start_gametype_cue(&match->config),humans,center);
    }
    if (match->phase == HC_MATCH_RUNNING && match->config.variant == HC_MODE_ODDBALL &&
        (state->time_announced & 0x80u) && !(state->time_announced & 1u)) {
        /* The single-ball variant starts with the ball already available. */
        state->time_announced |= 1u;
        emit(output,context,match->tick,HC_VOICE_PLAY_BALL,humans,center);
    }
    if (match->phase == HC_MATCH_RUNNING && ctf) {
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) {
            if (match->flags[team].state != HC_FLAG_CARRIED) state->flag_ticks[team] = 0;
            else if (++state->flag_ticks[team] > 20u * second) {
                state->flag_ticks[team] = 0;
                emit(output,context,match->tick,team ? HC_VOICE_RED_FLAG_TAKEN :
                     HC_VOICE_BLUE_FLAG_TAKEN,humans,center);
            }
        }
    }
    /* Timed objectives score in whole seconds. The warnings follow the
       player's remaining possession time, independent of the match clock. */
    if (match->phase == HC_MATCH_RUNNING &&
        (match->config.variant == HC_MODE_KOTH || match->config.variant == HC_MODE_ODDBALL)) {
        for (unsigned slot = 0; slot < HC_ACTORS; ++slot) {
            const HcMatchActor *actor = &match->actors[slot];
            const unsigned score = actor->score;
            if (actor->kind == HC_EMPTY || state->previous_score[slot] == score) continue;
            state->previous_score[slot] = (uint16_t)score;
            if (!score || score >= match->config.score_limit) continue;
            const unsigned left = match->config.score_limit - score;
            if (left == 60 || left == 30)
                emit(output,context,match->tick,left == 60 ? HC_VOICE_ONE_MINUTE_TO_WIN :
                     HC_VOICE_THIRTY_SECONDS_TO_WIN,humans,center);
            if (score % 5u == 0)
                emit(output,context,match->tick,HC_VOICE_COUNTDOWN_TIMER_END,humans,center);
        }
    }
    if (match->phase == HC_MATCH_RUNNING && match->config.variant == HC_MODE_KOTH &&
        (match->config.objectives || match->config.hill_radius > 0)) {
        unsigned inside = 0;
        uint8_t owner = 0;
        for (unsigned slot = 0; slot < HC_ACTORS; ++slot) {
            const HcMatchActor *actor = &match->actors[slot];
            if (actor->kind == HC_EMPTY || !actor->alive) continue;
            if (hc_match_in_hill(&match->config, actor->position)) {
                ++inside;
                owner = (uint8_t)(slot + 1u);
            }
        }
        if (inside > 1u) {
            if (state->hill_ticks >= 10u * second)
                emit(output,context,match->tick,HC_VOICE_HILL_CONTESTED,humans,center);
            owner = 0;
        }
        if (!owner || owner != state->hill_owner) state->hill_ticks = 0;
        else if (state->hill_ticks <= 10u * second && ++state->hill_ticks == 10u * second)
            emit(output,context,match->tick,HC_VOICE_HILL_CONTROLLED,humans,center);
        state->hill_owner = owner;
    }
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (ctf && event->team < HC_CTF_TEAMS) {
            unsigned cue = 0;
            if (event->kind == HC_MATCH_FLAG_RETURNED) {
                state->pending_returns |= (uint8_t)(1u << event->team);
            } else if (event->kind == HC_MATCH_FLAG_TAKEN || event->kind == HC_MATCH_FLAG_CAPTURED) {
                /* Take and score identify the carrier team, return identifies the flag. */
                state->pending_returns &= (uint8_t)~(1u << (event->team ^ 1u));
                cue = event->kind == HC_MATCH_FLAG_TAKEN ? HC_VOICE_BLUE_FLAG_TAKEN :
                    HC_VOICE_BLUE_FLAG_CAPTURED;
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
    if (ctf && match->phase == HC_MATCH_RUNNING) {
        if (respawn) state->spawn_tail = (uint8_t)((SPAWN_FRAMES*second + PCM_HZ-1u)/PCM_HZ);
        else if (state->spawn_tail) --state->spawn_tail;
        if (state->pending_returns && !protect_spawn && !state->spawn_tail) {
            for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) {
                if ((state->pending_returns & (1u << team)) && match->flags[team].state == HC_FLAG_AT_BASE)
                    emit(output,context,match->tick,team ? HC_VOICE_BLUE_FLAG_RETURNED :
                         HC_VOICE_RED_FLAG_RETURNED,humans,center);
            }
            state->pending_returns = 0;
        }
    }
    if (match->phase == HC_MATCH_FINISHED) {
        state->pending_returns = 0;
        state->time_announced |= 0x40u;
        emit(output,context,match->tick,HC_VOICE_GAME_OVER,humans,center);
    } else {
        emit(output,context,match->tick,HC_VOICE_RESPAWN_COUNTDOWN,countdown,center);
        emit(output,context,match->tick,HC_VOICE_RESPAWN,respawn,center);
    }
}

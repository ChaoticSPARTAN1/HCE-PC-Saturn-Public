#include <assert.h>
#include "hc/match_voice.h"

typedef struct { HcMatchVoiceEvent items[12]; unsigned count; } VoiceLog;

static void record(void *context, const HcMatchVoiceEvent *event)
{
    VoiceLog *log = context;
    assert(log->count < 12);
    log->items[log->count++] = *event;
}

static void expect(const VoiceLog *log, unsigned i, unsigned cue, unsigned listeners)
{
    assert(i < log->count);
    assert(log->items[i].cue == cue && log->items[i].listeners == listeners);
}

static void return_during_respawn(void)
{
    const HcMatchRules rules = {.tick_hz = 30};
    HcMatch match = {.config = {.rules = &rules, .variant = HC_MODE_CTF}, .phase = HC_MATCH_RUNNING};
    HcMatchVoiceState state = {0};
    HcMatchEvent items[2] = {0};
    HcMatchEvents events = {items,2,0};
    VoiceLog log = {0};
    match.actors[0] = (HcMatchActor){.kind = HC_HUMAN, .respawn_at = 1276};
    match.actors[1] = (HcMatchActor){.kind = HC_HUMAN, .alive = 1};
    /* A return occurs between the second and last beep, on the same
       timeline as a carrier death in a controller-driven match. */
    for (match.tick = 1186; match.tick < 1300; ++match.tick) {
        events.count = 0;
        if (match.tick == 1219) {
            events.count = 1;
            items[0] = (HcMatchEvent){.kind = HC_MATCH_FLAG_RETURNED, .team = 1};
        } else if (match.tick == 1276) {
            match.actors[0].alive = 1;
            events.count = 1;
            items[0] = (HcMatchEvent){.kind = HC_MATCH_SPAWNED, .actor = 0};
        }
        hc_match_voice_tick(&state,&match,&events,record,&log);
    }
    assert(log.count == 5 && state.pending_returns == 0);
    for (unsigned i=0; i<3; ++i) {
        expect(&log,i,HC_VOICE_RESPAWN_COUNTDOWN,1);
        assert(log.items[i].tick == 1186u + 30u*i);
    }
    expect(&log,3,HC_VOICE_RESPAWN,1);
    expect(&log,4,HC_VOICE_BLUE_FLAG_RETURNED,3);
    assert(log.items[4].tick == 1283);

    /* A retake by red cancels the blue return, even during player two's countdown. */
    log.count = 0;
    match.actors[1].alive = 0;
    match.actors[1].respawn_at = match.tick + 110;
    items[0] = (HcMatchEvent){.kind = HC_MATCH_FLAG_RETURNED, .team = 1};
    events.count = 1;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 0 && state.pending_returns == 2);
    ++match.tick;
    items[0] = (HcMatchEvent){.kind = HC_MATCH_FLAG_TAKEN, .team = 0};
    match.flags[1].state = HC_FLAG_CARRIED;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 1 && !state.pending_returns);
    expect(&log,0,HC_VOICE_RED_FLAG_TAKEN,3);

    /* A dead bot cannot postpone a human listener's call. */
    match.actors[1].kind = HC_BOT;
    items[0] = (HcMatchEvent){.kind = HC_MATCH_FLAG_RETURNED, .team = 0};
    ++match.tick;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,1,HC_VOICE_RED_FLAG_RETURNED,1);

    /* Returns held for a spawn must not follow the end of the match. */
    match.actors[1].kind = HC_HUMAN;
    ++match.tick;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(state.pending_returns == 1);
    match.phase = HC_MATCH_FINISHED;
    events.count = 0;
    ++match.tick;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,2,HC_VOICE_GAME_OVER,3);
    assert(!state.pending_returns && log.count == 3);
}

int main(void)
{
    return_during_respawn();
    const HcMatchRules rules = {.tick_hz = 30};
    HcMatch match = {.config.rules = &rules, .phase = HC_MATCH_RUNNING};
    HcMatchVoiceState state = {0};
    HcMatchEvent items[2] = {{.kind = HC_MATCH_DIED, .actor = 0, .target = 2,
                             .position = {1,2,3}}};
    HcMatchEvents events = {items,2,0};
    VoiceLog log = {0};

    match.actors[0] = (HcMatchActor){.kind = HC_HUMAN,.alive = 1};
    match.actors[1] = (HcMatchActor){.kind = HC_HUMAN,.alive = 1};
    match.actors[2] = (HcMatchActor){.kind = HC_BOT,.alive = 1};
    match.tick = 59;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 0);
    match.tick++;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,0,HC_VOICE_SLAYER,3);
    /* Start-of-match gametype announcement must never repeat on same match. */
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 1);
    log.count = 0;

    match.actors[0].alive = match.actors[1].alive = match.actors[2].alive = 0;
    match.actors[0].respawn_at = match.actors[1].respawn_at = match.actors[2].respawn_at = 300;
    for (match.tick = 200; match.tick < 300; ++match.tick)
        hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 3);
    for (unsigned i = 0; i < 3; ++i) expect(&log,i,HC_VOICE_RESPAWN_COUNTDOWN,3);

    items[0] = (HcMatchEvent){.kind = HC_MATCH_SPAWNED, .actor = 1};
    items[1] = (HcMatchEvent){.kind = HC_MATCH_SPAWNED, .actor = 2};
    events.count = 2;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,3,HC_VOICE_RESPAWN,2);
    assert(log.count == 4);
    log.count = 0;

    events.count = 1;
    /* AI bot death must NOT emit HC_VOICE_DEATH_QUIET, while still tracking killer streak/chain. */
    items[0] = (HcMatchEvent){.kind = HC_MATCH_DIED,.actor = 0,.target = 2,.position = {1,2,3}};
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 0);
    match.tick += 120;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,0,HC_VOICE_DOUBLE_KILL,1);
    match.tick++;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,1,HC_VOICE_TRIPLE_KILL,1);
    match.tick += 121;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 2);
    match.tick += 121;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,2,HC_VOICE_KILLING_SPREE,1);
    /* Human death emits HC_VOICE_DEATH_QUIET ONLY to that dying human's listener bit. */
    items[0].actor = items[0].target = 0;
    match.tick++;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,3,HC_VOICE_DEATH_QUIET,1);
    assert(log.items[3].position.z == 3);
    assert(log.count == 4 && !state.streak[0]);
    match.phase = HC_MATCH_FINISHED;
    events.count = 0;
    match.tick++;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,4,HC_VOICE_GAME_OVER,3);
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 5);

    log.count = 0;
    state = (HcMatchVoiceState){0};
    match.phase = HC_MATCH_RUNNING;
    match.config.mode = HC_GAME_CTF;
    match.actors[0].alive = match.actors[1].alive = 1;
    match.tick = 2*rules.tick_hz;
    events.count = 2;
    items[0] = (HcMatchEvent){.kind = HC_MATCH_FLAG_TAKEN,.actor = 0,.team = 0};
    items[1] = (HcMatchEvent){.kind = HC_MATCH_FLAG_RETURNED,.actor = 1,.team = 1};
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 3);
    expect(&log,0,HC_VOICE_CAPTURE_THE_FLAG,3);
    expect(&log,1,HC_VOICE_RED_FLAG_TAKEN,3);
    expect(&log,2,HC_VOICE_BLUE_FLAG_RETURNED,3);

    match.phase = HC_MATCH_FINISHED;
    match.tick++;
    events.count = 1;
    items[0] = (HcMatchEvent){.kind = HC_MATCH_FLAG_CAPTURED,.actor = 0,.team = 0};
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 5);
    expect(&log,3,HC_VOICE_RED_FLAG_CAPTURED,3);
    expect(&log,4,HC_VOICE_GAME_OVER,3);
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 5);

    /* Verify priority hierarchy across announcer tiers. */
    assert(hc_match_voice_priority(HC_VOICE_GAME_OVER) == HC_VOICE_PRIO_CRITICAL);
    assert(hc_match_voice_priority(HC_VOICE_RED_FLAG_CAPTURED) == HC_VOICE_PRIO_CRITICAL);
    assert(hc_match_voice_priority(HC_VOICE_BLUE_FLAG_CAPTURED) == HC_VOICE_PRIO_CRITICAL);
    assert(hc_match_voice_priority(HC_VOICE_DOUBLE_KILL) == HC_VOICE_PRIO_OBJECTIVE);
    assert(hc_match_voice_priority(HC_VOICE_KILLTACULAR) == HC_VOICE_PRIO_OBJECTIVE);
    assert(hc_match_voice_priority(HC_VOICE_KILLING_SPREE) == HC_VOICE_PRIO_OBJECTIVE);
    assert(hc_match_voice_priority(HC_VOICE_RUNNING_RIOT) == HC_VOICE_PRIO_OBJECTIVE);
    assert(hc_match_voice_priority(HC_VOICE_RED_FLAG_TAKEN) == HC_VOICE_PRIO_OBJECTIVE);
    assert(hc_match_voice_priority(HC_VOICE_FLAG_FAILURE) == HC_VOICE_PRIO_STATUS);
    assert(hc_match_voice_priority(HC_VOICE_BLUE_FLAG_RETURNED) == HC_VOICE_PRIO_STATUS);
    assert(hc_match_voice_priority(HC_VOICE_ONE_MINUTE_TO_WIN) == HC_VOICE_PRIO_STATUS);
    assert(hc_match_voice_priority(HC_VOICE_SLAYER) == HC_VOICE_PRIO_AMBIENT);
    assert(hc_match_voice_priority(HC_VOICE_HILL_OCCUPIED) == HC_VOICE_PRIO_AMBIENT);

    /* Cue 28 is a failed capture, never a voluntary flag release. */
    log.count = 0;
    state = (HcMatchVoiceState){0};
    match.phase = HC_MATCH_RUNNING;
    match.config.mode = HC_GAME_CTF;
    match.config.variant = HC_MODE_CTF;
    match.tick = 100;
    events.count = 1;
    items[0] = (HcMatchEvent){.kind = HC_MATCH_FLAG_DROPPED, .actor = 0, .team = 1};
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 0);
    events.count = 0;
    match.flags[0].state = HC_FLAG_CARRIED;
    for (unsigned i = 0; i < 20u * rules.tick_hz; ++i) {
        ++match.tick;
        hc_match_voice_tick(&state,&match,&events,record,&log);
    }
    assert(log.count == 0);
    ++match.tick;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,0,HC_VOICE_BLUE_FLAG_TAKEN,3);
    match.flags[0].state = HC_FLAG_AT_BASE;
    ++match.tick;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(!state.flag_ticks[0]);

    /* Verify all gametype start announcements (Team Slayer, KOTH, Oddball). */
    {
        static const struct { HcMatchVariant variant; HcMatchVoice cue; } modes[] = {
            {HC_MODE_TEAM_SLAYER, HC_VOICE_TEAM_SLAYER},
            {HC_MODE_KOTH, HC_VOICE_KING_OF_THE_HILL},
            {HC_MODE_ODDBALL, HC_VOICE_ODDBALL}
        };
        events.count = 0;
        match.config.mode = HC_GAME_SLAYER;
        match.tick = 2 * rules.tick_hz;
        for (unsigned m = 0; m < sizeof(modes) / sizeof(*modes); ++m) {
            log.count = 0;
            state = (HcMatchVoiceState){0};
            match.config.variant = (uint8_t)modes[m].variant;
            hc_match_voice_tick(&state,&match,&events,record,&log);
            assert(log.count == (modes[m].variant == HC_MODE_ODDBALL ? 2u : 1u));
            expect(&log,0,modes[m].cue,3);
            if (modes[m].variant == HC_MODE_ODDBALL) {
                expect(&log,1,HC_VOICE_PLAY_BALL,3);
                events.count = 1;
                items[0] = (HcMatchEvent){.kind = HC_MATCH_FLAG_TAKEN, .team = HC_MATCH_NO_SLOT};
                hc_match_voice_tick(&state,&match,&events,record,&log);
                items[0].kind = HC_MATCH_FLAG_RETURNED;
                items[0].team = 0;
                hc_match_voice_tick(&state,&match,&events,record,&log);
                assert(log.count == 2);
                events.count = 0;
            }
        }
    }

    /* Verify human-only death grunt routing (actor 1 -> listener 2, bot 2 -> silent)
       and non-repeating variant selection across HC_DEATH_VOICE_VARIANTS (5). */
    assert(HC_DEATH_VOICE_VARIANTS == 5);
    log.count = 0;
    state = (HcMatchVoiceState){0};
    match.config.mode = HC_GAME_SLAYER;
    match.config.variant = HC_MODE_SLAYER;
    match.tick = 200;
    events.count = 1;
    items[0] = (HcMatchEvent){.kind = HC_MATCH_DIED, .actor = 2, .target = 2, .position = {4,5,6}};
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 0);
    items[0] = (HcMatchEvent){.kind = HC_MATCH_DIED, .actor = 2, .target = 1, .position = {4,5,6}};
    uint8_t prev_variant = 255;
    unsigned seen_mask = 0;
    for (unsigned d = 0; d < 8; ++d) {
        match.tick += 1u + (d & 3u);
        hc_match_voice_tick(&state,&match,&events,record,&log);
        expect(&log,d,HC_VOICE_DEATH_QUIET,2);
        assert(log.items[d].variant < HC_DEATH_VOICE_VARIANTS);
        assert(log.items[d].variant != prev_variant);
        prev_variant = log.items[d].variant;
        seen_mask |= 1u << prev_variant;
    }
    assert(seen_mask != 0 && (seen_mask & (seen_mask - 1u)) != 0);

    /* Verify Killtacular (4-kill chain) and Running Riot (10-kill streak),
       plus Team Slayer friendly-fire streak guard (bot deaths emit no death grunt). */
    log.count = 0;
    state = (HcMatchVoiceState){0};
    match.tick = 500;
    items[0] = (HcMatchEvent){.kind = HC_MATCH_DIED, .actor = 0, .target = 2};
    for (unsigned k = 0; k < 4; ++k) {
        match.tick += 10;
        hc_match_voice_tick(&state,&match,&events,record,&log);
    }
    /* Double + Triple + Killtacular -> 3 announcer cues, 0 bot death grunts */
    assert(log.count == 3);
    expect(&log,2,HC_VOICE_KILLTACULAR,1);
    assert(log.items[2].priority == HC_VOICE_PRIO_OBJECTIVE);
    /* Advance 6 more separated kills to hit streak == 10 (Running Riot) */
    for (unsigned k = 0; k < 6; ++k) {
        log.count = 0;
        match.tick += 5 * rules.tick_hz;
        hc_match_voice_tick(&state,&match,&events,record,&log);
    }
    assert(state.streak[0] == 10);
    assert(log.count == 1);
    expect(&log,0,HC_VOICE_RUNNING_RIOT,1);

    /* Team Slayer friendly fire must not increment killer streak */
    log.count = 0;
    match.config.variant = HC_MODE_TEAM_SLAYER;
    match.actors[0].team = 0;
    match.actors[2].team = 0;
    match.tick += 10;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(state.streak[0] == 10 && log.count == 0);

    /* Round time alone cannot mean that a player is close to a win. */
    log.count = 0;
    state = (HcMatchVoiceState){0};
    events.count = 0;
    match.config.variant = HC_MODE_SLAYER;
    match.config.time_limit_ticks = 300 * rules.tick_hz;
    match.tick = 240 * rules.tick_hz;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    match.config.variant = HC_MODE_TEAM_SLAYER;
    match.team_score[0] = 5;
    match.team_score[1] = 12;
    match.tick = 270 * rules.tick_hz;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(!log.count);

    for (unsigned mode = HC_MODE_KOTH; mode <= HC_MODE_ODDBALL; ++mode) {
        state = (HcMatchVoiceState){0};
        log.count = 0;
        match.config.variant = (HcMatchVariant)mode;
        match.config.score_limit = 120;
        match.actors[0].score = 60;
        hc_match_voice_tick(&state,&match,&events,record,&log);
        expect(&log,0,HC_VOICE_ONE_MINUTE_TO_WIN,3);
        expect(&log,1,HC_VOICE_COUNTDOWN_TIMER_END,3);
        match.tick++;
        hc_match_voice_tick(&state,&match,&events,record,&log);
        assert(log.count == 2);
        match.actors[0].score = 90;
        hc_match_voice_tick(&state,&match,&events,record,&log);
        expect(&log,2,HC_VOICE_THIRTY_SECONDS_TO_WIN,3);
        expect(&log,3,HC_VOICE_COUNTDOWN_TIMER_END,3);
        match.actors[0].score = 120;
        hc_match_voice_tick(&state,&match,&events,record,&log);
        assert(log.count == 4);
        match.actors[0].score = 0;
    }

    /* Only sustained possession starts the control and contest cues. */
    log.count = 0;
    state = (HcMatchVoiceState){0};
    match.config.variant = HC_MODE_KOTH;
    match.config.time_limit_ticks = 0;
    match.config.hill_position = (HcCollisionPoint){0,0,0};
    match.config.hill_radius = 100;
    match.actors[0].alive = match.actors[1].alive = match.actors[2].alive = 1;
    match.actors[0].position = (HcCollisionPoint){10,0,0};
    match.actors[1].position = (HcCollisionPoint){500,0,0};
    match.actors[2].position = (HcCollisionPoint){500,0,0};
    match.tick = 100;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 0);
    for (unsigned t = 0; t < 10u * rules.tick_hz; ++t) {
        match.tick++;
        hc_match_voice_tick(&state,&match,&events,record,&log);
    }
    /* The next tick may already be contested. Do not require a spare
       uncontested tick between the control call and the first challenger. */
    HcMatchVoiceState edge = state;
    match.actors[2].position = (HcCollisionPoint){-10,0,0};
    ++match.tick;
    hc_match_voice_tick(&edge,&match,&events,record,&log);
    expect(&log,1,HC_VOICE_HILL_CONTESTED,3);
    ++match.tick;
    hc_match_voice_tick(&edge,&match,&events,record,&log);
    assert(log.count == 2);
    match.tick -= 2;
    match.actors[2].position = (HcCollisionPoint){500,0,0};
    log.count = 1;
    expect(&log,0,HC_VOICE_HILL_CONTROLLED,3);
    match.tick++;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 1);
    match.actors[2].position = (HcCollisionPoint){-10,0,0};
    match.tick++;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    expect(&log,1,HC_VOICE_HILL_CONTESTED,3);
    match.actors[0].position = (HcCollisionPoint){500,0,0};
    match.tick++;
    hc_match_voice_tick(&state,&match,&events,record,&log);
    assert(log.count == 2);
    return 0;
}

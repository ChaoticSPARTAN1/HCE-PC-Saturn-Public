#include "hc/timing.h"
#include <string.h>

static int valid(const HcTickClock *clock) {
    uint64_t scale;
    if(!clock || clock->initialized!=1 || clock->paused>1 || !clock->rate_numerator ||
        clock->rate_numerator>1000000 || !clock->rate_denominator || clock->rate_denominator>1000000) return 0;
    scale=UINT64_C(1000000)*clock->rate_denominator;
    return clock->phase<scale;
}
HcStatus hc_tick_clock_init(HcTickClock *clock,uint32_t numerator,uint32_t denominator,uint64_t now) {
    HcTickClock next;
    if(!clock || !numerator || numerator>1000000 || !denominator || denominator>1000000) return HC_INVALID_ARGUMENT;
    memset(&next,0,sizeof(next)); next.rate_numerator=numerator; next.rate_denominator=denominator;
    next.last_us=now; next.initialized=1; *clock=next; return HC_OK;
}
static HcStatus accrue(HcTickClock *clock,uint64_t now) {
    uint64_t elapsed,scaled,added,scale=UINT64_C(1000000)*clock->rate_denominator;
    if(now<clock->last_us) return HC_INVALID_ARGUMENT;
    elapsed=now-clock->last_us;
    if(!clock->paused) {
        if(elapsed>(UINT64_MAX-clock->phase)/clock->rate_numerator) return HC_CAPACITY;
        scaled=elapsed*clock->rate_numerator+clock->phase;
        added=scaled/scale;
        if(added>UINT64_MAX-clock->pending) return HC_CAPACITY;
        clock->pending+=added; clock->phase=scaled%scale;
    }
    clock->last_us=now; return HC_OK;
}
HcStatus hc_tick_clock_advance(HcTickClock *clock,uint64_t now,uint32_t limit,HcTickBatch *out) {
    HcTickClock next; HcTickBatch batch; HcStatus status; uint64_t issued;
    if(!valid(clock) || !out) return HC_INVALID_ARGUMENT;
    next=*clock; status=accrue(&next,now); if(status!=HC_OK) return status;
    issued=next.paused?0:(next.pending<limit?next.pending:limit);
    if(issued>UINT64_MAX-next.tick) return HC_CAPACITY;
    memset(&batch,0,sizeof(batch)); batch.count=(uint32_t)issued;
    batch.first_tick=issued?next.tick+1:0;
    next.tick+=issued; next.pending-=issued; batch.backlog=next.pending;
    *clock=next; *out=batch; return HC_OK;
}
HcStatus hc_tick_clock_pause(HcTickClock *clock,uint64_t now,uint8_t paused) {
    HcTickClock next; HcStatus status;
    if(!valid(clock) || paused>1) return HC_INVALID_ARGUMENT;
    next=*clock; status=accrue(&next,now); if(status!=HC_OK) return status;
    next.paused=paused; *clock=next; return HC_OK;
}

#ifndef HC_TIMING_H
#define HC_TIMING_H
#include "hc/core.h"

typedef struct {
    uint32_t rate_numerator,rate_denominator;
    uint64_t last_us,phase,pending,tick;
    uint8_t initialized,paused;
} HcTickClock;
typedef struct { uint64_t first_tick,backlog; uint32_t count; } HcTickBatch;

/* Caller supplies a source-bound logical rate and a qualified monotonic clock.
   Rational accumulation retains fractional ticks; rendering never sets the rate.
   No frame, wall-time interval or pending tick is silently dropped. */
HcStatus hc_tick_clock_init(HcTickClock *,uint32_t numerator,uint32_t denominator,uint64_t now_us);
/* At most limit ticks are issued, in order. Backlog remains explicit and can be
   drained with the same now_us. limit zero accumulates without issuing ticks.
   first_tick is zero for an empty batch. Failures preserve state and output. */
HcStatus hc_tick_clock_advance(HcTickClock *,uint64_t now_us,uint32_t limit,HcTickBatch *);
/* Entering pause accrues time through now_us but preserves pending work. Paused
   wall time is explicitly excluded; resuming does not create catch-up ticks. */
HcStatus hc_tick_clock_pause(HcTickClock *,uint64_t now_us,uint8_t paused);
#endif

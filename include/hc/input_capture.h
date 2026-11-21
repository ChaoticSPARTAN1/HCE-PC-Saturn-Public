#ifndef HC_INPUT_CAPTURE_H
#define HC_INPUT_CAPTURE_H
#include "hc/input.h"

enum { HC_CAPTURE_FRAMES=32, HC_CAPTURE_SOURCE_AGE_UNKNOWN=1u };
typedef struct {
    HcPadSample pads[HC_HUMANS];
    uint64_t sequence;
    uint32_t engine_vblank, flags;
} HcCapturedPads;
/* The adapter must provide mutual exclusion and compiler/CPU ordering for every
   participant. On one master CPU this can save/mask/restore interrupts. A no-op
   guard is valid only when the caller guarantees fully serialized execution.
   This is not a lock-free or cross-CPU queue. Initialize before publishing. */
typedef uintptr_t (*HcCaptureEnter)(void *context);
typedef void (*HcCaptureLeave)(void *context,uintptr_t token);
typedef struct { HcCaptureEnter enter; HcCaptureLeave leave; void *context; } HcCaptureGuard;
typedef struct {
    uint64_t accepted, rejected_full, last_sequence;
    uint32_t queued, high_water;
    uint8_t loss_latched;
} HcCaptureStats;
typedef struct {
    HcCaptureGuard guard;
    HcCapturedPads frames[HC_CAPTURE_FRAMES];
    HcCaptureStats stats;
    uint32_t head;
    uint8_t initialized;
} HcInputCapture;

HcStatus hc_input_capture_init(HcInputCapture *,HcCaptureGuard);
/* The producer owns an immutable input pair until this call returns.
   Publish once per sampled pair. Full queues reject the new pair, count the loss
   and retain every older pair. Rejected samples must not be silently retried as
   fresh captures. Loss is sticky until explicit reinitialization while stopped. */
HcStatus hc_input_capture_publish(HcInputCapture *,const HcCapturedPads *);
/* Empty returns HC_NOT_READY, leaving output unchanged. Output must not alias the
   queue. Both ports are copied as one pair while the supplied guard is held. */
HcStatus hc_input_capture_take(HcInputCapture *,HcCapturedPads *);
HcStatus hc_input_capture_stats(HcInputCapture *,HcCaptureStats *);
/* Master-only atomic application of a pair to two independent player states.
   Failure on either player changes neither. No tick rate is chosen here; the
   caller consumes each player's ordered transitions on its explicit tick. */
HcStatus hc_input_capture_apply(HcRuntime *,HcInputState states[HC_HUMANS],
    const HcCapturedPads *,const HcInputContext contexts[HC_HUMANS],
    const HcUseIntent intents[HC_HUMANS]);
#endif

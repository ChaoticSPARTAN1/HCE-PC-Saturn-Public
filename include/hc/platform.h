#ifndef HC_PLATFORM_H
#define HC_PLATFORM_H
#include "hc/core.h"
typedef struct { uint64_t deadline_us; HcBuffer staging; HcHandle fence; HcMemoryPool pool; } HcPlatformRequest;
/* Unimplemented operations leave all caller outputs and runtime state unchanged. */
HcStatus hc_platform_boot(HcRuntime *, const HcPlatformRequest *);
HcStatus hc_platform_poll_vblank(HcRuntime *, const HcPlatformRequest *);
HcStatus hc_platform_clock_read(HcRuntime *, const HcPlatformRequest *);
HcStatus hc_platform_dma_submit(HcRuntime *, const HcPlatformRequest *);
HcStatus hc_platform_dma_wait(HcRuntime *, const HcPlatformRequest *);
HcStatus hc_platform_job_publish(HcRuntime *, const HcPlatformRequest *);
HcStatus hc_platform_job_wait(HcRuntime *, const HcPlatformRequest *);
HcStatus hc_platform_cache_sync(HcRuntime *, const HcPlatformRequest *);
HcStatus hc_platform_shutdown(HcRuntime *, const HcPlatformRequest *);
#endif

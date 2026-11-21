#ifndef HC_PROFILING_H
#define HC_PROFILING_H
#include "hc/core.h"
enum { HC_PROFILE_SAMPLES = 128 };
typedef struct {
    uint64_t present_us;
    uint32_t frame_us, simulation_us, view_prepare_us[HC_VIEWS], dma_us,
        draw_us, wait_us, stream_wait_us, input_latency_us;
    uint32_t commands, audio_underruns, overflows;
    uint8_t views;
} HcFrameSample;
typedef struct { HcFrameSample samples[HC_PROFILE_SAMPLES];
    size_t next, count; uint64_t overwritten; } HcProfiler;
typedef struct { size_t capacity, used, high_water; } HcBudget;
typedef struct {
    uint32_t samples, median_us, p95_us, p99_us, max_us, min_us;
    uint64_t total_us, mean_fps_milli, worst_window_us, overflows, audio_underruns;
    uint32_t window_frames, windows, max_stream_wait_us, max_input_latency_us;
} HcProfileSummary;
HcStatus hc_profile_record(HcProfiler *, const HcFrameSample *);
/* Summarize a stopped/master-owned ring for exactly one/two views. Percentiles
   use nearest rank; median averages the middle pair with integer truncation.
   Sustained windows contain adjacent matching-view frames, never bridge another
   mode. Positive frame times and strictly increasing presentation times required.
   Caller supplies HC_PROFILE_SAMPLES uint32 entries as disjoint scratch. This
   summarizes supplied observations; it does not qualify their clock source. */
HcStatus hc_profile_summarize(const HcProfiler *,uint8_t views,uint32_t window_frames,
    HcBuffer scratch,HcProfileSummary *);
HcStatus hc_budget_reserve(HcBudget *, size_t);
HcStatus hc_budget_release(HcBudget *, size_t);
#endif

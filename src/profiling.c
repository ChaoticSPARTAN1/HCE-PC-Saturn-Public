#include "hc/profiling.h"
#include <string.h>
HcStatus hc_profile_record(HcProfiler *p, const HcFrameSample *s) {
    if (!p || !s || s->views > HC_VIEWS || p->next >= HC_PROFILE_SAMPLES ||
        p->count > HC_PROFILE_SAMPLES) return HC_INVALID_ARGUMENT;
    p->samples[p->next] = *s;
    p->next = (p->next + 1) % HC_PROFILE_SAMPLES;
    if (p->count < HC_PROFILE_SAMPLES) ++p->count;
    else if(p->overwritten<UINT64_MAX) ++p->overwritten;
    return HC_OK;
}
HcStatus hc_profile_summarize(const HcProfiler *p,uint8_t views,uint32_t window,
    HcBuffer scratch,HcProfileSummary *out) {
    HcProfileSummary summary;
    uint32_t *sorted=scratch.data;
    size_t i,first,count=0,run=0;
    uint64_t rolling=0,last_present=0;
    if(!p || !out || (views!=1 && views!=2) || !window || window>HC_PROFILE_SAMPLES ||
        !scratch.data || scratch.capacity<HC_PROFILE_SAMPLES*sizeof(uint32_t) ||
        (uintptr_t)scratch.data%sizeof(uint32_t) || p->next>=HC_PROFILE_SAMPLES ||
        p->count>HC_PROFILE_SAMPLES) return HC_INVALID_ARGUMENT;
    if(!p->count) return HC_NOT_READY;
    memset(&summary,0,sizeof(summary)); summary.window_frames=window;
    first=(p->next+HC_PROFILE_SAMPLES-p->count)%HC_PROFILE_SAMPLES;
    for(i=0;i<p->count;++i) {
        const HcFrameSample *sample=&p->samples[(first+i)%HC_PROFILE_SAMPLES];
        size_t j;
        if(!sample->frame_us || !sample->present_us || (i && sample->present_us<=last_present) ||
            sample->views<1 || sample->views>HC_VIEWS) return HC_INTEGRITY;
        last_present=sample->present_us;
        if(sample->views!=views) { run=0; rolling=0; continue; }
        j=count++;
        while(j && sorted[j-1]>sample->frame_us) { sorted[j]=sorted[j-1]; --j; }
        sorted[j]=sample->frame_us;
        summary.total_us+=sample->frame_us;
        summary.overflows+=sample->overflows; summary.audio_underruns+=sample->audio_underruns;
        if(summary.max_stream_wait_us<sample->stream_wait_us) summary.max_stream_wait_us=sample->stream_wait_us;
        if(summary.max_input_latency_us<sample->input_latency_us) summary.max_input_latency_us=sample->input_latency_us;
        ++run; rolling+=sample->frame_us;
        if(run>window) rolling-=p->samples[(first+i-window)%HC_PROFILE_SAMPLES].frame_us;
        if(run>=window) {
            ++summary.windows;
            if(summary.worst_window_us<rolling) summary.worst_window_us=rolling;
        }
    }
    if(!count || !summary.windows) return HC_NOT_READY;
    summary.samples=(uint32_t)count; summary.min_us=sorted[0]; summary.max_us=sorted[count-1];
    summary.median_us=(uint32_t)(((uint64_t)sorted[(count-1)/2]+sorted[count/2])/2);
    summary.p95_us=sorted[(95*count+99)/100-1]; summary.p99_us=sorted[(99*count+99)/100-1];
    summary.mean_fps_milli=UINT64_C(1000000000)*count/summary.total_us;
    *out=summary; return HC_OK;
}
HcStatus hc_budget_reserve(HcBudget *b, size_t amount) {
    if (!b || b->used > b->capacity || b->high_water < b->used ||
        b->high_water > b->capacity) return HC_INVALID_ARGUMENT;
    if (amount > b->capacity - b->used) return HC_CAPACITY;
    b->used += amount;
    if (b->used > b->high_water) b->high_water = b->used;
    return HC_OK;
}
HcStatus hc_budget_release(HcBudget *b, size_t amount) {
    if (!b || b->used > b->capacity || b->high_water < b->used ||
        b->high_water > b->capacity || amount > b->used) return HC_INVALID_ARGUMENT;
    b->used -= amount;
    return HC_OK;
}

#include "hc/profiling.h"
#include <assert.h>
#include <string.h>

static void record(HcProfiler *profiler,uint32_t us,uint8_t views,uint64_t present) {
    HcFrameSample frame;
    memset(&frame,0,sizeof(frame)); frame.frame_us=us; frame.views=views; frame.present_us=present;
    frame.overflows=2; frame.audio_underruns=1; frame.stream_wait_us=us/10; frame.input_latency_us=us/2;
    assert(hc_profile_record(profiler,&frame)==HC_OK);
}
int main(void) {
    HcProfiler p; HcProfileSummary result,before; uint32_t scratch[HC_PROFILE_SAMPLES];
    HcBuffer work={scratch,sizeof(scratch),0}; unsigned i;
    memset(&p,0,sizeof(p)); memset(&result,0x5a,sizeof(result)); before=result;
    assert(hc_profile_summarize(&p,1,1,work,&result)==HC_NOT_READY);
    assert(memcmp(&result,&before,sizeof(result))==0);
    for(i=1;i<=100;++i) record(&p,i*1000,1,i*100000);
    assert(hc_profile_summarize(&p,1,4,work,&result)==HC_OK);
    assert(result.samples==100 && result.min_us==1000 && result.max_us==100000);
    assert(result.median_us==50500 && result.p95_us==95000 && result.p99_us==99000);
    assert(result.total_us==5050000 && result.mean_fps_milli==19801);
    assert(result.worst_window_us==394000 && result.windows==97);
    assert(result.overflows==200 && result.audio_underruns==100);
    assert(result.max_input_latency_us==50000 && result.max_stream_wait_us==10000);
    memset(&p,0,sizeof(p));
    record(&p,100,1,100); record(&p,200,1,200); record(&p,999,2,300); record(&p,900,1,400);
    assert(hc_profile_summarize(&p,1,2,work,&result)==HC_OK);
    assert(result.windows==1 && result.worst_window_us==300 && result.samples==3 && result.median_us==200);
    assert(hc_profile_summarize(&p,2,2,work,&result)==HC_NOT_READY);
    memset(&p,0,sizeof(p));
    for(i=1;i<=200;++i) record(&p,UINT32_MAX,2,i);
    assert(p.overwritten==72);
    assert(hc_profile_summarize(&p,2,128,work,&result)==HC_OK);
    assert(result.samples==128 && result.total_us==UINT64_C(4294967295)*128 && result.windows==1);
    p.overwritten=UINT64_MAX; record(&p,UINT32_MAX,2,201); assert(p.overwritten==UINT64_MAX);
    before=result; p.samples[(p.next+127)%128].present_us=1;
    assert(hc_profile_summarize(&p,2,2,work,&result)==HC_INTEGRITY);
    assert(memcmp(&result,&before,sizeof(result))==0);
    assert(hc_profile_summarize(&p,0,1,work,&result)==HC_INVALID_ARGUMENT);
    assert(hc_profile_summarize(&p,1,0,work,&result)==HC_INVALID_ARGUMENT);
    work.capacity=1;
    assert(hc_profile_summarize(&p,1,1,work,&result)==HC_INVALID_ARGUMENT);
    return 0;
}

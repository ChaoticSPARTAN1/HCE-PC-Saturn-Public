#include "hc/input_capture.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

typedef struct {
#ifdef _WIN32
    CRITICAL_SECTION mutex;
#endif
    unsigned depth,enters,leaves;
} Guard;
static void guard_init(Guard *g) {
    memset(g,0,sizeof(*g));
#ifdef _WIN32
    InitializeCriticalSection(&g->mutex);
#endif
}
static void guard_destroy(Guard *g) {
    assert(!g->depth && g->enters==g->leaves);
#ifdef _WIN32
    DeleteCriticalSection(&g->mutex);
#endif
}
static uintptr_t enter(void *context) {
    Guard *g=context;
#ifdef _WIN32
    EnterCriticalSection(&g->mutex);
#endif
    assert(!g->depth); g->depth=1; ++g->enters; return 19;
}
static void leave(void *context,uintptr_t token) {
    Guard *g=context;
    assert(g->depth==1 && token==19); g->depth=0; ++g->leaves;
#ifdef _WIN32
    LeaveCriticalSection(&g->mutex);
#endif
}
static HcCapturedPads pair(uint64_t sequence) {
    HcCapturedPads frame; unsigned i;
    memset(&frame,0,sizeof(frame)); frame.sequence=sequence;
    frame.engine_vblank=(uint32_t)sequence; frame.flags=HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    for(i=0;i<HC_HUMANS;++i) {
        frame.pads[i].sequence=sequence; frame.pads[i].physical_port=(uint8_t)i;
        frame.pads[i].family=HC_PAD_REGULAR; frame.pads[i].mode=HC_PAD_DIGITAL;
        frame.pads[i].buttons=(sequence&1)?(i?HC_BUTTON_R:HC_BUTTON_A):0;
        frame.pads[i].stick_x=(uint16_t)(sequence%256); frame.pads[i].stick_y=(uint16_t)(255-sequence%256);
    }
    return frame;
}
static void coherent(const HcCapturedPads *frame) {
    HcCapturedPads expected=pair(frame->sequence); unsigned i;
    assert(frame->engine_vblank==expected.engine_vblank && frame->flags==expected.flags);
    for(i=0;i<HC_HUMANS;++i) {
        assert(frame->pads[i].sequence==frame->sequence && frame->pads[i].physical_port==i);
        assert(frame->pads[i].buttons==expected.pads[i].buttons);
        assert(frame->pads[i].stick_x==expected.pads[i].stick_x && frame->pads[i].stick_y==expected.pads[i].stick_y);
    }
}
static void bounds_and_order(void) {
    Guard guard; HcInputCapture capture; HcCaptureStats stats;
    HcCapturedPads frame,out,before; unsigned i;
    guard_init(&guard);
    assert(hc_input_capture_init(&capture,(HcCaptureGuard){enter,leave,&guard})==HC_OK);
    memset(&out,0x6a,sizeof(out)); before=out;
    assert(hc_input_capture_take(&capture,&out)==HC_NOT_READY && !memcmp(&before,&out,sizeof(out)));
    for(i=1;i<=HC_CAPTURE_FRAMES;++i) { frame=pair(i); assert(hc_input_capture_publish(&capture,&frame)==HC_OK); }
    frame=pair(HC_CAPTURE_FRAMES+1);
    assert(hc_input_capture_publish(&capture,&frame)==HC_CAPACITY);
    assert(hc_input_capture_stats(&capture,&stats)==HC_OK && stats.rejected_full==1 && stats.loss_latched);
    assert(stats.queued==HC_CAPTURE_FRAMES && stats.high_water==HC_CAPTURE_FRAMES);
    for(i=1;i<=HC_CAPTURE_FRAMES;++i) {
        assert(hc_input_capture_take(&capture,&out)==HC_OK); assert(out.sequence==i); coherent(&out);
    }
    frame=pair(HC_CAPTURE_FRAMES+2); assert(hc_input_capture_publish(&capture,&frame)==HC_OK);
    assert(hc_input_capture_publish(&capture,&frame)==HC_INVALID_ARGUMENT);
    assert(hc_input_capture_take(&capture,&out)==HC_OK && out.sequence==HC_CAPTURE_FRAMES+2);
    frame=pair(100); frame.pads[1].sequence=99;
    assert(hc_input_capture_publish(&capture,&frame)==HC_INVALID_ARGUMENT);
    frame=pair(100); frame.pads[1].physical_port=0;
    assert(hc_input_capture_publish(&capture,&frame)==HC_INVALID_ARGUMENT);
    frame=pair(100); frame.pads[1].buttons=1;
    assert(hc_input_capture_publish(&capture,&frame)==HC_INVALID_ARGUMENT);
    assert(hc_input_capture_stats(&capture,&stats)==HC_OK && !stats.queued && stats.loss_latched);
    guard_destroy(&guard);
}
static void consume(HcRuntime *runtime,HcInputState *state,uint64_t tick,HcActions *out) {
    HcInputRequest r; HcActions events[HC_INPUT_QUEUE]; size_t count;
    memset(&r,0,sizeof(r)); r.state=state; r.tick=tick; r.actions=out;
    r.transitions=events; r.transition_capacity=HC_INPUT_QUEUE; r.transition_count=&count;
    assert(hc_input_consume_tick(runtime,&r)==HC_OK);
}
static void paired_application(void) {
    HcRuntime runtime={0}; HcInputProfile profile; HcInputState states[HC_HUMANS],before[HC_HUMANS];
    HcInputContext contexts[HC_HUMANS]={HC_INPUT_GAMEPLAY,HC_INPUT_GAMEPLAY};
    HcUseIntent intents[HC_HUMANS]={HC_INTENT_RELOAD,HC_INTENT_RELOAD};
    HcCapturedPads frame; HcActions out; unsigned i;
    assert(hc_input_make_profile(HC_PRESET_DIGITAL_CLASSIC,&profile)==HC_OK);
    for(i=0;i<HC_HUMANS;++i) assert(hc_input_init(&states[i],(uint8_t)i,&profile)==HC_OK);
    frame=pair(1); frame.pads[0].buttons=frame.pads[1].buttons=0;
    assert(hc_input_capture_apply(&runtime,states,&frame,contexts,intents)==HC_OK);
    frame=pair(2); assert(hc_input_capture_apply(&runtime,states,&frame,contexts,intents)==HC_OK);
    frame=pair(3); assert(hc_input_capture_apply(&runtime,states,&frame,contexts,intents)==HC_OK);
    consume(&runtime,&states[0],3,&out); assert(out.pressed==HC_ACTION_BIT(HC_JUMP));
    consume(&runtime,&states[1],3,&out); assert(out.pressed==HC_ACTION_BIT(HC_FIRE));
    for(i=0;i<HC_INPUT_QUEUE;++i) {
        HcInputRequest r; HcPadSample p=pair(i+4).pads[1];
        memset(&r,0,sizeof(r)); r.state=&states[1]; r.samples=&p; r.sample_count=1;
        assert(hc_input_latch(&runtime,&r)==HC_OK);
    }
    frame=pair(HC_INPUT_QUEUE+4); frame.pads[0].buttons=HC_BUTTON_C;
    memcpy(before,states,sizeof(states));
    assert(hc_input_capture_apply(&runtime,states,&frame,contexts,intents)==HC_CAPACITY);
    assert(!memcmp(before,states,sizeof(states)));
    consume(&runtime,&states[1],frame.sequence,&out);
    assert(hc_input_capture_apply(&runtime,states,&frame,contexts,intents)==HC_OK);
    consume(&runtime,&states[0],frame.sequence,&out); assert(out.pressed==HC_ACTION_BIT(HC_MELEE));
}
#ifdef _WIN32
typedef struct { HcInputCapture capture; Guard guard; volatile LONG done; uint64_t consumed; } Concurrent;
static DWORD WINAPI produce(LPVOID parameter) {
    Concurrent *c=parameter; uint64_t n;
    for(n=1;n<=12000;++n) {
        HcCapturedPads frame=pair(n); HcStatus status=hc_input_capture_publish(&c->capture,&frame);
        assert(status==HC_OK || status==HC_CAPACITY);
        if(n%13==0) SwitchToThread();
    }
    InterlockedExchange(&c->done,1); return 0;
}
static DWORD WINAPI drain(LPVOID parameter) {
    Concurrent *c=parameter; uint64_t previous=0;
    for(;;) {
        HcCapturedPads frame; HcStatus status=hc_input_capture_take(&c->capture,&frame);
        if(status==HC_OK) {
            coherent(&frame); assert(frame.sequence>previous); previous=frame.sequence; ++c->consumed;
        } else {
            HcCaptureStats stats;
            assert(status==HC_NOT_READY);
            if(InterlockedCompareExchange(&c->done,0,0)) {
                assert(hc_input_capture_stats(&c->capture,&stats)==HC_OK);
                if(!stats.queued) break;
            }
            SwitchToThread();
        }
    }
    return 0;
}
static void concurrent_publication(void) {
    Concurrent c; HANDLE threads[2]; HcCaptureStats stats;
    memset(&c,0,sizeof(c)); guard_init(&c.guard);
    assert(hc_input_capture_init(&c.capture,(HcCaptureGuard){enter,leave,&c.guard})==HC_OK);
    threads[0]=CreateThread(0,0,produce,&c,0,0); threads[1]=CreateThread(0,0,drain,&c,0,0);
    assert(threads[0] && threads[1]);
    assert(WaitForMultipleObjects(2,threads,TRUE,30000)==WAIT_OBJECT_0);
    CloseHandle(threads[0]); CloseHandle(threads[1]);
    assert(hc_input_capture_stats(&c.capture,&stats)==HC_OK);
    assert(stats.accepted+stats.rejected_full==12000 && stats.accepted==c.consumed && !stats.queued);
    guard_destroy(&c.guard);
}
#endif
int main(void) {
    bounds_and_order(); paired_application();
#ifdef _WIN32
    concurrent_publication();
#endif
    puts("Capture queue ordering, capacity and paired application passed."); return 0;
}

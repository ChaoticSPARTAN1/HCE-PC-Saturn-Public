#include "hc/input_capture.h"
#include <string.h>

static int valid_capture(const HcInputCapture *capture) {
    return capture && capture->initialized==1 && capture->guard.enter && capture->guard.leave;
}
static int valid_pair(const HcCapturedPads *frame) {
    unsigned i;
    if(!frame || !frame->sequence || (frame->flags & ~HC_CAPTURE_SOURCE_AGE_UNKNOWN)) return 0;
    for(i=0;i<HC_HUMANS;++i) {
        const HcPadSample *p=&frame->pads[i];
        if(p->physical_port!=i || p->sequence!=frame->sequence ||
            (unsigned)p->family>HC_PAD_UNSUPPORTED ||
            (p->mode!=HC_PAD_DIGITAL && p->mode!=HC_PAD_ANALOG) ||
            (p->family==HC_PAD_REGULAR && p->mode==HC_PAD_ANALOG) ||
            (p->buttons & ~HC_BUTTON_MASK) || p->stick_x>255 || p->stick_y>255 ||
            p->trigger_l>255 || p->trigger_r>255) return 0;
    }
    return 1;
}
HcStatus hc_input_capture_init(HcInputCapture *capture,HcCaptureGuard guard) {
    if(!capture || !guard.enter || !guard.leave) return HC_INVALID_ARGUMENT;
    memset(capture,0,sizeof(*capture)); capture->guard=guard; capture->initialized=1;
    return HC_OK;
}
HcStatus hc_input_capture_publish(HcInputCapture *capture,const HcCapturedPads *frame) {
    uintptr_t token; HcStatus status=HC_OK;
    if(!valid_capture(capture) || !valid_pair(frame)) return HC_INVALID_ARGUMENT;
    token=capture->guard.enter(capture->guard.context);
    if(frame->sequence<=capture->stats.last_sequence) status=HC_INVALID_ARGUMENT;
    else if(capture->stats.queued==HC_CAPTURE_FRAMES) {
        if(capture->stats.rejected_full<UINT64_MAX) ++capture->stats.rejected_full;
        capture->stats.loss_latched=1; status=HC_CAPACITY;
    } else {
        uint32_t index=(capture->head+capture->stats.queued)%HC_CAPTURE_FRAMES;
        capture->frames[index]=*frame;
        ++capture->stats.queued;
        if(capture->stats.accepted<UINT64_MAX) ++capture->stats.accepted;
        capture->stats.last_sequence=frame->sequence;
        if(capture->stats.high_water<capture->stats.queued) capture->stats.high_water=capture->stats.queued;
    }
    capture->guard.leave(capture->guard.context,token);
    return status;
}
HcStatus hc_input_capture_take(HcInputCapture *capture,HcCapturedPads *out) {
    uintptr_t token; HcStatus status=HC_OK;
    if(!valid_capture(capture) || !out) return HC_INVALID_ARGUMENT;
    token=capture->guard.enter(capture->guard.context);
    if(!capture->stats.queued) status=HC_NOT_READY;
    else {
        *out=capture->frames[capture->head];
        capture->head=(capture->head+1)%HC_CAPTURE_FRAMES; --capture->stats.queued;
    }
    capture->guard.leave(capture->guard.context,token);
    return status;
}
HcStatus hc_input_capture_stats(HcInputCapture *capture,HcCaptureStats *out) {
    uintptr_t token;
    if(!valid_capture(capture) || !out) return HC_INVALID_ARGUMENT;
    token=capture->guard.enter(capture->guard.context); *out=capture->stats;
    capture->guard.leave(capture->guard.context,token); return HC_OK;
}
HcStatus hc_input_capture_apply(HcRuntime *runtime,HcInputState states[HC_HUMANS],
    const HcCapturedPads *frame,const HcInputContext contexts[HC_HUMANS],const HcUseIntent intents[HC_HUMANS]) {
    HcInputState next[HC_HUMANS]; unsigned i;
    if(!runtime || !states || !valid_pair(frame) || !contexts || !intents) return HC_INVALID_ARGUMENT;
    memcpy(next,states,sizeof(next));
    for(i=0;i<HC_HUMANS;++i) {
        HcInputRequest request; HcStatus status;
        if(next[i].physical_port!=i) return HC_INVALID_ARGUMENT;
        memset(&request,0,sizeof(request)); request.state=&next[i];
        request.samples=&frame->pads[i]; request.sample_count=1;
        request.context=contexts[i]; request.use_intent=intents[i];
        status=hc_input_latch(runtime,&request);
        if(status!=HC_OK) return status;
    }
    memcpy(states,next,sizeof(next)); return HC_OK;
}

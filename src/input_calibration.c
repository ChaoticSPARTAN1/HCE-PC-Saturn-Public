#include "hc/input_calibration.h"
#include <string.h>

int hc_input_calibration_active(const HcInputCalibration *c) {
    return c && c->initialized==1 && c->phase>=HC_CAL_WAIT_NEUTRAL && c->phase<=HC_CAL_FINAL;
}
HcStatus hc_input_calibration_policy_valid(const HcCalibrationPolicy *p) {
    if(!p || p->neutral_samples<2 || p->extreme_samples<2 ||
        p->max_phase_samples<p->neutral_samples || p->max_phase_samples<p->extreme_samples ||
        p->max_neutral_span>255 || p->neutral_margin_raw>255 || p->extreme_tolerance_raw>255 ||
        p->min_axis_excursion>127 || p->min_trigger_excursion>255 ||
        p->min_axis_excursion<=p->max_neutral_span+p->neutral_margin_raw ||
        p->min_trigger_excursion<=p->max_neutral_span+p->neutral_margin_raw ||
        p->extreme_tolerance_raw>=p->min_axis_excursion ||
        p->extreme_tolerance_raw>=p->min_trigger_excursion ||
        p->deadzone_margin_q15>=HC_AXIS_ONE || !p->trigger_release_q8 ||
        p->trigger_release_q8>=p->trigger_press_q8 || p->trigger_press_q8>=256 ||
        (uint32_t)p->min_trigger_excursion*p->trigger_release_q8/256<=p->neutral_margin_raw ||
        (uint32_t)p->min_trigger_excursion*p->trigger_release_q8/256>=
            (uint32_t)p->min_trigger_excursion*p->trigger_press_q8/256) return HC_INVALID_ARGUMENT;
    return HC_OK;
}
static int state_valid(const HcInputState *s,const HcInputCalibration *c) {
    return s && s->initialized==1 && s->physical_port<HC_HUMANS &&
        (!c || s->physical_port==c->physical_port);
}
static HcStatus reset_input(HcRuntime *r,HcInputState *s) {
    HcInputRequest request;
    memset(&request,0,sizeof(request)); request.state=s; request.profile=&s->profile;
    return hc_input_set_profile(r,&request);
}
static void phase(HcInputCalibration *c,HcCalibrationPhase next) {
    c->phase=next; c->phase_samples=0; c->reason=HC_CAL_NO_REASON; c->armed=c->returned=0;
}
static HcStatus end(HcRuntime *r,HcInputCalibration *c,HcInputState *s,
    HcCalibrationPhase next,HcCalibrationReason reason,HcStatus status) {
    HcStatus reset=reset_input(r,s);
    c->phase=next; c->reason=reason;
    return reset==HC_OK?status:reset;
}
HcStatus hc_input_calibration_begin(HcRuntime *r,HcInputCalibration *out,HcInputState *s,const HcCalibrationPolicy *policy) {
    HcInputCalibration next; HcInputRequest request; HcStatus status;
    if(!r || !out || !state_valid(s,0) || hc_input_calibration_policy_valid(policy)!=HC_OK ||
        (s->context!=HC_INPUT_MENU && s->context!=HC_INPUT_DISABLED)) return HC_INVALID_ARGUMENT;
    if(s->family!=HC_PAD_NIGHTS || s->mode!=HC_PAD_ANALOG || !s->have_sequence) return HC_NOT_READY;
    memset(&request,0,sizeof(request)); request.state=s; request.context=HC_INPUT_DISABLED;
    status=hc_input_validate_bindings(r,&request); if(status!=HC_OK) return status;
    status=hc_input_latch(r,&request); if(status!=HC_OK) return status;
    status=reset_input(r,s); if(status!=HC_OK) return status;
    memset(&next,0,sizeof(next)); next.initialized=1; next.physical_port=s->physical_port;
    next.policy=*policy; next.last_sequence=s->last_sequence; next.last_sample=s->last_raw;
    phase(&next,HC_CAL_WAIT_NEUTRAL); *out=next; return HC_OK;
}
HcStatus hc_input_calibration_cancel(HcRuntime *r,HcInputCalibration *c,HcInputState *s) {
    if(!r || !c || c->initialized!=1 || !state_valid(s,c)) return HC_INVALID_ARGUMENT;
    return end(r,c,s,HC_CAL_CANCELLED,HC_CAL_NO_REASON,HC_OK);
}
static void values(const HcPadSample *p,uint16_t v[4]) {
    v[0]=p->stick_x; v[1]=p->stick_y; v[2]=p->trigger_l; v[3]=p->trigger_r;
}
static void window(HcCalibrationWindow *w,const HcPadSample *p) {
    uint16_t v[4]; unsigned i;
    values(p,v);
    for(i=0;i<4;++i) {
        if(!w->count || v[i]<w->min[i]) w->min[i]=v[i];
        if(!w->count || v[i]>w->max[i]) w->max[i]=v[i];
    }
    if(w->count<UINT16_MAX) ++w->count;
}
static int quiet(const HcCalibrationWindow *w,const HcCalibrationPolicy *p) {
    unsigned i;
    for(i=0;i<4;++i) if(w->max[i]-w->min[i]>p->max_neutral_span) return 0;
    return 1;
}
static int rest_channel(const HcInputCalibration *c,unsigned channel,uint16_t value) {
    int low=(int)c->neutral.min[channel]-c->policy.neutral_margin_raw;
    unsigned high=c->neutral.max[channel]+c->policy.neutral_margin_raw;
    return (int)value>=low && value<=high;
}
static int rest_all(const HcInputCalibration *c,const HcPadSample *p) {
    uint16_t v[4]; unsigned i;
    values(p,v);
    for(i=0;i<4;++i) if(!rest_channel(c,i,v[i])) return 0;
    return 1;
}
static void minimum(uint16_t value,uint16_t tolerance,uint16_t *bound,uint16_t *hits) {
    if(value<*bound) { *bound=value; *hits=1; }
    else if(value<=*bound+tolerance && *hits<UINT16_MAX) ++*hits;
}
static void maximum(uint16_t value,uint16_t tolerance,uint16_t *bound,uint16_t *hits) {
    if(value>*bound) { *bound=value; *hits=1; }
    else if(value+tolerance>=*bound && *hits<UINT16_MAX) ++*hits;
}
static int stick_coverage(const HcInputCalibration *c) {
    unsigned i;
    for(i=0;i<2;++i) {
        if(c->axis_min[i]>=c->center[i] || c->axis_max[i]<=c->center[i] ||
            c->center[i]-c->axis_min[i]<c->policy.min_axis_excursion ||
            c->axis_max[i]-c->center[i]<c->policy.min_axis_excursion ||
            c->min_hits[i]<c->policy.extreme_samples || c->max_hits[i]<c->policy.extreme_samples) return 0;
    }
    return 1;
}
static uint32_t root_ceil(uint64_t n) {
    uint64_t original=n,bit=UINT64_C(1)<<62,result=0;
    while(bit>n) bit>>=2;
    while(bit) {
        if(n>=result+bit) { n-=result+bit; result=(result>>1)+bit; }
        else result>>=1;
        bit>>=2;
    }
    return (uint32_t)(result*result<original?result+1:result);
}
static HcStatus make_candidate(const HcInputCalibration *c,const HcInputProfile *original,HcInputProfile *out) {
    HcInputProfile p=*original; uint32_t noise[2],deadzone; unsigned i;
    for(i=0;i<2;++i) {
        uint32_t below=c->center[i]-c->neutral.min[i]+c->policy.neutral_margin_raw;
        uint32_t above=c->neutral.max[i]-c->center[i]+c->policy.neutral_margin_raw;
        uint32_t negative=c->center[i]-c->axis_min[i],positive=c->axis_max[i]-c->center[i];
        uint32_t a,b;
        if(!negative || !positive) return HC_INTEGRITY;
        /* Round outward so the measured rest box plus the explicit raw margin
           remains inside the radial deadzone; do not move the measured center. */
        a=(below*HC_AXIS_ONE+negative-1)/negative;
        b=(above*HC_AXIS_ONE+positive-1)/positive;
        noise[i]=a>b?a:b;
    }
    deadzone=root_ceil((uint64_t)noise[0]*noise[0]+(uint64_t)noise[1]*noise[1])+c->policy.deadzone_margin_q15;
    if(deadzone>=HC_AXIS_ONE) return HC_CAPACITY;
    p.center_x=(int16_t)c->center[0]; p.center_y=(int16_t)c->center[1];
    p.min_x=c->axis_min[0]; p.max_x=c->axis_max[0]; p.min_y=c->axis_min[1]; p.max_y=c->axis_max[1];
    p.deadzone=(uint16_t)deadzone; p.saturation=HC_AXIS_ONE; p.independent_triggers=1;
    for(i=0;i<2;++i) {
        uint32_t span,off,on;
        if(c->trigger_max[i]<=c->neutral.max[i+2]) return HC_INTEGRITY;
        span=c->trigger_max[i]-c->neutral.max[i+2];
        off=c->neutral.max[i+2]+span*c->policy.trigger_release_q8/256;
        on=c->neutral.max[i+2]+span*c->policy.trigger_press_q8/256;
        if(off<=c->neutral.max[i+2]+c->policy.neutral_margin_raw || off>=on || on>c->trigger_max[i]) return HC_INTEGRITY;
        if(!i) { p.trigger_l_off=(uint16_t)off; p.trigger_l_on=(uint16_t)on; }
        else { p.trigger_r_off=(uint16_t)off; p.trigger_r_on=(uint16_t)on; }
    }
    p.calibrated=1; *out=p; return HC_OK;
}
static HcStatus stick_sample(HcInputCalibration *c,const HcPadSample *p,unsigned gestures) {
    uint16_t v[2]={p->stick_x,p->stick_y}; unsigned i;
    if(!c->armed) {
        if(!p->buttons && rest_all(c,p)) {
            c->armed=1;
            for(i=0;i<2;++i) { c->axis_min[i]=c->axis_max[i]=v[i]; c->min_hits[i]=c->max_hits[i]=1; }
        }
        c->reason=HC_CAL_NEED_NEUTRAL; return HC_OK;
    }
    for(i=0;i<2;++i) {
        minimum(v[i],c->policy.extreme_tolerance_raw,&c->axis_min[i],&c->min_hits[i]);
        maximum(v[i],c->policy.extreme_tolerance_raw,&c->axis_max[i],&c->max_hits[i]);
    }
    c->reason=HC_CAL_NEED_COVERAGE;
    if(gestures & HC_CAL_CONFIRM) {
        if(!stick_coverage(c) || !rest_all(c,p)) return HC_NOT_READY;
        c->stick_confirm_sequence=p->sequence; phase(c,HC_CAL_LEFT_TRIGGER);
    }
    return HC_OK;
}
static HcStatus trigger_sample(HcInputCalibration *c,const HcPadSample *p,unsigned gestures) {
    unsigned side=c->phase==HC_CAL_LEFT_TRIGGER?0:1;
    uint16_t value=side?p->trigger_r:p->trigger_l,other=side?p->trigger_l:p->trigger_r;
    if(!rest_channel(c,side?2:3,other)) {
        c->armed=c->returned=0; c->trigger_hits[side]=0;
        c->reason=HC_CAL_NEED_NEUTRAL; return HC_NOT_READY;
    }
    if(!c->armed) {
        if(!p->buttons && rest_channel(c,side+2,value)) {
            c->armed=1; c->trigger_max[side]=value; c->trigger_hits[side]=1;
        }
        c->reason=HC_CAL_NEED_NEUTRAL; return HC_OK;
    }
    maximum(value,c->policy.extreme_tolerance_raw,&c->trigger_max[side],&c->trigger_hits[side]);
    c->returned=(uint8_t)rest_channel(c,side+2,value);
    c->reason=HC_CAL_NEED_EXCURSION;
    if(gestures & HC_CAL_CONFIRM) {
        if(c->trigger_max[side]<c->neutral.max[side+2]+c->policy.min_trigger_excursion ||
            c->trigger_hits[side]<c->policy.extreme_samples || !c->returned || !rest_all(c,p)) return HC_NOT_READY;
        c->trigger_confirm_sequence[side]=p->sequence;
        phase(c,side?HC_CAL_WAIT_FINAL:HC_CAL_RIGHT_TRIGGER);
    }
    return HC_OK;
}
HcStatus hc_input_calibration_step(HcRuntime *r,HcInputCalibration *c,HcInputState *s,
    const HcPadSample *p,HcInputContext context,unsigned gestures) {
    if(!r || !c || c->initialized!=1 || !state_valid(s,c) || !p ||
        (gestures & ~(HC_CAL_CONFIRM|HC_CAL_CANCEL))) return HC_INVALID_ARGUMENT;
    if(!hc_input_calibration_active(c)) return HC_NOT_READY;
    if(gestures & HC_CAL_CANCEL) return hc_input_calibration_cancel(r,c,s);
    if(context!=HC_INPUT_DISABLED || s->context!=HC_INPUT_DISABLED)
        return end(r,c,s,HC_CAL_CANCELLED,HC_CAL_CONTEXT_CHANGED,HC_NOT_READY);
    if(p->physical_port!=c->physical_port || (p->buttons & ~HC_BUTTON_MASK) ||
        p->stick_x>255 || p->stick_y>255 || p->trigger_l>255 || p->trigger_r>255)
        return end(r,c,s,HC_CAL_FAILED,HC_CAL_BAD_SAMPLE,HC_INVALID_ARGUMENT);
    if(p->family!=HC_PAD_NIGHTS || p->mode!=HC_PAD_ANALOG)
        return end(r,c,s,HC_CAL_CANCELLED,HC_CAL_DEVICE_CHANGED,HC_NOT_READY);
    if(p->sequence==c->last_sequence) return HC_OK;
    if(c->last_sequence==UINT64_MAX || p->sequence!=c->last_sequence+1)
        return end(r,c,s,HC_CAL_FAILED,HC_CAL_SAMPLE_ORDER,HC_INTEGRITY);
    c->last_sequence=p->sequence; c->last_sample=*p;
    if(c->phase_samples>=c->policy.max_phase_samples)
        return end(r,c,s,HC_CAL_FAILED,HC_CAL_TIMEOUT,HC_CAPACITY);
    ++c->phase_samples;
    if(c->phase==HC_CAL_WAIT_NEUTRAL) {
        if(gestures & HC_CAL_CONFIRM) {
            c->neutral_confirm_sequence=p->sequence; memset(&c->neutral,0,sizeof(c->neutral)); phase(c,HC_CAL_NEUTRAL);
        }
        return HC_OK;
    }
    if(c->phase==HC_CAL_NEUTRAL) {
        if(p->buttons) { memset(&c->neutral,0,sizeof(c->neutral)); return HC_OK; }
        window(&c->neutral,p);
        if(!quiet(&c->neutral,&c->policy)) {
            phase(c,HC_CAL_WAIT_NEUTRAL); c->reason=HC_CAL_NOISY; return HC_NOT_READY;
        }
        if(c->neutral.count>=c->policy.neutral_samples) {
            c->center[0]=(uint16_t)((c->neutral.min[0]+c->neutral.max[0])/2);
            c->center[1]=(uint16_t)((c->neutral.min[1]+c->neutral.max[1])/2);
            phase(c,HC_CAL_STICK);
        }
        return HC_OK;
    }
    if(c->phase==HC_CAL_STICK) return stick_sample(c,p,gestures);
    if(c->phase==HC_CAL_LEFT_TRIGGER || c->phase==HC_CAL_RIGHT_TRIGGER) return trigger_sample(c,p,gestures);
    if(c->phase==HC_CAL_WAIT_FINAL) {
        if(gestures & HC_CAL_CONFIRM) {
            c->apply_confirm_sequence=p->sequence; memset(&c->final,0,sizeof(c->final)); phase(c,HC_CAL_FINAL);
        }
        return HC_OK;
    }
    if(c->phase==HC_CAL_FINAL) {
        HcInputProfile candidate; HcInputRequest request; HcStatus status;
        if(p->buttons) { memset(&c->final,0,sizeof(c->final)); return HC_OK; }
        if(!rest_all(c,p)) {
            phase(c,HC_CAL_WAIT_FINAL); c->reason=HC_CAL_NEED_NEUTRAL; return HC_NOT_READY;
        }
        window(&c->final,p);
        if(!quiet(&c->final,&c->policy)) {
            phase(c,HC_CAL_WAIT_FINAL); c->reason=HC_CAL_NOISY; return HC_NOT_READY;
        }
        if(c->final.count<c->policy.neutral_samples) return HC_OK;
        status=make_candidate(c,&s->profile,&candidate);
        if(status!=HC_OK) return end(r,c,s,HC_CAL_FAILED,HC_CAL_RANGE_ERROR,status);
        memset(&request,0,sizeof(request)); request.state=s; request.profile=&candidate;
        request.samples=p; request.sample_count=1; request.neutral_confirmed=1;
        status=hc_input_calibrate(r,&request);
        if(status!=HC_OK) return end(r,c,s,HC_CAL_FAILED,HC_CAL_RANGE_ERROR,status);
        c->applied_sequence=p->sequence; phase(c,HC_CAL_APPLIED); return HC_OK;
    }
    return HC_NOT_READY;
}

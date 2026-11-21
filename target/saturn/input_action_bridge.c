#include "input_action_bridge.h"
#include <string.h>

/* Same diagnostic measurement policy as the qualified standalone input proof;
   acceptance counts/margins, not premeasured pad characteristics or game tuning. */
static const HcCalibrationPolicy policy={12,3,3600,6,2,2,24,32,512,64,128};

HcStatus hc_diag_input_init(HcDiagnosticInput *bridge) {
    unsigned i; HcInputProfile profile; HcStatus status;
    if(!bridge) return HC_INVALID_ARGUMENT;
    memset(bridge,0,sizeof(*bridge));
    for(i=0;i<HC_HUMANS;++i) {
        status=hc_input_make_profile(i?HC_PRESET_3D_PRECISION:HC_PRESET_3D_MOVE,&profile);
        if(status!=HC_OK) return bridge->fault=status;
        status=hc_input_init(&bridge->players[i],(uint8_t)i,&profile);
        if(status!=HC_OK) return bridge->fault=status;
        bridge->players[i].nominal_nights=1;
        bridge->contexts[i]=HC_INPUT_GAMEPLAY;
    }
    bridge->initialized=1; return HC_OK;
}
static HcStatus apply(HcDiagnosticInput *b,const HcCapturedPads *frame,HcDiagnosticInputFrame *out) {
    static const HcUseIntent intents[HC_HUMANS]={HC_INTENT_RELOAD,HC_INTENT_RELOAD};
    unsigned i; HcStatus status;
    for(i=0;i<HC_HUMANS;++i) if(hc_input_calibration_active(&b->calibrations[i])) {
        uint32_t pressed=frame->pads[i].buttons & ~b->ui_buttons[i];
        unsigned gestures=(pressed & HC_BUTTON_A)?HC_CAL_CONFIRM:0;
        if(pressed & HC_BUTTON_B) gestures|=HC_CAL_CANCEL;
        b->calibration_status[i]=hc_input_calibration_step(&b->runtime,&b->calibrations[i],
            &b->players[i],&frame->pads[i],b->contexts[i],gestures);
        if(!hc_input_calibration_active(&b->calibrations[i])) b->contexts[i]=HC_INPUT_MENU;
    }
    status=hc_input_capture_apply(&b->runtime,b->players,frame,b->contexts,intents);
    if(status!=HC_OK) return status;
    for(i=0;i<HC_HUMANS;++i) {
        HcInputRequest request; HcMenuEvent events[HC_INPUT_QUEUE]; size_t count=0,j;
        memset(&request,0,sizeof(request));
        request.state=&b->players[i]; request.actions=&out->actions[i]; request.tick=frame->sequence;
        request.transitions=out->transitions[i]; request.transition_capacity=HC_INPUT_QUEUE;
        request.transition_count=&out->transition_count[i];
        status=hc_input_consume_tick(&b->runtime,&request);
        if(status!=HC_OK) return status;
        if(b->contexts[i]==HC_INPUT_MENU) {
            request.menu_events=(HcBuffer){events,sizeof(events),0}; request.menu_event_count=&count;
            status=hc_input_menu_events(&b->runtime,&request);
            if(status!=HC_OK) return status;
            for(j=0;j<count;++j) {
                switch(events[j].action) {
                case HC_MENU_LEFT: out->pose_step[i]=-1; break;
                case HC_MENU_RIGHT: out->pose_step[i]=1; break;
                case HC_MENU_UP: out->reset[i]=1; break;
                case HC_MENU_DOWN:
                    b->calibration_status[i]=hc_input_calibration_begin(&b->runtime,&b->calibrations[i],&b->players[i],&policy);
                    if(b->calibration_status[i]==HC_OK) b->contexts[i]=HC_INPUT_DISABLED;
                    break;
                case HC_MENU_CONFIRM:
                    request.preset=(HcPreset)((b->players[i].profile.preset+1)%3);
                    status=hc_input_set_preset(&b->runtime,&request);
                    if(status!=HC_OK) return status;
                    break;
                case HC_MENU_BACK: case HC_MENU_START: b->contexts[i]=HC_INPUT_GAMEPLAY; break;
                }
                if(b->contexts[i]!=HC_INPUT_MENU) break;
            }
            /* Menu/confirmation gestures never reach the renderer as action edges. */
            memset(&out->actions[i],0,sizeof(out->actions[i]));
            out->transition_count[i]=0;
        } else if(b->contexts[i]==HC_INPUT_DISABLED) {
            memset(&out->actions[i],0,sizeof(out->actions[i]));
            out->transition_count[i]=0;
        } else if(out->actions[i].pressed & HC_ACTION_BIT(HC_PAUSE)) {
            b->contexts[i]=HC_INPUT_MENU;
            memset(&out->actions[i],0,sizeof(out->actions[i]));
            out->transition_count[i]=0;
        }
        b->ui_buttons[i]=frame->pads[i].buttons;
    }
    b->latest=*frame; out->sequence=frame->sequence; return HC_OK;
}
HcStatus hc_diag_input_apply(HcDiagnosticInput *b,const HcCapturedPads *frame,HcDiagnosticInputFrame *out) {
    HcStatus status;
    if(!out) return HC_INVALID_ARGUMENT;
    memset(out,0,sizeof(*out));
    if(!b || !frame || !b->initialized) return HC_INVALID_ARGUMENT;
    if(b->fault!=HC_OK) return b->fault;
    status=apply(b,frame,out);
    if(status!=HC_OK) { b->fault=status; memset(out,0,sizeof(*out)); }
    return status;
}
const char *hc_diag_calibration_prompt(const HcDiagnosticInput *b,unsigned port) {
    const HcInputCalibration *c;
    if(!b || port>=HC_HUMANS) return "INVALID PORT";
    c=&b->calibrations[port];
    switch(c->phase) {
    case HC_CAL_WAIT_NEUTRAL:return "CENTER/RELEASE: A THEN RELEASE";
    case HC_CAL_NEUTRAL:return "HOLD NEUTRAL: COLLECTING";
    case HC_CAL_STICK:return c->armed?"FULL CIRCLE, HOLD EDGES, CENTER, A":"CENTER/RELEASE TO START RANGE";
    case HC_CAL_LEFT_TRIGGER:return c->armed?"SQUEEZE L FULL, RELEASE, A":"RELEASE TRIGGERS TO START L";
    case HC_CAL_RIGHT_TRIGGER:return c->armed?"SQUEEZE R FULL, RELEASE, A":"RELEASE TRIGGERS TO START R";
    case HC_CAL_WAIT_FINAL:return "CENTER/RELEASE: A TO VERIFY";
    case HC_CAL_FINAL:return "VERIFYING NEUTRAL BEFORE APPLY";
    case HC_CAL_CANCELLED:return "CAL CANCELLED; PROFILE UNCHANGED";
    case HC_CAL_FAILED:return "CAL FAILED; PROFILE UNCHANGED";
    case HC_CAL_APPLIED:return "SESSION CAL APPLIED";
    default:return "DOWN: OPTIONAL ANALOG CAL";
    }
}

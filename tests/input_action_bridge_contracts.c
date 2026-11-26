#include "input_action_bridge.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static HcDiagnosticInput bridge;
static HcDiagnosticInputFrame output;
static HcCapturedPads frame;
static void setup(unsigned a,unsigned b) {
    unsigned i; unsigned types[2]={a,b};
    memset(&frame,0,sizeof(frame));
    assert(hc_diag_input_init(&bridge)==HC_OK);
    frame.flags=HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    for(i=0;i<2;++i) {
        frame.pads[i].physical_port=(uint8_t)i;
        frame.pads[i].family=types[i]?HC_PAD_NIGHTS:HC_PAD_REGULAR;
        frame.pads[i].mode=types[i]==2?HC_PAD_ANALOG:HC_PAD_DIGITAL;
        frame.pads[i].stick_x=frame.pads[i].stick_y=128;
    }
}
static void step(uint32_t a,uint32_t b) {
    ++frame.sequence; frame.pads[0].sequence=frame.pads[1].sequence=frame.sequence;
    frame.pads[0].buttons=a;frame.pads[1].buttons=b;
    assert(hc_diag_input_apply(&bridge,&frame,&output)==HC_OK);
}
static unsigned fire(unsigned p) {
    size_t j; unsigned count=0;
    for(j=0;j<output.transition_count[p];++j) {
        assert(output.transitions[p][j].sample_sequence==frame.sequence);
        count+=(output.transitions[p][j].pressed & HC_ACTION_BIT(HC_FIRE))!=0;
    }
    return count;
}
static void all_pairings(void) {
    unsigned a,b,p;
    for(a=0;a<3;++a) for(b=0;b<3;++b) {
        setup(a,b);
        step(HC_BUTTON_R,HC_BUTTON_R);assert(!fire(0)&&!fire(1));
        step(0,0);step(HC_BUTTON_R,HC_BUTTON_R);assert(fire(0)==1&&fire(1)==1);
        step(HC_BUTTON_R,HC_BUTTON_R);assert(!fire(0)&&!fire(1));
        step(0,0);step(HC_BUTTON_R,HC_BUTTON_R);assert(fire(0)==1&&fire(1)==1);
        step(0,0);step(HC_BUTTON_UP,HC_BUTTON_UP);
        for(p=0;p<2;++p) {
            unsigned analog = (p ? b : a)==2;
            assert((output.actions[p].move_y != 0)==!analog && !bridge.players[p].profile.calibrated);
            if(analog) {
                assert((output.actions[p].held & HC_ACTION_BIT(HC_RELOAD)) != 0);
                frame.pads[p].stick_y=1;
            }
        }
        step(0,0);
        if(a==2) assert(output.actions[0].move_y==HC_AXIS_ONE && !output.actions[0].look_y);
        if(b==2) assert(output.actions[1].look_y==HC_AXIS_ONE && !output.actions[1].move_y);
        frame.pads[0].stick_y=frame.pads[1].stick_y=128;
        step(0,0);step(HC_BUTTON_START,HC_BUTTON_START);step(0,0);
        assert(bridge.contexts[0]==HC_INPUT_MENU&&bridge.contexts[1]==HC_INPUT_MENU);
        step(0,0);step(HC_BUTTON_RIGHT|HC_BUTTON_R,HC_BUTTON_LEFT|HC_BUTTON_R);
        assert(output.pose_step[0]==1&&output.pose_step[1]==-1&&!fire(0)&&!fire(1));
        step(0,0);step(HC_BUTTON_UP,HC_BUTTON_UP);assert(output.reset[0]&&output.reset[1]);
        step(0,0);step(HC_BUTTON_B,HC_BUTTON_B);assert(!fire(0)&&!fire(1));
        step(HC_BUTTON_R,HC_BUTTON_R);assert(!fire(0)&&!fire(1));
        step(0,0);step(HC_BUTTON_R,HC_BUTTON_R);assert(fire(0)==1&&fire(1)==1);
    }
}
static void calibration_and_faults(void) {
    setup(2,0);step(0,0);step(0,0);step(HC_BUTTON_START,HC_BUTTON_START);step(0,0);step(0,0);
    step(HC_BUTTON_DOWN,HC_BUTTON_DOWN);
    assert(hc_input_calibration_active(&bridge.calibrations[0]));
    assert(bridge.calibration_status[1]==HC_NOT_READY);
    step(0,0);step(HC_BUTTON_A|HC_BUTTON_R,HC_BUTTON_R);
    assert(!fire(0)&&!fire(1)&&!bridge.players[0].profile.calibrated);
    step(0,0);step(HC_BUTTON_B,0);
    assert(!hc_input_calibration_active(&bridge.calibrations[0])&&!fire(0));
    assert(bridge.contexts[0]==HC_INPUT_MENU);
    step(0,0);step(HC_BUTTON_B,HC_BUTTON_B);step(0,0);
    step(HC_BUTTON_R,HC_BUTTON_R);assert(fire(0)==1&&fire(1)==1);
    ++frame.sequence;frame.pads[0].sequence=frame.pads[1].sequence=frame.sequence;
    frame.pads[1].physical_port=0;
    assert(hc_diag_input_apply(&bridge,&frame,&output)!=HC_OK);
    assert(!output.sequence&&!output.transition_count[0]&&!output.actions[0].held);
    frame.pads[1].physical_port=1;
    assert(hc_diag_input_apply(&bridge,&frame,&output)!=HC_OK);
    assert(!output.sequence);
}
int main(void) {
    all_pairings();calibration_and_faults();
    puts("Diagnostic action bridge: nine pairings, ordered edges, menu/cal isolation and sticky failure pass.");
    return 0;
}

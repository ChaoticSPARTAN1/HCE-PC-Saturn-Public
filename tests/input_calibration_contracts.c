#include "hc/input_calibration.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define BIT(a) HC_ACTION_BIT(a)
typedef struct {
    HcRuntime runtime; HcInputState state; HcInputCalibration calibration;
    HcCalibrationPolicy policy; HcPadSample sample; HcActions actions;
    uint64_t sequence,tick; uint16_t x,y,left,right;
} Fixture;
static HcCalibrationPolicy policy(void) {
    /* Synthetic measurement acceptance parameters, not pad or gameplay tuning. */
    HcCalibrationPolicy p={4,3,200,6,2,2,24,32,512,64,128}; return p;
}
static void consume(Fixture *f) {
    HcInputRequest r; HcActions events[HC_INPUT_QUEUE]; size_t count;
    memset(&r,0,sizeof(r)); r.state=&f->state; r.actions=&f->actions;
    r.tick=++f->tick; r.transitions=events; r.transition_capacity=HC_INPUT_QUEUE; r.transition_count=&count;
    assert(hc_input_consume_tick(&f->runtime,&r)==HC_OK);
}
static void latch(Fixture *f,HcInputContext context) {
    HcInputRequest r;
    memset(&r,0,sizeof(r)); r.state=&f->state; r.samples=&f->sample; r.sample_count=1; r.context=context;
    assert(hc_input_latch(&f->runtime,&r)==HC_OK); consume(f);
}
static void initialize(Fixture *f,unsigned port) {
    HcInputProfile p; HcInputRequest r; unsigned i;
    memset(f,0,sizeof(*f)); f->policy=policy();
    f->x=port?90:120; f->y=port?160:135; f->left=port?20:10; f->right=port?80:60;
    assert(hc_input_make_profile(HC_PRESET_3D_MOVE,&p)==HC_OK);
    p.invert_look=1; p.sensitivity=8; p.aim_assist=HC_ASSIST_LOW; p.crouch_toggle=0;
    p.trigger_off=6; p.trigger_on=9;
    for(i=0;i<p.digital_fallback.count;++i) {
        if(p.digital_fallback.bindings[i].action==HC_JUMP) p.digital_fallback.bindings[i].buttons=HC_BUTTON_C;
        else if(p.digital_fallback.bindings[i].action==HC_MELEE) p.digital_fallback.bindings[i].buttons=HC_BUTTON_A;
    }
    assert(hc_input_init(&f->state,(uint8_t)port,&p)==HC_OK);
    f->sample.family=HC_PAD_NIGHTS; f->sample.mode=HC_PAD_ANALOG; f->sample.physical_port=(uint8_t)port;
    f->sample.stick_x=f->x; f->sample.stick_y=f->y; f->sample.trigger_l=f->left; f->sample.trigger_r=f->right;
    for(i=0;i<2;++i) { f->sample.sequence=++f->sequence; latch(f,HC_INPUT_MENU); }
    memset(&r,0,sizeof(r)); r.state=&f->state;
    assert(hc_input_validate_bindings(&f->runtime,&r)==HC_OK);
    assert(hc_input_calibration_begin(&f->runtime,&f->calibration,&f->state,&f->policy)==HC_OK);
    assert(f->state.context==HC_INPUT_DISABLED && f->state.awaiting_neutral);
}
static HcStatus observe(Fixture *f,uint16_t x,uint16_t y,uint16_t l,uint16_t r,unsigned gestures) {
    HcStatus status;
    f->sample.stick_x=x; f->sample.stick_y=y; f->sample.trigger_l=l; f->sample.trigger_r=r;
    f->sample.buttons=(gestures & HC_CAL_CONFIRM)?HC_BUTTON_A:0;
    f->sample.sequence=++f->sequence;
    status=hc_input_calibration_step(&f->runtime,&f->calibration,&f->state,&f->sample,HC_INPUT_DISABLED,gestures);
    latch(f,HC_INPUT_DISABLED);
    assert(!f->actions.held && !f->actions.pressed);
    return status;
}
static HcStatus rest(Fixture *f,unsigned gestures) {
    return observe(f,f->x,f->y,f->left,f->right,gestures);
}
static void baseline(Fixture *f) {
    unsigned i;
    assert(rest(f,HC_CAL_CONFIRM)==HC_OK);
    assert(f->calibration.phase==HC_CAL_NEUTRAL);
    for(i=0;i<f->policy.neutral_samples;++i) {
        int delta=(i&1)?1:-1;
        assert(observe(f,(uint16_t)(f->x+delta),(uint16_t)(f->y+delta),
            (uint16_t)(f->left+delta),(uint16_t)(f->right+delta),0)==HC_OK);
    }
    assert(f->calibration.phase==HC_CAL_STICK);
}
static void stick_range(Fixture *f) {
    unsigned i;
    assert(rest(f,0)==HC_OK);
    for(i=0;i<f->policy.extreme_samples;++i) assert(observe(f,16,f->y,f->left,f->right,0)==HC_OK);
    for(i=0;i<f->policy.extreme_samples;++i) assert(observe(f,232,f->y,f->left,f->right,0)==HC_OK);
    for(i=0;i<f->policy.extreme_samples;++i) assert(observe(f,f->x,20,f->left,f->right,0)==HC_OK);
    for(i=0;i<f->policy.extreme_samples;++i) assert(observe(f,f->x,240,f->left,f->right,0)==HC_OK);
    assert(rest(f,HC_CAL_CONFIRM)==HC_OK); assert(f->calibration.phase==HC_CAL_LEFT_TRIGGER);
}
static void trigger_range(Fixture *f,unsigned side) {
    unsigned i;
    assert(rest(f,0)==HC_OK);
    for(i=0;i<f->policy.extreme_samples;++i)
        assert(observe(f,f->x,f->y,(uint16_t)(f->left+(side?0:201)),(uint16_t)(f->right+(side?81:0)),0)==HC_OK);
    assert(rest(f,HC_CAL_CONFIRM)==HC_OK);
    assert(f->calibration.phase==(side?HC_CAL_WAIT_FINAL:HC_CAL_RIGHT_TRIGGER));
}
static void final_apply(Fixture *f) {
    unsigned i;
    assert(!f->state.profile.calibrated);
    assert(rest(f,HC_CAL_CONFIRM)==HC_OK); assert(f->calibration.phase==HC_CAL_FINAL);
    for(i=0;i<f->policy.neutral_samples;++i) assert(rest(f,0)==HC_OK);
    assert(f->calibration.phase==HC_CAL_APPLIED && f->state.profile.calibrated);
    assert(f->calibration.applied_sequence==f->sample.sequence && !f->sample.buttons);
    assert(f->calibration.apply_confirm_sequence<f->calibration.applied_sequence);
}
static void test_measurement_and_preservation(void) {
    Fixture f[2]; HcInputProfile original[2]; unsigned i;
    for(i=0;i<2;++i) { initialize(&f[i],i); original[i]=f[i].state.profile; }
    for(i=0;i<2;++i) {
        HcInputProfile *p=&f[i].state.profile;
        baseline(&f[i]); stick_range(&f[i]); trigger_range(&f[i],0); trigger_range(&f[i],1); final_apply(&f[i]);
        assert(p->center_x==f[i].x && p->center_y==f[i].y);
        assert(p->min_x==16 && p->max_x==232 && p->min_y==20 && p->max_y==240);
        assert(p->deadzone>512 && p->deadzone<HC_AXIS_ONE && p->saturation==HC_AXIS_ONE);
        assert(p->independent_triggers && p->trigger_l_off==f[i].left+51 && p->trigger_l_on==f[i].left+101);
        assert(p->trigger_r_off==f[i].right+21 && p->trigger_r_on==f[i].right+41);
        assert(p->trigger_off==6 && p->trigger_on==9);
        assert(p->invert_look==original[i].invert_look && p->sensitivity==8 && p->aim_assist==HC_ASSIST_LOW && !p->crouch_toggle);
        assert(!memcmp(&p->primary,&original[i].primary,sizeof(p->primary)));
        assert(!memcmp(&p->digital_fallback,&original[i].digital_fallback,sizeof(p->digital_fallback)));
        if(!i) assert(!f[1].state.profile.calibrated && f[1].calibration.phase==HC_CAL_WAIT_NEUTRAL);
    }
    {
        Fixture replay; initialize(&replay,0);
        baseline(&replay); stick_range(&replay); trigger_range(&replay,0); trigger_range(&replay,1); final_apply(&replay);
        assert(!memcmp(&replay.state.profile,&f[0].state.profile,sizeof(replay.state.profile)));
        assert(replay.calibration.applied_sequence==f[0].calibration.applied_sequence);
    }
}
static void test_confirmation_noise_and_stale_ranges(void) {
    Fixture f; HcInputProfile original; unsigned i;
    initialize(&f,0); original=f.state.profile;
    for(i=0;i<8;++i) assert(rest(&f,0)==HC_OK);
    assert(f.calibration.phase==HC_CAL_WAIT_NEUTRAL && f.calibration.neutral.count==0);
    assert(rest(&f,HC_CAL_CONFIRM)==HC_OK); assert(rest(&f,0)==HC_OK);
    assert(observe(&f,(uint16_t)(f.x+10),f.y,f.left,f.right,0)==HC_NOT_READY);
    assert(f.calibration.phase==HC_CAL_WAIT_NEUTRAL && f.calibration.reason==HC_CAL_NOISY);
    baseline(&f);
    for(i=0;i<6;++i) assert(observe(&f,232,f.y,f.left,f.right,0)==HC_OK);
    assert(observe(&f,232,f.y,f.left,f.right,HC_CAL_CONFIRM)==HC_OK);
    assert(f.calibration.phase==HC_CAL_STICK && !f.calibration.armed);
    assert(rest(&f,0)==HC_OK);
    for(i=0;i<6;++i) assert(observe(&f,232,f.y,f.left,f.right,0)==HC_OK);
    assert(rest(&f,HC_CAL_CONFIRM)==HC_NOT_READY && f.calibration.phase==HC_CAL_STICK);
    assert(!memcmp(&original,&f.state.profile,sizeof(original)));
    stick_range(&f);
    for(i=0;i<6;++i) assert(observe(&f,f.x,f.y,(uint16_t)(f.left+201),f.right,0)==HC_OK);
    assert(observe(&f,f.x,f.y,(uint16_t)(f.left+201),f.right,HC_CAL_CONFIRM)==HC_OK);
    assert(!f.calibration.armed && f.calibration.phase==HC_CAL_LEFT_TRIGGER);
    assert(rest(&f,0)==HC_OK);
    for(i=0;i<3;++i) assert(observe(&f,f.x,f.y,(uint16_t)(f.left+20),f.right,0)==HC_OK);
    assert(rest(&f,HC_CAL_CONFIRM)==HC_NOT_READY && !f.state.profile.calibrated);
    trigger_range(&f,0); trigger_range(&f,1);
    assert(rest(&f,HC_CAL_CONFIRM)==HC_OK);
    assert(observe(&f,(uint16_t)(f.x+20),f.y,f.left,f.right,0)==HC_NOT_READY);
    assert(f.calibration.phase==HC_CAL_WAIT_FINAL && !f.state.profile.calibrated);
    for(i=0;i<8;++i) assert(rest(&f,0)==HC_OK);
    assert(!f.state.profile.calibrated); final_apply(&f);
}
static void test_cancel_order_and_timeout(void) {
    Fixture f; HcInputProfile original; HcInputCalibration before; HcStatus status; unsigned i;
    initialize(&f,0); original=f.state.profile; before=f.calibration;
    assert(hc_input_calibration_step(&f.runtime,&f.calibration,&f.state,&f.sample,HC_INPUT_DISABLED,HC_CAL_CONFIRM)==HC_OK);
    assert(!memcmp(&before,&f.calibration,sizeof(before)));
    assert(rest(&f,HC_CAL_CANCEL)==HC_OK && f.calibration.phase==HC_CAL_CANCELLED);
    assert(!memcmp(&original,&f.state.profile,sizeof(original)));
    initialize(&f,0); f.sample.sequence=f.sequence+2;
    status=hc_input_calibration_step(&f.runtime,&f.calibration,&f.state,&f.sample,HC_INPUT_DISABLED,0);
    assert(status==HC_INTEGRITY && f.calibration.phase==HC_CAL_FAILED && f.state.awaiting_neutral);
    initialize(&f,0); f.sample.sequence=++f.sequence; f.sample.mode=HC_PAD_DIGITAL; f.sample.family=HC_PAD_REGULAR;
    assert(hc_input_calibration_step(&f.runtime,&f.calibration,&f.state,&f.sample,HC_INPUT_DISABLED,0)==HC_NOT_READY);
    assert(f.calibration.phase==HC_CAL_CANCELLED && !f.state.profile.calibrated);
    initialize(&f,0); f.sample.sequence=++f.sequence;
    assert(hc_input_calibration_step(&f.runtime,&f.calibration,&f.state,&f.sample,HC_INPUT_GAMEPLAY,0)==HC_NOT_READY);
    assert(f.calibration.phase==HC_CAL_CANCELLED && f.state.awaiting_neutral);
    initialize(&f,0); f.sample.sequence=++f.sequence; f.sample.stick_x=256;
    assert(hc_input_calibration_step(&f.runtime,&f.calibration,&f.state,&f.sample,HC_INPUT_DISABLED,0)==HC_INVALID_ARGUMENT);
    assert(f.calibration.phase==HC_CAL_FAILED && !f.state.profile.calibrated);
    initialize(&f,0); f.policy.max_phase_samples=4;
    assert(hc_input_calibration_begin(&f.runtime,&f.calibration,&f.state,&f.policy)==HC_OK);
    for(i=0;i<4;++i) assert(rest(&f,0)==HC_OK);
    assert(rest(&f,0)==HC_CAPACITY && f.calibration.phase==HC_CAL_FAILED);
}
static void test_policy_and_digital_bypass(void) {
    Fixture f; HcInputCalibration before; HcInputState state_before; HcCalibrationPolicy p=policy();
    assert(hc_input_calibration_policy_valid(&p)==HC_OK);
    p.trigger_release_q8=p.trigger_press_q8; assert(hc_input_calibration_policy_valid(&p)==HC_INVALID_ARGUMENT);
    p=policy(); p.min_axis_excursion=2; assert(hc_input_calibration_policy_valid(&p)==HC_INVALID_ARGUMENT);
    p=policy(); p.neutral_samples=1; assert(hc_input_calibration_policy_valid(&p)==HC_INVALID_ARGUMENT);
    initialize(&f,0); assert(hc_input_calibration_cancel(&f.runtime,&f.calibration,&f.state)==HC_OK);
    f.sample.family=HC_PAD_REGULAR; f.sample.mode=HC_PAD_DIGITAL; f.sample.sequence=++f.sequence; latch(&f,HC_INPUT_MENU);
    before=f.calibration; state_before=f.state;
    assert(hc_input_calibration_begin(&f.runtime,&f.calibration,&f.state,&f.policy)==HC_NOT_READY);
    assert(!memcmp(&before,&f.calibration,sizeof(before)) && !memcmp(&state_before,&f.state,sizeof(state_before)));
    f.sample.sequence=++f.sequence; latch(&f,HC_INPUT_GAMEPLAY);
    f.sample.sequence=++f.sequence; f.sample.buttons=HC_BUTTON_C; latch(&f,HC_INPUT_GAMEPLAY);
    assert(f.actions.pressed==BIT(HC_JUMP));
}
static void test_asymmetric_and_legacy_thresholds(void) {
    Fixture f; HcInputRequest r; HcInputProfile p; unsigned i;
    initialize(&f,0); baseline(&f); stick_range(&f); trigger_range(&f,0); trigger_range(&f,1); final_apply(&f);
    f.sample.sequence=++f.sequence; latch(&f,HC_INPUT_GAMEPLAY);
    f.sample.trigger_l=(uint16_t)(f.state.profile.trigger_l_on-1);
    f.sample.trigger_r=f.state.profile.trigger_r_on;
    f.sample.sequence=++f.sequence; latch(&f,HC_INPUT_GAMEPLAY);
    assert((f.actions.held & BIT(HC_FIRE)) && !(f.actions.held & BIT(HC_THROW_GRENADE)));
    f.sample.trigger_l=f.state.profile.trigger_l_on; f.sample.trigger_r=f.state.profile.trigger_r_off+1;
    f.sample.sequence=++f.sequence; latch(&f,HC_INPUT_GAMEPLAY);
    assert((f.actions.held & (BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)))==(BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)));
    f.sample.trigger_l=f.state.profile.trigger_l_off; f.sample.trigger_r=f.state.profile.trigger_r_off;
    f.sample.sequence=++f.sequence; latch(&f,HC_INPUT_GAMEPLAY);
    assert(!f.actions.held && (f.actions.released & BIT(HC_FIRE)) && (f.actions.released & BIT(HC_THROW_GRENADE)));
    p=f.state.profile; p.independent_triggers=0; p.trigger_off=80; p.trigger_on=100;
    p.trigger_l_on=p.trigger_r_on=0; p.trigger_l_off=p.trigger_r_off=255;
    memset(&r,0,sizeof(r)); r.state=&f.state; r.profile=&p;
    assert(hc_input_set_profile(&f.runtime,&r)==HC_OK);
    f.sample.trigger_l=f.left; f.sample.trigger_r=f.right; f.sample.sequence=++f.sequence; latch(&f,HC_INPUT_GAMEPLAY);
    for(i=0;i<2;++i) {
        f.sample.trigger_l=f.sample.trigger_r=(uint16_t)(i?100:99); f.sample.sequence=++f.sequence; latch(&f,HC_INPUT_GAMEPLAY);
        assert(!!(f.actions.held & BIT(HC_FIRE))==(int)i && !!(f.actions.held & BIT(HC_THROW_GRENADE))==(int)i);
    }
    p.independent_triggers=1; assert(hc_input_validate_bindings(&f.runtime,&r)==HC_INVALID_ARGUMENT);
}
static void test_extremum_noise_and_interleaving(void) {
    Fixture f[2]; unsigned i;
    initialize(&f[0],0); initialize(&f[1],1);
    assert(rest(&f[0],HC_CAL_CONFIRM)==HC_OK); assert(rest(&f[1],HC_CAL_CONFIRM)==HC_OK);
    for(i=0;i<4;++i) { assert(rest(&f[0],0)==HC_OK); assert(rest(&f[1],0)==HC_OK); }
    assert(f[0].calibration.phase==HC_CAL_STICK && f[1].calibration.phase==HC_CAL_STICK);
    assert(rest(&f[1],HC_CAL_CANCEL)==HC_OK);
    stick_range(&f[0]); assert(rest(&f[0],0)==HC_OK);
    assert(observe(&f[0],f[0].x,f[0].y,255,f[0].right,0)==HC_OK);
    for(i=0;i<4;++i) assert(observe(&f[0],f[0].x,f[0].y,211,f[0].right,0)==HC_OK);
    assert(rest(&f[0],HC_CAL_CONFIRM)==HC_NOT_READY);
    assert(f[0].calibration.trigger_hits[0]==1 && !f[0].state.profile.calibrated);
    assert(f[1].calibration.phase==HC_CAL_CANCELLED && !f[1].state.profile.calibrated);
}
int main(void) {
    test_measurement_and_preservation(); test_confirmation_noise_and_stale_ranges();
    test_cancel_order_and_timeout(); test_policy_and_digital_bypass(); test_asymmetric_and_legacy_thresholds();
    test_extremum_noise_and_interleaving();
    puts("Confirmed calibration measurement contracts passed; no physical calibration claim."); return 0;
}

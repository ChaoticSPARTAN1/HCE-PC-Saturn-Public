#include "hc/input.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define BIT(a) HC_ACTION_BIT(a)
typedef struct {
    HcRuntime runtime; HcInputState state; HcInputRequest request;
    HcPadSample sample; HcActions result, events[HC_INPUT_QUEUE];
    HcMenuEvent menu[HC_INPUT_QUEUE]; size_t count, menu_count;
    uint64_t sequence,tick;
} Fixture;
static void initialize(Fixture *f,HcPreset preset,uint8_t port) {
    HcInputProfile profile;
    memset(f,0,sizeof(*f));
    assert(hc_input_make_profile(preset,&profile)==HC_OK);
    assert(hc_input_init(&f->state,port,&profile)==HC_OK);
    f->sample.family=HC_PAD_REGULAR; f->sample.mode=HC_PAD_DIGITAL;
    f->sample.physical_port=port; f->sample.stick_x=f->sample.stick_y=128;
    f->request.state=&f->state; f->request.samples=&f->sample; f->request.sample_count=1;
    f->request.actions=&f->result; f->request.transitions=f->events;
    f->request.transition_capacity=HC_INPUT_QUEUE; f->request.transition_count=&f->count;
    f->request.menu_events=(HcBuffer){f->menu,sizeof(f->menu),0};
    f->request.menu_event_count=&f->menu_count;
}
static HcStatus send(Fixture *f,uint32_t buttons) {
    f->sample.buttons=buttons; f->sample.sequence=++f->sequence;
    return hc_input_latch(&f->runtime,&f->request);
}
static void consume(Fixture *f) {
    f->request.tick=++f->tick;
    assert(hc_input_consume_tick(&f->runtime,&f->request)==HC_OK);
}
static void ready_digital(Fixture *f) {
    assert(send(f,0)==HC_OK); assert(send(f,0)==HC_OK);
    assert(!f->state.awaiting_neutral);
}
static HcInputProfile calibrated_profile(const Fixture *f) {
    HcInputProfile p=f->state.profile;
    /* Synthetic protocol fixtures, not measured pad defaults or gameplay tuning. */
    p.min_x=p.min_y=0; p.max_x=p.max_y=255; p.center_x=p.center_y=128;
    p.deadzone=1000; p.saturation=30000; p.trigger_off=80; p.trigger_on=100; p.calibrated=1;
    return p;
}
static void ready_analog(Fixture *f) {
    HcInputProfile p=calibrated_profile(f);
    f->sample.family=HC_PAD_NIGHTS; f->sample.mode=HC_PAD_ANALOG;
    f->sample.sequence=++f->sequence;
    f->request.profile=&p; f->request.neutral_confirmed=1;
    assert(hc_input_calibrate(&f->runtime,&f->request)==HC_OK);
    f->request.profile=0;
    assert(send(f,0)==HC_OK); assert(!f->state.awaiting_neutral);
}
static void test_presets_and_pairs(void) {
    unsigned preset,port,first,second;
    for(preset=0;preset<3;++preset) for(port=0;port<2;++port) {
        Fixture f; initialize(&f,(HcPreset)preset,(uint8_t)port); ready_digital(&f);
        assert(send(&f,HC_BUTTON_UP|HC_BUTTON_RIGHT|HC_BUTTON_Y|HC_BUTTON_X)==HC_OK); consume(&f);
        assert(f.result.move_x>0 && f.result.move_y>0 && f.result.look_x<0 && f.result.look_y>0);
        assert((int64_t)f.result.move_x*f.result.move_x+(int64_t)f.result.move_y*f.result.move_y<=
            (int64_t)HC_AXIS_ONE*HC_AXIS_ONE);
        assert(send(&f,0)==HC_OK); assert(send(&f,HC_BUTTON_A|HC_BUTTON_C|HC_BUTTON_R|HC_BUTTON_L)==HC_OK); consume(&f);
        assert((f.result.held & (BIT(HC_JUMP)|BIT(HC_MELEE)|BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)))==
            (BIT(HC_JUMP)|BIT(HC_MELEE)|BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)));
    }
    for(first=0;first<2;++first) for(second=0;second<2;++second) {
        Fixture players[2];
        for(port=0;port<2;++port) {
            initialize(&players[port],HC_PRESET_3D_MOVE,(uint8_t)port);
            if(port?second:first) ready_analog(&players[port]); else ready_digital(&players[port]);
        }
        assert(send(&players[0],HC_BUTTON_A)==HC_OK); consume(&players[0]); consume(&players[1]);
        assert(players[0].result.pressed==BIT(HC_JUMP) && !players[1].result.held);
        players[1].sample.physical_port=0;
        assert(send(&players[1],HC_BUTTON_R)==HC_INVALID_ARGUMENT);
        assert(players[1].state.physical_port==1);
    }
}
static void test_analog(void) {
    unsigned preset,port;
    for(preset=0;preset<3;++preset) for(port=0;port<2;++port) {
        Fixture f; initialize(&f,(HcPreset)preset,(uint8_t)port); ready_analog(&f);
        f.sample.stick_x=130; f.sample.stick_y=127;
        assert(send(&f,0)==HC_OK); consume(&f);
        assert(!f.result.move_x && !f.result.look_x && !f.result.move_y && !f.result.look_y);
        f.sample.stick_x=255; f.sample.stick_y=0;
        assert(send(&f,HC_BUTTON_Y)==HC_OK); consume(&f);
        if(preset==HC_PRESET_3D_MOVE) assert(f.result.move_x>0 && f.result.move_y>0 && f.result.look_y==HC_AXIS_ONE);
        if(preset==HC_PRESET_3D_PRECISION) assert(f.result.look_x>0 && f.result.look_y>0 && f.result.move_y==HC_AXIS_ONE);
        if(preset==HC_PRESET_DIGITAL_CLASSIC) assert(!f.result.move_x && !f.result.move_y && f.result.look_y==HC_AXIS_ONE);
        assert((int64_t)f.result.look_x*f.result.look_x+(int64_t)f.result.look_y*f.result.look_y<=
            (int64_t)HC_AXIS_ONE*HC_AXIS_ONE);
        if(preset==HC_PRESET_3D_PRECISION) {
            assert(send(&f,HC_BUTTON_Y|HC_BUTTON_Z)==HC_OK); consume(&f);
            assert(f.result.move_x>0 && f.result.move_y>0 && f.result.look_x>0 && f.result.look_y>0);
            assert(send(&f,HC_BUTTON_B|HC_BUTTON_X)==HC_OK); consume(&f);
            assert(f.result.move_x<0 && f.result.move_y<0 && f.result.look_x>0 && f.result.look_y>0);
        }
        if(preset!=HC_PRESET_DIGITAL_CLASSIC) {
            assert(send(&f,HC_BUTTON_UP|HC_BUTTON_RIGHT)==HC_OK); consume(&f);
            assert((f.result.held & (BIT(HC_RELOAD)|BIT(HC_ZOOM)))==(BIT(HC_RELOAD)|BIT(HC_ZOOM)));
            assert(send(&f,HC_BUTTON_DOWN|HC_BUTTON_LEFT)==HC_OK); consume(&f);
            assert((f.result.held & (BIT(HC_SWITCH_WEAPON)|BIT(HC_SWITCH_GRENADE)))==
                   (BIT(HC_SWITCH_WEAPON)|BIT(HC_SWITCH_GRENADE)));
            if(preset==HC_PRESET_3D_PRECISION) assert(!f.result.move_x && !f.result.move_y);
        }
        f.sample.stick_x=f.sample.stick_y=128;
        assert(send(&f,0)==HC_OK); consume(&f);
        f.sample.trigger_r=99; assert(send(&f,HC_BUTTON_R)==HC_OK); consume(&f); assert(!(f.result.held & BIT(HC_FIRE)));
        f.sample.trigger_r=100; assert(send(&f,HC_BUTTON_R)==HC_OK); consume(&f); assert(f.result.pressed & BIT(HC_FIRE));
        f.sample.trigger_r=90; assert(send(&f,0)==HC_OK); consume(&f); assert((f.result.held & BIT(HC_FIRE)) && !(f.result.pressed & BIT(HC_FIRE)));
        f.sample.trigger_r=80; assert(send(&f,HC_BUTTON_R)==HC_OK); consume(&f); assert(f.result.released & BIT(HC_FIRE));
        if(preset!=HC_PRESET_DIGITAL_CLASSIC) {
            assert(send(&f,HC_BUTTON_UP)==HC_OK); consume(&f); assert(f.result.pressed & BIT(HC_RELOAD));
            assert(send(&f,0)==HC_OK); f.request.use_intent=HC_INTENT_USE;
            assert(send(&f,HC_BUTTON_UP)==HC_OK); consume(&f); assert((f.result.pressed & BIT(HC_USE)) && !(f.result.held & BIT(HC_RELOAD)));
            assert(send(&f,0)==HC_OK);
            assert(send(&f,HC_BUTTON_START|HC_BUTTON_A)==HC_OK); consume(&f); assert(f.result.pressed & BIT(HC_USE));
            assert(send(&f,0)==HC_OK); f.request.use_intent=HC_INTENT_RELOAD;
        }
    }
    {
        Fixture f; HcInputProfile p; HcInputState before;
        initialize(&f,HC_PRESET_3D_MOVE,0); p=calibrated_profile(&f);
        f.sample.family=HC_PAD_NIGHTS; f.sample.mode=HC_PAD_ANALOG; f.sample.stick_x=200; f.sample.sequence=1;
        f.request.profile=&p; f.request.neutral_confirmed=1; before=f.state;
        assert(hc_input_calibrate(&f.runtime,&f.request)==HC_NOT_READY);
        assert(!memcmp(&before,&f.state,sizeof before));
        p.trigger_off=p.trigger_on; assert(hc_input_calibrate(&f.runtime,&f.request)==HC_INVALID_ARGUMENT);
        p=calibrated_profile(&f); f.sample.stick_x=128; f.request.neutral_confirmed=0;
        assert(hc_input_calibrate(&f.runtime,&f.request)==HC_INVALID_ARGUMENT);
    }
}
static void test_transitions(void) {
    Fixture f; HcInputState before; HcActions output; size_t count;
    initialize(&f,HC_PRESET_DIGITAL_CLASSIC,0); ready_digital(&f);
    assert(send(&f,HC_BUTTON_R)==HC_OK); assert(send(&f,0)==HC_OK);
    assert(send(&f,HC_BUTTON_R)==HC_OK); assert(send(&f,0)==HC_OK);
    before=f.state; f.request.transition_capacity=3; f.request.tick=1;
    memset(&f.result,0x55,sizeof f.result); output=f.result; f.count=71; count=f.count;
    assert(hc_input_consume_tick(&f.runtime,&f.request)==HC_CAPACITY);
    assert(!memcmp(&before,&f.state,sizeof before) && !memcmp(&output,&f.result,sizeof output) && f.count==count);
    f.request.transition_capacity=HC_INPUT_QUEUE; consume(&f);
    assert(f.count==4 && f.events[0].pressed==BIT(HC_FIRE) && f.events[1].released==BIT(HC_FIRE));
    assert(f.events[2].pressed==BIT(HC_FIRE) && f.events[3].released==BIT(HC_FIRE));
    assert(f.events[0].sample_sequence<f.events[2].sample_sequence && f.events[2].tick==1);
    consume(&f); assert(!f.count && !f.result.pressed && !f.result.released);
    before=f.state; output=f.result;
    assert(hc_input_consume_tick(&f.runtime,&f.request)==HC_INVALID_ARGUMENT);
    assert(!memcmp(&before,&f.state,sizeof before) && !memcmp(&output,&f.result,sizeof output));
    assert(hc_input_latch(&f.runtime,&f.request)==HC_OK); assert(!memcmp(&before,&f.state,sizeof before));
    --f.sample.sequence; assert(hc_input_latch(&f.runtime,&f.request)==HC_INVALID_ARGUMENT);
}
static void test_chords(void) {
    const uint32_t keys[]={HC_BUTTON_A,HC_BUTTON_C,HC_BUTTON_X,HC_BUTTON_Y,HC_BUTTON_Z,HC_BUTTON_B,HC_BUTTON_L};
    const HcAction actions[]={HC_RELOAD,HC_SWITCH_WEAPON,HC_SWITCH_GRENADE,HC_ZOOM,HC_CROUCH,HC_FLASHLIGHT,HC_SCOREBOARD};
    unsigned i;
    for(i=0;i<sizeof(keys)/sizeof(keys[0]);++i) {
        Fixture f; initialize(&f,HC_PRESET_DIGITAL_CLASSIC,0); ready_digital(&f);
        assert(send(&f,HC_BUTTON_START|keys[i])==HC_OK); consume(&f);
        assert(f.result.pressed==BIT(actions[i]));
        assert(send(&f,keys[i])==HC_OK); consume(&f);
        assert(!(f.result.pressed & BIT(HC_PAUSE)));
        if(actions[i]!=HC_CROUCH) assert(!f.result.held);
        assert(send(&f,0)==HC_OK); assert(send(&f,HC_BUTTON_A)==HC_OK); consume(&f);
        assert(f.result.pressed & BIT(HC_JUMP));
    }
    {
        Fixture f; initialize(&f,HC_PRESET_DIGITAL_CLASSIC,0); ready_digital(&f);
        assert(send(&f,HC_BUTTON_START)==HC_OK); assert(send(&f,0)==HC_OK); consume(&f);
        assert(f.result.pressed==BIT(HC_PAUSE) && f.result.released==BIT(HC_PAUSE) && !f.result.held);
        assert(send(&f,HC_BUTTON_A)==HC_OK); consume(&f);
        assert(send(&f,HC_BUTTON_A|HC_BUTTON_START)==HC_OK); consume(&f);
        assert(!(f.result.pressed & BIT(HC_RELOAD)) && (f.result.released & BIT(HC_JUMP)));
        assert(send(&f,HC_BUTTON_START)==HC_OK); assert(send(&f,HC_BUTTON_START|HC_BUTTON_A)==HC_OK); consume(&f);
        assert(f.result.pressed & BIT(HC_RELOAD));
        assert(send(&f,HC_BUTTON_START)==HC_OK); assert(send(&f,0)==HC_OK); consume(&f);
        assert(!(f.result.pressed & BIT(HC_PAUSE)));
        assert(send(&f,HC_BUTTON_START)==HC_OK); assert(send(&f,HC_BUTTON_START|HC_BUTTON_L|HC_BUTTON_A)==HC_OK); consume(&f);
        assert((f.result.held & (BIT(HC_SCOREBOARD)|BIT(HC_RELOAD)))==(BIT(HC_SCOREBOARD)|BIT(HC_RELOAD)));
        assert(!(f.result.held & (BIT(HC_THROW_GRENADE)|BIT(HC_JUMP))));
        assert(send(&f,0)==HC_OK); consume(&f); assert(f.result.released & BIT(HC_SCOREBOARD));
    }
    {
        Fixture f; initialize(&f,HC_PRESET_DIGITAL_CLASSIC,0); ready_digital(&f);
        assert(send(&f,HC_BUTTON_START|HC_BUTTON_Z)==HC_OK); assert(send(&f,0)==HC_OK); consume(&f);
        assert(f.result.held==BIT(HC_CROUCH));
        assert(send(&f,HC_BUTTON_START|HC_BUTTON_Z)==HC_OK); consume(&f);
        assert(!f.result.held && (f.result.released & BIT(HC_CROUCH)));
        {
            HcInputProfile p=f.state.profile; p.crouch_toggle=0; f.request.profile=&p;
            assert(hc_input_set_profile(&f.runtime,&f.request)==HC_OK); f.request.profile=0;
        }
        assert(send(&f,0)==HC_OK); assert(send(&f,HC_BUTTON_START|HC_BUTTON_Z)==HC_OK); consume(&f);
        assert(f.result.held==BIT(HC_CROUCH));
        assert(send(&f,0)==HC_OK); consume(&f); assert(f.result.released & BIT(HC_CROUCH));
    }
}
static void test_boundaries(void) {
    Fixture f; HcInputState before;
    initialize(&f,HC_PRESET_3D_MOVE,0); ready_digital(&f);
    assert(send(&f,HC_BUTTON_R)==HC_OK); consume(&f);
    f.sample.family=HC_PAD_ABSENT; assert(send(&f,0)==HC_OK); consume(&f);
    assert(f.result.released==BIT(HC_FIRE) && !f.result.held && f.result.cancelled);
    assert(f.count==1 && f.events[0].cancelled);
    f.sample.family=HC_PAD_NIGHTS; f.sample.mode=HC_PAD_DIGITAL;
    assert(send(&f,HC_BUTTON_R|HC_BUTTON_START)==HC_OK);
    assert(send(&f,HC_BUTTON_R|HC_BUTTON_START)==HC_OK); consume(&f); assert(!f.result.held && !f.result.pressed);
    assert(send(&f,0)==HC_OK); assert(send(&f,HC_BUTTON_R)==HC_OK); consume(&f); assert(f.result.pressed==BIT(HC_FIRE));
    f.sample.mode=HC_PAD_ANALOG; assert(send(&f,HC_BUTTON_R)==HC_OK); consume(&f); assert(f.result.released==BIT(HC_FIRE));
    assert(send(&f,0)==HC_OK); assert(send(&f,HC_BUTTON_UP)==HC_OK); consume(&f);
    assert(f.result.move_y==HC_AXIS_ONE); /* Uncalibrated analog report uses complete digital fallback. */
    f.sample.family=HC_PAD_UNSUPPORTED; assert(send(&f,0)==HC_OK); consume(&f); assert(!f.result.held);
    before=f.state; assert(send(&f,1)==HC_INVALID_ARGUMENT); assert(!memcmp(&before,&f.state,sizeof before));
    f.sample.family=HC_PAD_REGULAR; f.sample.mode=HC_PAD_DIGITAL; f.sample.stick_x=256;
    assert(send(&f,0)==HC_INVALID_ARGUMENT); assert(!memcmp(&before,&f.state,sizeof before));
}
static void test_overflow_and_menus(void) {
    Fixture f; HcInputState before; unsigned i;
    initialize(&f,HC_PRESET_DIGITAL_CLASSIC,0); ready_digital(&f);
    for(i=0;i<HC_INPUT_QUEUE;++i) assert(send(&f,(i&1)?0:HC_BUTTON_A)==HC_OK);
    before=f.state; assert(send(&f,HC_BUTTON_A)==HC_CAPACITY); assert(!memcmp(&before,&f.state,sizeof before));
    consume(&f); assert(f.count==HC_INPUT_QUEUE);
    assert(hc_input_latch(&f.runtime,&f.request)==HC_OK); consume(&f); assert(f.result.pressed==BIT(HC_JUMP));
    f.request.context=HC_INPUT_MENU; assert(send(&f,HC_BUTTON_A)==HC_OK);
    consume(&f); assert(f.result.released==BIT(HC_JUMP));
    assert(hc_input_menu_events(&f.runtime,&f.request)==HC_OK && f.menu_count==0);
    assert(send(&f,0)==HC_OK); assert(send(&f,HC_BUTTON_UP|HC_BUTTON_A)==HC_OK);
    assert(send(&f,HC_BUTTON_UP|HC_BUTTON_A)==HC_OK);
    assert(hc_input_menu_events(&f.runtime,&f.request)==HC_OK && f.menu_count==2);
    assert(f.menu[0].action==HC_MENU_UP && f.menu[1].action==HC_MENU_CONFIRM);
    consume(&f); assert(!f.result.held && !f.result.pressed);
    assert(send(&f,0)==HC_OK);
    for(i=0;i<HC_INPUT_QUEUE;++i) {
        assert(send(&f,HC_BUTTON_A)==HC_OK); assert(send(&f,0)==HC_OK);
    }
    before=f.state; assert(send(&f,HC_BUTTON_A)==HC_CAPACITY); assert(!memcmp(&before,&f.state,sizeof before));
    f.request.menu_events.capacity=1;
    assert(hc_input_menu_events(&f.runtime,&f.request)==HC_CAPACITY); assert(!memcmp(&before,&f.state,sizeof before));
    f.request.menu_events.capacity=sizeof f.menu;
    assert(hc_input_menu_events(&f.runtime,&f.request)==HC_OK && f.menu_count==HC_INPUT_QUEUE);
    f.request.context=HC_INPUT_GAMEPLAY; assert(send(&f,HC_BUTTON_A)==HC_OK); consume(&f); assert(!f.result.pressed);
    assert(send(&f,0)==HC_OK); assert(send(&f,HC_BUTTON_A)==HC_OK); consume(&f); assert(f.result.pressed==BIT(HC_JUMP));
}
static void test_remaps_and_replay(void) {
    Fixture a,b; HcInputProfile p; HcInputState before; unsigned i;
    const uint32_t stream[]={HC_BUTTON_UP,HC_BUTTON_UP|HC_BUTTON_A,0,HC_BUTTON_START,HC_BUTTON_START|HC_BUTTON_A,HC_BUTTON_A,0,HC_BUTTON_A};
    initialize(&a,HC_PRESET_3D_MOVE,0); p=a.state.profile; a.request.profile=&p;
    assert(hc_input_validate_bindings(&a.runtime,&a.request)==HC_OK);
    --p.digital_fallback.count; assert(hc_input_validate_bindings(&a.runtime,&a.request)==HC_INVALID_ARGUMENT);
    p=a.state.profile; p.primary.bindings[0].buttons=p.primary.bindings[1].buttons;
    assert(hc_input_validate_bindings(&a.runtime,&a.request)==HC_INVALID_ARGUMENT);
    p=a.state.profile; p.primary.bindings[0].buttons=1; before=a.state;
    assert(hc_input_set_profile(&a.runtime,&a.request)==HC_INVALID_ARGUMENT); assert(!memcmp(&before,&a.state,sizeof before));
    p=a.state.profile;
    for(i=0;i<p.digital_fallback.count;++i) {
        HcBinding *entry=&p.digital_fallback.bindings[i];
        if(entry->action==HC_JUMP) entry->buttons=HC_BUTTON_C;
        if(entry->action==HC_MELEE) entry->buttons=HC_BUTTON_A;
    }
    assert(hc_input_set_profile(&a.runtime,&a.request)==HC_OK); a.request.profile=0;
    ready_digital(&a); assert(send(&a,HC_BUTTON_C)==HC_OK); consume(&a); assert(a.result.pressed==BIT(HC_JUMP));
    a.request.preset=HC_PRESET_DIGITAL_CLASSIC; assert(hc_input_set_preset(&a.runtime,&a.request)==HC_OK);
    assert(send(&a,HC_BUTTON_C)==HC_OK); consume(&a); assert(!a.result.held);
    assert(send(&a,0)==HC_OK); assert(send(&a,HC_BUTTON_C)==HC_OK); consume(&a); assert(a.result.held==BIT(HC_MELEE));
    p=a.state.profile; p.crouch_toggle=0;
    for(i=0;i<p.digital_fallback.count;++i)
        if(p.digital_fallback.bindings[i].action==HC_CROUCH) p.digital_fallback.bindings[i].buttons=HC_BUTTON_UP;
    a.request.profile=&p; assert(hc_input_set_profile(&a.runtime,&a.request)==HC_OK); a.request.profile=0;
    assert(send(&a,0)==HC_OK); assert(send(&a,HC_BUTTON_START|HC_BUTTON_UP)==HC_OK); consume(&a);
    assert(a.result.held==BIT(HC_CROUCH) && !a.result.move_y);
    assert(send(&a,HC_BUTTON_UP)==HC_OK); consume(&a); assert(!a.result.held && !a.result.move_y);
    initialize(&a,HC_PRESET_DIGITAL_CLASSIC,0); initialize(&b,HC_PRESET_DIGITAL_CLASSIC,0);
    ready_digital(&a); ready_digital(&b);
    for(i=0;i<sizeof(stream)/sizeof(stream[0]);++i) {
        assert(send(&a,stream[i])==HC_OK); assert(send(&b,stream[i])==HC_OK);
        if(i%3==0) { consume(&a); consume(&b); assert(!memcmp(&a.result,&b.result,sizeof a.result)); assert(a.count==b.count); }
    }
    consume(&a); consume(&b);
    assert(!memcmp(&a.state,&b.state,sizeof a.state));
    assert(!memcmp(a.events,b.events,a.count*sizeof a.events[0]));
}
static void test_batch_and_axis_bounds(void) {
    Fixture f; HcPadSample batch[4]; HcInputState before; unsigned i,x,y;
    initialize(&f,HC_PRESET_DIGITAL_CLASSIC,0); ready_digital(&f);
    for(i=0;i<4;++i) {
        batch[i]=f.sample; batch[i].sequence=f.sequence+i+1;
        batch[i].buttons=(i&1)?0:HC_BUTTON_R;
    }
    f.request.samples=batch; f.request.sample_count=4;
    batch[3].buttons=1; before=f.state;
    assert(hc_input_latch(&f.runtime,&f.request)==HC_INVALID_ARGUMENT);
    assert(!memcmp(&before,&f.state,sizeof before));
    batch[3].buttons=0; assert(hc_input_latch(&f.runtime,&f.request)==HC_OK); consume(&f);
    assert(f.count==4 && f.events[2].pressed==BIT(HC_FIRE));
    initialize(&f,HC_PRESET_3D_PRECISION,0); ready_analog(&f);
    for(x=0;x<=255;x+=17) for(y=0;y<=255;y+=17) {
        f.sample.stick_x=(uint16_t)x; f.sample.stick_y=(uint16_t)y;
        assert(send(&f,0)==HC_OK); consume(&f);
        assert((int64_t)f.result.look_x*f.result.look_x+(int64_t)f.result.look_y*f.result.look_y<=
            (int64_t)HC_AXIS_ONE*HC_AXIS_ONE);
    }
    {
        HcInputProfile p=f.state.profile; p.invert_look=1; f.request.profile=&p;
        assert(hc_input_set_profile(&f.runtime,&f.request)==HC_OK); f.request.profile=0;
    }
    f.sample.stick_x=f.sample.stick_y=128; assert(send(&f,0)==HC_OK);
    f.sample.stick_y=0; assert(send(&f,0)==HC_OK); consume(&f);
    assert(f.result.look_y<0 && f.result.held==BIT(HC_LOOK_DOWN) && f.result.pressed==BIT(HC_LOOK_DOWN));
    f.sample.stick_y=128; assert(send(&f,0)==HC_OK); consume(&f);
    assert(!f.result.look_y && f.result.released==BIT(HC_LOOK_DOWN));

    initialize(&f,HC_PRESET_DIGITAL_CLASSIC,0); ready_digital(&f);
    HcInputProfile p=f.state.profile; p.invert_look=1; f.request.profile=&p;
    assert(hc_input_set_profile(&f.runtime,&f.request)==HC_OK); f.request.profile=0;
    assert(send(&f,0)==HC_OK);
    assert(send(&f,HC_BUTTON_Y)==HC_OK); consume(&f);
    assert(f.result.look_y==-HC_AXIS_ONE && f.result.held==BIT(HC_LOOK_DOWN));
    assert(send(&f,HC_BUTTON_B)==HC_OK); consume(&f);
    assert(f.result.look_y==HC_AXIS_ONE && f.result.pressed==BIT(HC_LOOK_UP) && f.result.released==BIT(HC_LOOK_DOWN));
}
static void test_nominal_hair_trigger(void) {
    unsigned preset;
    for(preset=0;preset<3;++preset) {
        Fixture f;
        initialize(&f,(HcPreset)preset,0);
        f.state.nominal_nights=1;
        f.sample.family=HC_PAD_NIGHTS; f.sample.mode=HC_PAD_ANALOG;
        f.sample.stick_x=128; f.sample.stick_y=128;
        /* Device switch boundary sample. */
        assert(send(&f,0)==HC_OK); assert(f.state.awaiting_neutral);
        /* Trigger drift > 28 (e.g. 29 or 44) keeps awaiting_neutral armed so startup never latches stuck. */
        f.sample.trigger_r=29; f.sample.trigger_l=0;
        assert(send(&f,0)==HC_OK); assert(f.state.awaiting_neutral);
        f.sample.trigger_r=44; f.sample.trigger_l=0;
        assert(send(&f,0)==HC_OK); assert(f.state.awaiting_neutral);
        /* Resting trigger noise (0..28) arms cleanly and always releases after a pull. */
        f.sample.trigger_r=28; f.sample.trigger_l=24;
        assert(send(&f,0)==HC_OK); assert(!f.state.awaiting_neutral);
        /* Light hair-trigger analog pull (>= 44) fires R (Fire) and L (Grenade) immediately. */
        f.sample.trigger_r=43; f.sample.trigger_l=43;
        assert(send(&f,0)==HC_OK); consume(&f);
        assert(!(f.result.held & (BIT(HC_FIRE)|BIT(HC_THROW_GRENADE))));
        f.sample.trigger_r=44; f.sample.trigger_l=44;
        assert(send(&f,0)==HC_OK); consume(&f);
        assert((f.result.pressed & (BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)))==(BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)));
        /* Hysteresis holds down to 29 and releases cleanly at <= 28 (zero latch-stick at rest 0..28). */
        f.sample.trigger_r=29; f.sample.trigger_l=29;
        assert(send(&f,0)==HC_OK); consume(&f);
        assert((f.result.held & (BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)))==(BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)));
        f.sample.trigger_r=28; f.sample.trigger_l=28;
        assert(send(&f,0)==HC_OK); consume(&f);
        assert((f.result.released & (BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)))==(BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)));
        assert(!(f.result.held & (BIT(HC_FIRE)|BIT(HC_THROW_GRENADE))));
        /* Digital bottom-switch click still fires even with zero analog axis value. */
        f.sample.trigger_r=0; f.sample.trigger_l=0;
        assert(send(&f,HC_BUTTON_R|HC_BUTTON_L|HC_BUTTON_C)==HC_OK); consume(&f);
        assert((f.result.pressed & (BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)|BIT(HC_MELEE)))==
            (BIT(HC_FIRE)|BIT(HC_THROW_GRENADE)|BIT(HC_MELEE)));
    }
}
static void test_radial_wheel(void) {
    /* 1. Quick START tap (< HC_WHEEL_OPEN_SAMPLES) still pulses HC_PAUSE and never opens wheel. */
    {
        Fixture f;
        initialize(&f, HC_PRESET_3D_PRECISION, 0);
        ready_digital(&f);
        for (unsigned s = 1; s < HC_WHEEL_OPEN_SAMPLES; ++s) {
            assert(send(&f, HC_BUTTON_START) == HC_OK);
            assert(f.state.start_hold_samples == s && !f.state.wheel_open);
        }
        assert(send(&f, 0) == HC_OK);
        consume(&f);
        assert(f.result.pressed == BIT(HC_PAUSE) && f.result.released == BIT(HC_PAUSE) && !f.result.held);
        assert(!f.state.wheel_open && !f.state.start_hold_samples);
    }
    /* 2. Direct START+L hold for > 12 samples never pops open the wheel. */
    {
        Fixture f;
        initialize(&f, HC_PRESET_3D_PRECISION, 0);
        ready_digital(&f);
        assert(send(&f, HC_BUTTON_START | HC_BUTTON_L) == HC_OK);
        for (unsigned s = 0; s < 20; ++s) {
            assert(send(&f, HC_BUTTON_START | HC_BUTTON_L) == HC_OK);
            assert(!f.state.wheel_open);
        }
        consume(&f);
        assert(f.result.held == BIT(HC_SCOREBOARD));
        assert(send(&f, 0) == HC_OK);
        consume(&f);
        assert(f.result.released == BIT(HC_SCOREBOARD) && !f.result.held);
    }
    /* 3. Hold START >= 12 samples opens wheel; releasing at HC_WHEEL_NONE cancels without pause. */
    {
        Fixture f;
        initialize(&f, HC_PRESET_3D_PRECISION, 0);
        ready_analog(&f);
        for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
        assert(f.state.wheel_open == 1 && f.state.wheel_slot == HC_WHEEL_NONE);
        assert(send(&f, 0) == HC_OK);
        consume(&f);
        assert(!f.result.pressed && !f.result.released && !f.result.held);
        assert(!f.state.wheel_open && !f.state.wheel_slot);
    }
    /* 4. 3D Analog Stick 8-wedge geometry (r2 >= 471969, 53 deg cardinals / 37 deg diagonals) + invert_look immunity. */
    {
        const struct {
            uint16_t x, y;
            HcWheelSlot slot;
            HcAction action;
            HcUseIntent intent;
        } cases[] = {
            {128, 0,   HC_WHEEL_RELOAD_USE,     HC_RELOAD,         HC_INTENT_RELOAD},
            {128, 0,   HC_WHEEL_RELOAD_USE,     HC_USE,            HC_INTENT_USE},
            {128, 255, HC_WHEEL_SWITCH_WEAPON,  HC_SWITCH_WEAPON,  HC_INTENT_RELOAD},
            {0,   128, HC_WHEEL_SWITCH_GRENADE, HC_SWITCH_GRENADE, HC_INTENT_RELOAD},
            {255, 128, HC_WHEEL_ZOOM,           HC_ZOOM,           HC_INTENT_RELOAD},
            {16,  16,  HC_WHEEL_CROUCH,         HC_CROUCH,         HC_INTENT_RELOAD},
            {240, 16,  HC_WHEEL_FLASHLIGHT,     HC_FLASHLIGHT,     HC_INTENT_RELOAD},
            {16,  240, HC_WHEEL_SCOREBOARD,     HC_SCOREBOARD,     HC_INTENT_RELOAD},
            {240, 240, HC_WHEEL_PAUSE,          HC_PAUSE,          HC_INTENT_RELOAD},
        };
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            Fixture f;
            initialize(&f, HC_PRESET_3D_PRECISION, 0);
            ready_analog(&f);
            HcInputProfile p = f.state.profile;
            p.invert_look = 1;
            f.request.profile = &p;
            assert(hc_input_set_profile(&f.runtime, &f.request) == HC_OK);
            f.request.profile = 0;
            assert(send(&f, 0) == HC_OK);
            for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
            assert(f.state.wheel_open == 1);
            /* Small deflection below r2 threshold (471969) stays at HC_WHEEL_NONE. */
            f.sample.stick_x = 158; f.sample.stick_y = 128;
            assert(send(&f, HC_BUTTON_START) == HC_OK);
            assert(f.state.wheel_slot == HC_WHEEL_NONE);
            /* Steer to target wedge; movement/aim must be completely suppressed while open. */
            f.request.use_intent = cases[i].intent;
            f.sample.stick_x = cases[i].x; f.sample.stick_y = cases[i].y;
            assert(send(&f, HC_BUTTON_START) == HC_OK);
            assert(f.state.wheel_slot == cases[i].slot);
            consume(&f);
            assert(!f.result.move_x && !f.result.move_y && !f.result.look_x && !f.result.look_y);
            assert(!f.result.held);
            /* Release START with stick centered -> dispatches selected action cleanly. */
            f.sample.stick_x = 128; f.sample.stick_y = 128;
            assert(send(&f, 0) == HC_OK);
            consume(&f);
            if (cases[i].action == HC_CROUCH) {
                assert(f.result.held == BIT(HC_CROUCH) && f.result.pressed == BIT(HC_CROUCH));
                assert(f.state.crouched == 1);
            } else {
                assert(f.result.pressed == BIT(cases[i].action));
                assert(f.result.released == BIT(cases[i].action));
                assert(!f.result.held);
                if (cases[i].action == HC_SCOREBOARD) {
                    assert(f.count == 1 &&
                           (f.events[0].pressed & f.events[0].released & BIT(HC_SCOREBOARD)) != 0u);
                }
            }
            assert(!f.state.wheel_open && !f.state.wheel_slot);
        }
    }
    /* 5. Angle boundary check: 53 deg cardinals (ay >= 2*ax) vs 37 deg diagonals. */
    {
        Fixture f;
        initialize(&f, HC_PRESET_3D_MOVE, 0);
        ready_analog(&f);
        for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
        /* ~20 deg right of UP -> stays UP cardinal (HC_WHEEL_RELOAD_USE). */
        f.sample.stick_x = 128 + 36; f.sample.stick_y = 128 - 100;
        assert(send(&f, HC_BUTTON_START) == HC_OK);
        assert(f.state.wheel_slot == HC_WHEEL_RELOAD_USE);
        /* ~35 deg right of UP -> enters UR diagonal (HC_WHEEL_FLASHLIGHT). */
        f.sample.stick_x = 128 + 70; f.sample.stick_y = 128 - 100;
        assert(send(&f, HC_BUTTON_START) == HC_OK);
        assert(f.state.wheel_slot == HC_WHEEL_FLASHLIGHT);
    }
    /* 6. D-Pad 8-way + 3-sample diagonal roll-off debounce + 6-sample flick-release grace + held-D-Pad block. */
    {
        for (unsigned preset = 0; preset < 3; ++preset) {
            Fixture f;
            initialize(&f, (HcPreset)preset, 0);
            if (preset == HC_PRESET_DIGITAL_CLASSIC) ready_digital(&f);
            else ready_analog(&f);
            for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
            assert(f.state.wheel_open == 1);
            /* Select UL diagonal (CROUCH). */
            assert(send(&f, HC_BUTTON_START | HC_BUTTON_UP | HC_BUTTON_LEFT) == HC_OK);
            assert(f.state.wheel_slot == HC_WHEEL_CROUCH && f.state.wheel_diag_hold == 3);
            consume(&f);
            /* Unchorded D-Pad actions (including 3D_MOVE UP reload) and move/look are suppressed. */
            assert(!f.result.held && !f.result.move_x && !f.result.move_y && !f.result.look_x && !f.result.look_y);
            /* 3 samples of adjacent cardinal roll-off (UP) preserve diagonal HC_WHEEL_CROUCH. */
            for (unsigned r = 0; r < 3; ++r) {
                assert(send(&f, HC_BUTTON_START | HC_BUTTON_UP) == HC_OK);
                assert(f.state.wheel_slot == HC_WHEEL_CROUCH);
            }
            /* 4th sample of deliberate UP switches cleanly to HC_WHEEL_RELOAD_USE. */
            assert(send(&f, HC_BUTTON_START | HC_BUTTON_UP) == HC_OK);
            assert(f.state.wheel_slot == HC_WHEEL_RELOAD_USE);
            /* Release START while UP is STILL held: dispatches RELOAD once and blocks UP until neutral! */
            assert(send(&f, HC_BUTTON_UP) == HC_OK);
            consume(&f);
            assert(f.result.pressed == BIT(HC_RELOAD) && f.result.released == BIT(HC_RELOAD) && !f.result.held);
            assert(!f.result.move_y);
            assert(send(&f, HC_BUTTON_UP) == HC_OK);
            consume(&f);
            assert(!f.result.held && !f.result.pressed && !f.result.move_y);
            /* Returning to neutral unblocks UP cleanly. */
            assert(send(&f, 0) == HC_OK);
            consume(&f);
            assert(send(&f, HC_BUTTON_UP) == HC_OK);
            consume(&f);
            if (preset != HC_PRESET_DIGITAL_CLASSIC) assert(f.result.pressed == BIT(HC_RELOAD));
            else assert(f.result.move_y == HC_AXIS_ONE);
        }
    }
    /* 7. Diagonal roll-off release dispatches CROUCH toggle ON and then OFF cleanly. */
    {
        Fixture f;
        initialize(&f, HC_PRESET_DIGITAL_CLASSIC, 0);
        ready_digital(&f);
        for (unsigned toggle = 0; toggle < 2; ++toggle) {
            for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
            assert(send(&f, HC_BUTTON_START | HC_BUTTON_UP | HC_BUTTON_LEFT) == HC_OK);
            assert(send(&f, HC_BUTTON_START | HC_BUTTON_UP) == HC_OK); /* 1-sample roll-off */
            assert(f.state.wheel_slot == HC_WHEEL_CROUCH);
            assert(send(&f, 0) == HC_OK);
            consume(&f);
            if (toggle == 0) assert(f.result.held == BIT(HC_CROUCH) && f.state.crouched == 1);
            else assert(!f.result.held && (f.result.released & BIT(HC_CROUCH)) && f.state.crouched == 0);
        }
    }
    /* 8. 6-sample flick-release grace (stick & D-Pad): survives 6 neutral samples, cancels on 7th. */
    {
        Fixture f;
        initialize(&f, HC_PRESET_3D_PRECISION, 0);
        ready_analog(&f);
        for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
        f.sample.stick_x = 255; f.sample.stick_y = 128;
        assert(send(&f, HC_BUTTON_START) == HC_OK);
        assert(f.state.wheel_slot == HC_WHEEL_ZOOM && f.state.wheel_grace == 6);
        f.sample.stick_x = 128; f.sample.stick_y = 128;
        for (unsigned g = 0; g < 6; ++g) {
            assert(send(&f, HC_BUTTON_START) == HC_OK);
            assert(f.state.wheel_slot == HC_WHEEL_ZOOM);
        }
        /* Release START after 6 neutral grace samples -> still dispatches ZOOM! */
        assert(send(&f, 0) == HC_OK);
        consume(&f);
        assert(f.result.pressed == BIT(HC_ZOOM) && f.result.released == BIT(HC_ZOOM));
        /* Now hold neutral for 7 samples -> cancels cleanly to HC_WHEEL_NONE! */
        for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
        assert(send(&f, HC_BUTTON_START | HC_BUTTON_RIGHT) == HC_OK);
        assert(f.state.wheel_slot == HC_WHEEL_ZOOM);
        for (unsigned g = 0; g < 6; ++g) {
            assert(send(&f, HC_BUTTON_START) == HC_OK);
            assert(f.state.wheel_slot == HC_WHEEL_ZOOM);
        }
        assert(send(&f, HC_BUTTON_START) == HC_OK);
        assert(f.state.wheel_slot == HC_WHEEL_NONE);
        assert(send(&f, 0) == HC_OK);
        consume(&f);
        assert(!f.result.pressed && !f.result.released);
    }
    /* 9. Instant face-button chords while wheel_open == 1: wheel_chord_flash feedback + zero double-fire! */
    {
        const uint32_t keys[] = {HC_BUTTON_A, HC_BUTTON_C, HC_BUTTON_X, HC_BUTTON_Y,
                                 HC_BUTTON_Z, HC_BUTTON_B, HC_BUTTON_L};
        const HcAction actions[] = {HC_RELOAD, HC_SWITCH_WEAPON, HC_SWITCH_GRENADE, HC_ZOOM,
                                    HC_CROUCH, HC_FLASHLIGHT, HC_SCOREBOARD};
        const HcWheelSlot slots[] = {HC_WHEEL_RELOAD_USE, HC_WHEEL_SWITCH_WEAPON, HC_WHEEL_SWITCH_GRENADE,
                                     HC_WHEEL_ZOOM, HC_WHEEL_CROUCH, HC_WHEEL_FLASHLIGHT, HC_WHEEL_SCOREBOARD};
        for (unsigned mode = 0; mode < 2; ++mode) {
            for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
                Fixture f;
                initialize(&f, mode ? HC_PRESET_3D_PRECISION : HC_PRESET_DIGITAL_CLASSIC, 0);
                if (mode) ready_analog(&f); else ready_digital(&f);
                for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
                /* Tilt stick or press D-Pad UP before tapping chord to verify zero double-fire on release. */
                if (mode) { f.sample.stick_x = 128; f.sample.stick_y = 0; }
                assert(send(&f, HC_BUTTON_START | (mode ? 0u : HC_BUTTON_UP)) == HC_OK);
                assert(f.state.wheel_slot == HC_WHEEL_RELOAD_USE);
                if (mode && keys[i] == HC_BUTTON_L) f.sample.trigger_l = 120;
                assert(send(&f, HC_BUTTON_START | keys[i]) == HC_OK);
                assert(f.state.wheel_chord_flash == slots[i] && f.state.wheel_slot == HC_WHEEL_NONE);
                consume(&f);
                assert(f.result.pressed == BIT(actions[i]));
                /* Release chord & START while stick is still UP: zero double-fire! */
                f.sample.trigger_l = 0;
                assert(send(&f, HC_BUTTON_START) == HC_OK);
                assert(f.state.wheel_slot == HC_WHEEL_NONE);
                consume(&f);
                f.sample.stick_y = 128;
                assert(send(&f, 0) == HC_OK);
                consume(&f);
                assert(!(f.result.pressed & (BIT(actions[i]) | BIT(HC_RELOAD) | BIT(HC_PAUSE))));
                assert(!f.state.wheel_open && !f.state.wheel_chord_flash);
            }
        }
    }
    /* 10. boundary() clears all wheel state cleanly on disconnect/context/mode switch. */
    {
        Fixture f;
        initialize(&f, HC_PRESET_3D_PRECISION, 0);
        ready_analog(&f);
        for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s) assert(send(&f, HC_BUTTON_START) == HC_OK);
        assert(send(&f, HC_BUTTON_START | HC_BUTTON_UP | HC_BUTTON_LEFT) == HC_OK);
        assert(f.state.wheel_open && f.state.wheel_slot == HC_WHEEL_CROUCH &&
               f.state.wheel_grace && f.state.wheel_diag_hold && f.state.start_hold_samples >= HC_WHEEL_OPEN_SAMPLES);
        f.sample.family = HC_PAD_ABSENT;
        assert(send(&f, 0) == HC_OK);
        assert(!f.state.wheel_open && !f.state.wheel_slot && !f.state.wheel_grace &&
               !f.state.wheel_diag_hold && !f.state.wheel_chord_flash && !f.state.start_hold_samples);
    }
}
int main(void) {
    test_presets_and_pairs(); test_analog(); test_nominal_hair_trigger(); test_transitions(); test_chords();
    test_radial_wheel(); test_boundaries(); test_overflow_and_menus(); test_remaps_and_replay(); test_batch_and_axis_bounds();
    puts("Portable input contracts passed; hardware sampling and latency unqualified.");
    return 0;
}

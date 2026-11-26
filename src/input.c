#include "hc/input.h"
#include <string.h>

#define FACE_SHOULDERS (HC_BUTTON_A|HC_BUTTON_B|HC_BUTTON_C|HC_BUTTON_X|HC_BUTTON_Y|HC_BUTTON_Z|HC_BUTTON_L|HC_BUTTON_R)
#define DPAD_KEYS (HC_BUTTON_UP|HC_BUTTON_DOWN|HC_BUTTON_LEFT|HC_BUTTON_RIGHT)
#define BIT(a) HC_ACTION_BIT(a)
#define UNCALIBRATED_TRIGGER_ON  44u
#define UNCALIBRATED_TRIGGER_OFF 28u
#define WHEEL_GRACE_SAMPLES      6u
#define WHEEL_DIAG_DEBOUNCE      3u
#define WHEEL_STICK_R2_MIN       UINT32_C(471969)

static int preset_valid(HcPreset p) {
    return p==HC_PRESET_3D_MOVE || p==HC_PRESET_3D_PRECISION || p==HC_PRESET_DIGITAL_CLASSIC;
}
static int context_valid(HcInputContext c) {
    return c==HC_INPUT_GAMEPLAY || c==HC_INPUT_MENU || c==HC_INPUT_DISABLED;
}
static int calibration_valid(const HcInputProfile *p) {
    int triggers=p->independent_triggers ?
        (p->trigger_l_off<p->trigger_l_on && p->trigger_l_on<=255 &&
         p->trigger_r_off<p->trigger_r_on && p->trigger_r_on<=255) :
        (p->trigger_off<p->trigger_on && p->trigger_on<=255);
    return p->min_x < p->center_x && p->center_x < p->max_x && p->max_x<=255 &&
        p->min_y < p->center_y && p->center_y < p->max_y && p->max_y<=255 &&
        p->deadzone < p->saturation && p->saturation<=HC_AXIS_ONE &&
        triggers;
}
static uint16_t trigger_threshold(const HcInputProfile *p,int left,int press) {
    if(!p->independent_triggers) return press?p->trigger_on:p->trigger_off;
    if(left) return press?p->trigger_l_on:p->trigger_l_off;
    return press?p->trigger_r_on:p->trigger_r_off;
}
static int reload_use_pair(HcAction a,HcAction b) {
    return (a==HC_RELOAD && b==HC_USE) || (a==HC_USE && b==HC_RELOAD);
}
static HcStatus map_valid(const HcBindingMap *map,HcPreset preset) {
    uint32_t reachable=0, required=(BIT(HC_ACTION_COUNT)-1u);
    unsigned i,j;
    if(map->count>HC_INPUT_BINDINGS) return HC_INVALID_ARGUMENT;
    if(preset==HC_PRESET_3D_MOVE)
        required &= ~(BIT(HC_MOVE_FORWARD)|BIT(HC_MOVE_BACK)|BIT(HC_STRAFE_LEFT)|BIT(HC_STRAFE_RIGHT));
    if(preset==HC_PRESET_3D_PRECISION)
        required &= ~(BIT(HC_LOOK_UP)|BIT(HC_LOOK_DOWN)|BIT(HC_LOOK_LEFT)|BIT(HC_LOOK_RIGHT));
    for(i=0;i<map->count;++i) {
        const HcBinding *b=&map->bindings[i];
        if((unsigned)b->action>=HC_ACTION_COUNT || !b->buttons ||
            (b->buttons & ~HC_BUTTON_MASK) || (b->buttons & (b->buttons-1u)) ||
            (b->modifier && b->modifier!=HC_BUTTON_START)) return HC_INVALID_ARGUMENT;
        /* Analog directions have one authority: the selected stick axis. */
        if(!(required & BIT(b->action))) return HC_INVALID_ARGUMENT;
        if(b->action==HC_PAUSE) {
            if(b->buttons!=HC_BUTTON_START || b->modifier) return HC_INVALID_ARGUMENT;
        } else if(b->buttons==HC_BUTTON_START) return HC_INVALID_ARGUMENT;
        for(j=0;j<i;++j) {
            const HcBinding *other=&map->bindings[j];
            if(b->buttons==other->buttons && b->modifier==other->modifier &&
                !reload_use_pair(b->action,other->action)) return HC_INVALID_ARGUMENT;
        }
        reachable |= BIT(b->action);
    }
    return (reachable & required)==required ? HC_OK : HC_INVALID_ARGUMENT;
}
static HcStatus profile_valid(const HcInputProfile *p) {
    if(!p || !preset_valid(p->preset) || p->calibrated>1 || p->independent_triggers>1 || p->invert_look>1 ||
        p->crouch_toggle>1 || p->sensitivity<1 || p->sensitivity>10 || p->aim_assist>HC_ASSIST_MAX ||
        (p->calibrated && !calibration_valid(p))) return HC_INVALID_ARGUMENT;
    if(map_valid(&p->primary,p->preset)!=HC_OK ||
        map_valid(&p->digital_fallback,HC_PRESET_DIGITAL_CLASSIC)!=HC_OK) return HC_INVALID_ARGUMENT;
    return HC_OK;
}
static void bind(HcBindingMap *m,uint32_t key,uint32_t modifier,HcAction action) {
    m->bindings[m->count++] = (HcBinding){key,modifier,action};
}
static void directions(HcBindingMap *m,int move,int face) {
    bind(m,face?HC_BUTTON_Y:HC_BUTTON_UP,0,move?HC_MOVE_FORWARD:HC_LOOK_UP);
    bind(m,face?HC_BUTTON_B:HC_BUTTON_DOWN,0,move?HC_MOVE_BACK:HC_LOOK_DOWN);
    bind(m,face?HC_BUTTON_X:HC_BUTTON_LEFT,0,move?HC_STRAFE_LEFT:HC_LOOK_LEFT);
    bind(m,face?HC_BUTTON_Z:HC_BUTTON_RIGHT,0,move?HC_STRAFE_RIGHT:HC_LOOK_RIGHT);
}
static void preset_map(HcBindingMap *m,HcPreset p) {
    memset(m,0,sizeof(*m));
    if(p==HC_PRESET_DIGITAL_CLASSIC || p==HC_PRESET_3D_PRECISION) directions(m,1,0);
    directions(m,p==HC_PRESET_3D_PRECISION,1);
    bind(m,HC_BUTTON_R,0,HC_FIRE); bind(m,HC_BUTTON_L,0,HC_THROW_GRENADE);
    bind(m,HC_BUTTON_A,0,HC_JUMP); bind(m,HC_BUTTON_C,0,HC_MELEE);
    bind(m,HC_BUTTON_A,HC_BUTTON_START,HC_RELOAD);
    bind(m,HC_BUTTON_A,HC_BUTTON_START,HC_USE);
    bind(m,HC_BUTTON_C,HC_BUTTON_START,HC_SWITCH_WEAPON);
    bind(m,HC_BUTTON_X,HC_BUTTON_START,HC_SWITCH_GRENADE);
    bind(m,HC_BUTTON_Y,HC_BUTTON_START,HC_ZOOM);
    bind(m,HC_BUTTON_Z,HC_BUTTON_START,HC_CROUCH);
    bind(m,HC_BUTTON_B,HC_BUTTON_START,HC_FLASHLIGHT);
    bind(m,HC_BUTTON_L,HC_BUTTON_START,HC_SCOREBOARD);
    bind(m,HC_BUTTON_START,0,HC_PAUSE);
    if(p==HC_PRESET_3D_MOVE) {
        bind(m,HC_BUTTON_UP,0,HC_RELOAD); bind(m,HC_BUTTON_UP,0,HC_USE);
        bind(m,HC_BUTTON_DOWN,0,HC_SWITCH_WEAPON);
        bind(m,HC_BUTTON_LEFT,0,HC_SWITCH_GRENADE); bind(m,HC_BUTTON_RIGHT,0,HC_ZOOM);
    }
}
HcStatus hc_input_make_profile(HcPreset preset,HcInputProfile *out) {
    HcInputProfile p;
    if(!out || !preset_valid(preset)) return HC_INVALID_ARGUMENT;
    memset(&p,0,sizeof(p)); p.preset=preset; p.crouch_toggle=1;
    p.sensitivity=5; p.aim_assist=HC_ASSIST_HIGH;
    preset_map(&p.primary,preset); preset_map(&p.digital_fallback,HC_PRESET_DIGITAL_CLASSIC);
    *out=p; return HC_OK;
}
HcStatus hc_input_init(HcInputState *out,uint8_t port,const HcInputProfile *profile) {
    HcInputState state;
    if(!out || port>=HC_HUMANS || profile_valid(profile)!=HC_OK) return HC_INVALID_ARGUMENT;
    memset(&state,0,sizeof(state)); state.profile=*profile;
    state.physical_port=port; state.awaiting_neutral=1; state.initialized=1;
    state.context=HC_INPUT_GAMEPLAY; *out=state; return HC_OK;
}
static int state_valid(const HcInputState *s) {
    return s && s->initialized==1 && s->physical_port<HC_HUMANS &&
        context_valid(s->context) && s->transition_head<HC_INPUT_QUEUE &&
        s->menu_head<HC_INPUT_QUEUE && s->transition_count<=HC_INPUT_QUEUE && s->menu_count<=HC_INPUT_QUEUE;
}
static void wheel_clear(HcInputState *s) {
    s->start_hold_samples = 0;
    s->wheel_open = 0;
    s->wheel_slot = HC_WHEEL_NONE;
    s->wheel_grace = 0;
    s->wheel_diag_hold = 0;
    s->wheel_chord_flash = 0;
}
static void boundary(HcInputState *s) {
    HcActions neutral;
    memset(&neutral,0,sizeof(neutral)); neutral.sample_sequence=s->last_sequence;
    s->transition_head=s->transition_count=s->menu_head=s->menu_count=0;
    if(s->delivered.held) {
        neutral.released=s->delivered.held;
        neutral.cancelled=1;
        s->transitions[0]=neutral; s->transition_count=1; neutral.released=0; neutral.cancelled=0;
    }
    s->pending=neutral; s->previous_buttons=s->blocked_buttons=s->chord_buttons=s->previous_mapped=0;
    s->start_active=s->start_used=s->crouched=s->trigger_l=s->trigger_r=0;
    wheel_clear(s);
    s->awaiting_neutral=1;
}
static int sample_valid(const HcPadSample *p,uint8_t port) {
    return p && p->physical_port==port && (unsigned)p->family<=HC_PAD_UNSUPPORTED &&
        (p->mode==HC_PAD_DIGITAL || p->mode==HC_PAD_ANALOG) &&
        !(p->family==HC_PAD_REGULAR && p->mode==HC_PAD_ANALOG) &&
        !(p->buttons & ~HC_BUTTON_MASK) && p->stick_x<=255 && p->stick_y<=255 &&
        p->trigger_l<=255 && p->trigger_r<=255;
}
static uint32_t root_floor(uint64_t n) {
    uint64_t bit=UINT64_C(1)<<62,result=0;
    while(bit>n) bit>>=2;
    while(bit) {
        if(n>=result+bit) { n-=result+bit; result=(result>>1)+bit; }
        else result>>=1;
        bit>>=2;
    }
    return (uint32_t)result;
}
static uint32_t length_ceil(int32_t x,int32_t y) {
    uint64_t n=(uint64_t)((int64_t)x*x)+(uint64_t)((int64_t)y*y);
    uint32_t length=root_floor(n);
    return (uint64_t)length*length<n ? length+1 : length;
}
static int32_t normalize_axis(uint16_t raw,uint16_t min,int16_t center,uint16_t max) {
    if(raw<=min) return -HC_AXIS_ONE;
    if(raw>=max) return HC_AXIS_ONE;
    return raw<center ? ((int32_t)raw-center)*HC_AXIS_ONE/(center-min) :
        ((int32_t)raw-center)*HC_AXIS_ONE/(max-center);
}
static void stick(const HcInputProfile *p,const HcPadSample *raw,int16_t *out_x,int16_t *out_y) {
    int32_t x=normalize_axis(raw->stick_x,p->min_x,p->center_x,p->max_x);
    int32_t y=normalize_axis(raw->stick_y,p->min_y,p->center_y,p->max_y);
    uint32_t length=length_ceil(x,y),magnitude;
    *out_x=*out_y=0;
    if(length<=p->deadzone) return;
    magnitude=length>=p->saturation ? HC_AXIS_ONE :
        ((length-p->deadzone)*HC_AXIS_ONE/(p->saturation-p->deadzone));
    *out_x=(int16_t)(x*(int32_t)magnitude/(int32_t)length);
    *out_y=(int16_t)(y*(int32_t)magnitude/(int32_t)length);
}
static int analog(const HcInputState *s) {
    return s->family==HC_PAD_NIGHTS && s->mode==HC_PAD_ANALOG &&
           (s->profile.calibrated || s->nominal_nights);
}
static const HcInputProfile *stick_profile(const HcInputState *s) {
    static const HcInputProfile nominal = {
        .center_x=128,.center_y=128,.min_x=1,.max_x=255,.min_y=1,.max_y=255,
        .deadzone=4096,.saturation=HC_AXIS_ONE
    };
    return s->profile.calibrated ? &s->profile : &nominal;
}
static int neutral(const HcInputState *s,const HcPadSample *p,int require_stick) {
    if(p->buttons) return 0;
    if(analog(s)) {
        if(require_stick) {
            int16_t x,y;
            stick(stick_profile(s),p,&x,&y);
            if(x || y) return 0;
        }
        if(s->profile.calibrated) {
            if(p->trigger_l>trigger_threshold(&s->profile,1,0) ||
                p->trigger_r>trigger_threshold(&s->profile,0,0)) return 0;
        } else if(p->trigger_l>UNCALIBRATED_TRIGGER_OFF || p->trigger_r>UNCALIBRATED_TRIGGER_OFF) {
            return 0;
        }
    }
    return 1;
}
static HcStatus transition(HcInputState *s,HcActions *a,uint32_t pulse) {
    int changed;
    a->pressed=(a->held & ~s->pending.held)|pulse;
    a->released=(s->pending.held & ~a->held)|pulse;
    changed=a->pressed || a->released || a->move_x!=s->pending.move_x ||
        a->move_y!=s->pending.move_y || a->look_x!=s->pending.look_x || a->look_y!=s->pending.look_y;
    if(changed) {
        unsigned index;
        if(s->transition_count==HC_INPUT_QUEUE) return HC_CAPACITY;
        index=(s->transition_head+s->transition_count)%HC_INPUT_QUEUE;
        s->transitions[index]=*a; ++s->transition_count;
    }
    a->pressed=a->released=0; s->pending=*a; return HC_OK;
}
static void digital_axes(uint32_t held,HcAction left,HcAction right,HcAction up,HcAction down,int16_t *x,int16_t *y) {
    int32_t dx=((held & BIT(right)) ? HC_AXIS_ONE : 0)-((held & BIT(left)) ? HC_AXIS_ONE : 0);
    int32_t dy=((held & BIT(up)) ? HC_AXIS_ONE : 0)-((held & BIT(down)) ? HC_AXIS_ONE : 0);
    uint32_t len=length_ceil(dx,dy);
    if(len>HC_AXIS_ONE) { dx=dx*HC_AXIS_ONE/(int32_t)len; dy=dy*HC_AXIS_ONE/(int32_t)len; }
    *x=(int16_t)dx; *y=(int16_t)dy;
}
static void axis_bits(HcActions *a,int move,int16_t x,int16_t y) {
    if(x<0) a->held |= BIT(move?HC_STRAFE_LEFT:HC_LOOK_LEFT);
    if(x>0) a->held |= BIT(move?HC_STRAFE_RIGHT:HC_LOOK_RIGHT);
    if(y>0) a->held |= BIT(move?HC_MOVE_FORWARD:HC_LOOK_UP);
    if(y<0) a->held |= BIT(move?HC_MOVE_BACK:HC_LOOK_DOWN);
}
static int wheel_is_diagonal(uint8_t slot) {
    return slot>=HC_WHEEL_CROUCH && slot<=HC_WHEEL_PAUSE;
}
static int wheel_diag_adjacent(uint8_t diag,uint8_t card) {
    switch(diag) {
    case HC_WHEEL_CROUCH:     return card==HC_WHEEL_RELOAD_USE || card==HC_WHEEL_SWITCH_GRENADE;
    case HC_WHEEL_FLASHLIGHT: return card==HC_WHEEL_RELOAD_USE || card==HC_WHEEL_ZOOM;
    case HC_WHEEL_SCOREBOARD: return card==HC_WHEEL_SWITCH_WEAPON || card==HC_WHEEL_SWITCH_GRENADE;
    case HC_WHEEL_PAUSE:      return card==HC_WHEEL_SWITCH_WEAPON || card==HC_WHEEL_ZOOM;
    default:                  return 0;
    }
}
static HcWheelSlot wheel_slot_for_action(HcAction action) {
    switch(action) {
    case HC_RELOAD: case HC_USE: return HC_WHEEL_RELOAD_USE;
    case HC_SWITCH_WEAPON:       return HC_WHEEL_SWITCH_WEAPON;
    case HC_SWITCH_GRENADE:      return HC_WHEEL_SWITCH_GRENADE;
    case HC_ZOOM:                return HC_WHEEL_ZOOM;
    case HC_CROUCH:              return HC_WHEEL_CROUCH;
    case HC_FLASHLIGHT:          return HC_WHEEL_FLASHLIGHT;
    case HC_SCOREBOARD:          return HC_WHEEL_SCOREBOARD;
    case HC_PAUSE:               return HC_WHEEL_PAUSE;
    default:                     return HC_WHEEL_NONE;
    }
}
static HcWheelSlot wheel_stick_slot(const HcInputState *s,const HcPadSample *raw) {
    const HcInputProfile *p=stick_profile(s);
    const int32_t nx=normalize_axis(raw->stick_x,p->min_x,p->center_x,p->max_x);
    const int32_t ny=-normalize_axis(raw->stick_y,p->min_y,p->center_y,p->max_y);
    const uint32_t ax=(uint32_t)(nx<0 ? -nx : nx)>>4;
    const uint32_t ay=(uint32_t)(ny<0 ? -ny : ny)>>4;
    if(ax*ax + ay*ay < WHEEL_STICK_R2_MIN) return HC_WHEEL_NONE;
    if(ay >= (ax<<1)) return ny>0 ? HC_WHEEL_RELOAD_USE : HC_WHEEL_SWITCH_WEAPON;
    if(ax >= (ay<<1)) return nx<0 ? HC_WHEEL_SWITCH_GRENADE : HC_WHEEL_ZOOM;
    if(ny > 0) return nx<0 ? HC_WHEEL_CROUCH : HC_WHEEL_FLASHLIGHT;
    return nx<0 ? HC_WHEEL_SCOREBOARD : HC_WHEEL_PAUSE;
}
static HcWheelSlot wheel_dpad_slot(uint32_t buttons) {
    const int dx=((buttons & HC_BUTTON_RIGHT) ? 1 : 0) - ((buttons & HC_BUTTON_LEFT) ? 1 : 0);
    const int dy=((buttons & HC_BUTTON_UP) ? 1 : 0) - ((buttons & HC_BUTTON_DOWN) ? 1 : 0);
    if(!dx && !dy) return HC_WHEEL_NONE;
    if(!dx) return dy>0 ? HC_WHEEL_RELOAD_USE : HC_WHEEL_SWITCH_WEAPON;
    if(!dy) return dx<0 ? HC_WHEEL_SWITCH_GRENADE : HC_WHEEL_ZOOM;
    if(dy>0) return dx<0 ? HC_WHEEL_CROUCH : HC_WHEEL_FLASHLIGHT;
    return dx<0 ? HC_WHEEL_SCOREBOARD : HC_WHEEL_PAUSE;
}
static void wheel_update(HcInputState *s,const HcPadSample *raw,uint32_t buttons) {
    const HcWheelSlot stick_dir=analog(s) ? wheel_stick_slot(s,raw) : HC_WHEEL_NONE;
    if(stick_dir!=HC_WHEEL_NONE) {
        s->wheel_slot=(uint8_t)stick_dir;
        s->wheel_grace=WHEEL_GRACE_SAMPLES;
        s->wheel_diag_hold=0;
        return;
    }
    const HcWheelSlot dpad_dir=wheel_dpad_slot(buttons);
    if(dpad_dir!=HC_WHEEL_NONE) {
        if(wheel_is_diagonal(s->wheel_slot) && !wheel_is_diagonal((uint8_t)dpad_dir) &&
            wheel_diag_adjacent(s->wheel_slot,(uint8_t)dpad_dir) && s->wheel_diag_hold>0u) {
            --s->wheel_diag_hold;
            s->wheel_grace=WHEEL_GRACE_SAMPLES;
            return;
        }
        s->wheel_slot=(uint8_t)dpad_dir;
        s->wheel_grace=WHEEL_GRACE_SAMPLES;
        s->wheel_diag_hold=wheel_is_diagonal((uint8_t)dpad_dir) ? WHEEL_DIAG_DEBOUNCE : 0u;
        return;
    }
    if(s->wheel_grace>0u) {
        --s->wheel_grace;
    } else {
        s->wheel_slot=HC_WHEEL_NONE;
        s->wheel_diag_hold=0;
    }
}
static HcStatus gameplay(HcInputState *s,const HcPadSample *raw,HcUseIntent intent) {
    const HcBindingMap *map=analog(s)?&s->profile.primary:&s->profile.digital_fallback;
    uint32_t buttons=raw->buttons,new_buttons,held=0,pulse=0,modifier_keys=0;
    unsigned i;
    HcActions a;
    memset(&a,0,sizeof(a)); a.sample_sequence=raw->sequence;
    if(analog(s) && s->profile.calibrated) {
        if(raw->trigger_l>=trigger_threshold(&s->profile,1,1)) s->trigger_l=1;
        else if(raw->trigger_l<=trigger_threshold(&s->profile,1,0)) s->trigger_l=0;
        if(raw->trigger_r>=trigger_threshold(&s->profile,0,1)) s->trigger_r=1;
        else if(raw->trigger_r<=trigger_threshold(&s->profile,0,0)) s->trigger_r=0;
        buttons &= ~(HC_BUTTON_L|HC_BUTTON_R);
        if(s->trigger_l) buttons |= HC_BUTTON_L;
        if(s->trigger_r) buttons |= HC_BUTTON_R;
    } else if(analog(s)) {
        if(raw->trigger_l>=UNCALIBRATED_TRIGGER_ON) s->trigger_l=1;
        else if(raw->trigger_l<=UNCALIBRATED_TRIGGER_OFF) s->trigger_l=0;
        if(raw->trigger_r>=UNCALIBRATED_TRIGGER_ON) s->trigger_r=1;
        else if(raw->trigger_r<=UNCALIBRATED_TRIGGER_OFF) s->trigger_r=0;
        if(s->trigger_l) buttons |= HC_BUTTON_L;
        if(s->trigger_r) buttons |= HC_BUTTON_R;
    }
    new_buttons=buttons & ~s->previous_buttons;
    s->blocked_buttons &= buttons;
    for(i=0;i<map->count;++i) if(map->bindings[i].modifier) modifier_keys |= map->bindings[i].buttons;
    if(buttons & HC_BUTTON_START) {
        if(!s->start_active) {
            s->start_active=1; s->start_used=0; s->chord_buttons=0;
            wheel_clear(s);
        }
        s->chord_buttons=(s->chord_buttons|new_buttons)&buttons;
        if(s->start_hold_samples<UINT8_MAX) ++s->start_hold_samples;
        if(!s->wheel_open && !s->start_used && !(s->chord_buttons & modifier_keys) &&
            s->start_hold_samples>=HC_WHEEL_OPEN_SAMPLES) {
            s->wheel_open=1; s->start_used=1;
        }
    } else if(s->start_active) {
        if(s->wheel_open) {
            if(!s->wheel_chord_flash) {
                switch((HcWheelSlot)s->wheel_slot) {
                case HC_WHEEL_RELOAD_USE:
                    pulse |= BIT(intent==HC_INTENT_USE ? HC_USE : HC_RELOAD);
                    break;
                case HC_WHEEL_SWITCH_WEAPON:
                    pulse |= BIT(HC_SWITCH_WEAPON);
                    break;
                case HC_WHEEL_SWITCH_GRENADE:
                    pulse |= BIT(HC_SWITCH_GRENADE);
                    break;
                case HC_WHEEL_ZOOM:
                    pulse |= BIT(HC_ZOOM);
                    break;
                case HC_WHEEL_CROUCH:
                    s->crouched ^= 1;
                    break;
                case HC_WHEEL_FLASHLIGHT:
                    pulse |= BIT(HC_FLASHLIGHT);
                    break;
                case HC_WHEEL_SCOREBOARD:
                    pulse |= BIT(HC_SCOREBOARD);
                    break;
                case HC_WHEEL_PAUSE:
                    pulse |= BIT(HC_PAUSE);
                    break;
                case HC_WHEEL_NONE:
                default:
                    break;
                }
            }
            s->blocked_buttons |= buttons & (FACE_SHOULDERS|DPAD_KEYS|modifier_keys);
        } else {
            if(!s->start_used) pulse=BIT(HC_PAUSE);
            s->blocked_buttons |= buttons & (FACE_SHOULDERS|modifier_keys);
        }
        s->start_active=s->start_used=0; s->chord_buttons=0;
        wheel_clear(s);
    }
    for(i=0;i<map->count;++i) {
        const HcBinding *b=&map->bindings[i];
        if(b->action==HC_PAUSE) continue;
        if(b->modifier) {
            if(!s->start_active || !(s->chord_buttons & b->buttons)) continue;
            s->start_used=1;
        } else {
            if(s->wheel_open) continue;
            if(!(buttons & b->buttons) || (s->blocked_buttons & b->buttons) ||
                (s->start_active && (b->buttons & (FACE_SHOULDERS|modifier_keys)))) continue;
        }
        if((b->action==HC_RELOAD && intent!=HC_INTENT_RELOAD) ||
            (b->action==HC_USE && intent!=HC_INTENT_USE)) continue;
        if(b->modifier && s->wheel_open && (new_buttons & b->buttons)) {
            const HcWheelSlot flash=wheel_slot_for_action(b->action);
            if(flash!=HC_WHEEL_NONE) {
                s->wheel_chord_flash=(uint8_t)flash;
                s->wheel_slot=HC_WHEEL_NONE;
                s->wheel_grace=0;
                s->wheel_diag_hold=0;
            }
        }
        held |= BIT(b->action);
    }
    if(s->wheel_open && !s->wheel_chord_flash) wheel_update(s,raw,buttons);
    if(s->profile.crouch_toggle) {
        if((held & BIT(HC_CROUCH)) && !(s->previous_mapped & BIT(HC_CROUCH))) s->crouched ^= 1;
        s->previous_mapped=held;
        held &= ~BIT(HC_CROUCH);
        if(s->crouched) held |= BIT(HC_CROUCH);
    } else {
        if((held & BIT(HC_CROUCH)) || (s->previous_mapped & BIT(HC_CROUCH))) s->crouched = 0;
        s->previous_mapped=held;
        if(s->crouched) held |= BIT(HC_CROUCH);
    }
    a.held=held;
    digital_axes(held,HC_STRAFE_LEFT,HC_STRAFE_RIGHT,HC_MOVE_FORWARD,HC_MOVE_BACK,&a.move_x,&a.move_y);
    digital_axes(held,HC_LOOK_LEFT,HC_LOOK_RIGHT,HC_LOOK_UP,HC_LOOK_DOWN,&a.look_x,&a.look_y);
    if(!s->wheel_open && analog(s) && s->profile.preset!=HC_PRESET_DIGITAL_CLASSIC) {
        int16_t x,y;
        stick(stick_profile(s),raw,&x,&y); y=(int16_t)-y;
        if(s->profile.preset==HC_PRESET_3D_MOVE) { a.move_x=x; a.move_y=y; axis_bits(&a,1,x,y); }
        else { a.look_x=x; a.look_y=y; axis_bits(&a,0,x,y); }
    }
    if(s->profile.invert_look) {
        const uint32_t vertical=a.held & (BIT(HC_LOOK_UP)|BIT(HC_LOOK_DOWN));
        a.look_y=(int16_t)-a.look_y;
        a.held &= ~(BIT(HC_LOOK_UP)|BIT(HC_LOOK_DOWN));
        if(vertical & BIT(HC_LOOK_UP)) a.held |= BIT(HC_LOOK_DOWN);
        if(vertical & BIT(HC_LOOK_DOWN)) a.held |= BIT(HC_LOOK_UP);
    }
    s->previous_buttons=buttons;
    return transition(s,&a,pulse);
}
static HcStatus menu_sample(HcInputState *s,const HcPadSample *raw) {
    static const uint32_t keys[]={HC_BUTTON_UP,HC_BUTTON_DOWN,HC_BUTTON_LEFT,HC_BUTTON_RIGHT,HC_BUTTON_A,HC_BUTTON_B,HC_BUTTON_START};
    uint32_t edges=raw->buttons & ~s->previous_buttons;
    unsigned i;
    for(i=0;i<sizeof(keys)/sizeof(keys[0]);++i) if(edges & keys[i]) {
        unsigned index;
        if(s->menu_count==HC_INPUT_QUEUE) return HC_CAPACITY;
        index=(s->menu_head+s->menu_count)%HC_INPUT_QUEUE;
        s->menu[index]=(HcMenuEvent){(HcMenuAction)i,raw->sequence}; ++s->menu_count;
    }
    s->previous_buttons=raw->buttons; return HC_OK;
}
HcStatus hc_input_poll(HcRuntime *runtime,const HcInputRequest *request) {
    if(!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_input_latch(HcRuntime *runtime,const HcInputRequest *r) {
    HcInputState next;
    size_t i;
    if(!runtime || !r || !state_valid(r->state) || !context_valid(r->context) ||
        (r->use_intent!=HC_INTENT_RELOAD && r->use_intent!=HC_INTENT_USE) ||
        (r->sample_count && !r->samples)) return HC_INVALID_ARGUMENT;
    if(r->sample_count>HC_INPUT_BATCH) return HC_CAPACITY;
    next=*r->state;
    if(next.context!=r->context) { next.context=r->context; boundary(&next); }
    for(i=0;i<r->sample_count;++i) {
        const HcPadSample *p=&r->samples[i]; HcStatus status;
        if(!sample_valid(p,next.physical_port)) return HC_INVALID_ARGUMENT;
        if(next.have_sequence && p->sequence<next.last_sequence) return HC_INVALID_ARGUMENT;
        if(next.have_sequence && p->sequence==next.last_sequence) continue;
        next.have_sequence=1; next.last_sequence=p->sequence; next.last_raw=*p;
        if(next.family!=p->family || next.mode!=p->mode) {
            next.family=p->family; next.mode=p->mode; boundary(&next); continue;
        }
        if(p->family==HC_PAD_ABSENT || p->family==HC_PAD_UNSUPPORTED) {
            boundary(&next); continue;
        }
        if(next.awaiting_neutral) {
            /* Menu input is button-only. A drifting stick must not block
               access to its own calibration or the digital preset. */
            if(next.context==HC_INPUT_GAMEPLAY ?
                neutral(&next,p,next.profile.preset!=HC_PRESET_DIGITAL_CLASSIC) : !p->buttons)
                next.awaiting_neutral=0;
            continue;
        }
        if(next.context==HC_INPUT_GAMEPLAY) status=gameplay(&next,p,r->use_intent);
        else if(next.context==HC_INPUT_MENU) status=menu_sample(&next,p);
        else status=HC_OK;
        if(status!=HC_OK) return status;
    }
    *r->state=next; return HC_OK;
}
HcStatus hc_input_consume_tick(HcRuntime *runtime,const HcInputRequest *r) {
    HcInputState *s; HcActions result; unsigned i;
    if(!runtime || !r || !state_valid(r->state) || !r->actions || !r->transition_count)
        return HC_INVALID_ARGUMENT;
    s=r->state;
    if(s->have_tick && r->tick<=s->last_tick) return HC_INVALID_ARGUMENT;
    if(r->transition_capacity<s->transition_count) return HC_CAPACITY;
    if(s->transition_count && !r->transitions) return HC_INVALID_ARGUMENT;
    result=s->pending; result.tick=r->tick; result.pressed=result.released=0;
    for(i=0;i<s->transition_count;++i) {
        HcActions event=s->transitions[(s->transition_head+i)%HC_INPUT_QUEUE];
        event.tick=r->tick; r->transitions[i]=event;
        result.pressed |= event.pressed; result.released |= event.released; result.cancelled |= event.cancelled;
    }
    *r->transition_count=s->transition_count; *r->actions=result;
    s->transition_count=s->transition_head=0;
    s->delivered=result; s->delivered.pressed=s->delivered.released=0;
    s->last_tick=r->tick; s->have_tick=1; return HC_OK;
}
HcStatus hc_input_menu_events(HcRuntime *runtime,const HcInputRequest *r) {
    HcInputState *s; unsigned i;
    if(!runtime || !r || !state_valid(r->state) || !r->menu_event_count) return HC_INVALID_ARGUMENT;
    s=r->state;
    if(s->context!=HC_INPUT_MENU) return HC_NOT_READY;
    if(r->menu_events.capacity/sizeof(HcMenuEvent)<s->menu_count) return HC_CAPACITY;
    if(s->menu_count && !r->menu_events.data) return HC_INVALID_ARGUMENT;
    for(i=0;i<s->menu_count;++i) {
        HcMenuEvent event=s->menu[(s->menu_head+i)%HC_INPUT_QUEUE];
        memcpy((uint8_t *)r->menu_events.data+i*sizeof(event),&event,sizeof(event));
    }
    *r->menu_event_count=s->menu_count; s->menu_count=s->menu_head=0; return HC_OK;
}
HcStatus hc_input_validate_bindings(HcRuntime *runtime,const HcInputRequest *r) {
    if(!runtime || !r) return HC_INVALID_ARGUMENT;
    return profile_valid(r->profile ? r->profile : (state_valid(r->state) ? &r->state->profile : 0));
}
HcStatus hc_input_set_profile(HcRuntime *runtime,const HcInputRequest *r) {
    HcInputProfile profile;
    if(!runtime || !r || !state_valid(r->state) || profile_valid(r->profile)!=HC_OK) return HC_INVALID_ARGUMENT;
    profile=*r->profile; r->state->profile=profile; boundary(r->state); return HC_OK;
}
HcStatus hc_input_set_preset(HcRuntime *runtime,const HcInputRequest *r) {
    HcInputProfile profile;
    if(!runtime || !r || !state_valid(r->state) || !preset_valid(r->preset)) return HC_INVALID_ARGUMENT;
    profile=r->state->profile; profile.preset=r->preset;
    preset_map(&profile.primary,r->preset); preset_map(&profile.digital_fallback,HC_PRESET_DIGITAL_CLASSIC);
    r->state->profile=profile; boundary(r->state); return HC_OK;
}
HcStatus hc_input_calibrate(HcRuntime *runtime,const HcInputRequest *r) {
    HcInputState next;
    const HcPadSample *p;
    if(!runtime || !r || !state_valid(r->state) || !r->neutral_confirmed ||
        !r->profile || !r->profile->calibrated || profile_valid(r->profile)!=HC_OK ||
        r->sample_count!=1 || !r->samples) return HC_INVALID_ARGUMENT;
    p=r->samples;
    if(!sample_valid(p,r->state->physical_port) || p->family!=HC_PAD_NIGHTS || p->mode!=HC_PAD_ANALOG ||
        (r->state->have_sequence && p->sequence<=r->state->last_sequence)) return HC_INVALID_ARGUMENT;
    next=*r->state; next.profile=*r->profile; next.family=p->family; next.mode=p->mode;
    if(!neutral(&next,p,1)) return HC_NOT_READY;
    next.have_sequence=1; next.last_sequence=p->sequence; next.last_raw=*p;
    boundary(&next); *r->state=next; return HC_OK;
}

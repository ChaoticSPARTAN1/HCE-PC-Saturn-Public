#ifndef HC_INPUT_H
#define HC_INPUT_H
#include "hc/core.h"

typedef enum { HC_PAD_ABSENT, HC_PAD_REGULAR, HC_PAD_NIGHTS, HC_PAD_UNSUPPORTED } HcPadFamily;
typedef enum { HC_PAD_DIGITAL, HC_PAD_ANALOG } HcPadMode;
typedef enum { HC_PRESET_3D_MOVE, HC_PRESET_3D_PRECISION, HC_PRESET_DIGITAL_CLASSIC } HcPreset;
typedef enum { HC_MOVE_FORWARD, HC_MOVE_BACK, HC_STRAFE_LEFT, HC_STRAFE_RIGHT,
    HC_LOOK_UP, HC_LOOK_DOWN, HC_LOOK_LEFT, HC_LOOK_RIGHT, HC_FIRE, HC_THROW_GRENADE,
    HC_JUMP, HC_MELEE, HC_RELOAD, HC_USE, HC_SWITCH_WEAPON, HC_SWITCH_GRENADE,
    HC_ZOOM, HC_CROUCH, HC_FLASHLIGHT, HC_SCOREBOARD, HC_PAUSE, HC_ACTION_COUNT } HcAction;
typedef enum { HC_MENU_UP, HC_MENU_DOWN, HC_MENU_LEFT, HC_MENU_RIGHT,
    HC_MENU_CONFIRM, HC_MENU_BACK, HC_MENU_START } HcMenuAction;
typedef enum { HC_WHEEL_NONE = 0, HC_WHEEL_RELOAD_USE = 1, HC_WHEEL_SWITCH_WEAPON = 2,
    HC_WHEEL_SWITCH_GRENADE = 3, HC_WHEEL_ZOOM = 4, HC_WHEEL_CROUCH = 5,
    HC_WHEEL_FLASHLIGHT = 6, HC_WHEEL_SCOREBOARD = 7, HC_WHEEL_PAUSE = 8 } HcWheelSlot;
/* Active-high protocol masks; ports are physical 0/1, not peripheral-array indices. */
enum { HC_BUTTON_RIGHT=1u<<15, HC_BUTTON_LEFT=1u<<14, HC_BUTTON_DOWN=1u<<13,
    HC_BUTTON_UP=1u<<12, HC_BUTTON_START=1u<<11, HC_BUTTON_A=1u<<10,
    HC_BUTTON_C=1u<<9, HC_BUTTON_B=1u<<8, HC_BUTTON_R=1u<<7,
    HC_BUTTON_X=1u<<6, HC_BUTTON_Y=1u<<5, HC_BUTTON_Z=1u<<4,
    HC_BUTTON_L=1u<<3, HC_BUTTON_MASK=0xfff8u,
    HC_INPUT_QUEUE=32, HC_INPUT_BINDINGS=32, HC_INPUT_BATCH=64,
    HC_AXIS_ONE=32767, HC_WHEEL_OPEN_SAMPLES=12 };
#define HC_ACTION_BIT(action) (UINT32_C(1) << (action))
typedef enum { HC_INPUT_GAMEPLAY, HC_INPUT_MENU, HC_INPUT_DISABLED } HcInputContext;
typedef enum { HC_INTENT_RELOAD, HC_INTENT_USE } HcUseIntent;
typedef enum { HC_ASSIST_OFF, HC_ASSIST_LOW, HC_ASSIST_NORMAL, HC_ASSIST_HIGH, HC_ASSIST_MAX } HcAimAssist;
typedef struct { uint32_t held, pressed, released; int16_t move_x, move_y, look_x, look_y;
    uint8_t cancelled; /* Synthetic release at an input boundary. */
    uint64_t sample_sequence, tick; } HcActions;
typedef struct { HcPadFamily family; HcPadMode mode; uint8_t physical_port;
    uint32_t buttons; uint16_t stick_x, stick_y, trigger_l, trigger_r;
    uint64_t sequence; } HcPadSample;
typedef struct { uint32_t buttons, modifier; HcAction action; } HcBinding;
typedef struct { HcBinding bindings[HC_INPUT_BINDINGS]; uint8_t count; } HcBindingMap;
typedef struct { HcPreset preset; HcBindingMap primary, digital_fallback;
    /* Stick ranges are raw 0..255; deadzone/saturation are radial 0..32767.
       Triggers are raw 0..255, with off < on. No measured defaults are supplied. */
    int16_t center_x, center_y; uint16_t min_x,max_x,min_y,max_y;
    uint16_t deadzone, saturation, trigger_on, trigger_off;
    /* Optional measured asymmetric thresholds. Zero flag retains the original
       shared trigger_on/off contract; no profile serialization ABI is defined. */
    uint8_t independent_triggers;
    uint16_t trigger_l_on,trigger_l_off,trigger_r_on,trigger_r_off;
    /* Sensitivity/assist are saved option selections, not implemented turn rates or
       target assistance. Source-authoritative simulation must interpret them. */
    uint8_t calibrated, invert_look, sensitivity, aim_assist, crouch_toggle;
} HcInputProfile;
typedef struct { HcMenuAction action; uint64_t sample_sequence; } HcMenuEvent;
typedef struct {
    uint8_t physical_port, awaiting_neutral, initialized, have_sequence, have_tick;
    /* Saturn gameplay opts in to the protocol's nominal stick center and range. */
    uint8_t nominal_nights;
    HcPadFamily family; HcPadMode mode; HcInputContext context;
    HcActions pending, delivered;
    HcInputProfile profile;
    HcPadSample last_raw;
    uint64_t last_sequence, last_tick;
    uint32_t previous_buttons, blocked_buttons, chord_buttons, previous_mapped;
    uint8_t start_active, start_used, crouched, trigger_l, trigger_r;
    uint8_t start_hold_samples, wheel_open, wheel_slot, wheel_grace, wheel_diag_hold, wheel_chord_flash;
    HcActions transitions[HC_INPUT_QUEUE];
    HcMenuEvent menu[HC_INPUT_QUEUE];
    uint8_t transition_head, transition_count, menu_head, menu_count;
} HcInputState;
typedef struct {
    HcInputState *state; const HcPadSample *samples; size_t sample_count;
    HcActions *actions; HcBuffer menu_events; uint64_t tick;
    HcInputContext context; HcUseIntent use_intent;
    HcActions *transitions; size_t transition_capacity; size_t *transition_count;
    size_t *menu_event_count;
    const HcInputProfile *profile; HcPreset preset; uint8_t neutral_confirmed;
} HcInputRequest;

HcStatus hc_input_make_profile(HcPreset, HcInputProfile *);
HcStatus hc_input_init(HcInputState *, uint8_t physical_port, const HcInputProfile *);
/* After initialization, mutate state only through these serialized master-thread
   APIs. Hardware sampling must publish snapshots, not concurrently edit state.
   Output arrays/counts must be disjoint from state and each other. */
/* poll is the only unimplemented platform adapter. latch receives raw samples.
   One state belongs to one physical port for its entire lifetime. */
HcStatus hc_input_poll(HcRuntime *, const HcInputRequest *);
/* Transactional batch: invalid samples or queue overflow change nothing. Duplicate
   sequences are ignored; older sequences are rejected. Caller must drain/retry on
   HC_CAPACITY, never discard samples. Changes of device/mode/context/profile cancel
   obsolete queued gestures and emit releases for previously delivered actions.
   A fresh neutral sample is required after every such boundary. */
HcStatus hc_input_latch(HcRuntime *, const HcInputRequest *);
/* Ordered transitions are authoritative for repeated edges. actions is the final
   held/axis snapshot plus an OR summary of edges. Consume once per increasing tick;
   insufficient output capacity leaves both queue and caller outputs unchanged.
   Events acquire this tick number at consumption, retaining source sequence. */
HcStatus hc_input_consume_tick(HcRuntime *, const HcInputRequest *);
/* Menu is fixed D-pad/A/B/Start, rising edges only; no automatic repeat or stick nav.
   Drain only the selected menu-owner state. Gameplay remaps never affect this map. */
HcStatus hc_input_menu_events(HcRuntime *, const HcInputRequest *);
HcStatus hc_input_validate_bindings(HcRuntime *, const HcInputRequest *);
HcStatus hc_input_set_profile(HcRuntime *, const HcInputRequest *);
/* Explicit confirmed neutral + complete caller-provided calibrated profile required.
   This validates supplied calibration; it never infers a center from held input. */
HcStatus hc_input_calibrate(HcRuntime *, const HcInputRequest *);
HcStatus hc_input_set_preset(HcRuntime *, const HcInputRequest *);
#endif

#include "game_input.h"
#include <assert.h>
#include <string.h>

static HcRuntime runtime;
static HcSession session;
static HcGameInput input;
static HcCapturedPads frame;
static HcGameMenuBatch batch;
static const HcUseIntent intents[HC_HUMANS] = {HC_INTENT_RELOAD, HC_INTENT_RELOAD};
static const HcCalibrationPolicy policy = {12, 3, 3600, 6, 2, 2, 24, 32, 512, 64, 128};

static void observe(uint32_t first, uint32_t second) {
    ++frame.sequence;
    frame.pads[0].buttons = first;
    frame.pads[1].buttons = second;
    for (unsigned port = 0; port < HC_HUMANS; ++port) frame.pads[port].sequence = frame.sequence;
    assert(hc_game_input_observe(&input, &runtime, &session, &frame, intents, &batch) == HC_OK);
}

static void initialize(void) {
    HcProfile profiles[HC_HUMANS] = {0};
    for (unsigned port = 0; port < HC_HUMANS; ++port) {
        memcpy(profiles[port].name, "PLAYER", 7);
        assert(hc_input_make_profile(HC_PRESET_3D_PRECISION, &profiles[port].controls) == HC_OK);
    }
    assert(hc_session_init(&session, profiles, 0) == HC_OK);
    assert(hc_game_input_init(&input, &session, &policy) == HC_OK);
    memset(&frame, 0, sizeof(frame));
    frame.flags = HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    frame.pads[0] = (HcPadSample){.family = HC_PAD_NIGHTS, .mode = HC_PAD_ANALOG,
                                 .stick_x = 128, .stick_y = 128};
    frame.pads[1] = (HcPadSample){.family = HC_PAD_REGULAR, .physical_port = 1};
    observe(0, 0);
    observe(0, 0);
}

static void analog_sample(unsigned x, unsigned y, unsigned l, unsigned r, uint32_t buttons) {
    frame.pads[0].stick_x = x;
    frame.pads[0].stick_y = y;
    frame.pads[0].trigger_l = l;
    frame.pads[0].trigger_r = r;
    observe(buttons, 0);
}

static void nominal_mixed_pads(void) {
    for (unsigned port = 0; port < HC_HUMANS; ++port) {
        const HcPreset presets[] = {HC_PRESET_3D_PRECISION, HC_PRESET_3D_MOVE, HC_PRESET_DIGITAL_CLASSIC};
        for (unsigned test = 0; test < sizeof(presets) / sizeof(presets[0]); ++test) {
            const HcPreset preset = presets[test];
            HcGameTickInput actions;
            initialize();
            frame.pads[port] = (HcPadSample){.family=HC_PAD_NIGHTS,.mode=HC_PAD_ANALOG,
                .stick_x=128,.stick_y=128,.physical_port=(uint8_t)port};
            frame.pads[1-port] = (HcPadSample){.family=HC_PAD_REGULAR,.physical_port=(uint8_t)(1-port)};
            assert(hc_input_make_profile(preset,&session.menu.profiles[port].controls)==HC_OK);
            assert(hc_menu_open(&session.menu,HC_QUICK_BATTLE)==HC_OK);
            session.menu.options.roster.humans = 2;
            session.menu.options.roster.bots = 0;
            observe(0,0);
            observe(0,0);
            observe(HC_BUTTON_START,0);
            assert(hc_session_loaded(&session,session.launch.generation,HC_OK)==HC_OK);
            frame.pads[port].stick_x = 250;
            observe(0,0);
            observe(0,0);
            assert(hc_game_input_tick(&input,&runtime,&session,1,&actions)==HC_OK);
            assert(!actions.actors[port].move_x && !actions.actors[port].look_x);
            if (preset != HC_PRESET_DIGITAL_CLASSIC) {
                frame.pads[port].stick_x = 128;
                observe(0,0);
            }
            frame.pads[port].stick_x = 220;
            uint32_t buttons[2] = {HC_BUTTON_UP,HC_BUTTON_UP};
            if (preset == HC_PRESET_3D_MOVE) buttons[port] = HC_BUTTON_DOWN;
            if (preset == HC_PRESET_3D_PRECISION) buttons[port] = HC_BUTTON_Y | HC_BUTTON_UP;
            if (preset == HC_PRESET_DIGITAL_CLASSIC) buttons[port] |= HC_BUTTON_X;
            observe(buttons[0],buttons[1]);
            assert(hc_game_input_tick(&input,&runtime,&session,2,&actions)==HC_OK);
            assert(actions.actors[1-port].move_y==HC_AXIS_ONE && !actions.actors[1-port].look_x);
            if (preset == HC_PRESET_3D_MOVE)
                assert(actions.actors[port].move_x>0 && !actions.actors[port].look_x &&
                       (actions.actors[port].held & HC_ACTION_BIT(HC_SWITCH_WEAPON)));
            else if (preset == HC_PRESET_DIGITAL_CLASSIC)
                assert(actions.actors[port].move_y==HC_AXIS_ONE && actions.actors[port].look_x==-HC_AXIS_ONE);
            else assert(actions.actors[port].look_x>0 && !actions.actors[port].move_x &&
                        actions.actors[port].move_y==HC_AXIS_ONE &&
                        (actions.actors[port].held & HC_ACTION_BIT(HC_RELOAD)));
            assert(!session.menu.profiles[port].controls.calibrated);
            /* Hair-trigger uncalibrated L/R + C melee work on nominal 3D pad alongside regular pad. */
            frame.pads[port].trigger_r = 44;
            frame.pads[port].trigger_l = 44;
            observe(port == 0 ? HC_BUTTON_C : HC_BUTTON_R | HC_BUTTON_L | HC_BUTTON_C,
                    port == 1 ? HC_BUTTON_C : HC_BUTTON_R | HC_BUTTON_L | HC_BUTTON_C);
            assert(hc_game_input_tick(&input,&runtime,&session,3,&actions)==HC_OK);
            assert((actions.actors[port].pressed &
                    (HC_ACTION_BIT(HC_FIRE)|HC_ACTION_BIT(HC_THROW_GRENADE)|HC_ACTION_BIT(HC_MELEE))) ==
                   (HC_ACTION_BIT(HC_FIRE)|HC_ACTION_BIT(HC_THROW_GRENADE)|HC_ACTION_BIT(HC_MELEE)));
            assert((actions.actors[1-port].pressed &
                    (HC_ACTION_BIT(HC_FIRE)|HC_ACTION_BIT(HC_THROW_GRENADE)|HC_ACTION_BIT(HC_MELEE))) ==
                   (HC_ACTION_BIT(HC_FIRE)|HC_ACTION_BIT(HC_THROW_GRENADE)|HC_ACTION_BIT(HC_MELEE)));
        }
    }
}

static void calibrate_and_aim(void) {
    HcGameTickInput actions;
    const unsigned rest_x = 156, rest_y = 133;
    const unsigned endpoints[][2] = {{20, 133}, {232, 133}, {156, 20}, {156, 232}};
    initialize();
    assert(hc_menu_open(&session.menu, HC_CONTROLS) == HC_OK);
    session.menu.row[HC_CONTROLS] = 9;
    frame.pads[0].family = HC_PAD_REGULAR;
    frame.pads[0].mode = HC_PAD_DIGITAL;
    observe(0, 0);
    frame.pads[0].family = HC_PAD_NIGHTS;
    frame.pads[0].mode = HC_PAD_ANALOG;
    analog_sample(rest_x, rest_y, 0, 0, 0);
    observe(0, 0);
    observe(HC_BUTTON_A, 0);
    assert(input.calibration_port == 0);
    observe(0, 0);
    observe(HC_BUTTON_A, 0);
    for (unsigned i = 0; i < policy.neutral_samples; ++i) observe(0, 0);
    assert(input.calibration[0].phase == HC_CAL_STICK);
    observe(0, 0);
    for (unsigned direction = 0; direction < sizeof(endpoints) / sizeof(endpoints[0]); ++direction)
        for (unsigned i = 0; i < policy.extreme_samples; ++i)
            analog_sample(endpoints[direction][0], endpoints[direction][1], 0, 0, 0);
    analog_sample(rest_x, rest_y, 0, 0, HC_BUTTON_A);
    for (unsigned trigger = 0; trigger < 2; ++trigger) {
        observe(0, 0);
        for (unsigned i = 0; i < policy.extreme_samples; ++i)
            analog_sample(rest_x, rest_y, trigger ? 0 : 200, trigger ? 200 : 0, 0);
        analog_sample(rest_x, rest_y, 0, 0, HC_BUTTON_A);
    }
    observe(0, 0);
    observe(HC_BUTTON_A, 0);
    for (unsigned i = 0; i < policy.neutral_samples; ++i) observe(0, 0);
    assert(input.calibration[0].phase == HC_CAL_APPLIED && session.menu.profiles[0].controls.calibrated);
    assert(session.menu.profiles[0].controls.center_x == (int16_t)rest_x && session.menu.profiles[0].controls.center_y == (int16_t)rest_y);
    assert(!session.menu.profiles[1].controls.calibrated);

    assert(hc_menu_open(&session.menu, HC_QUICK_BATTLE) == HC_OK);
    session.menu.options.roster.humans = 2;
    session.menu.options.roster.bots = 0;
    observe(0, 0);
    observe(HC_BUTTON_START, 0);
    assert(hc_session_loaded(&session, session.launch.generation, HC_OK) == HC_OK);
    observe(0, 0);
    observe(0, 0);
    frame.pads[0].stick_x = 225;
    observe(0, HC_BUTTON_UP);
    assert(hc_game_input_tick(&input, &runtime, &session, 1, &actions) == HC_OK);
    assert(actions.actors[0].look_x > 0 && !actions.actors[0].move_x);
    assert(actions.actors[1].move_y > 0 && !actions.actors[1].look_x);

    frame.pads[0].family = HC_PAD_REGULAR;
    frame.pads[0].mode = HC_PAD_DIGITAL;
    frame.pads[0].stick_x = frame.pads[0].stick_y = 0;
    observe(HC_BUTTON_Z, 0);
    assert(hc_game_input_tick(&input, &runtime, &session, 2, &actions) == HC_OK);
    assert(!actions.actors[0].look_x);
    observe(0, 0);
    observe(HC_BUTTON_Z, 0);
    assert(hc_game_input_tick(&input, &runtime, &session, 3, &actions) == HC_OK);
    assert(actions.actors[0].look_x > 0);
}

static void test_splitscreen_independent_wheels(void) {
    HcGameTickInput actions;
    initialize();
    assert(hc_menu_open(&session.menu, HC_QUICK_BATTLE) == HC_OK);
    session.menu.options.roster.humans = 2;
    session.menu.options.roster.bots = 0;
    observe(0, 0);
    observe(HC_BUTTON_START, 0);
    assert(hc_session_loaded(&session, session.launch.generation, HC_OK) == HC_OK);
    observe(0, 0);
    observe(0, 0);
    assert(hc_game_input_tick(&input, &runtime, &session, 1, &actions) == HC_OK);

    /* P1 (MK-80117 3D Pad) holds START 12 samples to open wheel while P2 (MK-80116) keeps moving & firing. */
    for (unsigned s = 0; s < HC_WHEEL_OPEN_SAMPLES; ++s)
        observe(HC_BUTTON_START, HC_BUTTON_UP | HC_BUTTON_R);
    assert(input.pads[0].wheel_open == 1 && input.pads[1].wheel_open == 0);
    /* P1 flicks 3D stick RIGHT (ZOOM) while P2 stays active; P1 look/move suppressed, P2 unaffected. */
    frame.pads[0].stick_x = 250;
    frame.pads[0].stick_y = 128;
    observe(HC_BUTTON_START, HC_BUTTON_UP | HC_BUTTON_R);
    assert(input.pads[0].wheel_slot == HC_WHEEL_ZOOM);
    assert(hc_game_input_tick(&input, &runtime, &session, 2, &actions) == HC_OK);
    assert(!actions.actors[0].look_x && !actions.actors[0].move_y);
    assert(actions.actors[1].move_y == HC_AXIS_ONE && (actions.actors[1].held & HC_ACTION_BIT(HC_FIRE)));

    /* P1 releases START -> dispatches ZOOM; simultaneously P2 opens wheel and selects DR (PAUSE). */
    frame.pads[0].stick_x = 128;
    observe(0, HC_BUTTON_START);
    assert(hc_game_input_tick(&input, &runtime, &session, 3, &actions) == HC_OK);
    assert((actions.actors[0].pressed & HC_ACTION_BIT(HC_ZOOM)) != 0u);
    assert(!input.pads[0].wheel_open && !input.pads[1].wheel_open);

    for (unsigned s = 1; s < HC_WHEEL_OPEN_SAMPLES; ++s)
        observe(HC_BUTTON_A, HC_BUTTON_START);
    assert(input.pads[1].wheel_open == 1 && input.pads[0].wheel_open == 0);
    observe(HC_BUTTON_A, HC_BUTTON_START | HC_BUTTON_DOWN | HC_BUTTON_RIGHT);
    assert(input.pads[1].wheel_slot == HC_WHEEL_PAUSE);
    observe(0, 0);
    assert(hc_game_input_tick(&input, &runtime, &session, 4, &actions) == HC_OK);
    assert(actions.pause_port == 1 && (actions.actors[0].pressed & HC_ACTION_BIT(HC_JUMP)));
}

int main(void) {
    HcGameTickInput actions;
    uint32_t fire = HC_ACTION_BIT(HC_FIRE);
    unsigned pressed = 0;

    initialize();
    observe(0, HC_BUTTON_START);
    assert(session.menu.owner == 1 && session.menu.screen == HC_MAIN);
    observe(0, 0);
    observe(0, HC_BUTTON_DOWN);
    observe(0, HC_BUTTON_A);
    assert(session.menu.screen == HC_MULTIPLAYER);
    observe(0, 0);
    observe(0, HC_BUTTON_DOWN);
    observe(0, HC_BUTTON_A);
    assert(session.menu.screen == HC_QUICK_BATTLE);
    observe(0, 0);
    observe(0, HC_BUTTON_A | HC_BUTTON_R);
    assert(batch.count == 1 && batch.events[0].result.command == HC_SESSION_LOAD);
    assert(hc_session_loaded(&session, session.launch.generation, HC_OK) == HC_OK);
    observe(HC_BUTTON_R, HC_BUTTON_R);
    assert(hc_game_input_tick(&input, &runtime, &session, 1, &actions) == HC_OK);
    assert(!(actions.actors[0].held & fire));
    observe(0, 0);
    observe(HC_BUTTON_R, HC_BUTTON_R);
    observe(0, 0);
    observe(0, HC_BUTTON_R);
    observe(0, 0);
    assert(hc_game_input_tick(&input, &runtime, &session, 2, &actions) == HC_OK);
    for (unsigned i = 0; i < actions.counts[0]; ++i) pressed += !!(actions.transitions[0][i].pressed & fire);
    assert(pressed == 2 && actions.counts[1] == 0 && actions.pause_port == HC_GAME_NO_PORT);
    observe(HC_BUTTON_START, HC_BUTTON_START);
    observe(0, 0);
    assert(hc_game_input_tick(&input, &runtime, &session, 3, &actions) == HC_OK && actions.pause_port == 1);
    assert(hc_session_pause(&session, actions.pause_port) == HC_OK);
    observe(0, 0);
    observe(0, HC_BUTTON_START | HC_BUTTON_R);
    assert(session.phase == HC_SESSION_PLAYING);
    observe(0, HC_BUTTON_R);
    assert(hc_game_input_tick(&input, &runtime, &session, 4, &actions) == HC_OK);
    assert(!(actions.actors[0].held & fire));

    initialize();
    assert(hc_menu_open(&session.menu, HC_CONTROLS) == HC_OK);
    session.menu.row[HC_CONTROLS] = 9;
    observe(HC_BUTTON_A, 0);
    assert(input.calibration_port == 0 && session.menu.pending == HC_MENU_CALIBRATE_PAD);
    observe(0, HC_BUTTON_START);
    assert(input.calibration_port == 0 && batch.count == 0);
    observe(HC_BUTTON_B, 0);
    assert(input.calibration[0].phase == HC_CAL_CANCELLED && input.calibration_port == HC_GAME_NO_PORT &&
           session.menu.pending == HC_MENU_NO_REQUEST && session.menu.screen == HC_CONTROLS && batch.count == 0);
    frame.sequence += 2;
    assert(hc_game_input_observe(&input, &runtime, &session, &frame, intents, &batch) == HC_INTEGRITY);
    assert(input.fault == HC_INTEGRITY);
    nominal_mixed_pads();
    calibrate_and_aim();
    test_splitscreen_independent_wheels();
    return 0;
}

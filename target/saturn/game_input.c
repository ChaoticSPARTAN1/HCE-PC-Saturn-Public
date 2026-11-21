#include "game_input.h"
#include <string.h>

static HcInputContext context_for(const HcGameInput *input, const HcSession *session, unsigned port) {
    if (input->calibration_port != HC_GAME_NO_PORT || session->phase == HC_SESSION_LOADING || session->leaving)
        return HC_INPUT_DISABLED;
    if (session->phase != HC_SESSION_PLAYING) return HC_INPUT_MENU;
    return (port == session->launch.human_port[0] || port == session->launch.human_port[1])
        ? HC_INPUT_GAMEPLAY : HC_INPUT_DISABLED;
}

HcStatus hc_game_input_init(HcGameInput *input, const HcSession *session, const HcCalibrationPolicy *policy) {
    HcGameInput next = {0};
    HcStatus status;

    if (!input || !session) return HC_INVALID_ARGUMENT;
    status = hc_input_calibration_policy_valid(policy);
    if (status != HC_OK) return status;
    next.policy = *policy;
    next.calibration_port = HC_GAME_NO_PORT;
    for (unsigned port = 0; port < HC_HUMANS; ++port) {
        status = hc_input_init(&next.pads[port], (uint8_t)port, &session->menu.profiles[port].controls);
        if (status != HC_OK) return status;
        next.pads[port].nominal_nights = 1;
    }
    next.initialized = 1;
    *input = next;
    return HC_OK;
}

static HcStatus reset_profiles(HcGameInput *input, HcRuntime *runtime, const HcSession *session) {
    for (unsigned port = 0; port < HC_HUMANS; ++port) {
        HcInputRequest request = {0};
        request.state = &input->pads[port];
        request.profile = &session->menu.profiles[port].controls;
        HcStatus status = hc_input_set_profile(runtime, &request);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

static HcStatus calibration_observation(HcGameInput *input, HcRuntime *runtime, HcSession *session,
                                        const HcCapturedPads *frame) {
    unsigned port = input->calibration_port;
    HcInputCalibration *calibration = &input->calibration[port];
    const HcPadSample *sample = &frame->pads[port];
    uint32_t pressed = sample->buttons & ~input->last_buttons[port];
    unsigned gestures = (pressed & HC_BUTTON_A ? HC_CAL_CONFIRM : 0) |
                        (pressed & HC_BUTTON_B ? HC_CAL_CANCEL : 0);

    input->calibration_status = hc_input_calibration_step(runtime, calibration, &input->pads[port],
                                                          sample, HC_INPUT_DISABLED, gestures);
    if (hc_input_calibration_active(calibration)) return HC_OK;
    if (calibration->phase == HC_CAL_APPLIED)
        session->menu.profiles[port].controls = input->pads[port].profile;
    input->calibration_port = HC_GAME_NO_PORT;
    HcStatus status = hc_menu_clear_request(&session->menu);
    return status == HC_OK ? reset_profiles(input, runtime, session) : status;
}

static HcStatus begin_calibration(HcGameInput *input, HcRuntime *runtime, HcSession *session, unsigned port) {
    input->calibration_status = hc_input_calibration_begin(runtime, &input->calibration[port],
                                                           &input->pads[port], &input->policy);
    if (input->calibration_status == HC_OK) {
        input->calibration_port = (uint8_t)port;
        return HC_OK;
    }
    if (input->calibration_status != HC_NOT_READY) return input->calibration_status;
    HcStatus status = hc_menu_clear_request(&session->menu);
    if (status == HC_OK) session->menu.note = HC_MENU_NOTE_UNAVAILABLE;
    return status;
}

static HcStatus dispatch_menu(HcGameInput *input, HcRuntime *runtime, HcSession *session,
                              HcGameMenuBatch *batch) {
    for (unsigned port = 0; port < HC_HUMANS; ++port) {
        if (input->pads[port].context != HC_INPUT_MENU) continue;
        HcMenuEvent events[HC_INPUT_QUEUE];
        size_t count;
        HcInputRequest request = {0};
        request.state = &input->pads[port];
        request.menu_events = (HcBuffer){events, sizeof(events), 0};
        request.menu_event_count = &count;
        HcStatus status = hc_input_menu_events(runtime, &request);
        if (status != HC_OK) return status;

        for (size_t i = 0; i < count; ++i) {
            HcSessionPhase before = session->phase;
            HcGameMenuEvent event = {.action = events[i].action, .port = (uint8_t)port};
            status = hc_session_action(session, (uint8_t)port, event.action, &event.result);
            if (status == HC_NOT_READY) continue;
            if (status != HC_OK) return status;
            if (batch->count == HC_GAME_MENU_EVENTS) return HC_CAPACITY;
            batch->events[batch->count++] = event;
            if (event.result.menu.request == HC_MENU_CALIBRATE_PAD) {
                status = begin_calibration(input, runtime, session, event.result.menu.player);
                if (status != HC_OK || input->calibration_port != HC_GAME_NO_PORT) return status;
            }
            if (session->phase != before || event.result.menu.screen_changed ||
                event.result.menu.controls_changed || event.result.menu.request != HC_MENU_NO_REQUEST ||
                event.result.command != HC_SESSION_IDLE) {
                /* The rest of this report belongs to the old screen/context. */
                return reset_profiles(input, runtime, session);
            }
        }
    }
    return HC_OK;
}

HcStatus hc_game_input_observe(HcGameInput *input, HcRuntime *runtime, HcSession *session,
                               const HcCapturedPads *frame, const HcUseIntent intents[HC_HUMANS],
                               HcGameMenuBatch *batch) {
    HcInputContext contexts[HC_HUMANS];
    HcStatus status;
    int calibrating;

    if (!input || !input->initialized || !runtime || !session || !frame || !intents || !batch)
        return HC_INVALID_ARGUMENT;
    if (input->fault != HC_OK) return input->fault;
    batch->count = 0;
    if (input->last_sequence == UINT64_MAX || frame->sequence != input->last_sequence + 1)
        return input->fault = HC_INTEGRITY;

    calibrating = input->calibration_port != HC_GAME_NO_PORT;
    if (calibrating) {
        status = calibration_observation(input, runtime, session, frame);
        if (status != HC_OK) return input->fault = status;
    }
    for (unsigned port = 0; port < HC_HUMANS; ++port)
        contexts[port] = context_for(input, session, port);
    status = hc_input_capture_apply(runtime, input->pads, frame, contexts, intents);
    if (status != HC_OK) return input->fault = status;
    input->last_sequence = frame->sequence;
    for (unsigned port = 0; port < HC_HUMANS; ++port)
        input->last_buttons[port] = frame->pads[port].buttons;
    if (calibrating) return HC_OK;

    status = dispatch_menu(input, runtime, session, batch);
    if (status != HC_OK) {
        batch->count = 0;
        input->fault = status;
    }
    return status;
}

HcStatus hc_game_input_tick(HcGameInput *input, HcRuntime *runtime, const HcSession *session,
                            uint64_t tick, HcGameTickInput *out) {
    uint64_t first_pause = UINT64_MAX;
    unsigned humans;

    if (!input || !input->initialized || !runtime || !session || !out) return HC_INVALID_ARGUMENT;
    if (input->fault != HC_OK) return input->fault;
    if (session->phase != HC_SESSION_PLAYING) return HC_NOT_READY;
    humans = session->launch.options.roster.humans;
    if (!humans || humans > HC_HUMANS || (humans == 2 && session->launch.human_port[0] == session->launch.human_port[1]))
        return input->fault = HC_INTEGRITY;
    memset(out, 0, sizeof(*out));
    out->pause_port = HC_GAME_NO_PORT;
    for (unsigned actor = 0; actor < humans; ++actor) {
        HcInputRequest request = {0};
        unsigned port = session->launch.human_port[actor];
        size_t count;
        HcStatus status;

        if (port >= HC_HUMANS) return input->fault = HC_INTEGRITY;
        request.state = &input->pads[port];
        request.context = HC_INPUT_GAMEPLAY;
        request.use_intent = HC_INTENT_RELOAD;
        if (request.state->context != request.context) {
            status = hc_input_latch(runtime, &request);
            if (status != HC_OK) return input->fault = status;
        }
        request.tick = tick;
        request.actions = &out->actors[actor];
        request.transitions = out->transitions[actor];
        request.transition_capacity = HC_INPUT_QUEUE;
        request.transition_count = &count;
        status = hc_input_consume_tick(runtime, &request);
        if (status != HC_OK) return input->fault = status;
        out->counts[actor] = (uint8_t)count;

        for (size_t i = 0; i < count; ++i) {
            const HcActions *edge = &out->transitions[actor][i];
            if ((edge->pressed & HC_ACTION_BIT(HC_PAUSE)) &&
                (edge->sample_sequence < first_pause ||
                 (edge->sample_sequence == first_pause && port < out->pause_port))) {
                first_pause = edge->sample_sequence;
                out->pause_port = (uint8_t)port;
            }
        }
    }
    return HC_OK;
}

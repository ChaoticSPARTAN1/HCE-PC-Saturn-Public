#include <jo/jo.h>
#include <string.h>
#include "pad_capture.h"
#include "hc/input_calibration.h"

/* Clear the whole visible text row when switching between measurement and action
   displays. All formats below are fixed and fit the bounded local buffer. */
#define DIAG_LINE(row,...) do { char line[96]; jo_sprintf(line,__VA_ARGS__); \
    jo_printf(1,row,"%-38s",line); } while(0)

/* Diagnostic text only. No game content, gameplay clock or physical input pass. */
static HcRuntime runtime;
static HcInputState players[HC_HUMANS];
static HcInputContext contexts[HC_HUMANS]={HC_INPUT_GAMEPLAY,HC_INPUT_GAMEPLAY};
static const HcUseIntent intents[HC_HUMANS]={HC_INTENT_RELOAD,HC_INTENT_RELOAD};
static HcActions actions[HC_HUMANS],last_event[HC_HUMANS];
static HcCapturedPads latest;
static HcStatus fault;
static uint32_t renders,observations,events[HC_HUMANS],changes[HC_HUMANS];
static HcMenuAction menu_action[HC_HUMANS];
static HcCaptureStats capture_stats;
static HcInputCalibration calibrations[HC_HUMANS];
static HcStatus calibration_status[HC_HUMANS];
static uint32_t ui_buttons[HC_HUMANS];
typedef struct {
    uint32_t family, mode, waiting, transitions;
    int32_t move_x, move_y, look_x, look_y;
} InputView;
typedef struct {
    uint32_t magic, observations, fault, lost;
    InputView ports[HC_HUMANS];
} InputResult;
volatile InputResult input_result __attribute__((used, externally_visible));
typedef struct { uint64_t sequence,confirmation; uint32_t buttons; } AppliedCalibration;
static AppliedCalibration applied_calibrations[HC_HUMANS];
/* Diagnostic measurement acceptance policy, not premeasured pad characteristics:
   observation counts, raw noise/travel margins, normalized deadzone allowance,
   and separate /256 release/press fractions of each measured trigger excursion. */
static const HcCalibrationPolicy diagnostic_policy={
    .neutral_samples=12,.extreme_samples=3,.max_phase_samples=3600,
    .max_neutral_span=6,.neutral_margin_raw=2,.extreme_tolerance_raw=2,
    .min_axis_excursion=24,.min_trigger_excursion=32,.deadzone_margin_q15=512,
    .trigger_release_q8=64,.trigger_press_q8=128
};

static HcStatus apply_observation(const HcCapturedPads *frame) {
    HcStatus status; unsigned i;
    for(i=0;i<HC_HUMANS;++i) if(hc_input_calibration_active(&calibrations[i])) {
        uint32_t pressed=frame->pads[i].buttons & ~ui_buttons[i];
        unsigned gestures=(pressed & HC_BUTTON_A)?HC_CAL_CONFIRM:0;
        if(pressed & HC_BUTTON_B) gestures |= HC_CAL_CANCEL;
        calibration_status[i]=hc_input_calibration_step(&runtime,&calibrations[i],&players[i],
            &frame->pads[i],contexts[i],gestures);
        if(calibrations[i].phase==HC_CAL_APPLIED) {
            applied_calibrations[i].sequence=calibrations[i].applied_sequence;
            applied_calibrations[i].confirmation=calibrations[i].apply_confirm_sequence;
            applied_calibrations[i].buttons=calibrations[i].last_sample.buttons;
        }
        if(!hc_input_calibration_active(&calibrations[i])) contexts[i]=HC_INPUT_MENU;
    }
    status=hc_input_capture_apply(&runtime,players,frame,contexts,intents);
    if(status!=HC_OK) return status;
    for(i=0;i<HC_HUMANS;++i) {
        HcInputRequest request; HcActions transitions[HC_INPUT_QUEUE];
        HcMenuEvent menu[HC_INPUT_QUEUE]; size_t count=0,j,menu_count=0;
        memset(&request,0,sizeof(request)); request.state=&players[i];
        request.actions=&actions[i]; request.tick=frame->sequence;
        request.transitions=transitions; request.transition_capacity=HC_INPUT_QUEUE;
        request.transition_count=&count;
        /* A diagnostic tick per observation demonstrates decoupling from render;
           this does not select the eventual game's simulation frequency. */
        status=hc_input_consume_tick(&runtime,&request);
        if(status!=HC_OK) return status;
        events[i]+=(uint32_t)count;
        if(count) last_event[i]=transitions[count-1];
        if(frame->pads[i].family!=latest.pads[i].family || frame->pads[i].mode!=latest.pads[i].mode) ++changes[i];
        if(contexts[i]==HC_INPUT_MENU) {
            request.menu_events=(HcBuffer){menu,sizeof(menu),0}; request.menu_event_count=&menu_count;
            status=hc_input_menu_events(&runtime,&request);
            if(status!=HC_OK) return status;
            for(j=0;j<menu_count;++j) {
                menu_action[i]=menu[j].action;
                if(menu[j].action==HC_MENU_CONFIRM) {
                    request.preset=(HcPreset)((players[i].profile.preset+1)%3);
                    status=hc_input_set_preset(&runtime,&request);
                    if(status!=HC_OK) return status;
                }
                if(menu[j].action==HC_MENU_DOWN) {
                    calibration_status[i]=hc_input_calibration_begin(&runtime,&calibrations[i],&players[i],&diagnostic_policy);
                    if(calibration_status[i]==HC_OK) { contexts[i]=HC_INPUT_DISABLED; break; }
                }
                if(menu[j].action==HC_MENU_BACK || menu[j].action==HC_MENU_START) contexts[i]=HC_INPUT_GAMEPLAY;
            }
        } else if(actions[i].pressed & HC_ACTION_BIT(HC_PAUSE)) contexts[i]=HC_INPUT_MENU;
        ui_buttons[i]=frame->pads[i].buttons;
    }
    latest=*frame; ++observations; return HC_OK;
}
static const char *calibration_prompt(const HcInputCalibration *c) {
    switch(c->phase) {
    case HC_CAL_WAIT_NEUTRAL: return c->reason==HC_CAL_NOISY?
        "NEUTRAL MOVED: CENTER, A AGAIN":"CENTER/RELEASE: A THEN RELEASE";
    case HC_CAL_NEUTRAL: return "HOLD NEUTRAL: COLLECTING";
    case HC_CAL_STICK: return c->armed?"FULL CIRCLE, HOLD EDGES, CENTER, A":"CENTER/RELEASE TO START STICK RANGE";
    case HC_CAL_LEFT_TRIGGER: return c->armed?"SQUEEZE L FULL, RELEASE, A":"RELEASE BOTH TRIGGERS TO START L";
    case HC_CAL_RIGHT_TRIGGER: return c->armed?"SQUEEZE R FULL, RELEASE, A":"RELEASE BOTH TRIGGERS TO START R";
    case HC_CAL_WAIT_FINAL: return c->reason==HC_CAL_NOISY || c->reason==HC_CAL_NEED_NEUTRAL?
        "NOT NEUTRAL: CENTER, A AGAIN":"CENTER/RELEASE: A TO VERIFY + APPLY";
    case HC_CAL_FINAL: return "VERIFYING NEUTRAL BEFORE APPLY";
    case HC_CAL_CANCELLED: return "CAL CANCELLED; PROFILE UNCHANGED";
    case HC_CAL_FAILED: return "CAL FAILED; PROFILE UNCHANGED";
    default: return "MENU DOWN: ANALOG CALIBRATION";
    }
}
static void player_text(unsigned player) {
    int row=player?16:6;
    const HcPadSample *pad=&latest.pads[player]; const HcActions *a=&actions[player];
    DIAG_LINE(row,"P%u TYPE %u MODE %u CTX %u PRESET %u",player+1,(unsigned)pad->family,
        (unsigned)pad->mode,(unsigned)contexts[player],(unsigned)players[player].profile.preset);
    DIAG_LINE(row+1,"RAW %04X XY %3u %3u LR %3u %3u",(unsigned)pad->buttons,
        (unsigned)pad->stick_x,(unsigned)pad->stick_y,(unsigned)pad->trigger_l,(unsigned)pad->trigger_r);
    const HcInputCalibration *c=&calibrations[player];
    const HcInputProfile *profile=&players[player].profile;
    DIAG_LINE(row+7,"APPLY %6u CONF %6u RAW %04X",(unsigned)applied_calibrations[player].sequence,
        (unsigned)applied_calibrations[player].confirmation,(unsigned)applied_calibrations[player].buttons);
    if(hc_input_calibration_active(c)) {
        jo_printf(1,row+2,"%-38s",calibration_prompt(c));
        DIAG_LINE(row+3,"REST %2u/%2u STEP %u CHECK %u",
            (unsigned)(c->phase==HC_CAL_FINAL?c->final.count:c->neutral.count),
            (unsigned)c->policy.neutral_samples,(unsigned)c->phase,(unsigned)c->reason);
        if(c->phase==HC_CAL_STICK)
            DIAG_LINE(row+4,"X %3u..%3u Y %3u..%3u HOLD EDGES",(unsigned)c->axis_min[0],
                (unsigned)c->axis_max[0],(unsigned)c->axis_min[1],(unsigned)c->axis_max[1]);
        else DIAG_LINE(row+4,"CENTER %3u %3u L/R PEAK %3u %3u",(unsigned)c->center[0],
                (unsigned)c->center[1],(unsigned)c->trigger_max[0],(unsigned)c->trigger_max[1]);
        jo_printf(1,row+5,"%-38s","A CONFIRM / B CANCEL; RELEASE BUTTONS");
        jo_printf(1,row+6,"%-38s","GAME ACTIONS DISABLED DURING CAL");
        return;
    }
    if(c->phase==HC_CAL_CANCELLED || c->phase==HC_CAL_FAILED)
        DIAG_LINE(row+2,"%s",calibration_prompt(c));
    else if(profile->calibrated)
        DIAG_LINE(row+2,"CAL 1 DZ %4u L%3u/%3u R%3u/%3u",(unsigned)profile->deadzone,
            (unsigned)profile->trigger_l_off,(unsigned)profile->trigger_l_on,
            (unsigned)profile->trigger_r_off,(unsigned)profile->trigger_r_on);
    else if (pad->mode != HC_PAD_ANALOG || profile->preset == HC_PRESET_DIGITAL_CLASSIC)
        DIAG_LINE(row+2,"D-PAD MOVE / FACE BUTTON AIM");
    else if (profile->preset == HC_PRESET_3D_PRECISION)
        DIAG_LINE(row+2,"STICK AIM / FACE MOVE / D-PAD ACT");
    else
        DIAG_LINE(row+2,"STICK MOVE / FACE AIM / D-PAD ACT");
    DIAG_LINE(row+3,"HELD %06X NEUTRAL WAIT %u",(unsigned)a->held,(unsigned)players[player].awaiting_neutral);
    DIAG_LINE(row+4,"MOVE %6d %6d AIM %6d %6d",(int)a->move_x,(int)a->move_y,(int)a->look_x,(int)a->look_y);
    DIAG_LINE(row+5,"LAST +%06X -%06X SEQ %6u",(unsigned)last_event[player].pressed,
        (unsigned)last_event[player].released,(unsigned)last_event[player].sample_sequence);
    DIAG_LINE(row+6,"EDGES %6u CHANGES %4u MENU %u",events[player],changes[player],(unsigned)menu_action[player]);
}
static void draw_frame(void) {
    HcCapturedPads frame; HcStatus producer,status; unsigned drained=0;
    ++renders;
    status=hc_saturn_pad_capture_status(&capture_stats,&producer);
    if(status!=HC_OK) fault=status;
    else if(capture_stats.loss_latched || producer!=HC_OK) fault=producer==HC_OK?HC_INTEGRITY:producer;
    /* A loss is a diagnostic failure, never a successful lower sampling rate. */
    while(fault==HC_OK && drained<HC_CAPTURE_FRAMES) {
        status=hc_saturn_pad_capture_take(&frame);
        if(status==HC_NOT_READY) break;
        if(status!=HC_OK) { fault=status; break; }
        fault=apply_observation(&frame); ++drained;
    }
    status=hc_saturn_pad_capture_status(&capture_stats,&producer);
    if(status!=HC_OK) fault=status;
    else if(capture_stats.loss_latched || producer!=HC_OK) fault=producer==HC_OK?HC_INTEGRITY:producer;
    if(fault!=HC_OK) {
        unsigned i;
        memset(actions,0,sizeof(actions));
        for(i=0;i<HC_HUMANS;++i) if(hc_input_calibration_active(&calibrations[i])) {
            hc_input_calibration_cancel(&runtime,&calibrations[i],&players[i]);
            calibration_status[i]=fault; contexts[i]=HC_INPUT_DISABLED;
        }
    }
    jo_printf(1,0,"SATURN INPUT CAPTURE DIAGNOSTIC");
    jo_printf(1,1,"RENDER %6u OBS %6u VBL %6u",renders,observations,jo_core_get_vblank_count());
    jo_printf(1,2,"DRAIN %2u QUEUE HI %2u LOST %6u",drained,(unsigned)capture_stats.high_water,(unsigned)capture_stats.rejected_full);
    jo_printf(1,3,"FAULT %u SOURCE REPORT AGE UNKNOWN",(unsigned)fault);
    jo_printf(1,4,"START TAP: MENU / RELEASE TO ARM");
    player_text(0); player_text(1);
    jo_printf(1,24,"CALIBRATION IS SESSION ONLY");
    jo_printf(1,25,"MENU DOWN: CAL A: PRESET B: GAME");
    jo_printf(1,26,"3D PAD: O ANALOG / + DIGITAL");
    input_result.magic = UINT32_C(0x50414431);
    input_result.observations = observations;
    input_result.fault = fault;
    input_result.lost = capture_stats.rejected_full;
    for (unsigned i = 0; i < HC_HUMANS; ++i) {
        const HcActions *a = &actions[i];
        input_result.ports[i] = (InputView){latest.pads[i].family, latest.pads[i].mode,
            players[i].awaiting_neutral, events[i], a->move_x, a->move_y, a->look_x, a->look_y};
    }
}
void jo_main(void) {
    unsigned i; HcInputProfile profile;
    jo_core_init(JO_COLOR_Black);
    for(i=0;i<HC_HUMANS;++i) {
        fault=hc_input_make_profile(HC_PRESET_3D_PRECISION,&profile);
        if(fault!=HC_OK) break;
        fault=hc_input_init(&players[i],(uint8_t)i,&profile);
        if(fault!=HC_OK) break;
        players[i].nominal_nights = 1;
    }
    if(fault==HC_OK) fault=hc_saturn_pad_capture_start();
    jo_core_add_callback(draw_frame); jo_core_run();
}

#ifndef HC_SATURN_GAME_INPUT_H
#define HC_SATURN_GAME_INPUT_H

#include "hc/input_calibration.h"
#include "hc/input_capture.h"
#include "hc/session.h"

enum { HC_GAME_MENU_EVENTS = HC_HUMANS * (HC_MENU_START + 1), HC_GAME_NO_PORT = UINT8_MAX };

typedef struct {
    HcInputState pads[HC_HUMANS];
    HcInputCalibration calibration[HC_HUMANS];
    HcCalibrationPolicy policy;
    uint64_t last_sequence;
    uint32_t last_buttons[HC_HUMANS];
    HcStatus fault, calibration_status;
    uint8_t initialized, calibration_port;
} HcGameInput;

typedef struct {
    HcSessionAction result;
    HcMenuAction action;
    uint8_t port;
} HcGameMenuEvent;

typedef struct {
    HcGameMenuEvent events[HC_GAME_MENU_EVENTS];
    size_t count;
} HcGameMenuBatch;

typedef struct {
    HcActions actors[HC_ACTORS];
    HcActions transitions[HC_HUMANS][HC_INPUT_QUEUE];
    uint8_t counts[HC_HUMANS], pause_port;
} HcGameTickInput;

/* The caller drains a loss-checked capture queue in order. A hard fault is sticky.
   The measurement policy is supplied by the caller and applies to both ports. */
HcStatus hc_game_input_init(HcGameInput *, const HcSession *, const HcCalibrationPolicy *);
HcStatus hc_game_input_observe(HcGameInput *, HcRuntime *, HcSession *, const HcCapturedPads *,
                               const HcUseIntent physical_intents[HC_HUMANS], HcGameMenuBatch *);
/* Consume each active human's ordered edges at a monotonically increasing
   input tick. The tick identifier is independent of the match-relative clock.
   Pause requests take effect at the end of the delivered simulation tick. */
HcStatus hc_game_input_tick(HcGameInput *, HcRuntime *, const HcSession *, uint64_t tick,
                            HcGameTickInput *);

#endif

#ifndef HC_DIAGNOSTIC_INPUT_BRIDGE_H
#define HC_DIAGNOSTIC_INPUT_BRIDGE_H
#include "hc/input_capture.h"
#include "hc/input_calibration.h"

/* Diagnostic input only; no simulation cadence, firing rate or physics authority.
   Drain each captured pair once, then consume every output transition in order.
   Caller must stop applying on capture loss/fault; source report age is unknown.
   Do not alias output/input/state. Use serialized master-thread calls only. */
typedef struct {
    HcActions actions[HC_HUMANS];
    HcActions transitions[HC_HUMANS][HC_INPUT_QUEUE];
    size_t transition_count[HC_HUMANS];
    int8_t pose_step[HC_HUMANS];
    uint8_t reset[HC_HUMANS];
    uint64_t sequence;
} HcDiagnosticInputFrame;
typedef struct {
    HcRuntime runtime;
    HcInputState players[HC_HUMANS];
    HcInputContext contexts[HC_HUMANS];
    HcInputCalibration calibrations[HC_HUMANS];
    HcStatus calibration_status[HC_HUMANS],fault;
    uint32_t ui_buttons[HC_HUMANS];
    HcCapturedPads latest;
    uint8_t initialized;
} HcDiagnosticInput;

/* Original profiles; no measured analog defaults. D-pad fallback works without
   calibration on regular/analog/digital reports in either physical port. */
HcStatus hc_diag_input_init(HcDiagnosticInput *);
/* Start tap: menu. Menu Left/Right: source pose; Up: source camera reset;
   Down: session calibration; A: next preset; B/Start: resume after neutral.
   Calibration A: confirm; B: cancel. Requests are one-observation pulses.
   Failure latches fault and zeroes output; reinitialize explicitly to retry. */
HcStatus hc_diag_input_apply(HcDiagnosticInput *,const HcCapturedPads *,HcDiagnosticInputFrame *);
const char *hc_diag_calibration_prompt(const HcDiagnosticInput *,unsigned port);
#endif

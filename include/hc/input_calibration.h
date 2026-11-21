#ifndef HC_INPUT_CALIBRATION_H
#define HC_INPUT_CALIBRATION_H
#include "hc/input.h"

typedef enum { HC_CAL_IDLE, HC_CAL_WAIT_NEUTRAL, HC_CAL_NEUTRAL, HC_CAL_STICK,
    HC_CAL_LEFT_TRIGGER, HC_CAL_RIGHT_TRIGGER, HC_CAL_WAIT_FINAL, HC_CAL_FINAL,
    HC_CAL_APPLIED, HC_CAL_CANCELLED, HC_CAL_FAILED } HcCalibrationPhase;
typedef enum { HC_CAL_NO_REASON, HC_CAL_NEED_NEUTRAL, HC_CAL_NEED_COVERAGE,
    HC_CAL_NEED_EXCURSION, HC_CAL_NOISY, HC_CAL_DEVICE_CHANGED, HC_CAL_CONTEXT_CHANGED,
    HC_CAL_SAMPLE_ORDER, HC_CAL_TIMEOUT, HC_CAL_BAD_SAMPLE, HC_CAL_RANGE_ERROR } HcCalibrationReason;
enum { HC_CAL_CONFIRM=1u, HC_CAL_CANCEL=2u };
/* Caller-selected measurement acceptance policy, never measured pad defaults or
   gameplay tuning. Every field must be supplied and retained with the result.
   Raw tolerances/spans use 0..255 units; deadzone margin uses 0..32767 units;
   trigger fractions use /256 of each independently observed usable excursion. */
typedef struct {
    uint16_t neutral_samples,extreme_samples,max_phase_samples;
    uint16_t max_neutral_span,neutral_margin_raw,extreme_tolerance_raw;
    uint16_t min_axis_excursion,min_trigger_excursion,deadzone_margin_q15;
    uint16_t trigger_release_q8,trigger_press_q8;
} HcCalibrationPolicy;
typedef struct { uint16_t count,min[4],max[4]; } HcCalibrationWindow;
typedef struct {
    HcCalibrationPolicy policy;
    HcCalibrationPhase phase;
    HcCalibrationReason reason;
    uint8_t initialized,physical_port,armed,returned;
    uint32_t phase_samples;
    uint64_t last_sequence,neutral_confirm_sequence,stick_confirm_sequence,
        trigger_confirm_sequence[2],apply_confirm_sequence,applied_sequence;
    HcCalibrationWindow neutral,final;
    uint16_t center[2],axis_min[2],axis_max[2],min_hits[2],max_hits[2];
    uint16_t trigger_max[2],trigger_hits[2];
    HcPadSample last_sample;
} HcInputCalibration;
/* Copy an APPLIED record with its profile before starting another attempt if a
   caller needs a retained measurement receipt. This module performs no storage. */

int hc_input_calibration_active(const HcInputCalibration *);
HcStatus hc_input_calibration_policy_valid(const HcCalibrationPolicy *);
/* Begin from menu/disabled context on a reported analog pad. A digital pad returns
   NOT_READY without mutation and remains usable. Beginning neutralizes gameplay
   and puts this player in DISABLED context; the caller must keep that context
   until completion/cancel, then return to its menu with neutral gating intact. */
HcStatus hc_input_calibration_begin(HcRuntime *,HcInputCalibration *,HcInputState *,const HcCalibrationPolicy *);
/* Process every ordered raw sample BEFORE passing it to hc_input_latch. Confirm
   and cancel are explicit UI gestures, never inferred from a stationary axis.
   Initial confirm arms neutral collection after button release. Stick/trigger
   confirmations require actual excursions and a fresh return to observed rest.
   Final confirm arms a separate neutral window; its last actual released sample
   is passed to hc_input_calibrate. No calibrated profile exists before that apply.
   Duplicate samples do nothing; gaps, regression, timeout or invalid reports fail
   closed. Mode/device/context changes cancel. Source age remains adapter evidence;
   a distinct capture sequence does not prove a fresh hardware completion. */
HcStatus hc_input_calibration_step(HcRuntime *,HcInputCalibration *,HcInputState *,
    const HcPadSample *,HcInputContext,unsigned gestures);
HcStatus hc_input_calibration_cancel(HcRuntime *,HcInputCalibration *,HcInputState *);
#endif

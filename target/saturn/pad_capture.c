#include <jo/jo.h>
#include "pad_capture.h"

static HcInputCapture capture;
static uint64_t sequence;
static int callback_id;
static HcStatus producer_status;
static HcSaturnPadSink sink;

static uintptr_t enter(void *unused) {
    (void)unused; return __jo_core_disable_interrupts();
}
static void leave(void *unused,uintptr_t saved) {
    (void)unused; __jo_core_restore_interrupts((unsigned int)saved);
}
static void sample_pair(void) {
    HcCapturedPads frame; unsigned i; HcStatus status;
    /* The pinned engine copies its last completed peripheral report before this
       appended callback, then requests the next report after all callbacks.
       A capture sequence therefore timestamps observation, not fresh SMPC data.
       Both callbacks run on the master under the engine's existing interrupt
       handler. No replacement handler or slave/cache-sharing path is installed. */
    if(sequence==UINT64_MAX) { producer_status=HC_CAPACITY; return; }
    frame.sequence=++sequence; frame.engine_vblank=jo_core_get_vblank_count();
    frame.flags=HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    for(i=0;i<HC_HUMANS;++i) {
        int port=i==0?JO_INPUT_PORT1_FIRST_DEVICE:JO_INPUT_PORT2_FIRST_DEVICE;
        jo_gamepad_type type=jo_get_input_type(port);
        HcPadSample *out=&frame.pads[i];
        out->physical_port=(uint8_t)i; out->sequence=frame.sequence;
        /* A 3D pad in digital mode reports the standard protocol; that report
           cannot identify its physical casing versus a regular digital pad. */
        out->family=type==JoRegularGamepad?HC_PAD_REGULAR:type==JoNightsPad?HC_PAD_NIGHTS:
            type==JoNotConnectedGamepad?HC_PAD_ABSENT:HC_PAD_UNSUPPORTED;
        out->mode=type==JoNightsPad?HC_PAD_ANALOG:HC_PAD_DIGITAL;
        out->buttons=(out->family==HC_PAD_REGULAR || out->family==HC_PAD_NIGHTS)?
            ((uint16_t)~jo_inputs[port].data & HC_BUTTON_MASK):0;
        /* Digital reports have no axes. Zero is an absent channel, not calibration. */
        out->stick_x=out->mode==HC_PAD_ANALOG?jo_get_input_axis(port,JoAxis1):0;
        out->stick_y=out->mode==HC_PAD_ANALOG?jo_get_input_axis(port,JoAxis2):0;
        out->trigger_r=out->mode==HC_PAD_ANALOG?jo_get_input_axis(port,JoAxis3):0;
        out->trigger_l=out->mode==HC_PAD_ANALOG?jo_get_input_axis(port,JoAxis4):0;
    }
    status=sink ? sink(&frame) : hc_input_capture_publish(&capture,&frame);
    if(status!=HC_OK) producer_status=status;
}
HcStatus hc_saturn_pad_capture_start(void) {
    unsigned int saved; HcStatus status;
    saved=__jo_core_disable_interrupts();
    if(callback_id) { __jo_core_restore_interrupts(saved); return HC_NOT_READY; }
    status=hc_input_capture_init(&capture,(HcCaptureGuard){enter,leave,0});
    sequence=0; producer_status=HC_OK;
    if(status==HC_OK) {
        sink=NULL;
        callback_id=jo_core_add_vblank_callback(sample_pair);
        if(!callback_id) status=HC_CAPACITY;
    }
    __jo_core_restore_interrupts(saved); return status;
}
HcStatus hc_saturn_pad_capture_stop(void) {
    unsigned int saved=__jo_core_disable_interrupts();
    if(!callback_id) { __jo_core_restore_interrupts(saved); return HC_NOT_READY; }
    jo_core_remove_vblank_callback(callback_id); callback_id=0; sink=NULL;
    __jo_core_restore_interrupts(saved); return HC_OK;
}
HcStatus hc_saturn_pad_capture_take(HcCapturedPads *out) {
    return hc_input_capture_take(&capture,out);
}
HcStatus hc_saturn_pad_capture_status(HcCaptureStats *out,HcStatus *producer) {
    HcStatus status; unsigned int saved;
    if(!producer) return HC_INVALID_ARGUMENT;
    saved=__jo_core_disable_interrupts();
    status=hc_input_capture_stats(&capture,out);
    if(status==HC_OK) *producer=producer_status;
    __jo_core_restore_interrupts(saved); return status;
}
void hc_saturn_pad_capture_sink(HcSaturnPadSink next) {
    const unsigned int saved=__jo_core_disable_interrupts();
    sink=next;
    __jo_core_restore_interrupts(saved);
}

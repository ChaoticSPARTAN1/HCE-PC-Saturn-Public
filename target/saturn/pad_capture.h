#ifndef HC_SATURN_PAD_CAPTURE_H
#define HC_SATURN_PAD_CAPTURE_H
#include "hc/input_capture.h"
/* Call after platform initialization, from the master CPU before the game loop.
   Registration is a one-time engine allocation; capture/drain do not allocate. */
HcStatus hc_saturn_pad_capture_start(void);
HcStatus hc_saturn_pad_capture_stop(void);
HcStatus hc_saturn_pad_capture_take(HcCapturedPads *);
HcStatus hc_saturn_pad_capture_status(HcCaptureStats *,HcStatus *producer_status);
/* Select a sink for long synchronous I/O. It runs inside VBlank, must be
   bounded, and must copy each observation before returning. No queued ring
   observations are moved. The VBlank sequence is shared across both sinks. */
typedef HcStatus (*HcSaturnPadSink)(const HcCapturedPads *);
void hc_saturn_pad_capture_sink(HcSaturnPadSink);
#endif

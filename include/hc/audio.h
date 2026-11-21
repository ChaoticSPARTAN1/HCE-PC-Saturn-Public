#ifndef HC_AUDIO_H
#define HC_AUDIO_H
#include "hc/core.h"
#include "hc/render.h"
typedef struct { HcHandle bank, event; const HcView *listeners; size_t listener_count; HcBuffer stream; uint64_t tick; } HcAudioRequest;
/* Unimplemented operations leave all caller outputs and runtime state unchanged. */
HcStatus hc_audio_load_bank(HcRuntime *, const HcAudioRequest *);
HcStatus hc_audio_bind_events(HcRuntime *, const HcAudioRequest *);
HcStatus hc_audio_emit(HcRuntime *, const HcAudioRequest *);
HcStatus hc_audio_mix_listeners(HcRuntime *, const HcAudioRequest *);
HcStatus hc_audio_stream_refill(HcRuntime *, const HcAudioRequest *);
HcStatus hc_audio_pause(HcRuntime *, const HcAudioRequest *);
HcStatus hc_audio_resume(HcRuntime *, const HcAudioRequest *);
HcStatus hc_audio_stop(HcRuntime *, const HcAudioRequest *);
#endif

#ifndef HC_AUDIO_PCM_H
#define HC_AUDIO_PCM_H
#include "hc/core.h"

/* Immutable complete 16-bit big-endian samples. Stereo planes are left then
   right. This view does not allocate/upload RAM, mix, resample or play audio. */
typedef struct {
    const uint8_t *samples;
    uint32_t sample_rate, frames, channels;
} HcAudioPcmView;

/* Strict complete-clip admission; longer originals require a separate qualified
   streaming path. Failure preserves output. Caller retains immutable bytes. */
HcStatus hc_audio_pcm_open(const void *,size_t,HcAudioPcmView *);
/* Validate the first 32 bytes and complete clip length for segmented storage.
   The returned metadata has no contiguous sample pointer. */
HcStatus hc_audio_pcm_header_open(const void *,size_t header_bytes,size_t complete_bytes,HcAudioPcmView *);
#endif

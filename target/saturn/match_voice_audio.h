#ifndef HC_SATURN_MATCH_VOICE_AUDIO_H
#define HC_SATURN_MATCH_VOICE_AUDIO_H

#include <jo/jo.h>
#include "hc/match_voice.h"
#include "disc_io.h"

enum {
    HC_RESIDENT_MATCH_VOICE_COUNT = 4,
    HC_MATCH_ANNOUNCER_COUNT = 37,
    HC_MATCH_ANNOUNCER_BLOCK_FRAMES = 2048,
    HC_MATCH_ANNOUNCER_BLOCK_BYTES = HC_MATCH_ANNOUNCER_BLOCK_FRAMES * 4,
    HC_MATCH_ANNOUNCER_RING_BLOCKS = 4,
    HC_MATCH_ANNOUNCER_RING_BYTES = HC_MATCH_ANNOUNCER_RING_BLOCKS * HC_MATCH_ANNOUNCER_BLOCK_BYTES,
    HC_MATCH_ANNOUNCER_MAX_BLOCKS = 32,
    HC_MATCH_ANNOUNCER_QUEUE = 8
};
typedef struct {
    uint32_t offset, crc_offset, index_crc;
    uint16_t frames;
    uint8_t cue;
} HcSaturnAnnouncerRow;
typedef struct {
    jo_sound clips[HC_RESIDENT_MATCH_VOICE_COUNT];
    jo_sound death_variants[HC_DEATH_VOICE_VARIANTS];
    uint32_t started[HC_RESIDENT_MATCH_VOICE_COUNT], last_tick[HC_RESIDENT_MATCH_VOICE_COUNT];
    uint32_t busy, unavailable;
    uint8_t ready, death_variant_count, announcer_count;
    HcSaturnAnnouncerRow announcer[HC_MATCH_ANNOUNCER_COUNT];
    HcBuffer stream_work;
    jo_sound stream;
    uint64_t stream_clock, stream_began;
    uint32_t stream_clock_scale, stream_checksums[HC_MATCH_ANNOUNCER_MAX_BLOCKS], stream_next_block;
    uint32_t stream_vblank_start, stream_vblank_limit;
    uint32_t stream_started, stream_finished, stream_refills, stream_failures, stream_preempted;
    uint32_t stream_last_service, stream_max_service_gap, stream_max_refill, stream_min_headroom;
    HcStatus stream_last_fault;
    uint16_t stream_previous_timer;
    uint8_t stream_queue[HC_MATCH_ANNOUNCER_QUEUE], stream_queue_prio[HC_MATCH_ANNOUNCER_QUEUE];
    uint8_t stream_count, stream_cue, stream_priority, stream_preempt;
    volatile uint8_t stream_active;
    int stream_callback;
} HcSaturnMatchVoice;

HcStatus hc_saturn_match_voice_open(HcSaturnMatchVoice *, unsigned map, HcBuffer);
HcStatus hc_saturn_match_voice_open_range(HcSaturnMatchVoice *, unsigned map, HcBuffer,
                                          uint32_t pcm_begin, uint32_t pcm_end);
HcStatus hc_saturn_match_voice_open_stream(HcSaturnMatchVoice *, unsigned map, HcBuffer,
                                           HcBuffer stream_work, uint32_t pcm_begin, uint32_t pcm_end);
void hc_saturn_match_voice_emit(void *, const HcMatchVoiceEvent *);
void hc_saturn_match_voice_service(HcSaturnMatchVoice *);
void hc_saturn_match_voice_stop(HcSaturnMatchVoice *);

#endif

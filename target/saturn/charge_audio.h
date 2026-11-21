#ifndef HC_SATURN_CHARGE_AUDIO_H
#define HC_SATURN_CHARGE_AUDIO_H
#include "game_sfx_player.h"

enum { HC_CHARGE_RING_FRAMES = 2048, HC_CHARGE_RING_BYTES = HC_CHARGE_RING_FRAMES*2,
       HC_CHARGE_RESIDENT_BYTES = HC_ACTORS*HC_CHARGE_RING_BYTES, HC_CHARGE_MAX_SECTORS = 65,
       HC_THERMAL_RING_BYTES = 2048, HC_PLASMA_AUDIO_CLIPS = 4 };
typedef struct {
    uint64_t began;
    uint32_t next_half, stop_field, fade_fields;
    uint8_t active, fading, volume, clip;
    jo_sound ring;
} HcSaturnChargeVoice;
typedef struct {
    void *storage[HC_PLASMA_AUDIO_CLIPS][HC_CHARGE_MAX_SECTORS];
    HcAudioPcmView clips[HC_PLASMA_AUDIO_CLIPS];
    HcSaturnChargeVoice voices[HC_ACTORS];
    HcSaturnChargeVoice thermal[HC_ACTORS];
    HcSaturnWeaponAudio *weapons;
    uint64_t clock_q32;
    uint32_t samples_per_frc_q32, started, stopped, refills, underruns, loop_refills;
    uint32_t low_cache_bytes;
    uint32_t thermal_started[HC_ACTORS][2], thermal_finished, thermal_replaced;
    uint16_t previous_frc;
    int callback;
    HcStatus fault;
} HcSaturnChargeAudio;

HcStatus hc_saturn_charge_audio_open(HcSaturnChargeAudio *, const HcSaturnSfxPlayer *,
                                     HcSaturnWeaponAudio *, uint32_t pcm_begin, HcBuffer low_cache);
HcStatus hc_saturn_charge_audio_update(HcSaturnChargeAudio *, const HcMatch *, bool playing);
HcStatus hc_saturn_charge_audio_events(HcSaturnChargeAudio *, const HcMatchEvents *);
void hc_saturn_charge_audio_close(HcSaturnChargeAudio *);
#endif

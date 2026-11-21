#include "charge_audio.h"
#include "hc/map_bank.h"
#include <string.h>

static HcSaturnChargeAudio *serviced;
static const uint8_t channels[HC_ACTORS] = {8,13,6,7};
static const uint8_t thermal_channels[HC_ACTORS] = {5,4,3,2};
enum { CHARGE_INTRO, CHARGE_LOOP, OVERHEAT_EXIT, OVERHEAT_RECOIL };
_Static_assert(HC_SATURN_THERMAL_PCM_BEGIN + HC_ACTORS*HC_THERMAL_RING_BYTES == HC_SATURN_PCM_END,
               "Thermal streams occupy the sound RAM above menu cues");

static uint16_t timer(void)
{
    unsigned high, low;
    do {
        high = jo_time_peek_byte(RegisterHighFRC);
        low = jo_time_peek_byte(RegisterLowFRC);
    } while (high != jo_time_peek_byte(RegisterHighFRC));
    return (uint16_t)(high<<8 | low);
}

static uint64_t sample_clock(const HcSaturnChargeAudio *audio)
{
    return audio->clock_q32 + (uint64_t)(uint16_t)(timer()-audio->previous_frc)*audio->samples_per_frc_q32;
}

static void reserve_voice(HcSaturnChargeAudio *audio, unsigned channel, bool reserve)
{
    if (channel >= HC_SATURN_WEAPON_CHANNELS) return;
    unsigned mask = 1u << channel;
    if (reserve) {
        unsigned group = audio->weapons->voice_group[channel];
        for (unsigned i = 0; i < HC_SATURN_WEAPON_CHANNELS; ++i)
            if (group & (1u<<i)) jo_audio_stop_channel((unsigned char)(HC_SATURN_WEAPON_CHANNEL+i));
        for (unsigned i = 0; i < HC_SATURN_WEAPON_CHANNELS; ++i)
            audio->weapons->voice_group[i] &= (uint8_t)~group;
        audio->weapons->protected_channels |= mask;
    }
    else audio->weapons->protected_channels &= (uint8_t)~mask;
}

static void stop_voice(HcSaturnChargeAudio *audio, HcSaturnChargeVoice *voice, unsigned channel)
{
    if (!voice->active) return;
    jo_audio_stop_channel((unsigned char)channel);
    reserve_voice(audio,channel,false);
    voice->active = 0;
    voice->fading = 0;
    voice->volume = 0;
    if (voice->clip == CHARGE_INTRO) ++audio->stopped;
}

static void fill_half(HcSaturnChargeAudio *audio, const HcSaturnChargeVoice *voice,
                      unsigned half, uint32_t sample)
{
    const HcAudioPcmView *intro = &audio->clips[CHARGE_INTRO];
    unsigned remaining = voice->ring.data_length/4;
    volatile uint16_t *dest = (volatile uint16_t *)(JO_SOUND_RAM +
        voice->ring.resident-1 + half*voice->ring.data_length/2);
    if (voice->clip == CHARGE_INTRO && sample >= intro->frames) ++audio->loop_refills;
    while (remaining) {
        unsigned slot = voice->clip;
        unsigned offset = sample;
        if (slot == CHARGE_INTRO && sample >= intro->frames) {
            slot = CHARGE_LOOP;
            offset = (sample-intro->frames)%audio->clips[slot].frames;
        }
        const HcAudioPcmView *clip = &audio->clips[slot];
        if (offset >= clip->frames) {
            while (remaining--) *dest++ = 0;
            return;
        }
        unsigned count = clip->frames-offset;
        if (count > remaining) count = remaining;
        unsigned byte = 32+2*offset;
        unsigned sector = byte/HC_GAME_SFX_SECTOR, within = byte%HC_GAME_SFX_SECTOR;
        unsigned available = (HC_GAME_SFX_SECTOR-within)/2;
        if (count > available) count = available;
        const uint16_t *source = (const uint16_t *)((const uint8_t *)audio->storage[slot][sector]+within);
        for (unsigned i = 0; i < count; ++i) *dest++ = source[i];
        sample += count;
        remaining -= count;
    }
}

static void start_voice(HcSaturnChargeAudio *audio, HcSaturnChargeVoice *voice, unsigned channel,
                        unsigned clip, unsigned volume)
{
    stop_voice(audio,voice,channel);
    reserve_voice(audio,channel,true);
    voice->clip = (uint8_t)clip;
    voice->ring.volume = voice->volume = (unsigned char)volume;
    fill_half(audio,voice,0,0);
    fill_half(audio,voice,1,voice->ring.data_length/4);
    jo_audio_play_sound_loop_on_channel(&voice->ring,(unsigned char)channel);
    voice->began = sample_clock(audio);
    voice->next_half = 1;
    voice->active = 1;
}

static bool service_voice(HcSaturnChargeAudio *audio, HcSaturnChargeVoice *voice, unsigned channel)
{
    if (!voice->active) return true;
    uint32_t played = (uint32_t)((sample_clock(audio)-voice->began)>>32);
    if (voice->clip != CHARGE_INTRO && played >= audio->clips[voice->clip].frames+32) {
        stop_voice(audio,voice,channel);
        ++audio->thermal_finished;
        return true;
    }
    const unsigned half_frames = voice->ring.data_length/4;
    uint32_t half = played/half_frames;
    if (half > voice->next_half) return false;
    /* Reuse a half after playback crosses its boundary with a timing guard. */
    if (half == voice->next_half && played%half_frames >= 32) {
        if (played%half_frames > half_frames-32) return false;
        fill_half(audio,voice,(half-1)%2,(half+1)*half_frames);
        ++voice->next_half;
        if (voice->clip == CHARGE_INTRO) ++audio->refills;
    }
    if (voice->clip != CHARGE_INTRO) return true;
    unsigned volume = voice->volume;
    if (voice->fading) {
        uint32_t remaining = voice->stop_field-jo_core_get_vblank_count();
        if ((int32_t)remaining <= 0) { stop_voice(audio,voice,channel); return true; }
        volume = volume*remaining/voice->fade_fields;
    }
    jo_audio_set_channel_volume((unsigned char)channel,(unsigned char)volume);
    return true;
}

static void service(void)
{
    HcSaturnChargeAudio *audio = serviced;
    if (!audio || audio->fault != HC_OK) return;
    uint16_t now = timer();
    audio->clock_q32 += (uint64_t)(uint16_t)(now-audio->previous_frc)*audio->samples_per_frc_q32;
    audio->previous_frc = now;
    for (unsigned actor = 0; actor < HC_ACTORS; ++actor) {
        if (service_voice(audio,&audio->voices[actor],channels[actor]) &&
            service_voice(audio,&audio->thermal[actor],thermal_channels[actor])) continue;
        ++audio->underruns;
        audio->fault = HC_CAPACITY;
        for (unsigned i = 0; i < HC_ACTORS; ++i) {
            stop_voice(audio,&audio->voices[i],channels[i]);
            stop_voice(audio,&audio->thermal[i],thermal_channels[i]);
        }
        return;
    }
}

static HcStatus load_clip(HcSaturnChargeAudio *audio, unsigned slot, const HcSaturnSfxPlayer *source,
                           const HcGameSfxBinding *binding, HcBuffer *cache)
{
    unsigned sectors = (binding->bytes+HC_GAME_SFX_SECTOR-1)/HC_GAME_SFX_SECTOR;
    if (sectors > HC_CHARGE_MAX_SECTORS) return HC_CAPACITY;
    uint32_t crc = UINT32_MAX;
    for (unsigned i = 0; i < sectors; ++i) {
        uint8_t *data;
        if (cache->capacity-cache->used >= HC_GAME_SFX_SECTOR) {
            data = (uint8_t *)cache->data+cache->used;
            cache->used += HC_GAME_SFX_SECTOR;
        } else {
            data = jo_malloc(HC_GAME_SFX_SECTOR);
            if (!data || (uintptr_t)data < JO_WORK_RAM_HIGH) {
                if (data) jo_free(data);
                return HC_CAPACITY;
            }
        }
        audio->storage[slot][i] = data;
        HcStatus status = source->read(source->context,binding->offset/HC_GAME_SFX_SECTOR+i,1,data);
        if (status != HC_OK) return status;
        unsigned bytes = binding->bytes-i*HC_GAME_SFX_SECTOR;
        if (bytes > HC_GAME_SFX_SECTOR) bytes = HC_GAME_SFX_SECTOR;
        crc = hc_map_crc32_update(crc,data,bytes);
        for (unsigned j = bytes; j < HC_GAME_SFX_SECTOR; ++j)
            if (data[j]) return HC_INTEGRITY;
    }
    if (~crc != binding->crc32) return HC_INTEGRITY;
    HcStatus status = hc_audio_pcm_header_open(audio->storage[slot][0],HC_GAME_SFX_SECTOR,binding->bytes,&audio->clips[slot]);
    if (status == HC_OK && (audio->clips[slot].channels != 1 || audio->clips[slot].sample_rate != 22050))
        status = HC_UNSUPPORTED_VERSION;
    return status;
}

HcStatus hc_saturn_charge_audio_open(HcSaturnChargeAudio *audio, const HcSaturnSfxPlayer *source,
                                     HcSaturnWeaponAudio *weapons, uint32_t pcm_begin, HcBuffer low_cache)
{
    uintptr_t cache_base = (uintptr_t)low_cache.data;
    if (!audio || audio->callback || serviced || !source || !source->map || !source->read ||
        !weapons || !weapons->ready || (pcm_begin&31u) ||
        pcm_begin < HC_SATURN_GAME_PCM_BEGIN+weapons->resident_bytes ||
        pcm_begin+HC_CHARGE_RESIDENT_BYTES > HC_SATURN_PORTAL_PCM_BEGIN || low_cache.used ||
        (low_cache.capacity && (cache_base < JO_WORK_RAM_LOW || cache_base > JO_WORK_RAM_LOW+0x100000u ||
         (cache_base&3u) || low_cache.capacity > JO_WORK_RAM_LOW+0x100000u-cache_base))) return HC_INVALID_ARGUMENT;
    memset(audio,0,sizeof(*audio));
    audio->weapons = weapons;
    if ((jo_time_peek_byte(RegisterTCR)&3u) != JO_TIME_CKS_32_MODE) return HC_UNSUPPORTED_VERSION;
    const HcGameSfxEvent events[] = {HC_SFX_CHARGE_START,HC_SFX_CHARGE_LOOP,HC_SFX_OVERHEAT_EXIT,HC_SFX_OVERHEAT_RECOIL};
    HcGameSfxBinding bindings[HC_PLASMA_AUDIO_CLIPS] = {0};
    for (unsigned i = 0; i < HC_PLASMA_AUDIO_CLIPS; ++i) {
        uint32_t first, count;
        HcStatus status = hc_game_sfx_range(source->map,HC_PLASMA_PISTOL,events[i],&first,&count);
        if (status != HC_OK) return status;
        if (!count) {
            if (i < OVERHEAT_EXIT) return HC_MISSING_SOURCE;
            continue;
        }
        status = hc_game_sfx_binding_at(source->map,first,&bindings[i]);
        if (status != HC_OK) return status;
    }
    if (!!bindings[OVERHEAT_EXIT].bytes != !!bindings[OVERHEAT_RECOIL].bytes) return HC_INTEGRITY;
    HcStatus status = HC_OK;
    for (unsigned i = 0; status == HC_OK && i < HC_PLASMA_AUDIO_CLIPS; ++i)
        if (bindings[i].bytes) status = load_clip(audio,i,source,&bindings[i],&low_cache);
    if (status != HC_OK) { hc_saturn_charge_audio_close(audio); return status; }
    /* Use the pinned timing conversion for the selected video and CPU clock. */
    bool pal = (*(volatile uint16_t *)0x25f80004 & 1) != 0;
    bool fast = jo_time_peek_int(RegisterSysClock) != 0;
    double period = pal ? (fast ? 0.035164835 : 0.037470726) : (fast ? 0.03492059 : 0.037210548);
    audio->samples_per_frc_q32 = (uint32_t)(period*32*22050.0*4294967296.0/1000000.0+0.5);
    audio->low_cache_bytes = low_cache.used;
    for (unsigned actor = 0; actor < HC_ACTORS; ++actor) {
        audio->voices[actor].ring = (jo_sound){.resident=pcm_begin+actor*HC_CHARGE_RING_BYTES+1,
            .data_length=HC_CHARGE_RING_BYTES,.sample_rate=22050,.mode=JoSoundMono16Bit};
        audio->thermal[actor].ring = (jo_sound){.resident=HC_SATURN_THERMAL_PCM_BEGIN+actor*HC_THERMAL_RING_BYTES+1,
            .data_length=HC_THERMAL_RING_BYTES,.sample_rate=22050,.mode=JoSoundMono16Bit};
    }
    audio->previous_frc = timer();
    serviced = audio;
    audio->callback = jo_core_add_vblank_callback(service);
    if (!audio->callback) { serviced = NULL; hc_saturn_charge_audio_close(audio); return HC_CAPACITY; }
    return HC_OK;
}

HcStatus hc_saturn_charge_audio_update(HcSaturnChargeAudio *audio, const HcMatch *match, bool playing)
{
    if (!audio || !match || !audio->callback) return HC_INVALID_ARGUMENT;
    if (audio->fault != HC_OK) return audio->fault;
    unsigned sr = __jo_core_disable_interrupts();
    for (unsigned actor = 0; actor < HC_ACTORS; ++actor) {
        HcSaturnChargeVoice *v = &audio->voices[actor];
        const HcMatchActor *a = &match->actors[actor];
        const HcMatchWeapon *w = &a->weapons[a->active_weapon];
        unsigned charge = playing && a->alive && w->id == HC_PLASMA_PISTOL ? w->charge_ticks : 0;
        if (charge > 1) {
            if (!v->active || v->fading) {
                start_voice(audio,v,channels[actor],CHARGE_INTRO,0);
                ++audio->started;
            }
            unsigned ticks = match->config.rules->plasma_trigger->charge_ticks;
            unsigned gain = charge-1 > ticks ? ticks : charge-1;
            v->volume = (unsigned char)((JO_MAX_AUDIO_VOLUME-32)*gain/ticks);
        } else if (v->active && !v->fading) {
            unsigned ticks = match->config.rules->plasma_trigger->charge_fade_ticks;
            v->fade_fields = (ticks*jo_core_get_refresh_rate()+match->config.rules->tick_hz-1)/match->config.rules->tick_hz;
            if (!v->fade_fields) stop_voice(audio,v,channels[actor]);
            else { v->fading = 1; v->stop_field = jo_core_get_vblank_count()+v->fade_fields; }
        }
    }
    __jo_core_restore_interrupts(sr);
    return audio->fault;
}

HcStatus hc_saturn_charge_audio_events(HcSaturnChargeAudio *audio, const HcMatchEvents *events)
{
    if (!audio || !events || events->count > events->capacity || (events->count && !events->items))
        return HC_INVALID_ARGUMENT;
    if (!audio->clips[OVERHEAT_EXIT].frames) return HC_OK;
    if (audio->fault != HC_OK) return audio->fault;
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->weapon != HC_PLASMA_PISTOL || !event->weapon_presented) continue;
        unsigned clip;
        if (event->kind == HC_MATCH_WEAPON_RECOVERED) clip = OVERHEAT_EXIT;
        else if (event->kind == HC_MATCH_WEAPON_OVERHEATED && event->effect_variant == 1) clip = OVERHEAT_RECOIL;
        else continue;
        unsigned actor = event->actor;
        if (actor >= HC_ACTORS) return HC_INTEGRITY;
        unsigned sr = __jo_core_disable_interrupts();
        unsigned slot = 0;
        while (slot < HC_ACTORS && audio->thermal[slot].active) ++slot;
        if (slot == HC_ACTORS) {
            slot = 0;
            for (unsigned j = 1; j < HC_ACTORS; ++j)
                if (audio->thermal[j].began < audio->thermal[slot].began) slot = j;
            ++audio->thermal_replaced;
        }
        start_voice(audio,&audio->thermal[slot],thermal_channels[slot],clip,JO_MAX_AUDIO_VOLUME-32);
        ++audio->thermal_started[actor][clip-OVERHEAT_EXIT];
        __jo_core_restore_interrupts(sr);
    }
    return HC_OK;
}

void hc_saturn_charge_audio_close(HcSaturnChargeAudio *audio)
{
    if (!audio) return;
    unsigned sr = __jo_core_disable_interrupts();
    if (audio->callback) jo_core_remove_vblank_callback(audio->callback);
    if (serviced == audio) serviced = NULL;
    for (unsigned actor = 0; actor < HC_ACTORS; ++actor) {
        stop_voice(audio,&audio->voices[actor],channels[actor]);
        stop_voice(audio,&audio->thermal[actor],thermal_channels[actor]);
    }
    for (unsigned i = 0; i < HC_PLASMA_AUDIO_CLIPS; ++i)
        for (unsigned j = 0; j < HC_CHARGE_MAX_SECTORS; ++j)
            if ((uintptr_t)audio->storage[i][j] >= JO_WORK_RAM_HIGH) jo_free(audio->storage[i][j]);
    memset(audio,0,sizeof(*audio));
    __jo_core_restore_interrupts(sr);
}

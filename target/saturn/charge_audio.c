#include "charge_audio.h"
#include "hc/map_bank.h"
#include <string.h>

static HcSaturnChargeAudio *serviced;
/* Keep Ch 7 (vehicle loop), Ch 8 (announcer), Ch 12 (death/portal), and Ch 13
   (shield loop/respawn) completely isolated from plasma charge & thermal cues.
   Channels 0..6 reserve automatically via weapons->protected_channels. */
static const uint8_t channels[HC_ACTORS] = {6,5,4,3};
static const uint8_t thermal_channels[HC_ACTORS] = {2,1,0,11};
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
    voice->looping = 0;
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
        unsigned byte = audio->pcm_offset+2u*offset;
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
    voice->looping = 0;
    voice->volume = (unsigned char)volume;
    if (audio->direct_scsp) {
        jo_sound play = audio->direct[clip];
        play.volume = (unsigned char)volume;
        jo_audio_play_sound_on_channel(&play,(unsigned char)channel);
    } else {
        voice->ring.volume = (unsigned char)volume;
        fill_half(audio,voice,0,0);
        fill_half(audio,voice,1,voice->ring.data_length/4);
        jo_audio_play_sound_loop_on_channel(&voice->ring,(unsigned char)channel);
    }
    voice->began = sample_clock(audio);
    voice->next_half = 1;
    voice->active = 1;
}

static bool service_voice(HcSaturnChargeAudio *audio, HcSaturnChargeVoice *voice, unsigned channel)
{
    if (!voice->active) return true;
    uint32_t played = (uint32_t)((sample_clock(audio)-voice->began)>>32);
    if (voice->clip != CHARGE_INTRO) {
        if (played >= audio->clips[voice->clip].frames+32u ||
            (audio->direct_scsp && !jo_audio_is_channel_playing((unsigned char)channel))) {
            stop_voice(audio,voice,channel);
            ++audio->thermal_finished;
            return true;
        }
        if (audio->direct_scsp) return true;
    }
    if (audio->direct_scsp) {
        unsigned volume = voice->volume;
        if (voice->fading) {
            uint32_t remaining = voice->stop_field-jo_core_get_vblank_count();
            if ((int32_t)remaining <= 0) { stop_voice(audio,voice,channel); return true; }
            volume = volume*remaining/voice->fade_fields;
        }
        if (!voice->looping) {
            uint32_t lead = audio->sample_rate / 120u;
            if (played + lead >= audio->clips[CHARGE_INTRO].frames ||
                !jo_audio_is_channel_playing((unsigned char)channel)) {
                if (jo_audio_is_channel_playing((unsigned char)channel))
                    jo_audio_stop_channel((unsigned char)channel);
                jo_sound loop = audio->direct[CHARGE_LOOP];
                loop.volume = (unsigned char)volume;
                jo_audio_play_sound_loop_on_channel(&loop,(unsigned char)channel);
                voice->looping = 1;
                voice->next_half = played / 1024u + 1u;
                ++audio->refills;
                ++audio->loop_refills;
                return true;
            }
        } else {
            uint32_t window = played / 1024u;
            if (window >= voice->next_half) {
                voice->next_half = window + 1u;
                ++audio->refills;
                ++audio->loop_refills;
            }
        }
        jo_audio_set_channel_volume((unsigned char)channel,(unsigned char)volume);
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
        if (!service_voice(audio,&audio->voices[actor],channels[actor])) {
            ++audio->underruns;
            stop_voice(audio,&audio->voices[actor],channels[actor]);
        }
        if (!service_voice(audio,&audio->thermal[actor],thermal_channels[actor])) {
            ++audio->underruns;
            stop_voice(audio,&audio->thermal[actor],thermal_channels[actor]);
        }
    }
}

static void free_clip_storage(HcSaturnChargeAudio *audio)
{
    for (unsigned i = 0; i < HC_PLASMA_AUDIO_CLIPS; ++i) {
        for (unsigned j = 0; j < HC_CHARGE_MAX_SECTORS; ++j) {
            const uintptr_t base = (uintptr_t)audio->storage[i][j];
            if (base >= JO_WORK_RAM_HIGH && base < JO_WORK_RAM_HIGH+0x100000u) jo_free(audio->storage[i][j]);
            audio->storage[i][j] = NULL;
        }
        audio->clips[i] = (HcAudioPcmView){0};
    }
}

static uint8_t *alloc_sector(HcBuffer *low_cache, HcBuffer *cartridge)
{
    HcBuffer *cache = cartridge->capacity-cartridge->used >= HC_GAME_SFX_SECTOR ? cartridge : low_cache;
    if (cache->capacity-cache->used >= HC_GAME_SFX_SECTOR) {
        uint8_t *data = (uint8_t *)cache->data+cache->used;
        cache->used += HC_GAME_SFX_SECTOR;
        return data;
    }
    uint8_t *data = jo_malloc(HC_GAME_SFX_SECTOR);
    if (!data || (uintptr_t)data < JO_WORK_RAM_HIGH ||
        (uintptr_t)data > JO_WORK_RAM_HIGH+0x100000u-HC_GAME_SFX_SECTOR) {
        if (data) jo_free(data);
        return NULL;
    }
    return data;
}

static void write_scsp_words(volatile uint16_t *dest, const uint8_t *be16, uint32_t frames)
{
    for (uint32_t i = 0; i < frames; ++i)
        dest[i] = (uint16_t)((uint16_t)be16[i*2u]<<8 | be16[i*2u+1u]);
}

static uint32_t clip_aligned_bytes(const HcGameSfxBinding *binding, bool half_rate)
{
    uint32_t pcm = binding->bytes - 32u;
    if (half_rate) pcm = hc_game_sfx_half_rate_frames(pcm / 2u) * 2u;
    return (pcm + 31u) & ~UINT32_C(31);
}

/* Pick the least reduction of sample precision that fits the actual slice.
   The four clips retain their source timing and the same half-rate filter. */
static unsigned charge_precision(const uint32_t wide[4], const uint32_t narrow[4],
                                 uint32_t available)
{
    unsigned choice=16u;
    uint32_t best=0;
    for (unsigned mask=0;mask<16u;++mask) {
        uint32_t bytes=0;
        for (unsigned i=0;i<4u;++i)
            bytes += mask & (1u<<i) ? narrow[i] : wide[i];
        if (bytes<=available && (choice==16u || bytes>best)) {
            best=bytes;
            choice=mask;
        }
    }
    return choice;
}

static HcStatus upload_direct_clip(HcSaturnChargeAudio *audio, unsigned slot, const HcSaturnSfxPlayer *source,
                                   const HcGameSfxBinding *binding, uint32_t destination, uint32_t capacity,
                                   bool half_rate, uint32_t *used_bytes)
{
    uint32_t sector_words[HC_GAME_SFX_SECTOR / 4u];
    uint8_t *sector_buf = source->scratch && !((uintptr_t)source->scratch & 3u) &&
        source->scratch_bytes >= HC_GAME_SFX_SECTOR ? source->scratch : (uint8_t *)sector_words;
    uint8_t filtered[HC_GAME_SFX_SECTOR];
    unsigned sectors = (binding->bytes + HC_GAME_SFX_SECTOR - 1u) / HC_GAME_SFX_SECTOR;
    uint32_t crc = UINT32_MAX;
    HcAudioPcmView view = {0};
    HcGameSfxHalfRate filter;
    volatile uint16_t *dest = (volatile uint16_t *)(JO_SOUND_RAM + destination);
    uint32_t out_frames = 0, out_bytes = 0, aligned = 0;
    for (unsigned s = 0; s < sectors; ++s) {
        unsigned bytes = binding->bytes - s * HC_GAME_SFX_SECTOR;
        if (bytes > HC_GAME_SFX_SECTOR) bytes = HC_GAME_SFX_SECTOR;
        HcStatus status = source->read(source->context, binding->offset / HC_GAME_SFX_SECTOR + s, 1u, sector_buf);
        if (status != HC_OK) return status;
        crc = hc_map_crc32_update(crc, sector_buf, bytes);
        for (unsigned j = bytes; j < HC_GAME_SFX_SECTOR; ++j)
            if (sector_buf[j]) return HC_INTEGRITY;
        unsigned start = 0;
        if (!s) {
            status = hc_audio_pcm_header_open(sector_buf, HC_GAME_SFX_SECTOR, binding->bytes, &view);
            if (status != HC_OK) return status;
            if (view.channels != 1 || view.sample_rate != 22050) return HC_UNSUPPORTED_VERSION;
            out_frames = half_rate ? hc_game_sfx_half_rate_frames(view.frames) : view.frames;
            out_bytes = out_frames * 2u;
            aligned = (out_bytes + 31u) & ~UINT32_C(31);
            if (aligned > capacity) return HC_CAPACITY;
            if (half_rate) {
                status = hc_game_sfx_half_rate_init(&filter, view.frames);
                if (status != HC_OK) return status;
            }
            start = 32u;
        }
        if (bytes > start) {
            unsigned pcm_in = bytes - start;
            if (pcm_in & 1u) return HC_INTEGRITY;
            if (half_rate) {
                uint32_t written = 0;
                status = hc_game_sfx_half_rate_step(&filter, sector_buf + start, pcm_in / 2u,
                                                    filtered, sizeof(filtered) / 2u, &written);
                if (status != HC_OK) return status;
                write_scsp_words(dest, filtered, written);
                dest += written;
            } else {
                write_scsp_words(dest, sector_buf + start, pcm_in / 2u);
                dest += pcm_in / 2u;
            }
        }
    }
    if (~crc != binding->crc32) return HC_INTEGRITY;
    if (half_rate) {
        uint32_t written = 0;
        HcStatus status = hc_game_sfx_half_rate_finish(&filter, filtered, sizeof(filtered) / 2u, &written);
        if (status != HC_OK) return status;
        write_scsp_words(dest, filtered, written);
    }
    view.sample_rate = half_rate ? 11025u : 22050u;
    view.frames = out_frames;
    view.samples = NULL;
    audio->clips[slot] = view;
    audio->direct[slot] = (jo_sound){.resident = destination + 1u, .data_length = out_bytes,
        .sample_rate = (unsigned short)view.sample_rate, .mode = JoSoundMono16Bit};
    *used_bytes = aligned;
    return HC_OK;
}

static HcStatus load_clip(HcSaturnChargeAudio *audio, unsigned slot, const HcSaturnSfxPlayer *source,
                           const HcGameSfxBinding *binding, HcBuffer *low_cache, HcBuffer *cartridge)
{
    unsigned sectors = (binding->bytes+HC_GAME_SFX_SECTOR-1)/HC_GAME_SFX_SECTOR;
    if (sectors > HC_CHARGE_MAX_SECTORS) return HC_CAPACITY;
    uint32_t crc = UINT32_MAX;
    for (unsigned i = 0; i < sectors; ++i) {
        uint8_t *data = alloc_sector(low_cache, cartridge);
        if (!data) return HC_CAPACITY;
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

static HcStatus append_packed_pcm(HcSaturnChargeAudio *audio, unsigned slot, uint32_t *out_pos,
                                  const uint8_t *pcm, uint32_t bytes, HcBuffer *low_cache, HcBuffer *cartridge)
{
    uint32_t copied = 0;
    while (copied < bytes) {
        uint32_t sec = (*out_pos) / HC_GAME_SFX_SECTOR;
        uint32_t within = (*out_pos) % HC_GAME_SFX_SECTOR;
        if (sec >= HC_CHARGE_MAX_SECTORS) return HC_CAPACITY;
        if (!audio->storage[slot][sec]) {
            uint8_t *page = alloc_sector(low_cache, cartridge);
            if (!page) return HC_CAPACITY;
            audio->storage[slot][sec] = page;
        }
        uint32_t chunk = HC_GAME_SFX_SECTOR - within;
        if (chunk > bytes - copied) chunk = bytes - copied;
        memcpy((uint8_t *)audio->storage[slot][sec] + within, pcm + copied, chunk);
        *out_pos += chunk;
        copied += chunk;
    }
    return HC_OK;
}

static HcStatus load_clip_half(HcSaturnChargeAudio *audio, unsigned slot, const HcSaturnSfxPlayer *source,
                               const HcGameSfxBinding *binding, HcBuffer *low_cache, HcBuffer *cartridge)
{
    uint32_t sector_words[HC_GAME_SFX_SECTOR / 4u];
    uint8_t *sector_buf = source->scratch && !((uintptr_t)source->scratch & 3u) &&
        source->scratch_bytes >= HC_GAME_SFX_SECTOR ? source->scratch : (uint8_t *)sector_words;
    uint8_t filtered[HC_GAME_SFX_SECTOR];
    unsigned sectors = (binding->bytes + HC_GAME_SFX_SECTOR - 1u) / HC_GAME_SFX_SECTOR;
    uint32_t crc = UINT32_MAX, out_pos = 0;
    HcAudioPcmView view = {0};
    HcGameSfxHalfRate filter;
    for (unsigned s = 0; s < sectors; ++s) {
        unsigned bytes = binding->bytes - s * HC_GAME_SFX_SECTOR;
        if (bytes > HC_GAME_SFX_SECTOR) bytes = HC_GAME_SFX_SECTOR;
        HcStatus status = source->read(source->context, binding->offset / HC_GAME_SFX_SECTOR + s, 1u, sector_buf);
        if (status != HC_OK) return status;
        crc = hc_map_crc32_update(crc, sector_buf, bytes);
        for (unsigned j = bytes; j < HC_GAME_SFX_SECTOR; ++j)
            if (sector_buf[j]) return HC_INTEGRITY;
        unsigned start = 0;
        if (!s) {
            status = hc_audio_pcm_header_open(sector_buf, HC_GAME_SFX_SECTOR, binding->bytes, &view);
            if (status != HC_OK) return status;
            if (view.channels != 1 || view.sample_rate != 22050) return HC_UNSUPPORTED_VERSION;
            status = hc_game_sfx_half_rate_init(&filter, view.frames);
            if (status != HC_OK) return status;
            start = 32u;
        }
        if (bytes > start) {
            unsigned pcm_in = bytes - start;
            uint32_t written = 0;
            if (pcm_in & 1u) return HC_INTEGRITY;
            status = hc_game_sfx_half_rate_step(&filter, sector_buf + start, pcm_in / 2u,
                                                filtered, sizeof(filtered) / 2u, &written);
            if (status == HC_OK && written)
                status = append_packed_pcm(audio, slot, &out_pos, filtered, written * 2u, low_cache, cartridge);
            if (status != HC_OK) return status;
        }
    }
    if (~crc != binding->crc32) return HC_INTEGRITY;
    {
        uint32_t written = 0;
        HcStatus status = hc_game_sfx_half_rate_finish(&filter, filtered, sizeof(filtered) / 2u, &written);
        if (status == HC_OK && written)
            status = append_packed_pcm(audio, slot, &out_pos, filtered, written * 2u, low_cache, cartridge);
        if (status != HC_OK) return status;
    }
    view.sample_rate = 11025u;
    view.frames = hc_game_sfx_half_rate_frames(view.frames);
    view.samples = NULL;
    audio->clips[slot] = view;
    return HC_OK;
}

HcStatus hc_saturn_charge_audio_open_range(HcSaturnChargeAudio *audio, const HcSaturnSfxPlayer *source,
                                           HcSaturnWeaponAudio *weapons, uint32_t pcm_begin,
                                           uint32_t resident_begin, uint32_t resident_end,
                                           HcBuffer low_cache, HcBuffer *cartridge)
{
    uintptr_t cache_base = (uintptr_t)low_cache.data;
    const uint32_t weapon_begin = weapons ? (weapons->pcm_begin ? weapons->pcm_begin : HC_SATURN_GAME_PCM_BEGIN) : 0u;
    const uint32_t weapon_end = weapons ? weapon_begin + weapons->resident_bytes : 0u;
    const bool has_resident_slice = resident_end > resident_begin;
    if (!audio || audio->callback || serviced || !source || !source->map || !source->read ||
        !weapons || !weapons->ready || (pcm_begin&31u) || low_cache.used ||
        (low_cache.capacity && (cache_base < JO_WORK_RAM_LOW || cache_base > JO_WORK_RAM_LOW+0x100000u ||
         (cache_base&3u) || low_cache.capacity > JO_WORK_RAM_LOW+0x100000u-cache_base))) return HC_INVALID_ARGUMENT;
    if (has_resident_slice) {
        if (resident_begin < HC_SATURN_GAME_PCM_BEGIN || resident_end > HC_SATURN_PCM_END ||
            ((resident_begin | resident_end) & 31u) ||
            (resident_begin < weapon_end && resident_end > weapon_begin)) return HC_INVALID_ARGUMENT;
    } else if (pcm_begin < weapon_end || pcm_begin+HC_CHARGE_RESIDENT_BYTES > HC_SATURN_PORTAL_PCM_BEGIN) {
        return HC_INVALID_ARGUMENT;
    }
    HcBuffer cart = {0};
    if (cartridge) {
        if (cartridge->data != (void *)JO_RAM_CARTRIDGE_ADDRESS ||
            cartridge->capacity > JO_RAM_CARTRIDGE_32MBITS_SIZE ||
            cartridge->used > cartridge->capacity) return HC_INVALID_ARGUMENT;
        size_t used = (cartridge->used+3u)&~(size_t)3u;
        if (used <= cartridge->capacity) cart = (HcBuffer){cartridge->data,cartridge->capacity,used};
    }
    size_t cart_start = cart.used;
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
    uint32_t direct_full = 0;
    uint32_t wide[HC_PLASMA_AUDIO_CLIPS]={0}, narrow[HC_PLASMA_AUDIO_CLIPS]={0};
    _Static_assert(HC_PLASMA_AUDIO_CLIPS==4, "charge layout");
    for (unsigned i = 0; i < HC_PLASMA_AUDIO_CLIPS; ++i) {
        if (!bindings[i].bytes) continue;
        direct_full += clip_aligned_bytes(&bindings[i], false);
        wide[i] = clip_aligned_bytes(&bindings[i], true);
        uint32_t frames = hc_game_sfx_half_rate_frames((bindings[i].bytes-32u)/2u);
        narrow[i] = (frames+31u)&~UINT32_C(31);
    }
    unsigned mask = has_resident_slice ? charge_precision(wide,narrow,resident_end-resident_begin) : 16u;
    if (has_resident_slice && mask==16u && resident_end<=HC_SATURN_PACKED_GAME_PCM_END)
        return HC_CAPACITY; /* The packed announcer owns the thermal ring range. */
    if (mask<16u) {
        bool half_rate = direct_full > resident_end - resident_begin;
        uint32_t cursor = resident_begin;
        for (unsigned i = 0; status == HC_OK && i < HC_PLASMA_AUDIO_CLIPS; ++i) {
            uint32_t used = 0;
            if (!bindings[i].bytes) continue;
            if (mask & (1u<<i)) {
                status = hc_saturn_upload_charge8(source,&bindings[i],cursor,narrow[i],&audio->direct[i]);
                if (status != HC_OK) break;
                audio->clips[i].channels = 1;
                audio->clips[i].sample_rate = 11025u;
                audio->clips[i].frames = hc_game_sfx_half_rate_frames((bindings[i].bytes-32u)/2u);
                used = narrow[i];
            } else {
                status = upload_direct_clip(audio, i, source, &bindings[i], cursor, resident_end - cursor, half_rate, &used);
            }
            cursor += used;
        }
        if (status != HC_OK) { hc_saturn_charge_audio_close(audio); return status; }
        audio->direct_scsp = 1;
        audio->sample_rate = half_rate ? 11025u : 22050u;
        audio->resident_bytes = cursor - resident_begin;
        audio->low_cache_bytes = 0;
    } else {
        if (pcm_begin < weapon_end || pcm_begin+HC_CHARGE_RESIDENT_BYTES > HC_SATURN_PCM_END)
            return HC_INVALID_ARGUMENT;
        audio->sample_rate = 22050u;
        audio->pcm_offset = 32u;
        for (unsigned i = 0; status == HC_OK && i < HC_PLASMA_AUDIO_CLIPS; ++i)
            if (bindings[i].bytes) status = load_clip(audio,i,source,&bindings[i],&low_cache,&cart);
        if (status == HC_CAPACITY) {
            free_clip_storage(audio);
            low_cache.used = 0;
            cart.used = cart_start;
            audio->sample_rate = 11025u;
            audio->pcm_offset = 0u;
            status = HC_OK;
            for (unsigned i = 0; status == HC_OK && i < HC_PLASMA_AUDIO_CLIPS; ++i)
                if (bindings[i].bytes) status = load_clip_half(audio,i,source,&bindings[i],&low_cache,&cart);
        }
        if (status != HC_OK) { hc_saturn_charge_audio_close(audio); return status; }
        audio->low_cache_bytes = low_cache.used;
        audio->resident_bytes = HC_CHARGE_RESIDENT_BYTES;
        for (unsigned actor = 0; actor < HC_ACTORS; ++actor) {
            audio->voices[actor].ring = (jo_sound){.resident=pcm_begin+actor*HC_CHARGE_RING_BYTES+1,
                .data_length=HC_CHARGE_RING_BYTES,.sample_rate=(unsigned short)audio->sample_rate,.mode=JoSoundMono16Bit};
            audio->thermal[actor].ring = (jo_sound){.resident=HC_SATURN_THERMAL_PCM_BEGIN+actor*HC_THERMAL_RING_BYTES+1,
                .data_length=HC_THERMAL_RING_BYTES,.sample_rate=(unsigned short)audio->sample_rate,.mode=JoSoundMono16Bit};
        }
    }
    /* Use the pinned timing conversion for the selected video and CPU clock. */
    bool pal = (*(volatile uint16_t *)0x25f80004 & 1) != 0;
    bool fast = jo_time_peek_int(RegisterSysClock) != 0;
    double period = pal ? (fast ? 0.035164835 : 0.037470726) : (fast ? 0.03492059 : 0.037210548);
    audio->samples_per_frc_q32 = (uint32_t)(period*32*(double)audio->sample_rate*4294967296.0/1000000.0+0.5);
    audio->previous_frc = timer();
    serviced = audio;
    audio->callback = jo_core_add_vblank_callback(service);
    if (!audio->callback) { serviced = NULL; hc_saturn_charge_audio_close(audio); return HC_CAPACITY; }
    if (cart.used != cart_start) cartridge->used = cart.used;
    return HC_OK;
}

HcStatus hc_saturn_charge_audio_open(HcSaturnChargeAudio *audio, const HcSaturnSfxPlayer *source,
                                     HcSaturnWeaponAudio *weapons, uint32_t pcm_begin,
                                     HcBuffer low_cache, HcBuffer *cartridge)
{
    return hc_saturn_charge_audio_open_range(audio,source,weapons,pcm_begin,0u,0u,low_cache,cartridge);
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
    free_clip_storage(audio);
    memset(audio,0,sizeof(*audio));
    __jo_core_restore_interrupts(sr);
}

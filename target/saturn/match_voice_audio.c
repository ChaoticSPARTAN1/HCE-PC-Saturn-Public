#include "match_voice_audio.h"
#include "hc/audio_pcm.h"
#include "sound_layout.h"
#include <string.h>

enum { ANNOUNCER_CHANNEL = 8, DEATH_CHANNEL = 12, RESPAWN_CHANNEL = 13,
       STREAM_GUARD_FRAMES = 64 };

static const uint8_t cue_ids[] = {
    HC_VOICE_SLAYER, HC_VOICE_RESPAWN_COUNTDOWN, HC_VOICE_RESPAWN, HC_VOICE_DEATH_QUIET
};
static const uint8_t channels[] = {
    ANNOUNCER_CHANNEL, RESPAWN_CHANNEL, RESPAWN_CHANNEL, DEATH_CHANNEL
};
static const uint8_t streamed_cues[HC_MATCH_ANNOUNCER_COUNT] = {
    HC_VOICE_GAME_OVER, HC_VOICE_BLUE_FLAG_TAKEN, HC_VOICE_BLUE_FLAG_RETURNED, HC_VOICE_BLUE_FLAG_CAPTURED,
    HC_VOICE_RED_FLAG_TAKEN, HC_VOICE_RED_FLAG_RETURNED, HC_VOICE_RED_FLAG_CAPTURED, HC_VOICE_DOUBLE_KILL,
    HC_VOICE_TRIPLE_KILL, HC_VOICE_KILLTACULAR, HC_VOICE_RUNNING_RIOT, HC_VOICE_KILLING_SPREE,
    HC_VOICE_SLAYER, HC_VOICE_CAPTURE_THE_FLAG
};
static HcSaturnMatchVoice *clock_owner;

_Static_assert(sizeof(cue_ids) == HC_RESIDENT_MATCH_VOICE_COUNT, "Voice bank layout differs");
_Static_assert(RESPAWN_CHANNEL < JO_SOUND_MAX_CHANNEL &&
               ANNOUNCER_CHANNEL == HC_SATURN_WEAPON_CHANNEL+HC_SATURN_WEAPON_CHANNELS &&
               DEATH_CHANNEL == HC_SATURN_GRENADE_CHANNEL+HC_SATURN_GRENADE_CHANNELS,
               "Match voice uses the remaining logical channels");

static uint32_t read_be32(const uint8_t *p)
{
    return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3];
}

static uint16_t stream_timer(void)
{
    uint8_t high, low;
    do {
        high = jo_time_peek_byte(RegisterHighFRC);
        low = jo_time_peek_byte(RegisterLowFRC);
    } while (high != jo_time_peek_byte(RegisterHighFRC));
    return (uint16_t)(high << 8 | low);
}

static uint64_t stream_now(void)
{
    unsigned int saved = __jo_core_disable_interrupts();
    uint64_t value = clock_owner->stream_clock +
        (uint64_t)(uint16_t)(stream_timer() - clock_owner->stream_previous_timer) * clock_owner->stream_clock_scale;
    __jo_core_restore_interrupts(saved);
    return value;
}

static void update_stream_clock(void)
{
    if (!clock_owner) return;
    uint16_t now = stream_timer();
    clock_owner->stream_clock +=
        (uint64_t)(uint16_t)(now - clock_owner->stream_previous_timer) * clock_owner->stream_clock_scale;
    clock_owner->stream_previous_timer = now;
}

static HcStatus load_stream_index(HcSaturnMatchVoice *audio, unsigned map, HcBuffer work)
{
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file,"MATCHANN.HVA");
    if (status != HC_OK) return status;
    const uint8_t *p = work.data;
    status = hc_saturn_disc_read(&file,0,HC_DISC_SECTOR_BYTES,&work);
    if (status == HC_OK && (memcmp(p,"HCVA",4) || read_be32(p+4) != 1 ||
        read_be32(p+8) != HC_MAPS || read_be32(p+12) != HC_MATCH_ANNOUNCER_COUNT))
        status = HC_INTEGRITY;
    if (status == HC_OK) status = hc_saturn_disc_read(&file,(map+1)*HC_DISC_SECTOR_BYTES,HC_DISC_SECTOR_BYTES,&work);
    for (unsigned i = 0; status == HC_OK && i < HC_MATCH_ANNOUNCER_COUNT; ++i) {
        uint32_t cue = read_be32(p), offset = read_be32(p+4), crc_at = read_be32(p+8);
        uint32_t frames = read_be32(p+12), crc = read_be32(p+16);
        p += 20;
        if (cue != streamed_cues[i] || !frames || frames > UINT16_MAX ||
            offset < (HC_MAPS+1)*HC_DISC_SECTOR_BYTES || offset % HC_DISC_SECTOR_BYTES ||
            crc_at > file.bytes || file.bytes-crc_at < HC_DISC_SECTOR_BYTES ||
            (uint64_t)offset + ((frames+HC_MATCH_ANNOUNCER_BLOCK_FRAMES-1)/HC_MATCH_ANNOUNCER_BLOCK_FRAMES)*
            HC_MATCH_ANNOUNCER_BLOCK_BYTES != crc_at)
            status = HC_INTEGRITY;
        else audio->announcer[i] = (HcSaturnAnnouncerRow){offset,crc_at,frames,crc,(uint8_t)cue};
    }
    hc_saturn_disc_close(&file);
    return status;
}

static HcStatus fill_stream_block(HcSaturnMatchVoice *audio, HcSaturnDiscFile *file, uint32_t block,
                                  bool playing)
{
    const HcSaturnAnnouncerRow *row = &audio->announcer[audio->stream_cue];
    HcBuffer work = audio->stream_work;
    if (block * HC_MATCH_ANNOUNCER_BLOCK_FRAMES >= row->frames)
        memset(work.data,0,HC_MATCH_ANNOUNCER_BLOCK_BYTES);
    else {
        HcStatus status = hc_saturn_disc_read(file,row->offset+block*HC_MATCH_ANNOUNCER_BLOCK_BYTES,
                                              HC_MATCH_ANNOUNCER_BLOCK_BYTES,&work);
        if (status != HC_OK) return status;
        if (hc_map_crc32(work.data,HC_MATCH_ANNOUNCER_BLOCK_BYTES) != audio->stream_checksums[block])
            return HC_INTEGRITY;
    }
    if (playing) {
        uint32_t upload_started = (uint32_t)((stream_now()-audio->stream_began) >> 32);
        if (upload_started + STREAM_GUARD_FRAMES >= block * HC_MATCH_ANNOUNCER_BLOCK_FRAMES)
            return HC_CAPACITY;
    }
    const unsigned lane_bytes = HC_MATCH_ANNOUNCER_BLOCK_BYTES / 2u;
    const unsigned offset = audio->stream.resident - 1u + (block % HC_MATCH_ANNOUNCER_RING_BLOCKS) * lane_bytes;
    for (unsigned channel = 0; channel < 2; ++channel) {
        jo_dma_copy((const uint8_t *)work.data + channel * lane_bytes,
                    (void *)(JO_SOUND_RAM + offset + channel * (HC_MATCH_ANNOUNCER_RING_BYTES / 2u)),
                    lane_bytes);
    }
    return HC_OK;
}

static HcStatus start_stream(HcSaturnMatchVoice *audio, uint8_t index)
{
    HcSaturnDiscFile file = {0};
    HcBuffer work = audio->stream_work;
    const HcSaturnAnnouncerRow *row = &audio->announcer[index];
    HcStatus status = hc_saturn_disc_open(&file,"MATCHANN.HVA");
    if (status == HC_OK) status = hc_saturn_disc_read(&file,row->crc_offset,HC_DISC_SECTOR_BYTES,&work);
    unsigned blocks = (row->frames+HC_MATCH_ANNOUNCER_BLOCK_FRAMES-1)/HC_MATCH_ANNOUNCER_BLOCK_FRAMES;
    if (status == HC_OK && hc_map_crc32(work.data,blocks*4u) != row->index_crc) status = HC_INTEGRITY;
    if (status == HC_OK) {
        const uint8_t *checksums = work.data;
        for (unsigned i = 0; i < blocks; ++i) audio->stream_checksums[i] = read_be32(checksums+i*4);
        audio->stream_cue = index;
        for (unsigned block = 0; status == HC_OK && block < HC_MATCH_ANNOUNCER_RING_BLOCKS; ++block)
            status = fill_stream_block(audio,&file,block,false);
    }
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    jo_audio_play_sound_loop_on_channel(&audio->stream,ANNOUNCER_CHANNEL);
    audio->stream_began = stream_now();
    audio->stream_next_block = HC_MATCH_ANNOUNCER_RING_BLOCKS;
    audio->stream_last_service = 0;
    audio->stream_active = 1;
    ++audio->stream_started;
    return HC_OK;
}

static HcStatus load_clips(HcSaturnMatchVoice *audio, HcSaturnDiscFile *file, unsigned map, HcBuffer work,
                           uint32_t sound_offset, uint32_t sound_end, unsigned first)
{
    uint32_t rows[HC_RESIDENT_MATCH_VOICE_COUNT][3];
    const uint8_t *header = work.data;
    HcStatus status = hc_saturn_disc_read(file,0,HC_DISC_SECTOR_BYTES,&work);

    if (status != HC_OK) return status;
    if (read_be32(header) != UINT32_C(0x48435631) || read_be32(header+4) != 1 ||
        read_be32(header+8) != HC_MAPS || read_be32(header+12) != HC_RESIDENT_MATCH_VOICE_COUNT)
        return HC_INTEGRITY;
    const uint8_t *map_rows = header+16+map*HC_RESIDENT_MATCH_VOICE_COUNT*12;
    for (unsigned i = 0; i < HC_RESIDENT_MATCH_VOICE_COUNT; ++i)
        for (unsigned column = 0; column < 3; ++column)
            rows[i][column] = read_be32(map_rows+i*12+column*4);

    for (unsigned i = first; i < HC_RESIDENT_MATCH_VOICE_COUNT; ++i) {
        const uint32_t offset = rows[i][0], length = rows[i][1];
        if (offset < HC_DISC_SECTOR_BYTES || offset % HC_DISC_SECTOR_BYTES || length < 32 ||
            length > work.capacity || length > 32u + 65535u * 4u)
            return HC_INTEGRITY;
        const uint32_t read_bytes = (length+HC_DISC_SECTOR_BYTES-1) & ~(HC_DISC_SECTOR_BYTES-1u);
        status = hc_saturn_disc_read(file,offset,read_bytes,&work);
        if (status != HC_OK) return status;
        if (hc_map_crc32(work.data,length) != rows[i][2]) return HC_INTEGRITY;
        HcAudioPcmView clip;
        status = hc_audio_pcm_open(work.data,length,&clip);
        if (status != HC_OK) return status;
        const uint32_t pcm_bytes = length-32;
        const uint32_t reserved = (pcm_bytes+31) & ~UINT32_C(31);
        const uint32_t dma_bytes = (pcm_bytes+3) & ~UINT32_C(3);
        if (dma_bytes+32 > read_bytes) return HC_INTEGRITY;
        if (reserved > sound_end-sound_offset)
            return HC_CAPACITY;
        jo_dma_copy(clip.samples,(void *)(JO_SOUND_RAM+sound_offset),dma_bytes);
        audio->clips[i] = (jo_sound){.resident = sound_offset+1, .data_length = pcm_bytes,
            .sample_rate = (unsigned short)clip.sample_rate, .volume = JO_MAX_AUDIO_VOLUME,
            .mode = clip.channels == 2 ? JoSoundStereo16Bit : JoSoundMono16Bit};
        sound_offset += reserved;
    }
    return HC_OK;
}

static HcStatus open_range(HcSaturnMatchVoice *audio, unsigned map, HcBuffer work,
                           uint32_t pcm_begin, uint32_t pcm_end, unsigned first)
{
    HcSaturnDiscFile file = {0};
    HcSaturnMatchVoice next = {0};
    if (!audio || audio->ready || map >= HC_MAPS || !work.data || ((uintptr_t)work.data & 31u) ||
        pcm_begin < HC_SATURN_PORTAL_PCM_BEGIN || pcm_end <= pcm_begin || pcm_end > HC_SATURN_PCM_END ||
        ((pcm_begin | pcm_end) & 31u))
        return HC_INVALID_ARGUMENT;
    for (unsigned i = 0; i < HC_RESIDENT_MATCH_VOICE_COUNT; ++i)
        if (jo_audio_is_channel_playing(channels[i])) return HC_NOT_READY;
    /* This resident range and channel 12 are shared with the portal-only probe. */
    HcStatus status = hc_saturn_disc_open(&file,"MATCHVOX.HCV");
    if (status == HC_OK) status = load_clips(&next,&file,map,work,pcm_begin,pcm_end,first);
    hc_saturn_disc_close(&file);
    if (status == HC_OK) {
        next.ready = 1;
        *audio = next;
    }
    return status;
}

HcStatus hc_saturn_match_voice_open_range(HcSaturnMatchVoice *audio, unsigned map, HcBuffer work,
                                          uint32_t pcm_begin, uint32_t pcm_end)
{
    return open_range(audio,map,work,pcm_begin,pcm_end,0);
}

HcStatus hc_saturn_match_voice_open(HcSaturnMatchVoice *audio, unsigned map, HcBuffer work)
{
    return hc_saturn_match_voice_open_range(audio,map,work,HC_SATURN_PORTAL_PCM_BEGIN,HC_SATURN_MENU_PCM_BEGIN);
}

HcStatus hc_saturn_match_voice_open_stream(HcSaturnMatchVoice *audio, unsigned map, HcBuffer work,
                                           HcBuffer stream_work, uint32_t pcm_begin, uint32_t pcm_end)
{
    if (!audio || clock_owner || pcm_end < pcm_begin || pcm_end-pcm_begin <= HC_MATCH_ANNOUNCER_RING_BYTES ||
        !stream_work.data || ((uintptr_t)stream_work.data & 31u) ||
        stream_work.capacity < HC_MATCH_ANNOUNCER_BLOCK_BYTES) return HC_INVALID_ARGUMENT;
    uint32_t stream_start = pcm_end - HC_MATCH_ANNOUNCER_RING_BYTES;
    HcStatus status = open_range(audio,map,work,pcm_begin,stream_start,1);
    if (status != HC_OK) return status;
    status = load_stream_index(audio,map,work);
    if (status != HC_OK) { hc_saturn_match_voice_stop(audio); return status; }
    bool pal = (*(volatile uint16_t *)0x25f80004 & 1) != 0;
    bool fast = jo_time_peek_int(RegisterSysClock) != 0;
    double period = pal ? (fast ? 0.035164835 : 0.037470726) : (fast ? 0.03492059 : 0.037210548);
    audio->stream_clock_scale = (uint32_t)(period*32*22050.0*4294967296.0/1000000.0+0.5);
    audio->stream_previous_timer = stream_timer();
    audio->stream_min_headroom = UINT32_MAX;
    audio->stream_work = stream_work;
    audio->stream = (jo_sound){.resident=stream_start+1, .data_length=HC_MATCH_ANNOUNCER_RING_BYTES,
        .sample_rate=22050, .volume=JO_MAX_AUDIO_VOLUME, .mode=JoSoundStereo16Bit};
    clock_owner = audio;
    audio->stream_callback = jo_core_add_vblank_callback(update_stream_clock);
    if (!audio->stream_callback) {
        hc_saturn_match_voice_stop(audio);
        return HC_CAPACITY;
    }
    return HC_OK;
}

void hc_saturn_match_voice_emit(void *context, const HcMatchVoiceEvent *event)
{
    HcSaturnMatchVoice *audio = context;
    if (!audio || !audio->ready) return;
    for (unsigned i = 0; i < HC_RESIDENT_MATCH_VOICE_COUNT; ++i) {
        if (cue_ids[i] != event->cue || !audio->clips[i].resident) continue;
        if (jo_audio_is_channel_playing(channels[i])) {
            ++audio->busy;
            return;
        }
        jo_audio_play_sound_on_channel(&audio->clips[i],channels[i]);
        audio->last_tick[i] = event->tick;
        ++audio->started[i];
        return;
    }
    if (audio->stream_callback) {
        for (uint8_t i = 0; i < HC_MATCH_ANNOUNCER_COUNT; ++i) {
            if (streamed_cues[i] != event->cue) continue;
            if (audio->stream_count == HC_MATCH_ANNOUNCER_QUEUE) ++audio->busy;
            else audio->stream_queue[audio->stream_count++] = i;
            return;
        }
    }
    ++audio->unavailable;
}

void hc_saturn_match_voice_service(HcSaturnMatchVoice *audio)
{
    if (!audio || !audio->stream_callback || !audio->ready) return;
    if (audio->stream_active) {
        const HcSaturnAnnouncerRow *row = &audio->announcer[audio->stream_cue];
        uint32_t played = (uint32_t)((stream_now() - audio->stream_began) >> 32);
        uint32_t gap = played - audio->stream_last_service;
        audio->stream_last_service = played;
        if (gap > audio->stream_max_service_gap) audio->stream_max_service_gap = gap;
        if (played >= row->frames + STREAM_GUARD_FRAMES) {
            jo_audio_stop_channel(ANNOUNCER_CHANNEL);
            audio->stream_active = 0;
            if (audio->stream_next_block * HC_MATCH_ANNOUNCER_BLOCK_FRAMES < row->frames) {
                audio->stream_last_fault = HC_CAPACITY;
                ++audio->stream_failures;
            } else {
                ++audio->stream_finished;
            }
        }
        while (audio->stream_active) {
            const uint32_t block = audio->stream_next_block;
            const uint32_t deadline = block * HC_MATCH_ANNOUNCER_BLOCK_FRAMES;
            const uint32_t reusable = (block-HC_MATCH_ANNOUNCER_RING_BLOCKS+1u) * HC_MATCH_ANNOUNCER_BLOCK_FRAMES;
            if (played < reusable + STREAM_GUARD_FRAMES) break;
            HcSaturnDiscFile file = {0};
            HcStatus status = played + STREAM_GUARD_FRAMES < deadline ?
                hc_saturn_disc_open(&file,"MATCHANN.HVA") : HC_CAPACITY;
            if (status == HC_OK) status = fill_stream_block(audio,&file,block,true);
            hc_saturn_disc_close(&file);
            uint32_t after = (uint32_t)((stream_now() - audio->stream_began) >> 32);
            uint32_t elapsed = after - played;
            if (elapsed > audio->stream_max_refill) audio->stream_max_refill = elapsed;
            if (status != HC_OK || after >= deadline) {
                jo_audio_stop_channel(ANNOUNCER_CHANNEL);
                audio->stream_active = 0;
                audio->stream_last_fault = status != HC_OK ? status : HC_CAPACITY;
                ++audio->stream_failures;
            } else {
                uint32_t headroom = deadline - after;
                if (headroom < audio->stream_min_headroom) audio->stream_min_headroom = headroom;
                ++audio->stream_next_block;
                ++audio->stream_refills;
            }
            played = after;
        }
    }
    if (!audio->stream_active && audio->stream_count && !jo_audio_is_channel_playing(ANNOUNCER_CHANNEL)) {
        uint8_t index = audio->stream_queue[0];
        --audio->stream_count;
        memmove(audio->stream_queue,audio->stream_queue+1,audio->stream_count);
        HcStatus status = start_stream(audio,index);
        if (status != HC_OK) {
            audio->stream_last_fault = status;
            ++audio->stream_failures;
        }
    }
}

void hc_saturn_match_voice_stop(HcSaturnMatchVoice *audio)
{
    if (!audio || !audio->ready) return;
    for (unsigned i = 0; i < HC_RESIDENT_MATCH_VOICE_COUNT; ++i) jo_audio_stop_channel(channels[i]);
    unsigned sr = __jo_core_disable_interrupts();
    if (audio->stream_callback) jo_core_remove_vblank_callback(audio->stream_callback);
    if (clock_owner == audio) clock_owner = NULL;
    audio->stream_callback = 0;
    audio->stream_count = audio->stream_active = 0;
    __jo_core_restore_interrupts(sr);
    audio->ready = 0;
}

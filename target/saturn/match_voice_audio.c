#include "match_voice_audio.h"
#include "hc/audio_pcm.h"
#include "hc/game_sfx.h"
#include "sound_layout.h"
#include <string.h>

enum { ANNOUNCER_CHANNEL = HC_SATURN_ANNOUNCER_CHANNEL,
       DEATH_CHANNEL = HC_SATURN_DEATH_CHANNEL,
       RESPAWN_CHANNEL = HC_SATURN_RESPAWN_CHANNEL,
       STREAM_GUARD_FRAMES = 64,
       MAX_RESIDENT_VOICE_ROWS = HC_RESIDENT_MATCH_VOICE_COUNT + HC_DEATH_VOICE_VARIANTS - 1 };

static const uint8_t cue_ids[] = {
    HC_VOICE_SLAYER, HC_VOICE_RESPAWN_COUNTDOWN, HC_VOICE_RESPAWN, HC_VOICE_DEATH_QUIET
};
static const uint8_t channels[] = {
    ANNOUNCER_CHANNEL, RESPAWN_CHANNEL, RESPAWN_CHANNEL, DEATH_CHANNEL
};
static const uint8_t valid_stream_cues[HC_MATCH_ANNOUNCER_COUNT] = {
    HC_VOICE_PLAY_BALL, HC_VOICE_GAME_OVER,
    HC_VOICE_ONE_MINUTE_TO_WIN, HC_VOICE_THIRTY_SECONDS_TO_WIN,
    HC_VOICE_RED_ONE_MINUTE, HC_VOICE_RED_THIRTY_SECONDS,
    HC_VOICE_BLUE_ONE_MINUTE, HC_VOICE_BLUE_THIRTY_SECONDS,
    HC_VOICE_BLUE_FLAG_TAKEN, HC_VOICE_BLUE_FLAG_RETURNED, HC_VOICE_BLUE_FLAG_CAPTURED,
    HC_VOICE_RED_FLAG_TAKEN, HC_VOICE_RED_FLAG_RETURNED, HC_VOICE_RED_FLAG_CAPTURED,
    HC_VOICE_DOUBLE_KILL, HC_VOICE_TRIPLE_KILL, HC_VOICE_KILLTACULAR,
    HC_VOICE_RUNNING_RIOT, HC_VOICE_KILLING_SPREE,
    HC_VOICE_ODDBALL, HC_VOICE_RACE, HC_VOICE_SLAYER, HC_VOICE_CAPTURE_THE_FLAG,
    HC_VOICE_WARTHOG, HC_VOICE_GHOST, HC_VOICE_SCORPION,
    HC_VOICE_FLAG_FAILURE,
    HC_VOICE_TEAM_KOTH, HC_VOICE_TEAM_ODDBALL, HC_VOICE_TEAM_RACE,
    HC_VOICE_TEAM_SLAYER, HC_VOICE_KING_OF_THE_HILL,
    HC_VOICE_BLUE_TEAM_CTF, HC_VOICE_RED_TEAM_CTF,
    HC_VOICE_HILL_CONTESTED, HC_VOICE_HILL_CONTROLLED, HC_VOICE_HILL_OCCUPIED,
    HC_VOICE_COUNTDOWN_TIMER_END
};
static HcSaturnMatchVoice *clock_owner;
static HcSaturnDiscFile stream_file;
static bool stream_file_open;

static void close_stream_file(void)
{
    if (stream_file_open) {
        hc_saturn_disc_close(&stream_file);
        stream_file_open = false;
    }
}

_Static_assert(sizeof(cue_ids) == HC_RESIDENT_MATCH_VOICE_COUNT, "Voice bank layout differs");
_Static_assert(RESPAWN_CHANNEL < JO_SOUND_MAX_CHANNEL &&
               ANNOUNCER_CHANNEL == HC_SATURN_WEAPON_CHANNEL+HC_SATURN_WEAPON_CHANNELS &&
               DEATH_CHANNEL == HC_SATURN_GRENADE_CHANNEL+HC_SATURN_GRENADE_CHANNELS,
               "Match voice uses the remaining logical channels");

static bool is_valid_stream_cue(uint32_t cue)
{
    for (unsigned i = 0; i < HC_MATCH_ANNOUNCER_COUNT; ++i)
        if (valid_stream_cues[i] == cue) return true;
    return false;
}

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

static uint32_t stream_played_frames(const HcSaturnMatchVoice *audio)
{
    unsigned int saved = __jo_core_disable_interrupts();
    uint64_t now = clock_owner->stream_clock +
        (uint64_t)(uint16_t)(stream_timer() - clock_owner->stream_previous_timer) * clock_owner->stream_clock_scale;
    uint32_t vblanks = __jo_core_vblank_count - audio->stream_vblank_start;
    __jo_core_restore_interrupts(saved);
    uint32_t frt_played = (uint32_t)((now - audio->stream_began) >> 32);
    uint32_t refresh = (uint32_t)jo_core_get_refresh_rate();
    uint32_t vblank_played = vblanks < 190000u ? (vblanks * 22050u) / refresh : (vblanks / refresh) * 22050u;
    return frt_played >= vblank_played ? frt_played : vblank_played;
}

static bool stop_active_stream(HcSaturnMatchVoice *audio)
{
    unsigned int saved = __jo_core_disable_interrupts();
    bool was_active = audio->stream_active != 0;
    if (was_active) {
        jo_audio_stop_channel(ANNOUNCER_CHANNEL);
        audio->stream_active = 0;
    }
    __jo_core_restore_interrupts(saved);
    return was_active;
}

static void update_stream_clock(void)
{
    if (!clock_owner) return;
    uint16_t now = stream_timer();
    clock_owner->stream_clock +=
        (uint64_t)(uint16_t)(now - clock_owner->stream_previous_timer) * clock_owner->stream_clock_scale;
    clock_owner->stream_previous_timer = now;
    if (clock_owner->stream_active &&
        (__jo_core_vblank_count - clock_owner->stream_vblank_start) >= clock_owner->stream_vblank_limit) {
        jo_audio_stop_channel(ANNOUNCER_CHANNEL);
        clock_owner->stream_active = 0;
        const HcSaturnAnnouncerRow *row = &clock_owner->announcer[clock_owner->stream_cue];
        if (clock_owner->stream_next_block * HC_MATCH_ANNOUNCER_BLOCK_FRAMES < row->frames) {
            clock_owner->stream_last_fault = HC_CAPACITY;
            ++clock_owner->stream_failures;
        } else {
            ++clock_owner->stream_finished;
        }
    }
}

static HcStatus load_stream_index(HcSaturnMatchVoice *audio, unsigned map, HcBuffer work)
{
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file,"MATCHANN.HVA");
    if (status != HC_OK) return status;
    const uint8_t *p = work.data;
    uint32_t count = 0;
    status = hc_saturn_disc_read(&file,0,HC_DISC_SECTOR_BYTES,&work);
    if (status == HC_OK) {
        count = read_be32(p+12);
        if (memcmp(p,"HCVA",4) || read_be32(p+4) != 1 || read_be32(p+8) != HC_MAPS ||
            count != HC_MATCH_ANNOUNCER_COUNT || count * 20u > HC_DISC_SECTOR_BYTES)
            status = HC_INTEGRITY;
    }
    if (status == HC_OK) status = hc_saturn_disc_read(&file,(map+1)*HC_DISC_SECTOR_BYTES,HC_DISC_SECTOR_BYTES,&work);
    uint64_t seen_cues = 0;
    for (unsigned i = 0; status == HC_OK && i < count; ++i) {
        uint32_t cue = read_be32(p), offset = read_be32(p+4), crc_at = read_be32(p+8);
        uint32_t frames = read_be32(p+12), crc = read_be32(p+16);
        p += 20;
        if (!is_valid_stream_cue(cue) || (seen_cues & (UINT64_C(1) << cue)) ||
            !frames || frames > UINT16_MAX ||
            offset < (HC_MAPS+1)*HC_DISC_SECTOR_BYTES || offset % HC_DISC_SECTOR_BYTES ||
            crc_at > file.bytes || file.bytes-crc_at < HC_DISC_SECTOR_BYTES ||
            (uint64_t)offset + ((frames+HC_MATCH_ANNOUNCER_BLOCK_FRAMES-1)/HC_MATCH_ANNOUNCER_BLOCK_FRAMES)*
            HC_MATCH_ANNOUNCER_BLOCK_BYTES != crc_at)
            status = HC_INTEGRITY;
        else {
            seen_cues |= UINT64_C(1) << cue;
            audio->announcer[i] = (HcSaturnAnnouncerRow){offset,crc_at,crc,(uint16_t)frames,(uint8_t)cue};
        }
    }
    if (status == HC_OK) audio->announcer_count = (uint8_t)count;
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
        if (!audio->stream_active) return HC_OK;
        uint32_t upload_started = stream_played_frames(audio);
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

static HcStatus start_stream(HcSaturnMatchVoice *audio, uint8_t index, uint8_t priority)
{
    HcBuffer work = audio->stream_work;
    const HcSaturnAnnouncerRow *row = &audio->announcer[index];
    close_stream_file();
    HcStatus status = hc_saturn_disc_open(&stream_file,"MATCHANN.HVA");
    if (status == HC_OK) {
        stream_file_open = true;
        status = hc_saturn_disc_read(&stream_file,row->crc_offset,HC_DISC_SECTOR_BYTES,&work);
    }
    unsigned blocks = (row->frames+HC_MATCH_ANNOUNCER_BLOCK_FRAMES-1)/HC_MATCH_ANNOUNCER_BLOCK_FRAMES;
    if (status == HC_OK && hc_map_crc32(work.data,blocks*4u) != row->index_crc) status = HC_INTEGRITY;
    if (status == HC_OK) {
        const uint8_t *checksums = work.data;
        for (unsigned i = 0; i < blocks; ++i) audio->stream_checksums[i] = read_be32(checksums+i*4);
        audio->stream_cue = index;
        for (unsigned block = 0; status == HC_OK && block < HC_MATCH_ANNOUNCER_RING_BLOCKS; ++block)
            status = fill_stream_block(audio,&stream_file,block,false);
    }
    if (status != HC_OK || blocks <= HC_MATCH_ANNOUNCER_RING_BLOCKS)
        close_stream_file();
    if (status != HC_OK) return status;
    const uint32_t refresh = (uint32_t)jo_core_get_refresh_rate();
    const uint32_t vblank_limit = ((uint32_t)row->frames * refresh) / 22050u + 3u;
    jo_audio_play_sound_loop_on_channel(&audio->stream,ANNOUNCER_CHANNEL);
    unsigned int saved = __jo_core_disable_interrupts();
    audio->stream_began = audio->stream_clock +
        (uint64_t)(uint16_t)(stream_timer() - audio->stream_previous_timer) * audio->stream_clock_scale;
    audio->stream_vblank_start = __jo_core_vblank_count;
    audio->stream_vblank_limit = vblank_limit;
    audio->stream_next_block = HC_MATCH_ANNOUNCER_RING_BLOCKS;
    audio->stream_last_service = 0;
    audio->stream_priority = priority;
    audio->stream_preempt = 0;
    audio->stream_active = 1;
    __jo_core_restore_interrupts(saved);
    ++audio->stream_started;
    return HC_OK;
}

static void write_voice_scsp_be16(volatile uint16_t *dest, const uint8_t *be16, uint32_t frames)
{
    for (uint32_t i = 0; i < frames; ++i)
        dest[i] = (uint16_t)((uint16_t)be16[i*2u]<<8 | be16[i*2u+1u]);
}

static HcStatus upload_voice_half_rate(const HcAudioPcmView *clip, uint32_t *sound_offset,
                                       uint32_t sound_end, bool optional, jo_sound *out, bool *loaded)
{
    const uint32_t half_frames = hc_game_sfx_half_rate_frames(clip->frames);
    const uint32_t half_bytes = half_frames * 2u;
    const uint32_t half_reserved = (half_bytes + 31u) & ~UINT32_C(31);
    if (half_reserved > sound_end - *sound_offset) return optional ? HC_OK : HC_CAPACITY;
    HcGameSfxHalfRate filter;
    uint8_t chunk[512];
    volatile uint16_t *dest = (volatile uint16_t *)(JO_SOUND_RAM + *sound_offset);
    uint32_t pos = 0, written = 0;
    HcStatus status = hc_game_sfx_half_rate_init(&filter, clip->frames);
    if (status != HC_OK) return status;
    while (pos < clip->frames) {
        uint32_t step = clip->frames - pos < 256u ? clip->frames - pos : 256u;
        status = hc_game_sfx_half_rate_step(&filter, clip->samples + pos * 2u, step,
                                            chunk, sizeof(chunk) / 2u, &written);
        if (status != HC_OK) return status;
        write_voice_scsp_be16(dest, chunk, written);
        dest += written;
        pos += step;
    }
    status = hc_game_sfx_half_rate_finish(&filter, chunk, sizeof(chunk) / 2u, &written);
    if (status != HC_OK) return status;
    write_voice_scsp_be16(dest, chunk, written);
    *out = (jo_sound){.resident = *sound_offset + 1u, .data_length = half_bytes,
        .sample_rate = 11025, .volume = JO_MAX_AUDIO_VOLUME, .mode = JoSoundMono16Bit};
    *sound_offset += half_reserved;
    if (loaded) *loaded = true;
    return HC_OK;
}

static HcStatus upload_voice_clip(const HcAudioPcmView *clip, uint32_t length, uint32_t read_bytes,
                                  uint32_t *sound_offset, uint32_t sound_end, bool optional,
                                  bool prefer_half_rate, jo_sound *out, bool *loaded)
{
    const uint32_t pcm_bytes = length - 32u;
    const uint32_t reserved = (pcm_bytes + 31u) & ~UINT32_C(31);
    const uint32_t dma_bytes = (pcm_bytes + 3u) & ~UINT32_C(3);
    if (loaded) *loaded = false;
    if (dma_bytes + 32u > read_bytes) return HC_INTEGRITY;
    if (prefer_half_rate && clip->channels == 1 && clip->sample_rate == 22050)
        return upload_voice_half_rate(clip, sound_offset, sound_end, optional, out, loaded);
    if (reserved <= sound_end - *sound_offset) {
        jo_dma_copy(clip->samples,(void *)(JO_SOUND_RAM + *sound_offset),dma_bytes);
        *out = (jo_sound){.resident = *sound_offset + 1u, .data_length = pcm_bytes,
            .sample_rate = (unsigned short)clip->sample_rate, .volume = JO_MAX_AUDIO_VOLUME,
            .mode = clip->channels == 2 ? JoSoundStereo16Bit : JoSoundMono16Bit};
        *sound_offset += reserved;
        if (loaded) *loaded = true;
        return HC_OK;
    }
    if (!optional) return HC_CAPACITY;
    if (clip->channels == 1 && clip->sample_rate == 22050)
        return upload_voice_half_rate(clip, sound_offset, sound_end, true, out, loaded);
    return HC_OK;
}

static HcStatus load_clips(HcSaturnMatchVoice *audio, HcSaturnDiscFile *file, unsigned map, HcBuffer work,
                           uint32_t sound_offset, uint32_t sound_end, unsigned first)
{
    uint32_t rows[MAX_RESIDENT_VOICE_ROWS][3];
    const uint8_t *header = work.data;
    HcStatus status = hc_saturn_disc_read(file,0,HC_DISC_SECTOR_BYTES,&work);

    if (status != HC_OK) return status;
    const uint32_t row_count = read_be32(header+12);
    if (read_be32(header) != UINT32_C(0x48435631) || read_be32(header+4) != 1 ||
        read_be32(header+8) != HC_MAPS ||
        row_count < HC_RESIDENT_MATCH_VOICE_COUNT || row_count > MAX_RESIDENT_VOICE_ROWS ||
        16u + (uint32_t)HC_MAPS * row_count * 12u > HC_DISC_SECTOR_BYTES)
        return HC_INTEGRITY;
    const uint8_t *map_rows = header+16+map*row_count*12;
    for (unsigned i = 0; i < row_count; ++i)
        for (unsigned column = 0; column < 3; ++column)
            rows[i][column] = read_be32(map_rows+i*12+column*4);

    for (unsigned i = first; i < row_count; ++i) {
        const bool optional = i >= HC_RESIDENT_MATCH_VOICE_COUNT;
        const bool is_death = i >= HC_RESIDENT_MATCH_VOICE_COUNT - 1u;
        const bool prefer_half = is_death && (first > 0 || optional);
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
        if (!optional) {
            status = upload_voice_clip(&clip,length,read_bytes,&sound_offset,sound_end,false,
                                       prefer_half,&audio->clips[i],NULL);
            if (status != HC_OK) return status;
            if (i == HC_RESIDENT_MATCH_VOICE_COUNT - 1u) {
                audio->death_variants[0] = audio->clips[i];
                audio->death_variant_count = 1;
            }
        } else if (audio->death_variant_count < HC_DEATH_VOICE_VARIANTS) {
            jo_sound extra = {0};
            bool loaded = false;
            status = upload_voice_clip(&clip,length,read_bytes,&sound_offset,sound_end,true,
                                       prefer_half,&extra,&loaded);
            if (status != HC_OK) return status;
            if (loaded) audio->death_variants[audio->death_variant_count++] = extra;
        }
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

static void enqueue_stream_cue(HcSaturnMatchVoice *audio, uint8_t index, uint8_t prio)
{
    const unsigned cue = audio->announcer[index].cue;
    /* A winning capture precedes Game Over. Discard older queued status
       changes so a delayed possession or hill call cannot follow the result. */
    for (unsigned i = 0; i < audio->stream_count; ++i) {
        if (audio->stream_queue[i] == index ||
            audio->announcer[audio->stream_queue[i]].cue == HC_VOICE_GAME_OVER) return;
    }
    unsigned retained = 0;
    for (unsigned i = 0; i < audio->stream_count; ++i) {
        const unsigned pending = audio->announcer[audio->stream_queue[i]].cue;
        if (cue == HC_VOICE_GAME_OVER && audio->stream_queue_prio[i] < HC_VOICE_PRIO_CRITICAL)
            continue;
        if ((cue == HC_VOICE_HILL_CONTESTED || cue == HC_VOICE_HILL_CONTROLLED) &&
            (pending == HC_VOICE_HILL_CONTESTED || pending == HC_VOICE_HILL_CONTROLLED))
            continue;
        if ((pending == HC_VOICE_BLUE_FLAG_TAKEN &&
             (cue == HC_VOICE_BLUE_FLAG_CAPTURED || cue == HC_VOICE_RED_FLAG_RETURNED)) ||
            (pending == HC_VOICE_RED_FLAG_TAKEN &&
             (cue == HC_VOICE_RED_FLAG_CAPTURED || cue == HC_VOICE_BLUE_FLAG_RETURNED)))
            continue;
        audio->stream_queue[retained] = audio->stream_queue[i];
        audio->stream_queue_prio[retained++] = audio->stream_queue_prio[i];
    }
    audio->stream_count = (uint8_t)retained;
    if (audio->stream_active && prio >= HC_VOICE_PRIO_OBJECTIVE && prio > audio->stream_priority)
        audio->stream_preempt = 1;
    unsigned insert = audio->stream_count;
    while (insert && prio > audio->stream_queue_prio[insert - 1u]) --insert;
    if (audio->stream_count == HC_MATCH_ANNOUNCER_QUEUE) {
        ++audio->busy;
        if (insert >= HC_MATCH_ANNOUNCER_QUEUE) return;
        for (unsigned i = HC_MATCH_ANNOUNCER_QUEUE - 1u; i > insert; --i) {
            audio->stream_queue[i] = audio->stream_queue[i - 1u];
            audio->stream_queue_prio[i] = audio->stream_queue_prio[i - 1u];
        }
    } else {
        for (unsigned i = audio->stream_count; i > insert; --i) {
            audio->stream_queue[i] = audio->stream_queue[i - 1u];
            audio->stream_queue_prio[i] = audio->stream_queue_prio[i - 1u];
        }
        ++audio->stream_count;
    }
    audio->stream_queue[insert] = index;
    audio->stream_queue_prio[insert] = prio;
}

void hc_saturn_match_voice_emit(void *context, const HcMatchVoiceEvent *event)
{
    HcSaturnMatchVoice *audio = context;
    if (!audio || !audio->ready || !event) return;
    for (unsigned i = 0; i < HC_RESIDENT_MATCH_VOICE_COUNT; ++i) {
        if (cue_ids[i] != event->cue || !audio->clips[i].resident) continue;
        if (channels[i] == RESPAWN_CHANNEL) {
            /* Preempt any active shield warning/recharge loop on Ch 13 cleanly. */
            if (jo_audio_is_channel_playing(RESPAWN_CHANNEL))
                jo_audio_stop_channel(RESPAWN_CHANNEL);
        } else if (jo_audio_is_channel_playing(channels[i])) {
            ++audio->busy;
            return;
        }
        jo_sound *clip = &audio->clips[i];
        if (event->cue == HC_VOICE_DEATH_QUIET && audio->death_variant_count)
            clip = &audio->death_variants[event->variant % audio->death_variant_count];
        jo_audio_play_sound_on_channel(clip,channels[i]);
        audio->last_tick[i] = event->tick;
        ++audio->started[i];
        return;
    }
    if (audio->stream_callback) {
        for (uint8_t i = 0; i < audio->announcer_count; ++i) {
            if (audio->announcer[i].cue != event->cue) continue;
            uint8_t prio = event->priority ? event->priority :
                (uint8_t)hc_match_voice_priority((HcMatchVoice)event->cue);
            enqueue_stream_cue(audio,i,prio);
            return;
        }
    }
    ++audio->unavailable;
}

void hc_saturn_match_voice_service(HcSaturnMatchVoice *audio)
{
    if (!audio || !audio->stream_callback || !audio->ready) return;
    if (!audio->stream_active && stream_file_open)
        close_stream_file();
    if (audio->stream_active && audio->stream_preempt) {
        audio->stream_preempt = 0;
        if (stop_active_stream(audio)) ++audio->stream_preempted;
        close_stream_file();
    }
    if (audio->stream_active) {
        const HcSaturnAnnouncerRow *row = &audio->announcer[audio->stream_cue];
        uint32_t played = stream_played_frames(audio);
        uint32_t gap = played >= audio->stream_last_service ? played - audio->stream_last_service : 0u;
        audio->stream_last_service = played;
        if (gap > audio->stream_max_service_gap) audio->stream_max_service_gap = gap;
        if (played >= (uint32_t)row->frames + STREAM_GUARD_FRAMES) {
            if (stop_active_stream(audio)) {
                if (audio->stream_next_block * HC_MATCH_ANNOUNCER_BLOCK_FRAMES < row->frames) {
                    audio->stream_last_fault = HC_CAPACITY;
                    ++audio->stream_failures;
                } else {
                    ++audio->stream_finished;
                }
            }
            close_stream_file();
        }
        while (audio->stream_active) {
            const uint32_t block = audio->stream_next_block;
            const uint32_t deadline = block * HC_MATCH_ANNOUNCER_BLOCK_FRAMES;
            const uint32_t reusable = (block-HC_MATCH_ANNOUNCER_RING_BLOCKS+1u) * HC_MATCH_ANNOUNCER_BLOCK_FRAMES;
            if (played < reusable + STREAM_GUARD_FRAMES) break;
            const bool need_disc = block * HC_MATCH_ANNOUNCER_BLOCK_FRAMES < row->frames;
            HcStatus status = HC_OK;
            if (played + STREAM_GUARD_FRAMES >= deadline) {
                status = HC_CAPACITY;
            } else if (need_disc) {
                if (!stream_file_open) {
                    status = hc_saturn_disc_open(&stream_file,"MATCHANN.HVA");
                    if (status == HC_OK) stream_file_open = true;
                }
                if (status == HC_OK) status = fill_stream_block(audio,&stream_file,block,true);
                if (status == HC_OK && (block + 1u) * HC_MATCH_ANNOUNCER_BLOCK_FRAMES >= row->frames)
                    close_stream_file();
            } else {
                close_stream_file();
                status = fill_stream_block(audio,NULL,block,true);
            }
            if (!audio->stream_active) {
                close_stream_file();
                break;
            }
            uint32_t after = stream_played_frames(audio);
            uint32_t elapsed = after >= played ? after - played : 0u;
            if (elapsed > audio->stream_max_refill) audio->stream_max_refill = elapsed;
            if (status != HC_OK || after >= deadline) {
                if (stop_active_stream(audio)) {
                    audio->stream_last_fault = status != HC_OK ? status : HC_CAPACITY;
                    ++audio->stream_failures;
                }
                close_stream_file();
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
        uint8_t prio = audio->stream_queue_prio[0];
        --audio->stream_count;
        memmove(audio->stream_queue,audio->stream_queue+1,audio->stream_count);
        memmove(audio->stream_queue_prio,audio->stream_queue_prio+1,audio->stream_count);
        HcStatus status = start_stream(audio,index,prio);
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
    audio->stream_count = audio->stream_active = audio->stream_preempt = 0;
    __jo_core_restore_interrupts(sr);
    close_stream_file();
    audio->ready = 0;
}

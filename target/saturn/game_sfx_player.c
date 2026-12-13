#include <jo/jo.h>
#include <string.h>
#include "game_sfx_player.h"
#include "hc/map_bank.h"

typedef struct {
    HcCollisionPoint position;
    uint16_t yaw;
    uint8_t human_slot;
    uint8_t active;
} HcSaturnSfxListener;

static HcSaturnSfxListener sfx_listener;

static const uint16_t sfx_sin_q[17] = {
    0, 3212, 6393, 9512, 12540, 15447, 18205, 20788,
    23170, 25330, 27246, 28899, 30274, 31357, 32138, 32610, 32768
};

static int32_t sfx_sin(uint16_t angle)
{
    unsigned quarter = angle >> 14;
    unsigned phase = angle & 16383u;
    if (quarter & 1u) phase = 16384u - phase;
    unsigned idx = phase >> 10;
    unsigned frac = phase & 1023u;
    int32_t v = sfx_sin_q[idx];
    if (frac) v += (int32_t)(sfx_sin_q[idx + 1u] - sfx_sin_q[idx]) * (int32_t)frac / 1024;
    return quarter >= 2u ? -v : v;
}

static int32_t sfx_cos(uint16_t angle)
{
    return sfx_sin((uint16_t)(angle + 16384u));
}

static uint32_t sfx_isqrt32(uint32_t v)
{
    uint32_t root = 0, bit = UINT32_C(1) << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= root + bit) {
            v -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return root;
}

static int32_t sfx_clamp_q8(int64_t delta_q16)
{
    int64_t q8 = delta_q16 >> 8;
    if (q8 > 32767) return 32767;
    if (q8 < -32767) return -32767;
    return (int32_t)q8;
}

static void spatial_attenuate(HcCollisionPoint source, unsigned char base_vol,
                              unsigned char *out_vol, char *out_pan)
{
    *out_vol = base_vol;
    *out_pan = 0;
    if (!sfx_listener.active) return;
    int32_t rx = sfx_clamp_q8((int64_t)source.x - (int64_t)sfx_listener.position.x);
    int32_t ry = sfx_clamp_q8((int64_t)source.y - (int64_t)sfx_listener.position.y);
    int32_t rz = sfx_clamp_q8((int64_t)source.z - (int64_t)sfx_listener.position.z);
    uint32_t horiz2 = (uint32_t)(rx * rx) + (uint32_t)(ry * ry);
    uint32_t dist_q8 = sfx_isqrt32(horiz2 + (uint32_t)(rz * rz));
    enum { NEAR_Q8 = 4 * 256, FAR_Q8 = 28 * 256, SPAN_Q8 = FAR_Q8 - NEAR_Q8, MAX_ATTEN = 28 };
    uint32_t atten = 0;
    if (dist_q8 >= FAR_Q8) atten = MAX_ATTEN;
    else if (dist_q8 > NEAR_Q8) atten = ((dist_q8 - NEAR_Q8) * MAX_ATTEN + SPAN_Q8 / 2u) / SPAN_Q8;
    *out_vol = base_vol > atten ? (unsigned char)(base_vol - atten) : 0u;
    uint32_t horiz_q8 = sfx_isqrt32(horiz2);
    if (horiz_q8 >= 128u) {
        int32_t s = sfx_sin(sfx_listener.yaw);
        int32_t c = sfx_cos(sfx_listener.yaw);
        int32_t right_q8 = (int32_t)(((int64_t)rx * s - (int64_t)ry * c) / 32768);
        int32_t pan = (right_q8 * 80) / (int32_t)horiz_q8;
        if (pan > 80) pan = 80;
        else if (pan < -80) pan = -80;
        *out_pan = (char)pan;
    }
}

void hc_saturn_sfx_set_listener(HcCollisionPoint position, uint16_t yaw, uint8_t human_slot, bool active)
{
    sfx_listener.position = position;
    sfx_listener.yaw = yaw;
    sfx_listener.human_slot = human_slot;
    sfx_listener.active = active ? 1u : 0u;
}

HcStatus hc_saturn_sfx_disc_read(void *file, uint32_t first_sector, uint32_t sectors, void *destination)
{
    if (first_sector > UINT32_MAX/HC_GAME_SFX_SECTOR || sectors > UINT32_MAX/HC_GAME_SFX_SECTOR)
        return HC_CAPACITY;
    HcBuffer buffer = {destination,sectors*HC_GAME_SFX_SECTOR,0};
    return hc_saturn_disc_read(file,first_sector*HC_GAME_SFX_SECTOR,buffer.capacity,&buffer);
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_sfx_read_map(HcSaturnDiscFile *file, unsigned map, HcBuffer work, HcGameSfxMap *view)
{
    HcGameSfxIndex index;
    HcGameSfxSection section;
    if (!file || !work.data || work.capacity < HC_GAME_SFX_SECTOR) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_saturn_sfx_disc_read(file,0,1,work.data);
    if (status == HC_OK) status = hc_game_sfx_index_open(work.data,HC_GAME_SFX_SECTOR,file->bytes,&index);
    if (status == HC_OK) status = hc_game_sfx_map_section(&index,map,&section);
    if (status != HC_OK) return status;
    uint32_t sectors = (section.bytes+HC_GAME_SFX_SECTOR-1u)/HC_GAME_SFX_SECTOR;
    if (sectors > work.capacity/HC_GAME_SFX_SECTOR) return HC_CAPACITY;
    index.index = NULL;
    if (sectors)
        status = hc_saturn_sfx_disc_read(file,section.offset/HC_GAME_SFX_SECTOR,sectors,work.data);
    return status == HC_OK ? hc_game_sfx_page_open(&index,&section,work.data,sectors*HC_GAME_SFX_SECTOR,view) : status;
}

static int matches(const HcGameSfxBinding *binding, const HcSaturnSfxSelection *selection) {
    return binding->trigger == selection->trigger && binding->effect == selection->effect &&
           binding->pitch_range == selection->pitch_range &&
           binding->permutation == selection->permutation &&
           binding->source_frame == selection->source_frame;
}

_Static_assert((uint32_t)HC_SATURN_PACKED_FEEDBACK_PCM_BEGIN >= (uint32_t)HC_SATURN_PORTAL_PCM_BEGIN &&
               (uint32_t)HC_SATURN_PACKED_FEEDBACK_PCM_END == (uint32_t)HC_SATURN_PACKED_VOICE_PCM_BEGIN &&
               (uint32_t)HC_SATURN_PACKED_VOICE_PCM_END <= (uint32_t)HC_SATURN_PCM_END &&
               (((uint32_t)HC_SATURN_PACKED_FEEDBACK_PCM_BEGIN | (uint32_t)HC_SATURN_PACKED_VOICE_PCM_BEGIN |
                 (uint32_t)HC_SATURN_PACKED_VOICE_PCM_END) & 31u) == 0,
               "Packed match feedback and voice SCSP ranges must stay aligned within 512 KiB sound RAM");

__attribute__((optimize("Os"), noinline))
static void write_scsp_be16(volatile uint16_t *dest, const uint8_t *be16, uint32_t frames) {
    for (uint32_t i = 0; i < frames; ++i)
        dest[i] = (uint16_t)((uint16_t)be16[i * 2u] << 8 | be16[i * 2u + 1u]);
}

static int8_t quantize_s16_to_s8(int32_t v)
{
    int32_t q = (v + 128) >> 8;
    if (q > 127) q = 127;
    else if (q < -128) q = -128;
    return (int8_t)q;
}

typedef struct {
    volatile uint16_t *dest;
    uint32_t src_rate, dst_rate, out_limit;
    uint32_t acc, sum_cnt, out_idx;
    int32_t sum;
    uint8_t pair_lo;
    bool blend_right;
} PowerupDownsampler;

__attribute__((optimize("Os")))
static void powerup_ds_emit(PowerupDownsampler *ds, int8_t sample)
{
    if (ds->out_idx >= ds->out_limit) return;
    const uint32_t word_idx = ds->out_idx >> 1;
    if (!ds->blend_right) {
        if ((ds->out_idx & 1u) == 0u) {
            ds->pair_lo = (uint8_t)sample;
        } else {
            ds->dest[word_idx] = (uint16_t)(((uint16_t)ds->pair_lo << 8) | (uint8_t)sample);
        }
    } else {
        const uint16_t prev = ds->dest[word_idx];
        if ((ds->out_idx & 1u) == 0u) {
            const int8_t left = (int8_t)(prev >> 8);
            const int8_t mixed = (int8_t)(((int32_t)left + (int32_t)sample) >> 1);
            ds->pair_lo = (uint8_t)mixed;
        } else {
            const int8_t left = (int8_t)(prev & 0xFFu);
            const int8_t mixed = (int8_t)(((int32_t)left + (int32_t)sample) >> 1);
            ds->dest[word_idx] = (uint16_t)(((uint16_t)ds->pair_lo << 8) | (uint8_t)mixed);
        }
    }
    ++ds->out_idx;
}

__attribute__((optimize("Os"), noinline))
static void powerup_ds_feed(PowerupDownsampler *ds, int16_t sample)
{
    ds->sum += (int32_t)sample;
    ++ds->sum_cnt;
    ds->acc += ds->dst_rate;
    while (ds->acc >= ds->src_rate) {
        ds->acc -= ds->src_rate;
        const int32_t avg = ds->sum_cnt ? (ds->sum / (int32_t)ds->sum_cnt) : (int32_t)sample;
        powerup_ds_emit(ds, quantize_s16_to_s8(avg));
        ds->sum = 0;
        ds->sum_cnt = 0u;
    }
}

__attribute__((optimize("Os"), noinline))
static void powerup_ds_flush(PowerupDownsampler *ds)
{
    if (ds->sum_cnt && ds->out_idx < ds->out_limit) {
        powerup_ds_emit(ds, quantize_s16_to_s8(ds->sum / (int32_t)ds->sum_cnt));
        ds->sum = 0;
        ds->sum_cnt = 0u;
    }
    while (ds->out_idx < ds->out_limit)
        powerup_ds_emit(ds, 0);
}

typedef enum {
    UPLOAD_FULL_16 = 0,
    UPLOAD_HALF_16 = 1,
    UPLOAD_HALF_8 = 2,
    UPLOAD_COMPACT_8 = 3, UPLOAD_ACTION_8 = 4
} SfxUploadMode;

typedef struct {
    volatile uint16_t *dest;
    uint32_t written;
    uint8_t carry;
    bool has_carry;
} S8PairWriter;

static void s8_writer_push(S8PairWriter *w, int8_t sample)
{
    if (!w->has_carry) {
        w->carry = (uint8_t)sample;
        w->has_carry = true;
    } else {
        w->dest[w->written >> 1] = (uint16_t)(((uint16_t)w->carry << 8) | (uint8_t)sample);
        w->written += 2u;
        w->has_carry = false;
    }
}

__attribute__((optimize("Os"), noinline))
static void s8_writer_push_be16(S8PairWriter *w, const uint8_t *be16, uint32_t frames)
{
    for (uint32_t i = 0u; i < frames; ++i) {
        int16_t s = (int16_t)(((uint16_t)be16[i * 2u] << 8) | be16[i * 2u + 1u]);
        s8_writer_push(w, quantize_s16_to_s8(s));
    }
}

static void s8_writer_finish(S8PairWriter *w)
{
    if (w->has_carry) s8_writer_push(w, 0);
}

__attribute__((optimize("Os"), noinline))
static HcStatus upload_sound_mode(const HcSaturnSfxPlayer *player, const HcGameSfxBinding *binding,
                                  uint32_t destination, uint32_t capacity, SfxUploadMode mode,
                                  jo_sound *sound, bool *used_half_rate) {
    uint32_t read_sectors = (binding->bytes + HC_GAME_SFX_SECTOR - 1u) / HC_GAME_SFX_SECTOR;
    uint32_t read_bytes = read_sectors * HC_GAME_SFX_SECTOR;
    if (player->scratch_bytes < HC_GAME_SFX_SECTOR) return HC_CAPACITY;
    if (used_half_rate) *used_half_rate = false;
    const bool bulk = read_bytes <= player->scratch_bytes;
    HcStatus status;
    if (bulk) {
        status = player->read(player->context, binding->offset / HC_GAME_SFX_SECTOR, read_sectors, player->scratch);
        if (status != HC_OK) return status;
    }
    uint32_t crc = UINT32_MAX;
    HcAudioPcmView clip = {0};
    HcGameSfxHalfRate filter;
    PowerupDownsampler ds = {0};
    S8PairWriter writer = {.dest = (volatile uint16_t *)(JO_SOUND_RAM + destination)};
    uint8_t chunk[HC_GAME_SFX_SECTOR];
    volatile uint16_t *dest = (volatile uint16_t *)(JO_SOUND_RAM + destination);
    uint32_t out_bytes = 0;
    SfxUploadMode eff = UPLOAD_FULL_16;
    bool half_decimate = false;
    for (uint32_t s = 0; s < read_sectors; ++s) {
        uint8_t *sec_buf = bulk ? (player->scratch + s * HC_GAME_SFX_SECTOR) : player->scratch;
        uint32_t bytes = binding->bytes - s * HC_GAME_SFX_SECTOR;
        if (bytes > HC_GAME_SFX_SECTOR) bytes = HC_GAME_SFX_SECTOR;
        if (!bulk) {
            status = player->read(player->context, binding->offset / HC_GAME_SFX_SECTOR + s, 1u, sec_buf);
            if (status != HC_OK) return status;
        }
        crc = hc_map_crc32_update(crc, sec_buf, bytes);
        for (uint32_t j = bytes; j < HC_GAME_SFX_SECTOR; ++j)
            if (sec_buf[j]) return HC_INTEGRITY;
        uint32_t start = 0;
        if (!s) {
            status = hc_audio_pcm_header_open(sec_buf, HC_GAME_SFX_SECTOR, binding->bytes, &clip);
            if (status != HC_OK) return status;
            if ((mode == UPLOAD_COMPACT_8 || mode == UPLOAD_ACTION_8) && clip.channels == 1 && clip.sample_rate >= 8000u) {
                uint32_t rate = 8000u;
                if (mode == UPLOAD_ACTION_8 && clip.frames) {
                    const uint32_t limit = (uint32_t)(((uint64_t)(capacity & ~1u) * clip.sample_rate) / clip.frames);
                    if (limit < rate) rate = limit;
                    if (rate < 4500u) return HC_CAPACITY;
                }
                eff = UPLOAD_COMPACT_8;
                out_bytes = (uint32_t)(((uint64_t)clip.frames * rate + clip.sample_rate / 2u) / clip.sample_rate);
                out_bytes = (out_bytes + 1u) & ~UINT32_C(1);
                if (!out_bytes || out_bytes > 65535u || out_bytes > capacity) return HC_CAPACITY;
                ds = (PowerupDownsampler){
                    .dest = dest, .src_rate = clip.sample_rate, .dst_rate = rate, .out_limit = out_bytes
                };
            } else if (mode == UPLOAD_HALF_8 && clip.channels == 1) {
                eff = UPLOAD_HALF_8;
                half_decimate = clip.sample_rate == 22050u;
                out_bytes = half_decimate ? hc_game_sfx_half_rate_frames(clip.frames) : clip.frames;
                out_bytes = (out_bytes + 1u) & ~UINT32_C(1);
                if (!out_bytes || out_bytes > 65535u || out_bytes > capacity) return HC_CAPACITY;
                if (half_decimate) {
                    status = hc_game_sfx_half_rate_init(&filter, clip.frames);
                    if (status != HC_OK) return status;
                }
            } else if (mode == UPLOAD_HALF_16 && clip.channels == 1 && clip.sample_rate == 22050u) {
                eff = UPLOAD_HALF_16;
                half_decimate = true;
                out_bytes = hc_game_sfx_half_rate_frames(clip.frames) * 2u;
                if (out_bytes > capacity) return HC_CAPACITY;
                status = hc_game_sfx_half_rate_init(&filter, clip.frames);
                if (status != HC_OK) return status;
            } else {
                eff = UPLOAD_FULL_16;
                out_bytes = clip.frames * clip.channels * 2u;
                if (out_bytes > capacity) return HC_CAPACITY;
            }
            start = 32u;
        }
        if (bytes > start) {
            uint32_t pcm_in = bytes - start;
            if (pcm_in & 1u) return HC_INTEGRITY;
            if (eff == UPLOAD_COMPACT_8) {
                for (uint32_t p = start; p < bytes; p += 2u) {
                    int16_t sample = (int16_t)(((uint16_t)sec_buf[p] << 8) | sec_buf[p + 1u]);
                    powerup_ds_feed(&ds, sample);
                }
            } else if (eff == UPLOAD_HALF_8) {
                if (half_decimate) {
                    uint32_t written = 0u;
                    status = hc_game_sfx_half_rate_step(&filter, sec_buf + start, pcm_in / 2u,
                                                        chunk, sizeof(chunk) / 2u, &written);
                    if (status != HC_OK) return status;
                    s8_writer_push_be16(&writer, chunk, written);
                } else {
                    s8_writer_push_be16(&writer, sec_buf + start, pcm_in / 2u);
                }
            } else if (eff == UPLOAD_HALF_16) {
                uint32_t written = 0u;
                status = hc_game_sfx_half_rate_step(&filter, sec_buf + start, pcm_in / 2u,
                                                    chunk, sizeof(chunk) / 2u, &written);
                if (status != HC_OK) return status;
                write_scsp_be16(dest, chunk, written);
                dest += written;
            } else {
                write_scsp_be16(dest, sec_buf + start, pcm_in / 2u);
                dest += pcm_in / 2u;
            }
        }
    }
    if (~crc != binding->crc32) return HC_INTEGRITY;
    if (eff == UPLOAD_COMPACT_8) {
        powerup_ds_flush(&ds);
        sound->sample_rate = (unsigned short)ds.dst_rate;
        sound->mode = JoSoundMono8Bit;
    } else if (eff == UPLOAD_HALF_8) {
        if (half_decimate) {
            uint32_t written = 0u;
            status = hc_game_sfx_half_rate_finish(&filter, chunk, sizeof(chunk) / 2u, &written);
            if (status != HC_OK) return status;
            s8_writer_push_be16(&writer, chunk, written);
        }
        s8_writer_finish(&writer);
        sound->sample_rate = (unsigned short)(half_decimate ? 11025u : clip.sample_rate);
        sound->mode = JoSoundMono8Bit;
    } else if (eff == UPLOAD_HALF_16) {
        uint32_t written = 0u;
        status = hc_game_sfx_half_rate_finish(&filter, chunk, sizeof(chunk) / 2u, &written);
        if (status != HC_OK) return status;
        write_scsp_be16(dest, chunk, written);
        sound->sample_rate = 11025u;
        sound->mode = JoSoundMono16Bit;
    } else {
        sound->sample_rate = (unsigned short)clip.sample_rate;
        sound->mode = clip.channels == 2 ? JoSoundStereo16Bit : JoSoundMono16Bit;
    }
    sound->resident = destination + 1u;
    sound->data_length = out_bytes;
    if (used_half_rate) *used_half_rate = (eff == UPLOAD_COMPACT_8 || half_decimate);
    return HC_OK;
}

HcStatus hc_saturn_upload_charge8(const HcSaturnSfxPlayer *source, const HcGameSfxBinding *clip,
                                  uint32_t destination, uint32_t capacity, jo_sound *sound)
{
    bool filtered = false;
    HcStatus status = upload_sound_mode(source,clip,destination,capacity,UPLOAD_HALF_8,sound,&filtered);
    if (status != HC_OK) return status;
    if (!filtered || sound->sample_rate != 11025u || sound->mode != JoSoundMono8Bit)
        return HC_UNSUPPORTED_VERSION;
    return HC_OK;
}

static HcStatus upload_sound(const HcSaturnSfxPlayer *player, const HcGameSfxBinding *binding,
                             uint32_t destination, uint32_t capacity, jo_sound *sound) {
    return upload_sound_mode(player, binding, destination, capacity, UPLOAD_FULL_16, sound, NULL);
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_match_sfx_plan(uint16_t weapons, bool plasma_charge, bool streamed_voice,
                                  HcSaturnMatchSfxLayout *out) {
    if (!out || !weapons || (weapons >> HC_WEAPONS)) return HC_INVALID_ARGUMENT;
    uint32_t voice_begin = streamed_voice ? HC_SATURN_PACKED_VOICE_PCM_BEGIN : HC_SATURN_PORTAL_PCM_BEGIN;
    uint32_t voice_end = streamed_voice ? HC_SATURN_PACKED_VOICE_PCM_END : HC_SATURN_MENU_PCM_BEGIN;
    uint32_t feedback_begin = streamed_voice ? HC_SATURN_PACKED_FEEDBACK_PCM_BEGIN : 0u;
    uint32_t feedback_end = streamed_voice ? HC_SATURN_PACKED_FEEDBACK_PCM_END : 0u;
    uint32_t game_end = streamed_voice ? HC_SATURN_PACKED_FEEDBACK_PCM_BEGIN : HC_SATURN_PORTAL_PCM_BEGIN;
    uint32_t charge_reserve = plasma_charge ? HC_SATURN_CHARGE_DIRECT_HALF_BYTES : 0u;
    uint32_t grenade_reserve = (weapons & (1u << HC_ROCKET_LAUNCHER)) ?
        HC_SATURN_REQUIRED_GRENADE_ROCKET_SHARED_BYTES : HC_SATURN_REQUIRED_GRENADE_BYTES;
    uint32_t total_game = game_end - HC_SATURN_GAME_PCM_BEGIN;
    unsigned wep_count = 0u;
    for (unsigned w = 0u; w < HC_WEAPONS; ++w)
        if (weapons & (1u << w)) ++wep_count;
    if (wep_count >= 6u) {
        grenade_reserve = (weapons & (1u << HC_ROCKET_LAUNCHER)) ?
            HC_SATURN_REQUIRED_GRENADE_8BIT_SHARED_BYTES : HC_SATURN_REQUIRED_GRENADE_8BIT_BYTES;
    } else if (charge_reserve + grenade_reserve >= total_game ||
        (plasma_charge && total_game - charge_reserve - grenade_reserve < 114688u) ||
        ((weapons & (1u << HC_SHOTGUN)) && wep_count >= 2u) ||
        wep_count >= 4u) {
        grenade_reserve = HC_SATURN_REQUIRED_GRENADE_HALF_BYTES;
    }
    if (charge_reserve + grenade_reserve >= total_game) return HC_CAPACITY;
    uint32_t weapon_end = (game_end - charge_reserve - grenade_reserve) & ~UINT32_C(31);
    if (weapon_end <= HC_SATURN_GAME_PCM_BEGIN) return HC_CAPACITY;
    *out = (HcSaturnMatchSfxLayout){
        .weapon_begin = HC_SATURN_GAME_PCM_BEGIN,
        .weapon_end = weapon_end,
        .charge_reserve = charge_reserve,
        .grenade_reserve = grenade_reserve,
        .feedback_begin = feedback_begin,
        .feedback_end = feedback_end,
        .voice_begin = voice_begin,
        .voice_end = voice_end
    };
    return HC_OK;
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_sfx_player_init(HcSaturnSfxPlayer *player, const HcSaturnSfxPlayer *config) {
    if (!player || !config || !config->map || !config->read || !config->scratch ||
        (uintptr_t)config->scratch % 32 || config->scratch_bytes < HC_GAME_SFX_SECTOR ||
        !config->channels || config->channels > JO_SOUND_MAX_CHANNEL ||
        config->first_channel > JO_SOUND_MAX_CHANNEL - config->channels ||
        config->sound_offset < HC_SATURN_GAME_PCM_BEGIN || config->sound_offset >= HC_SATURN_PORTAL_PCM_BEGIN ||
        config->sound_offset % 32 || !config->slot_bytes || config->slot_bytes % 32 ||
        config->slot_bytes > (HC_SATURN_PORTAL_PCM_BEGIN - config->sound_offset) / config->channels ||
        (config->first_channel <= HC_SATURN_PORTAL_CHANNEL &&
         config->first_channel + config->channels > HC_SATURN_PORTAL_CHANNEL))
        return HC_INVALID_ARGUMENT;
#if defined(JO_COMPILE_WITH_AUDIO_DRIVER_SUPPORT) || defined(JO_COMPILE_WITH_AUDIO_DSP_SUPPORT)
    return HC_UNSUPPORTED_VERSION;
#else
    for (unsigned i = 0; i < config->channels; ++i) {
        if (jo_audio_is_channel_playing((unsigned char)(config->first_channel + i))) return HC_NOT_READY;
    }
    *player = *config;
    return HC_OK;
#endif
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_sfx_play(HcSaturnSfxPlayer *player, const HcSaturnSfxSelection *selection) {
    HcGameSfxBinding bindings[JO_SOUND_MAX_CHANNEL];
    jo_sound sounds[JO_SOUND_MAX_CHANNEL] = {{0}};
    unsigned char channels[JO_SOUND_MAX_CHANNEL];
    uint32_t first, count;
    unsigned wanted = 0, free_channels = 0;
    HcStatus status;
    if (!player || !player->map || !player->read || !selection || selection->volume > JO_MAX_AUDIO_VOLUME)
        return HC_INVALID_ARGUMENT;
    status = hc_game_sfx_range(player->map, selection->subject, selection->event, &first, &count);
    if (status != HC_OK) return status;
    for (uint32_t i = 0; i < count; ++i) {
        HcGameSfxBinding binding;
        status = hc_game_sfx_binding_at(player->map, first + i, &binding);
        if (status != HC_OK) return status;
        if (!matches(&binding, selection)) continue;
        if (wanted == player->channels) return HC_CAPACITY;
        bindings[wanted++] = binding;
    }
    if (!wanted) return HC_MISSING_SOURCE;
    for (unsigned i = 0; i < player->channels && free_channels < wanted; ++i) {
        unsigned char channel = (unsigned char)(player->first_channel + i);
        if (!jo_audio_is_channel_playing(channel)) channels[free_channels++] = channel;
    }
    if (free_channels != wanted) return HC_CAPACITY;
    for (unsigned i = 0; i < wanted; ++i) {
        const HcGameSfxBinding *binding = &bindings[i];
        uint32_t destination = player->sound_offset + (channels[i] - player->first_channel) * player->slot_bytes;
        status = upload_sound(player, binding, destination, player->slot_bytes, &sounds[i]);
        if (status != HC_OK) return status;
        sounds[i].volume = selection->volume;
        sounds[i].pan = selection->pan;
    }
    /* Resident offsets bypass the SDK's dynamic pointer-keyed PCM cache.
       A reused CD buffer cannot accidentally replay earlier sample bytes. */
    for (unsigned i = 0; i < wanted; ++i) jo_audio_play_sound_on_channel(&sounds[i], channels[i]);
    return HC_OK;
}

void hc_saturn_sfx_stop(HcSaturnSfxPlayer *player) {
    if (!player || !player->map) return;
    for (unsigned i = 0; i < player->channels; ++i)
        jo_audio_stop_channel((unsigned char)(player->first_channel + i));
    player->map = NULL;
}

enum { WEAPON_VOLUME = JO_MAX_AUDIO_VOLUME-14, PLASMA_CHARGED = 0, PLASMA_DRY = 1, PLASMA_MISFIRE = 2 };
enum {
    SHOTGUN_RELOAD_ENTER, SHOTGUN_RELOAD_INSERT, SHOTGUN_RELOAD_EXIT_EMPTY, SHOTGUN_RELOAD_EXIT_FULL,
    SHOTGUN_DRY, SHOTGUN_MELEE
};
_Static_assert(HC_SATURN_WEAPON_CHANNEL+HC_SATURN_WEAPON_CHANNELS <= HC_SATURN_GRENADE_CHANNEL,
               "Weapon voices must be disjoint from grenade voices");
_Static_assert(HC_SATURN_WEAPON_CHANNELS <= 8, "Weapon voice masks must fit in one byte");

__attribute__((optimize("Os"), noinline))
static HcStatus register_weapon_clip(HcSaturnWeaponAudio *audio, HcGameSfxBinding *loaded,
                                     uint8_t *fire_used, uint8_t *fixed_rate,
                                     const HcGameSfxBinding *binding, uint8_t is_fire, uint8_t is_fixed,
                                     uint8_t *out)
{
    for (unsigned i = 0; i < audio->clip_count; ++i) {
        if (binding->offset != loaded[i].offset) continue;
        if (binding->bytes != loaded[i].bytes || binding->crc32 != loaded[i].crc32) return HC_INTEGRITY;
        fire_used[i] |= is_fire;
        fixed_rate[i] |= is_fixed;
        *out = (uint8_t)i;
        return HC_OK;
    }
    if (audio->clip_count == HC_SATURN_WEAPON_CLIPS) return HC_CAPACITY;
    unsigned slot = audio->clip_count++;
    loaded[slot] = *binding;
    fire_used[slot] = is_fire;
    fixed_rate[slot] = is_fixed;
    *out = (uint8_t)slot;
    return HC_OK;
}

__attribute__((optimize("Os"), noinline))
static HcStatus scan_weapon_cue(HcSaturnWeaponAudio *audio, const HcSaturnSfxPlayer *source,
                                HcGameSfxBinding *loaded, uint8_t *fire_used, uint8_t *fixed_rate,
                                HcSaturnWeaponCue *cue, unsigned weapon, HcGameSfxEvent event,
                                unsigned trigger, uint8_t is_fire, uint8_t is_fixed)
{
    uint32_t first, count;
    HcGameSfxBinding first_match = {0}, shortest = {0};
    bool has_first = false, single_part = true;
    HcStatus status = hc_game_sfx_range(source->map,weapon,event,&first,&count);
    if (status != HC_OK) return status;
    for (uint32_t i = 0; i < count; ++i) {
        HcGameSfxBinding binding;
        status = hc_game_sfx_binding_at(source->map,first+i,&binding);
        if (status != HC_OK) return status;
        if ((trigger != UINT32_MAX && binding.trigger != trigger) ||
            (weapon == HC_SHOTGUN && binding.source_frame)) continue;
        if (!has_first) {
            first_match = shortest = binding;
            has_first = true;
        } else {
            if (binding.part != first_match.part) single_part = false;
            if (binding.bytes < shortest.bytes) shortest = binding;
        }
    }
    if (!has_first) return HC_MISSING_SOURCE;
    if (single_part) {
        status = register_weapon_clip(audio,loaded,fire_used,fixed_rate,&shortest,is_fire,is_fixed,&cue->clips[0]);
        if (status != HC_OK) return status;
        cue->parts = 1;
        return HC_OK;
    }
    HcSaturnSfxSelection selection = {.trigger = first_match.trigger,.effect = first_match.effect,
        .pitch_range = first_match.pitch_range,.permutation = first_match.permutation,
        .source_frame = first_match.source_frame};
    uint32_t last_part = 0;
    for (uint32_t i = 0; i < count; ++i) {
        HcGameSfxBinding binding;
        status = hc_game_sfx_binding_at(source->map,first+i,&binding);
        if (status != HC_OK) return status;
        if (!matches(&binding,&selection)) continue;
        if (cue->parts == HC_SATURN_WEAPON_PARTS) return HC_CAPACITY;
        if (cue->parts && binding.part <= last_part) return HC_INTEGRITY;
        uint8_t clip_idx = 0u;
        status = register_weapon_clip(audio,loaded,fire_used,fixed_rate,&binding,is_fire,is_fixed,&clip_idx);
        if (status != HC_OK) return status;
        last_part = binding.part;
        bool dup = false;
        for (unsigned k = 0u; k < cue->parts; ++k)
            if (cue->clips[k] == clip_idx) { dup = true; break; }
        if (!dup) cue->clips[cue->parts++] = clip_idx;
    }
    return cue->parts ? HC_OK : HC_MISSING_SOURCE;
}

static uint32_t weapon_clip_half_size(const HcGameSfxBinding *binding)
{
    uint32_t frames = (binding->bytes - 32u) / 2u;
    uint32_t pcm = hc_game_sfx_half_rate_frames(frames) * 2u;
    return (pcm + 31u) & ~UINT32_C(31);
}

static uint32_t weapon_clip_half8_size(const HcGameSfxBinding *binding, uint8_t is_fixed)
{
    uint32_t frames = (binding->bytes - 32u) / 2u;
    uint32_t out_frames = is_fixed ? frames : hc_game_sfx_half_rate_frames(frames);
    out_frames = (out_frames + 1u) & ~UINT32_C(1);
    return (out_frames + 31u) & ~UINT32_C(31);
}

static uint32_t weapon_clip_compact8_size(const HcGameSfxBinding *binding, uint8_t is_fixed)
{
    uint32_t frames = (binding->bytes - 32u) / 2u;
    uint32_t src_rate = is_fixed ? 11025u : 22050u;
    uint32_t out_frames = (uint32_t)(((uint64_t)frames * 8000u + src_rate / 2u) / src_rate);
    out_frames = (out_frames + 1u) & ~UINT32_C(1);
    return (out_frames + 31u) & ~UINT32_C(31);
}

__attribute__((optimize("Os"), noinline))
static HcStatus scan_optional_cue(HcSaturnWeaponAudio *audio, const HcSaturnSfxPlayer *source,
                                  HcGameSfxBinding *loaded, uint8_t *fire_used, uint8_t *fixed_rate,
                                  HcSaturnWeaponCue *cue, unsigned subject, HcGameSfxEvent event,
                                  unsigned trigger, uint8_t is_fire)
{
    HcStatus status = scan_weapon_cue(audio, source, loaded, fire_used, fixed_rate,
                                      cue, subject, event, trigger, is_fire, 0u);
    if (status == HC_MISSING_SOURCE) {
        *cue = (HcSaturnWeaponCue){0};
        return HC_OK;
    }
    return status;
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_weapon_audio_prepare_range(HcSaturnWeaponAudio *out, const HcSaturnSfxPlayer *source,
                                              uint16_t weapons, uint32_t pcm_begin, uint32_t pcm_end)
{
    HcSaturnWeaponAudio audio = {0};
    HcGameSfxBinding loaded[HC_SATURN_WEAPON_CLIPS];
    uint8_t fire_used[HC_SATURN_WEAPON_CLIPS] = {0};
    uint8_t fixed_rate[HC_SATURN_WEAPON_CLIPS] = {0};
    if (!out || !source || !source->map || !source->read || !source->scratch ||
        ((uintptr_t)source->scratch & 31u) || !weapons || (weapons >> HC_WEAPONS) ||
        pcm_begin < HC_SATURN_GAME_PCM_BEGIN || pcm_end <= pcm_begin || pcm_end > HC_SATURN_PCM_END ||
        ((pcm_begin | pcm_end) & 31u))
        return HC_INVALID_ARGUMENT;
    if (out->ready) return HC_NOT_READY;
#if defined(JO_COMPILE_WITH_AUDIO_DRIVER_SUPPORT) || defined(JO_COMPILE_WITH_AUDIO_DSP_SUPPORT)
    return HC_UNSUPPORTED_VERSION;
#endif
    for (unsigned channel = 0; channel < HC_SATURN_WEAPON_CHANNELS; ++channel)
        if (jo_audio_is_channel_playing(HC_SATURN_WEAPON_CHANNEL+channel)) return HC_NOT_READY;
    for (unsigned weapon = 0; weapon < HC_WEAPONS; ++weapon) {
        if (!(weapons & (1u << weapon))) continue;
        HcGameSfxEvent fire = HC_SFX_FIRE;
        if (weapon == HC_FLAMETHROWER) {
            uint32_t f_first = 0u, f_count = 0u;
            if (hc_game_sfx_range(source->map, HC_FLAMETHROWER, HC_SFX_FIRE, &f_first, &f_count) != HC_OK || !f_count)
                fire = HC_SFX_DETONATE;
        }
        uint8_t is_fixed = weapon == HC_SNIPER_RIFLE ? 1u : 0u;
        HcStatus status = scan_weapon_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.fire[weapon],
                                          weapon,fire,weapon == HC_PLASMA_PISTOL ? 0u : UINT32_MAX,1u,is_fixed);
        if (status != HC_OK) return status;
        if (weapon == HC_SHOTGUN) {
            static const HcGameSfxEvent roles[] = {HC_SFX_RELOAD_ENTER, HC_SFX_RELOAD_EMPTY, HC_SFX_RELOAD_EXIT_EMPTY,
                HC_SFX_RELOAD_EXIT_FULL, HC_SFX_DRY, HC_SFX_MELEE};
            _Static_assert(sizeof(roles)/sizeof(*roles) == HC_SATURN_SHOTGUN_EXTRA_CUES,
                           "Shotgun source cue inventory differs");
            for (unsigned i = 0; i < HC_SATURN_SHOTGUN_EXTRA_CUES; ++i) {
                status = scan_weapon_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.shotgun[i],
                                         weapon,roles[i],0u,0u,0u);
                if (status != HC_OK) return status;
            }
            status = scan_optional_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.shotgun_pump,
                                       weapon,HC_SFX_ANIMATION_FIRE,0u,0u);
            if (status != HC_OK) return status;
        }
        if (weapon == HC_ROCKET_LAUNCHER) {
            status = scan_weapon_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.rocket_detonate,
                                     weapon,HC_SFX_DETONATE,0u,0u,0u);
            if (status != HC_OK) return status;
        }
        if (weapon == HC_NEEDLER) {
            status = scan_optional_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.needler_detonate,
                                       weapon,HC_SFX_DETONATE,0u,0u);
            if (status == HC_OK)
                status = scan_optional_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.needler_supercombine,
                                           weapon,HC_SFX_SUPERCOMBINE,0u,0u);
            if (status != HC_OK) return status;
        }
        if (weapon == HC_FUEL_ROD) {
            status = scan_optional_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.fuel_rod_detonate,
                                       weapon,HC_SFX_DETONATE,0u,0u);
            if (status != HC_OK) return status;
        }
        if (weapon == HC_PLASMA_RIFLE) {
            status = scan_optional_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.plasma_rifle_overheat,
                                       weapon,HC_SFX_MISFIRE,0u,0u);
            if (status != HC_OK) return status;
        }
        if (weapon != HC_PLASMA_PISTOL) continue;
        status = scan_weapon_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.plasma[PLASMA_CHARGED],
                                 weapon,HC_SFX_FIRE,1u,1u,0u);
        if (status == HC_OK)
            status = scan_weapon_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.plasma[PLASMA_DRY],
                                     weapon,HC_SFX_DRY,0u,0u,0u);
        if (status == HC_OK)
            status = scan_weapon_cue(&audio,source,loaded,fire_used,fixed_rate,&audio.plasma[PLASMA_MISFIRE],
                                     weapon,HC_SFX_MISFIRE,0u,0u,0u);
        if (status != HC_OK) return status;
    }
    if (!audio.shotgun[SHOTGUN_MELEE].parts) {
        HcStatus status = scan_optional_cue(&audio, source, loaded, fire_used, fixed_rate,
                                            &audio.shotgun[SHOTGUN_MELEE], HC_SHOTGUN, HC_SFX_MELEE, 0u, 0u);
        if (status != HC_OK) return status;
    }
    /* Load per-map vehicle weapons & engine/turret loops whenever present on this map's page. */
    {
        static const HcGameSfxEvent veh_events[HC_SATURN_VEH_SFX_COUNT] = {
            HC_SFX_VEH_CHAINGUN_FIRE, HC_SFX_VEH_SCORPION_RUMBLE,
            HC_SFX_VEH_SCORPION_ENGINE, HC_SFX_VEH_WARTHOG_ENGINE,
            HC_SFX_VEH_GHOST_ENGINE, HC_SFX_VEH_BANSHEE_ENGINE, HC_SFX_VEH_TURRET_LOOP
        };
        for (unsigned v = 0u; v < HC_SATURN_VEH_SFX_COUNT; ++v) {
            HcStatus status = scan_optional_cue(&audio, source, loaded, fire_used, fixed_rate,
                                                &audio.vehicle[v], HC_SFX_VEHICLE, veh_events[v], 0u,
                                                v == HC_SATURN_VEH_SFX_CHAINGUN ? 1u : 0u);
            if (status != HC_OK) return status;
        }
        const bool has_hog = audio.vehicle[HC_SATURN_VEH_SFX_WARTHOG_ENGINE].parts != 0u;
        const bool has_tank = audio.vehicle[HC_SATURN_VEH_SFX_SCORPION_ENGINE].parts != 0u;
        const bool has_ghost = audio.vehicle[HC_SATURN_VEH_SFX_GHOST_ENGINE].parts != 0u;
        const bool has_banshee = audio.vehicle[HC_SATURN_VEH_SFX_BANSHEE_ENGINE].parts != 0u;
        const bool has_turret = audio.vehicle[HC_SATURN_VEH_SFX_TURRET_LOOP].parts != 0u;
        const struct {
            bool needed;
            HcSaturnWeaponCue *cue;
            unsigned subject;
            HcGameSfxEvent event;
            unsigned trigger;
            uint8_t is_fire;
        } veh_deps[] = {
            { has_turret, &audio.plasma[PLASMA_CHARGED], HC_PLASMA_PISTOL, HC_SFX_FIRE, 1u, 1u },
            { has_tank || has_hog, &audio.rocket_detonate, HC_ROCKET_LAUNCHER, HC_SFX_DETONATE, 0u, 0u },
            { has_hog, &audio.fire[HC_ROCKET_LAUNCHER], HC_ROCKET_LAUNCHER, HC_SFX_FIRE, UINT32_MAX, 1u },
            { has_ghost || has_banshee, &audio.fire[HC_PLASMA_RIFLE], HC_PLASMA_RIFLE, HC_SFX_FIRE, UINT32_MAX, 1u },
            { has_banshee, &audio.fire[HC_FUEL_ROD], HC_FUEL_ROD, HC_SFX_FIRE, UINT32_MAX, 1u },
            { has_banshee, &audio.fuel_rod_detonate, HC_FUEL_ROD, HC_SFX_DETONATE, 0u, 0u }
        };
        for (unsigned d = 0u; d < sizeof(veh_deps) / sizeof(veh_deps[0]); ++d) {
            if (!veh_deps[d].needed || veh_deps[d].cue->parts) continue;
            HcStatus status = scan_optional_cue(&audio, source, loaded, fire_used, fixed_rate,
                                                veh_deps[d].cue, veh_deps[d].subject, veh_deps[d].event,
                                                veh_deps[d].trigger, veh_deps[d].is_fire);
            if (status != HC_OK) return status;
        }
    }
    uint32_t budget = pcm_end - pcm_begin;
    uint32_t bytes_full = 0, bytes_aux_half = 0, bytes_all_half = 0;
    uint32_t bytes_half8 = 0, bytes_compact8 = 0;
    for (unsigned i = 0; i < audio.clip_count; ++i) {
        uint32_t full = (loaded[i].bytes - 32u + 31u) & ~UINT32_C(31);
        uint32_t half = fixed_rate[i] ? full : weapon_clip_half_size(&loaded[i]);
        uint32_t half8 = weapon_clip_half8_size(&loaded[i], fixed_rate[i]);
        uint32_t comp8 = weapon_clip_compact8_size(&loaded[i], fixed_rate[i]);
        bytes_full += full;
        bytes_aux_half += fire_used[i] ? full : half;
        bytes_all_half += half;
        bytes_half8 += half8;
        bytes_compact8 += comp8;
    }
    unsigned tier = HC_GAME_SFX_TIER_FULL;
    uint32_t expected_total = bytes_full;
    if (bytes_full > budget) {
        if (bytes_aux_half <= budget) { tier = HC_GAME_SFX_TIER_AUX_HALF; expected_total = bytes_aux_half; }
        else if (bytes_all_half <= budget) { tier = HC_GAME_SFX_TIER_ALL_HALF; expected_total = bytes_all_half; }
        else if (bytes_half8 <= budget) { tier = HC_GAME_SFX_TIER_ALL_HALF_8BIT; expected_total = bytes_half8; }
        else if (bytes_compact8 <= budget) { tier = HC_GAME_SFX_TIER_COMPACT_8BIT; expected_total = bytes_compact8; }
        else return HC_CAPACITY;
    }
    /* Choose the existing compact tier when extra animation audio can fit.
       The base inventory takes precedence on every map. */
    if ((weapons & (1u << HC_NEEDLER)) && bytes_compact8 <= budget) {
        tier = HC_GAME_SFX_TIER_COMPACT_8BIT;
        expected_total = bytes_compact8;
    }
    if (pcm_begin + expected_total > HC_SATURN_MATCH_GRENADE_PCM_BEGIN) {
        for (unsigned i = 0; i < HC_SATURN_GRENADE_CHANNELS; ++i)
            if (jo_audio_is_channel_playing((unsigned char)(HC_SATURN_GRENADE_CHANNEL+i))) return HC_NOT_READY;
    }
    HcStatus upload_status = HC_CAPACITY;
    for (; tier <= HC_GAME_SFX_TIER_COMPACT_8BIT; ++tier) {
        audio.resident_bytes = 0u;
        audio.half_rate_clips = 0u;
        memset(audio.clips, 0, sizeof(audio.clips));
        upload_status = HC_OK;
        for (unsigned i = 0; i < audio.clip_count; ++i) {
            SfxUploadMode mode = UPLOAD_FULL_16;
            if (tier == HC_GAME_SFX_TIER_COMPACT_8BIT) mode = UPLOAD_COMPACT_8;
            else if (tier == HC_GAME_SFX_TIER_ALL_HALF_8BIT) mode = UPLOAD_HALF_8;
            else if (tier == HC_GAME_SFX_TIER_ALL_HALF ||
                     (tier == HC_GAME_SFX_TIER_AUX_HALF && !fire_used[i])) mode = UPLOAD_HALF_16;
            bool used_half = false;
            uint32_t remaining = budget - audio.resident_bytes;
            upload_status = upload_sound_mode(source, &loaded[i], pcm_begin + audio.resident_bytes,
                                              remaining, mode, &audio.clips[i], &used_half);
            if (upload_status != HC_OK) break;
            uint32_t size = (audio.clips[i].data_length + 31u) & ~UINT32_C(31);
            if (size > remaining) {
                upload_status = HC_CAPACITY;
                break;
            }
            audio.clips[i].volume = WEAPON_VOLUME;
            audio.clip_offsets[i] = loaded[i].offset;
            audio.resident_bytes += size;
            if (used_half) ++audio.half_rate_clips;
        }
        if (upload_status != HC_CAPACITY) break;
    }
    if (upload_status != HC_OK) return upload_status;
    /* Keep the permanent shot bank resident. Reserve up to two bounded
       playback slots for actions copied from the cartridge on demand. */
    if (audio.clip_count < HC_SATURN_WEAPON_CLIPS) {
        uint32_t room = (budget - audio.resident_bytes) & ~31u;
        unsigned slots = room >= 38016u ? 2u : (room >= 12288u);
        if (slots) {
            unsigned stride = (room / slots) & ~31u;
            if (stride > 31744u) stride = 31744u;
            audio.action_base = pcm_begin + audio.resident_bytes;
            audio.action_stride = (uint16_t)stride;
            audio.action_slots = (uint8_t)slots;
            audio.resident_bytes += slots * stride;
        }
    }
    audio.pcm_begin = pcm_begin;
    audio.upload_tier = (uint8_t)tier;
    audio.veh_loop_slot = 0xFFu;
    audio.ready = 1;
    *out = audio;
    return HC_OK;
}

HcStatus hc_saturn_weapon_audio_prepare(HcSaturnWeaponAudio *out, const HcSaturnSfxPlayer *source,
                                        uint16_t weapons)
{
    return hc_saturn_weapon_audio_prepare_range(out,source,weapons,
                                                HC_SATURN_GAME_PCM_BEGIN,HC_SATURN_PORTAL_PCM_BEGIN);
}

static uint8_t action_voices[2];
static bool weapon_channels_protected(const HcSaturnWeaponAudio *audio, unsigned first, unsigned parts)
{
    return (audio->protected_channels & (((1u<<parts)-1u)<<first)) != 0;
}

static bool weapon_channels_playing(unsigned first, unsigned parts)
{
    for (unsigned i = 0; i < parts; ++i)
        if (jo_audio_is_channel_playing((unsigned char)(HC_SATURN_WEAPON_CHANNEL+first+i))) return true;
    return false;
}

static HcStatus play_weapon_cue(HcSaturnWeaponAudio *audio, const HcSaturnWeaponCue *cue,
                                HcCollisionPoint position, bool local, unsigned char volume_override)
{
    const unsigned parts = cue->parts;
    if (!parts) return HC_MISSING_SOURCE;
    if (parts > HC_SATURN_WEAPON_PARTS) return HC_INTEGRITY;
    const unsigned starts = HC_SATURN_WEAPON_CHANNELS - parts + 1u;
    unsigned first = audio->next_channel % starts;
    unsigned scanned = 0;
    while (scanned < starts && (weapon_channels_protected(audio,first,parts) || weapon_channels_playing(first,parts))) {
        first = (first+1u)%starts;
        ++scanned;
    }
    if (scanned == starts) {
        /* Prefer a non-blast voice when sustained fire fills the pool. Never
           take an engine or charge channel and fall back to the original
           rotation when all eligible channels are playing detonations. */
        for (unsigned n = 0; n < starts; ++n) {
            const unsigned mask = ((1u << parts)-1u) << first;
            if (!((audio->blast_mask | action_voices[0] | action_voices[1]) & mask) && !weapon_channels_protected(audio,first,parts)) break;
            first = (first+1u)%starts;
        }
        unsigned available = 0;
        while (available < starts && weapon_channels_protected(audio,first,parts)) {
            first = (first+1u)%starts;
            ++available;
        }
        if (available == starts) return HC_CAPACITY;
    }
    const unsigned channel = HC_SATURN_WEAPON_CHANNEL+first;
    if (scanned == starts) {
        /* Retire every part of a displaced cue together. */
        unsigned stop_mask = 0;
        for (unsigned part = 0; part < parts; ++part)
            stop_mask |= audio->voice_group[first+part];
        for (unsigned i = 0; i < HC_SATURN_WEAPON_CHANNELS; ++i)
            if (stop_mask & (1u << i)) jo_audio_stop_channel((unsigned char)(HC_SATURN_WEAPON_CHANNEL+i));
        ++audio->replaced;
    }
    const unsigned assigned = ((1u << parts)-1u) << first;
    action_voices[0] &= (uint8_t)~assigned;
    action_voices[1] &= (uint8_t)~assigned;
    audio->blast_mask &= (uint8_t)~assigned;
    if (cue == &audio->needler_supercombine)
        audio->blast_mask |= (uint8_t)assigned;
    /* A completed part can be reused while the old cue's tail still plays. */
    for (unsigned i = 0; i < HC_SATURN_WEAPON_CHANNELS; ++i)
        audio->voice_group[i] &= (uint8_t)~assigned;
    for (unsigned part = 0; part < parts; ++part) {
        audio->voice_group[first+part] = (uint8_t)assigned;
        jo_sound sound = audio->clips[cue->clips[part]];
        if (volume_override) sound.volume = volume_override;
        if (!local) spatial_attenuate(position, sound.volume, &sound.volume, &sound.pan);
        jo_audio_play_sound_on_channel(&sound, (unsigned char)(channel+part));
    }
    audio->next_channel = (uint8_t)((first+parts)%HC_SATURN_WEAPON_CHANNELS);
    return HC_OK;
}

/* Cache the map's own animation sounds. The scratch at the end of
   expansion RAM is handed back to the viewmodel loader before play. */
typedef struct {
    const uint16_t *samples;
    uint16_t bytes, rate;
    uint32_t offset;
} ActionPcm;
static ActionPcm actions[HC_WEAPONS][3];
static const ActionPcm *playing_action[2];
volatile uint32_t hc_action_audio[8];

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_action_cache_open(HcSaturnWeaponAudio *audio, HcBuffer *cart,
                                     unsigned map_index, unsigned primary)
{
    memset(actions,0,sizeof(actions));
    memset(playing_action,0,sizeof(playing_action));
    memset(action_voices,0,sizeof(action_voices));
    for (unsigned i=0;i<8;++i) hc_action_audio[i]=0;
    if (!cart || !cart->data || !audio || !audio->ready || !audio->action_slots) return HC_OK;
    /* Leave two complete solo poses and their sector padding for the next loader. */
    const size_t reserve = 2u * (56u*1024u+2048u);
    size_t at = (cart->used + 31u) & ~(size_t)31u;
    if (at > cart->capacity || reserve > cart->capacity-at) return HC_OK;
    const size_t end = (cart->capacity-reserve) & ~(size_t)31u;
    uint8_t *scratch = (uint8_t *)cart->data + end;
    HcSaturnDiscFile file = {0};
    HcGameSfxMap view;
    HcStatus status = hc_saturn_disc_open(&file,"MATCHSFX.HCA");
    if (status != HC_OK) return status;
    status = hc_saturn_sfx_read_map(&file,map_index,(HcBuffer){scratch,16384u,0},&view);
    const HcSaturnSfxPlayer source = {.map=&view,.read=hc_saturn_sfx_disc_read,.context=&file,
        .scratch=scratch+16384u,.scratch_bytes=81920u};
    hc_action_audio[0]=end-at;
    hc_action_audio[1]=audio->action_stride;
    const HcGameSfxEvent roles[] = {HC_SFX_MELEE,HC_SFX_RELOAD_EMPTY,HC_SFX_RELOAD_FULL};
    for (unsigned n=0; status==HC_OK && n<HC_WEAPONS+2u; ++n) {
        unsigned w = !n ? primary : n==1 ? HC_NEEDLER : n-2u;
        if (w>=HC_WEAPONS || w==HC_SHOTGUN || (n && w==primary) || (n>1 && w==HC_NEEDLER)) continue;
        for (unsigned k=0;k<3u;++k) {
            uint32_t first=0,count=0;
            status=hc_game_sfx_range(&view,w,roles[k],&first,&count);
            if (status==HC_MISSING_SOURCE) { status=HC_OK; continue; }
            if (status!=HC_OK) break;
            HcGameSfxBinding b={0};
            for (unsigned i=0;i<count;++i) {
                HcGameSfxBinding next;
                status=hc_game_sfx_binding_at(&view,first+i,&next);
                if (status!=HC_OK) break;
                if (next.trigger || next.source_frame || next.part) continue;
                if (!b.bytes || next.bytes<b.bytes) b=next;
            }
            if (status!=HC_OK) break;
            if (!b.bytes) continue;
            ActionPcm *out=&actions[w][k];
            for (unsigned j=0;j<HC_WEAPONS && !out->samples;++j)
                for (unsigned l=0;l<3u;++l)
                    if (actions[j][l].samples && actions[j][l].offset==b.offset) *out=actions[j][l];
            if (!out->samples) {
                if (end-at<2048u) continue;
                uint32_t room = end-at < audio->action_stride ? (uint32_t)(end-at) : audio->action_stride;
                jo_sound temp={0};
                status=upload_sound_mode(&source,&b,audio->action_base,room,UPLOAD_ACTION_8,&temp,NULL);
                if (status==HC_CAPACITY) { status=HC_OK; continue; }
                if (status!=HC_OK) break;
                if (temp.mode!=JoSoundMono8Bit || (temp.data_length&1u) || temp.data_length>room) {
                    status=HC_INTEGRITY; break;
                }
                uint16_t *dst=(uint16_t *)((uint8_t *)cart->data+at);
                const volatile uint16_t *pcm=(const volatile uint16_t *)(JO_SOUND_RAM+audio->action_base);
                for (unsigned i=0;i<temp.data_length/2u;++i) dst[i]=pcm[i];
                *out=(ActionPcm){dst,(uint16_t)temp.data_length,temp.sample_rate,b.offset};
                at+=(temp.data_length+31u)&~31u;
            }
            hc_action_audio[k+2u]|=1u<<w;
        }
    }
    hc_saturn_disc_close(&file);
    if (status==HC_OK) cart->used=at;
    return status;
}

__attribute__((optimize("Os"), noinline))
static HcStatus play_action(HcSaturnWeaponAudio *audio, const HcMatchEvent *event, bool local)
{
    const unsigned kind=event->kind==HC_MATCH_MELEE ? 0u : event->reload_partial ? 2u : 1u;
    const ActionPcm *pcm=&actions[event->weapon][kind];
    if (!pcm->samples || !audio->action_slots) { ++hc_action_audio[7]; return HC_OK; }
    if (pcm->bytes>audio->action_stride || audio->action_slots>2u) return HC_INTEGRITY;
    unsigned idx=audio->action_slots;
    for (unsigned i=0;i<audio->action_slots;++i) {
        if (playing_action[i]==pcm) { idx=i; break; }
        bool busy=false;
        for (unsigned c=0;c<HC_SATURN_WEAPON_CHANNELS;++c)
            if ((action_voices[i]&(1u<<c)) && weapon_channels_playing(c,1u)) busy=true;
        if (!busy) idx=i;
    }
    if (idx==audio->action_slots) {
        if (!local && event->actor >= audio->action_humans) { ++hc_action_audio[7]; return HC_OK; }
        idx=0u;
        for (unsigned c=0;c<HC_SATURN_WEAPON_CHANNELS;++c)
            if ((action_voices[idx]&(1u<<c)) && !weapon_channels_protected(audio,c,1u)) jo_audio_stop_channel((unsigned char)(HC_SATURN_WEAPON_CHANNEL+c));
    }
    const uint32_t dst=audio->action_base+idx*audio->action_stride;
    if (playing_action[idx]!=pcm) {
        volatile uint16_t *out=(volatile uint16_t *)(JO_SOUND_RAM+dst);
        for (unsigned j=0;j<pcm->bytes/2u;++j) out[j]=pcm->samples[j];
        playing_action[idx]=pcm;
        action_voices[idx]=0;
    }
    const uint8_t id=HC_SATURN_WEAPON_CLIPS-1u;
    audio->clips[id]=(jo_sound){.mode=JoSoundMono8Bit,.resident=dst+1u,.data_length=pcm->bytes,
                                .sample_rate=pcm->rate,.volume=JO_MAX_AUDIO_VOLUME-7};
    HcSaturnWeaponCue cue={{id,0},1};
    HcStatus status=play_weapon_cue(audio,&cue,event->position,local,0);
    if (status==HC_OK) {
        const unsigned channel=(audio->next_channel+HC_SATURN_WEAPON_CHANNELS-1u)%HC_SATURN_WEAPON_CHANNELS;
        action_voices[idx]|=(uint8_t)(1u<<channel);
        ++hc_action_audio[kind ? 5u : 6u];
    }
    return status;
}

HcStatus hc_saturn_weapon_audio_events(HcSaturnWeaponAudio *audio, const HcMatchEvents *events)
{
    if (!audio || !events || events->count > events->capacity || (events->count && !events->items))
        return HC_INVALID_ARGUMENT;
    if (!audio->ready) return HC_NOT_READY;
    /* Service delayed Shotgun pump-action rack and Flamethrower throttle timers once per tick. */
    for (unsigned a = 0u; a < HC_ACTORS; ++a) {
        if (audio->flamethrower_wait[a]) --audio->flamethrower_wait[a];
        if (audio->shotgun_pump_wait[a] && --audio->shotgun_pump_wait[a] == 0u && audio->shotgun_pump.parts) {
            const bool local = sfx_listener.active && a == sfx_listener.human_slot;
            (void)play_weapon_cue(audio, &audio->shotgun_pump, audio->shotgun_pump_pos[a], local,
                                  (unsigned char)(WEAPON_VOLUME - 6));
        }
    }
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->kind == HC_MATCH_DIED) {
            if (event->target < HC_ACTORS) audio->shotgun_pump_wait[event->target] = 0u;
            continue;
        }
        if (event->kind == HC_MATCH_WEAPON_SELECTED) {
            if (event->actor < HC_ACTORS) audio->shotgun_pump_wait[event->actor] = 0u;
            continue;
        }
        const bool is_veh = event->vehicle_weapon != HC_VEH_WEP_NONE;
        const bool is_melee = event->kind == HC_MATCH_MELEE && !is_veh;
        const bool extra_detonate =
            (event->kind == HC_MATCH_DETONATED &&
             (event->weapon == HC_FUEL_ROD || event->weapon == HC_NEEDLER || is_veh)) ||
            event->kind == HC_MATCH_SUPERCOMBINE;
        const bool pr_overheat =
            event->weapon == HC_PLASMA_RIFLE && !is_veh &&
            (event->kind == HC_MATCH_MISFIRE || event->kind == HC_MATCH_WEAPON_OVERHEATED);
        if (event->kind != HC_MATCH_FIRED && !is_melee && event->kind != HC_MATCH_RELOAD &&
            !(event->weapon == HC_ROCKET_LAUNCHER && event->kind == HC_MATCH_DETONATED) &&
            !extra_detonate && !pr_overheat &&
            !(event->weapon == HC_PLASMA_PISTOL && !is_veh &&
              (event->kind == HC_MATCH_DRY || event->kind == HC_MATCH_MISFIRE)) &&
            !(event->weapon == HC_SHOTGUN && !is_veh &&
              (event->kind == HC_MATCH_RELOAD || event->kind == HC_MATCH_DRY)))
            continue;
        if (event->actor >= HC_ACTORS || event->weapon >= HC_WEAPONS) return HC_INTEGRITY;
        if (event->weapon != HC_SHOTGUN && (is_melee || event->kind == HC_MATCH_RELOAD)) {
            if (!is_melee && event->effect_variant != HC_RELOAD_INSERT) continue;
            HcStatus result=play_action(audio,event,sfx_listener.active && event->actor==sfx_listener.human_slot);
            if (result!=HC_OK) return result;
            continue;
        }
        const HcSaturnWeaponCue *cue = &audio->fire[event->weapon];
        unsigned char vol_override = 0u;
        if (is_melee) {
            if (event->weapon == HC_SHOTGUN) audio->shotgun_pump_wait[event->actor] = 0u;
            cue = &audio->shotgun[SHOTGUN_MELEE];
            vol_override = JO_MAX_AUDIO_VOLUME - 7;
        } else if (is_veh) {
            if (event->kind == HC_MATCH_FIRED) {
                switch ((HcVehicleWeaponId)event->vehicle_weapon) {
                case HC_VEH_WEP_SCORPION_CANNON:
                    cue = &audio->rocket_detonate;
                    vol_override = (unsigned char)(JO_MAX_AUDIO_VOLUME - 6);
                    break;
                case HC_VEH_WEP_WARTHOG_CHAINGUN:
                case HC_VEH_WEP_SCORPION_COAX:
                    cue = &audio->vehicle[HC_SATURN_VEH_SFX_CHAINGUN];
                    break;
                case HC_VEH_WEP_ROCKET_WARTHOG:
                    cue = &audio->fire[HC_ROCKET_LAUNCHER];
                    break;
                case HC_VEH_WEP_GHOST_PLASMA:
                case HC_VEH_WEP_BANSHEE_PLASMA:
                    cue = &audio->fire[HC_PLASMA_RIFLE];
                    break;
                case HC_VEH_WEP_BANSHEE_FUEL_ROD:
                    cue = &audio->fire[HC_FUEL_ROD];
                    break;
                case HC_VEH_WEP_SHADE_TURRET:
                    cue = &audio->plasma[PLASMA_CHARGED];
                    break;
                default:
                    break;
                }
            } else if (event->kind == HC_MATCH_DETONATED) {
                if (event->vehicle_weapon == HC_VEH_WEP_BANSHEE_FUEL_ROD && audio->fuel_rod_detonate.parts) {
                    cue = &audio->fuel_rod_detonate;
                } else {
                    cue = &audio->rocket_detonate;
                    if (event->vehicle_weapon == HC_VEH_WEP_SCORPION_CANNON)
                        vol_override = (unsigned char)(JO_MAX_AUDIO_VOLUME - 4);
                }
            }
        } else if (event->kind == HC_MATCH_SUPERCOMBINE) {
            vol_override = JO_MAX_AUDIO_VOLUME - 8;
            cue = audio->needler_supercombine.parts ? &audio->needler_supercombine :
                  (audio->needler_detonate.parts ? &audio->needler_detonate : &audio->rocket_detonate);
        } else if (event->kind == HC_MATCH_DETONATED) {
            if (event->weapon == HC_NEEDLER && audio->needler_detonate.parts)
                cue = &audio->needler_detonate;
            else if (event->weapon == HC_FUEL_ROD && audio->fuel_rod_detonate.parts)
                cue = &audio->fuel_rod_detonate;
            else
                cue = &audio->rocket_detonate;
        } else if (pr_overheat) {
            cue = audio->plasma_rifle_overheat.parts ? &audio->plasma_rifle_overheat : &audio->plasma[PLASMA_MISFIRE];
        } else if (event->weapon == HC_PLASMA_PISTOL) {
            if (event->effect_variant > 1) return HC_INTEGRITY;
            if (event->kind == HC_MATCH_MISFIRE && event->effect_variant) continue;
            if (event->kind == HC_MATCH_MISFIRE) cue = &audio->plasma[PLASMA_MISFIRE];
            else if (event->kind == HC_MATCH_DRY) cue = &audio->plasma[PLASMA_DRY];
            else if (event->effect_variant) cue = &audio->plasma[PLASMA_CHARGED];
        } else if (event->weapon == HC_SHOTGUN) {
            if (event->kind == HC_MATCH_DRY) {
                audio->shotgun_pump_wait[event->actor] = 0u;
                cue = &audio->shotgun[SHOTGUN_DRY];
            } else if (event->kind == HC_MATCH_RELOAD) {
                if (event->effect_variant < HC_RELOAD_ENTER || event->effect_variant > HC_RELOAD_EXIT_FULL)
                    return HC_INTEGRITY;
                audio->shotgun_pump_wait[event->actor] = 0u;
                cue = &audio->shotgun[SHOTGUN_RELOAD_ENTER + event->effect_variant - HC_RELOAD_ENTER];
                vol_override = JO_MAX_AUDIO_VOLUME - 7;
            } else if (event->kind == HC_MATCH_FIRED && audio->shotgun_pump.parts) {
                audio->shotgun_pump_wait[event->actor] = 10u;
                audio->shotgun_pump_pos[event->actor] = event->position;
            }
        } else if (event->weapon == HC_FLAMETHROWER && event->kind == HC_MATCH_FIRED) {
            if (audio->flamethrower_wait[event->actor]) {
                ++audio->fired[event->actor][event->weapon];
                continue;
            }
            audio->flamethrower_wait[event->actor] = 18u;
        }
        if (!cue->parts) {
            if (!extra_detonate && !pr_overheat && !is_veh &&
                !(is_melee && event->weapon != HC_SHOTGUN))
                ++audio->missing;
            continue;
        }
        const bool local = sfx_listener.active &&
            event->actor == sfx_listener.human_slot &&
            event->kind != HC_MATCH_DETONATED &&
            event->kind != HC_MATCH_SUPERCOMBINE;
        HcStatus status = play_weapon_cue(audio, cue, event->position, local, vol_override);
        if (status != HC_OK) return status;
        if (event->kind == HC_MATCH_FIRED) {
            ++audio->fired[event->actor][event->weapon];
            if (!is_veh && event->weapon == HC_PLASMA_PISTOL && event->effect_variant)
                ++audio->plasma_charged[event->actor];
        }
    }
    return HC_OK;
}

void hc_saturn_vehicle_audio_tick(HcSaturnWeaponAudio *audio, const HcMatch *match, unsigned viewer_slot)
{
    enum {
        VEH_LOOP_REL = HC_SATURN_WEAPON_CHANNELS - 1u,
        VEH_LOOP_CH = HC_SATURN_WEAPON_CHANNEL + VEH_LOOP_REL,
        VEH_LOOP_MASK = 1u << VEH_LOOP_REL
    };
    if (!audio || !audio->ready || !match) return;
    if (audio->veh_rumble_wait) --audio->veh_rumble_wait;
#ifdef HC_MATCH_WARTHOGS
    HcVehicleSeat seat = HC_VSEAT_NONE;
    const HcMatchWarthog *car = (match->phase == HC_MATCH_RUNNING && viewer_slot < HC_ACTORS &&
                                 match->actors[viewer_slot].alive)
        ? hc_match_vehicle_occupant(match, viewer_slot, &seat) : NULL;
    uint8_t slot = 0xFFu;
    if (car && car->source) {
        switch ((HcVehicleClass)car->source->chassis.vehicle_class) {
        case HC_VCLASS_SCORPION: slot = HC_SATURN_VEH_SFX_SCORPION_ENGINE; break;
        case HC_VCLASS_WARTHOG:  slot = HC_SATURN_VEH_SFX_WARTHOG_ENGINE; break;
        case HC_VCLASS_GHOST:    slot = HC_SATURN_VEH_SFX_GHOST_ENGINE; break;
        case HC_VCLASS_BANSHEE:  slot = HC_SATURN_VEH_SFX_BANSHEE_ENGINE; break;
        case HC_VCLASS_TURRET:   slot = HC_SATURN_VEH_SFX_TURRET_LOOP; break;
        default: break;
        }
    }
    if (slot >= HC_SATURN_VEH_SFX_COUNT || !audio->vehicle[slot].parts) {
        if (audio->veh_loop_active) {
            jo_audio_stop_channel(VEH_LOOP_CH);
            audio->protected_channels &= (uint8_t)~VEH_LOOP_MASK;
            audio->veh_loop_active = 0u;
            audio->veh_loop_slot = 0xFFu;
            audio->veh_last_rate = 0u;
        }
        return;
    }
    const jo_sound *base = &audio->clips[audio->vehicle[slot].clips[0]];
    const int32_t spd_a = car->motion.speed < 0 ? -car->motion.speed : car->motion.speed;
    const int32_t str_a = car->motion.strafe_vel < 0 ? -car->motion.strafe_vel : car->motion.strafe_vel;
    const int32_t spd = spd_a + str_a;
    const int32_t max_spd = car->source->chassis.forward_speed > 0 ? car->source->chassis.forward_speed : 16384;
    uint32_t spd_frac = spd >= max_spd ? 256u : (((uint32_t)spd << 8) / (uint32_t)max_spd);
    int16_t tdiff = (int16_t)(car->motion.turret_yaw - audio->veh_prev_turret_yaw);
    if (!audio->veh_loop_active || audio->veh_loop_slot != slot) tdiff = 0;
    audio->veh_prev_turret_yaw = car->motion.turret_yaw;
    uint32_t tabs = (uint32_t)(tdiff < 0 ? -tdiff : tdiff);
    uint32_t tur_frac = (tabs * 256u) / 400u;
    if (tur_frac > 256u) tur_frac = 256u;
    const uint32_t pitch_pct = (spd_frac * 35u + tur_frac * 20u) / 256u;
    uint16_t target_rate = (uint16_t)(base->sample_rate + (uint32_t)base->sample_rate * pitch_pct / 100u);
    target_rate = (uint16_t)((target_rate + 64u) & ~127u);
    if (target_rate < 4000u) target_rate = 4000u;
    const unsigned char target_vol = (unsigned char)((JO_MAX_AUDIO_VOLUME - 38) +
        ((spd_frac + tur_frac) * 16u) / 512u);
    if (!audio->veh_loop_active || audio->veh_loop_slot != slot || !jo_audio_is_channel_playing(VEH_LOOP_CH)) {
        if (!audio->veh_loop_active && (audio->protected_channels & VEH_LOOP_MASK)) return;
        if (audio->veh_loop_active) {
            jo_audio_stop_channel(VEH_LOOP_CH);
        } else {
            unsigned stop_mask = audio->voice_group[VEH_LOOP_REL];
            unsigned clear_mask = stop_mask | VEH_LOOP_MASK;
            for (unsigned i = 0u; i < HC_SATURN_WEAPON_CHANNELS; ++i) {
                if (stop_mask & (1u << i)) jo_audio_stop_channel((unsigned char)(HC_SATURN_WEAPON_CHANNEL + i));
                audio->voice_group[i] &= (uint8_t)~clear_mask;
            }
        }
        action_voices[0] &= (uint8_t)~VEH_LOOP_MASK;
        action_voices[1] &= (uint8_t)~VEH_LOOP_MASK;
        audio->protected_channels |= VEH_LOOP_MASK;
        jo_sound play = *base;
        play.sample_rate = target_rate;
        play.volume = target_vol;
        play.pan = 0;
        jo_audio_play_sound_loop_on_channel(&play, VEH_LOOP_CH);
        audio->veh_loop_active = 1u;
        audio->veh_loop_slot = slot;
        audio->veh_last_rate = target_rate;
    } else if (target_rate != audio->veh_last_rate) {
        jo_audio_set_channel_sample_rate(VEH_LOOP_CH, target_rate);
        jo_audio_set_channel_volume(VEH_LOOP_CH, target_vol);
        audio->veh_last_rate = target_rate;
    }
    if (car->source->chassis.vehicle_class == HC_VCLASS_SCORPION && tabs > 120u &&
        !audio->veh_rumble_wait && audio->vehicle[HC_SATURN_VEH_SFX_SCORPION_RUMBLE].parts) {
        (void)play_weapon_cue(audio, &audio->vehicle[HC_SATURN_VEH_SFX_SCORPION_RUMBLE],
                              car->motion.position, true, (unsigned char)(WEAPON_VOLUME - 22));
        audio->veh_rumble_wait = 16u;
    }
#else
    (void)viewer_slot;
#endif
}

void hc_saturn_weapon_audio_stop(HcSaturnWeaponAudio *audio)
{
    if (!audio || !audio->ready) return;
    for (unsigned i = 0; i < HC_SATURN_WEAPON_CHANNELS; ++i)
        jo_audio_stop_channel((unsigned char)(HC_SATURN_WEAPON_CHANNEL+i));
    audio->protected_channels &= (uint8_t)~(1u << (HC_SATURN_WEAPON_CHANNELS - 1u));
    audio->veh_loop_active = 0u;
    audio->veh_loop_slot = 0xFFu;
    audio->ready = 0;
}


__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_portal_audio_prepare(HcSaturnPortalAudio *out, const HcSaturnSfxPlayer *source) {
    HcSaturnPortalAudio audio = {0};
    HcGameSfxBinding binding;
    uint32_t first, count;
    HcStatus status;
    if (!out || !source || !source->map || !source->read || !source->scratch ||
        (uintptr_t)source->scratch % 32 || source->scratch_bytes < HC_GAME_SFX_SECTOR)
        return HC_INVALID_ARGUMENT;
#if defined(JO_COMPILE_WITH_AUDIO_DRIVER_SUPPORT) || defined(JO_COMPILE_WITH_AUDIO_DSP_SUPPORT)
    return HC_UNSUPPORTED_VERSION;
#endif
    if (jo_audio_is_channel_playing(HC_SATURN_PORTAL_CHANNEL)) return HC_NOT_READY;
    status = hc_game_sfx_range(source->map, HC_SFX_WORLD, HC_SFX_TELEPORT, &first, &count);
    if (status != HC_OK) return status;
    if (!count) return HC_MISSING_SOURCE;
    if (count != 1) return HC_UNSUPPORTED_VERSION;
    status = hc_game_sfx_binding_at(source->map, first, &binding);
    if (status != HC_OK) return status;
    status = upload_sound(source, &binding, HC_SATURN_PORTAL_PCM_BEGIN,
                          HC_SATURN_MENU_PCM_BEGIN - HC_SATURN_PORTAL_PCM_BEGIN, &audio.sound);
    if (status != HC_OK) return status;
    audio.sound.volume = JO_MAX_AUDIO_VOLUME;
    audio.ready = 1;
    *out = audio;
    return HC_OK;
}

HcStatus hc_saturn_portal_audio_events(HcSaturnPortalAudio *audio, const HcMatchEvents *events, unsigned humans) {
    if (!audio || !events || events->count > events->capacity || (events->count && !events->items) ||
        !humans || humans > HC_HUMANS) return HC_INVALID_ARGUMENT;
    if (!audio->ready) return HC_NOT_READY;
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->kind != HC_MATCH_TELEPORTED || event->actor >= humans) continue;
        if (jo_audio_is_channel_playing(HC_SATURN_PORTAL_CHANNEL)) jo_audio_stop_channel(HC_SATURN_PORTAL_CHANNEL);
        jo_audio_play_sound_on_channel(&audio->sound, HC_SATURN_PORTAL_CHANNEL);
        break;
    }
    return HC_OK;
}

void hc_saturn_portal_audio_stop(HcSaturnPortalAudio *audio) {
    if (!audio || !audio->ready) return;
    jo_audio_stop_channel(HC_SATURN_PORTAL_CHANNEL);
    audio->ready = 0;
}


enum {
    GRENADE_DEFERRED = 255,
    /* Leave 12 dB per voice for up to three simultaneous grenade cues. */
    GRENADE_VOLUME = JO_MAX_AUDIO_VOLUME - 16
};
_Static_assert(HC_SATURN_GRENADE_CHANNEL + HC_SATURN_GRENADE_CHANNELS <= JO_SOUND_MAX_CHANNEL,
               "Grenade voices exceed Jo sound channels");

__attribute__((optimize("Os"), noinline))
static HcStatus find_grenade_binding(const HcSaturnSfxPlayer *source, unsigned subject, HcGameSfxEvent event,
                                     unsigned material, unsigned variant, bool required,
                                     HcGameSfxBinding *selected, bool *deferred) {
    uint32_t first, count;
    HcStatus status = hc_game_sfx_range(source->map,subject,event,&first,&count);
    *selected = (HcGameSfxBinding){0};
    *deferred = false;
    if (status != HC_OK) return status;
    for (uint32_t i = 0; i < count; ++i) {
        HcGameSfxBinding binding;
        status = hc_game_sfx_binding_at(source->map,first+i,&binding);
        if (status != HC_OK) return status;
        if (binding.trigger != material || binding.effect != variant) continue;
        if (selected->bytes && selected->part != binding.part) {
            if (required) return HC_UNSUPPORTED_VERSION;
            *deferred = true;
            return HC_OK;
        }
        if (!selected->bytes || binding.bytes < selected->bytes) *selected = binding;
    }
    if (!selected->bytes) return required ? HC_MISSING_SOURCE : HC_OK;
    return HC_OK;
}

static bool find_shared_weapon_clip(const HcSaturnWeaponAudio *weapons, uint32_t offset, jo_sound *out) {
    if (!weapons || !weapons->ready) return false;
    for (unsigned i = 0; i < weapons->clip_count; ++i) {
        if (weapons->clip_offsets[i] != offset) continue;
        *out = weapons->clips[i];
        out->volume = GRENADE_VOLUME;
        out->current_playing_channel = 0;
        return true;
    }
    return false;
}

__attribute__((optimize("Os"), noinline))
static HcStatus resident_grenade_cue(HcSaturnGrenadeAudio *audio, const HcSaturnSfxPlayer *source,
    const HcSaturnWeaponAudio *shared_weapons, uint32_t offsets[HC_SATURN_GRENADE_CLIPS],
    unsigned subject, HcGameSfxEvent event, unsigned material, unsigned variant, uint8_t *route,
    bool required, SfxUploadMode mode, uint32_t pcm_begin, uint32_t pcm_end) {
    HcGameSfxBinding selected;
    bool deferred = false;
    HcStatus status = find_grenade_binding(source,subject,event,material,variant,required,&selected,&deferred);
    if (status != HC_OK) return status;
    if (deferred) {
        *route = GRENADE_DEFERRED;
        return HC_OK;
    }
    if (!selected.bytes) return HC_OK;
    for (unsigned i = 0; i < audio->clip_count; ++i) {
        if (offsets[i] == selected.offset) {
            *route = (uint8_t)(i+1);
            return HC_OK;
        }
    }
    if (audio->clip_count == HC_SATURN_GRENADE_CLIPS) {
        if (required) return HC_CAPACITY;
        *route = GRENADE_DEFERRED;
        return HC_OK;
    }
    jo_sound *sound = &audio->clips[audio->clip_count];
    if (find_shared_weapon_clip(shared_weapons,selected.offset,sound)) {
        offsets[audio->clip_count++] = selected.offset;
        ++audio->shared_clips;
        *route = audio->clip_count;
        return HC_OK;
    }
    uint32_t remaining = pcm_end - pcm_begin - audio->resident_bytes;
    uint32_t expected = mode == UPLOAD_HALF_8 ? weapon_clip_half8_size(&selected, 0u) :
        (mode == UPLOAD_HALF_16 ? weapon_clip_half_size(&selected) :
         ((selected.bytes - 32u + 31u) & ~UINT32_C(31)));
    if (expected > remaining) {
        if (required) return HC_CAPACITY;
        *route = GRENADE_DEFERRED;
        return HC_OK;
    }
    bool used_half = false;
    status = upload_sound_mode(source,&selected,pcm_begin+audio->resident_bytes,remaining,
                               mode,sound,&used_half);
    if (status != HC_OK) return status;
    uint32_t size = (sound->data_length + 31u) & ~UINT32_C(31);
    if (size > remaining) return HC_CAPACITY;
    sound->volume = GRENADE_VOLUME;
    offsets[audio->clip_count++] = selected.offset;
    audio->resident_bytes += size;
    if (used_half) ++audio->half_rate_clips;
    *route = audio->clip_count;
    return HC_OK;
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_grenade_audio_prepare_shared(HcSaturnGrenadeAudio *out, const HcSaturnSfxPlayer *source,
                                                const HcSaturnWeaponAudio *shared_weapons,
                                                uint64_t material_mask, uint32_t pcm_begin, uint32_t pcm_end) {
    HcSaturnGrenadeAudio audio = {0};
    uint32_t offsets[HC_SATURN_GRENADE_CLIPS];
    if (!out || !source || !source->map || !source->read || !source->scratch ||
        ((uintptr_t)source->scratch & 31u) || source->scratch_bytes < HC_GAME_SFX_SECTOR ||
        pcm_begin < HC_SATURN_GAME_PCM_BEGIN || pcm_end <= pcm_begin || pcm_end > HC_SATURN_PCM_END ||
        ((pcm_begin | pcm_end) & 31u) ||
        source->sound_offset > pcm_begin ||
        (uint64_t)source->channels*source->slot_bytes > pcm_begin-source->sound_offset ||
        (source->channels && (unsigned)source->first_channel+source->channels > HC_SATURN_GRENADE_CHANNEL))
        return HC_INVALID_ARGUMENT;
    if (out->ready) return HC_NOT_READY;
#if defined(JO_COMPILE_WITH_AUDIO_DRIVER_SUPPORT) || defined(JO_COMPILE_WITH_AUDIO_DSP_SUPPORT)
    return HC_UNSUPPORTED_VERSION;
#endif
    for (unsigned i = 0; i < HC_SATURN_GRENADE_CHANNELS; ++i)
        if (jo_audio_is_channel_playing((unsigned char)(HC_SATURN_GRENADE_CHANNEL+i))) return HC_NOT_READY;
    /* Determine whether required grenade cues fit at full rate, half-rate 16-bit, or 8-bit 11 kHz. */
    uint32_t req_full = 0, req_half16 = 0;
    uint32_t seen[4] = {0};
    unsigned seen_count = 0;
    for (unsigned type = 0; type < HC_GRENADES; ++type) {
        static const HcGameSfxEvent req_events[2] = {HC_SFX_GRENADE_THROW, HC_SFX_GRENADE_DETONATE};
        for (unsigned r = 0; r < 2u; ++r) {
            HcGameSfxBinding b;
            bool deferred = false;
            HcStatus status = find_grenade_binding(source,HC_SFX_GRENADE_BASE+type,req_events[r],
                                                   0,0,true,&b,&deferred);
            if (status != HC_OK) return status;
            bool dup = false;
            for (unsigned k = 0; k < seen_count; ++k) if (seen[k] == b.offset) dup = true;
            jo_sound shared_probe;
            if (!dup && !find_shared_weapon_clip(shared_weapons,b.offset,&shared_probe)) {
                seen[seen_count++] = b.offset;
                req_full += (b.bytes - 32u + 31u) & ~UINT32_C(31);
                req_half16 += weapon_clip_half_size(&b);
            }
        }
    }
    const uint32_t gbudget = pcm_end - pcm_begin;
    const SfxUploadMode req_mode = req_full <= gbudget ? UPLOAD_FULL_16 :
        (req_half16 <= gbudget ? UPLOAD_HALF_16 : UPLOAD_HALF_8);
    const SfxUploadMode opt_mode = req_mode == UPLOAD_HALF_8 ? UPLOAD_HALF_8 : UPLOAD_FULL_16;
    for (unsigned type = 0; type < HC_GRENADES; ++type) {
        unsigned subject = HC_SFX_GRENADE_BASE + type;
        HcStatus status = resident_grenade_cue(&audio,source,shared_weapons,offsets,subject,HC_SFX_GRENADE_THROW,
                                              0,0,&audio.launch[type],true,req_mode,pcm_begin,pcm_end);
        if (status == HC_OK)
            status = resident_grenade_cue(&audio,source,shared_weapons,offsets,subject,HC_SFX_GRENADE_DETONATE,
                                           0,0,&audio.detonate[type],true,req_mode,pcm_begin,pcm_end);
        if (status != HC_OK) return status;
    }
    for (unsigned material = 0; material < HC_MATCH_MATERIAL_TYPES; ++material) {
        if (!(material_mask & (UINT64_C(1) << material))) continue;
        for (unsigned type = 0; type < HC_GRENADES; ++type) {
            unsigned subject = HC_SFX_GRENADE_BASE + type;
            for (unsigned variant = 0; variant < 2; ++variant) {
                HcStatus status = resident_grenade_cue(&audio,source,shared_weapons,offsets,subject,
                    HC_SFX_GRENADE_CONTACT,material,variant,&audio.contact[type][variant][material],
                    false,opt_mode,pcm_begin,pcm_end);
                if (status != HC_OK) return status;
            }
        }
    }
    for (unsigned material = 0; material < HC_MATCH_MATERIAL_TYPES; ++material) {
        if (!(material_mask & (UINT64_C(1) << material))) continue;
        for (unsigned type = 0; type < HC_GRENADES; ++type) {
            HcStatus status = resident_grenade_cue(&audio,source,shared_weapons,offsets,HC_SFX_GRENADE_BASE+type,
                HC_SFX_GRENADE_SURFACE_DETONATE,material,0,&audio.surface[type][material],
                false,opt_mode,pcm_begin,pcm_end);
            if (status != HC_OK) return status;
        }
    }
    audio.ready = 1;
    *out = audio;
    return HC_OK;
}

HcStatus hc_saturn_grenade_audio_prepare_range(HcSaturnGrenadeAudio *out, const HcSaturnSfxPlayer *source,
                                               uint64_t material_mask, uint32_t pcm_begin, uint32_t pcm_end) {
    return hc_saturn_grenade_audio_prepare_shared(out,source,NULL,material_mask,pcm_begin,pcm_end);
}

HcStatus hc_saturn_grenade_audio_prepare_at(HcSaturnGrenadeAudio *out, const HcSaturnSfxPlayer *source,
                                            uint64_t material_mask, uint32_t pcm_begin) {
    return hc_saturn_grenade_audio_prepare_range(out,source,material_mask,pcm_begin,HC_SATURN_PORTAL_PCM_BEGIN);
}

HcStatus hc_saturn_grenade_audio_prepare(HcSaturnGrenadeAudio *out, const HcSaturnSfxPlayer *source,
                                        uint64_t material_mask) {
    return hc_saturn_grenade_audio_prepare_at(out,source,material_mask,HC_SATURN_GRENADE_PCM_BEGIN);
}

static bool play_grenade_cue(HcSaturnGrenadeAudio *audio, unsigned route, unsigned priority,
                             HcCollisionPoint position, bool local) {
    unsigned slot = HC_SATURN_GRENADE_CHANNELS;
    if (!route) return false;
    if (route != GRENADE_DEFERRED) {
        for (unsigned i = 0; i < HC_SATURN_GRENADE_CHANNELS; ++i) {
            if (!jo_audio_is_channel_playing((unsigned char)(HC_SATURN_GRENADE_CHANNEL+i))) {
                slot = i;
                break;
            }
            if (audio->priority[i] < priority &&
                (slot == HC_SATURN_GRENADE_CHANNELS || audio->priority[i] < audio->priority[slot])) slot = i;
        }
    }
    if (slot == HC_SATURN_GRENADE_CHANNELS) {
        ++audio->deferred;
        return false;
    }
    unsigned char channel = (unsigned char)(HC_SATURN_GRENADE_CHANNEL+slot);
    if (jo_audio_is_channel_playing(channel)) jo_audio_stop_channel(channel);
    jo_sound sound = audio->clips[route-1];
    if (!local) spatial_attenuate(position, sound.volume, &sound.volume, &sound.pan);
    jo_audio_play_sound_on_channel(&sound, channel);
    audio->priority[slot] = (uint8_t)priority;
    return true;
}

HcStatus hc_saturn_grenade_audio_events(HcSaturnGrenadeAudio *audio, const HcMatchEvents *events) {
    if (!audio || !events || events->count > events->capacity || (events->count && !events->items))
        return HC_INVALID_ARGUMENT;
    if (!audio->ready) return HC_NOT_READY;
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->grenade >= HC_GRENADES) continue;
        if (event->kind == HC_MATCH_GRENADE_THROWN) {
            const bool local = sfx_listener.active && event->actor == sfx_listener.human_slot;
            if (play_grenade_cue(audio,audio->launch[event->grenade],2,event->position,local)) ++audio->launched;
        } else if (event->kind == HC_MATCH_GRENADE_CONTACT && event->material < HC_MATCH_MATERIAL_TYPES &&
                   event->effect_variant < 2) {
            if (play_grenade_cue(audio,audio->contact[event->grenade][event->effect_variant][event->material],1,
                                 event->position,false))
                ++audio->contacted;
        } else if (event->kind == HC_MATCH_GRENADE_DETONATED) {
            if (play_grenade_cue(audio,audio->detonate[event->grenade],3,event->position,false)) ++audio->detonated;
            if (event->material < HC_MATCH_MATERIAL_TYPES)
                play_grenade_cue(audio,audio->surface[event->grenade][event->material],2,event->position,false);
        }
    }
    return HC_OK;
}

void hc_saturn_grenade_audio_stop(HcSaturnGrenadeAudio *audio) {
    if (!audio || !audio->ready) return;
    for (unsigned i = 0; i < HC_SATURN_GRENADE_CHANNELS; ++i)
        jo_audio_stop_channel((unsigned char)(HC_SATURN_GRENADE_CHANNEL+i));
    audio->ready = 0;
}

/* ============================================================================
   Owned Shield, Blood Splatter & Powerup 8-bit SCSP Audio (SHIELD.HCA + POWERUP.HCA)
   ============================================================================ */

enum {
    FEEDBACK_SHIELD_SLOTS = 5,
    FEEDBACK_POWERUP_SLOTS = 3,
    FEEDBACK_LOOP_CHANNEL = HC_SATURN_FEEDBACK_LOOP_CHANNEL,
    FEEDBACK_LOOP_NONE = 0,
    FEEDBACK_LOOP_LOW = 1,
    FEEDBACK_LOOP_DEPLETED = 2,
    FEEDBACK_LOOP_RECHARGE = 3,
    FEEDBACK_POWERUP_RATE = 8000,
    FEEDBACK_SHIELD_VOLUME = JO_MAX_AUDIO_VOLUME - 8,
    FEEDBACK_LOOP_VOLUME = JO_MAX_AUDIO_VOLUME - 18,
    FEEDBACK_BLOOD_VOLUME = JO_MAX_AUDIO_VOLUME - 12,
    FEEDBACK_POWERUP_VOLUME = JO_MAX_AUDIO_VOLUME - 6
};

_Static_assert(FEEDBACK_LOOP_CHANNEL < JO_SOUND_MAX_CHANNEL,
               "Feedback loop channel must stay inside Jo sound channels");

static uint16_t fb_be16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t fb_be32(const uint8_t *p)
{
    return ((uint32_t)fb_be16(p) << 16) | fb_be16(p + 2);
}

__attribute__((optimize("Os"), noinline))
static HcStatus load_shield_hca_slot(HcSaturnDiscFile *file, HcBuffer work,
                                     uint32_t offset, uint32_t length, uint32_t expected_crc,
                                     uint16_t expected_rate, uint16_t expected_flags,
                                     uint32_t *cursor, uint32_t pcm_end,
                                     jo_sound *out, bool *loaded)
{
    *loaded = false;
    if (!offset || !length) return HC_OK;
    if (offset < HC_DISC_SECTOR_BYTES || (offset % HC_DISC_SECTOR_BYTES) != 0u ||
        length < 18u || offset > file->bytes || length > file->bytes - offset)
        return HC_INTEGRITY;
    const uint32_t sectors = (length + HC_DISC_SECTOR_BYTES - 1u) / HC_DISC_SECTOR_BYTES;
    if (sectors > (file->bytes - offset) / HC_DISC_SECTOR_BYTES) return HC_INTEGRITY;

    uint32_t crc = UINT32_MAX;
    uint32_t clip_rate = 0u, clip_frames = 0u, written = 0u;
    volatile uint16_t *dest = (volatile uint16_t *)(JO_SOUND_RAM + *cursor);
    uint8_t carry = 0u;
    bool has_carry = false;

    for (uint32_t s = 0u; s < sectors; ++s) {
        HcBuffer sec = {work.data, HC_DISC_SECTOR_BYTES, 0u};
        HcStatus status = hc_saturn_disc_read(file, offset + s * HC_DISC_SECTOR_BYTES, HC_DISC_SECTOR_BYTES, &sec);
        if (status != HC_OK) return status;
        const uint8_t *buf = (const uint8_t *)work.data;
        uint32_t bytes = length - s * HC_DISC_SECTOR_BYTES;
        if (bytes > HC_DISC_SECTOR_BYTES) bytes = HC_DISC_SECTOR_BYTES;
        crc = hc_map_crc32_update(crc, buf, bytes);
        for (uint32_t j = bytes; j < HC_DISC_SECTOR_BYTES; ++j)
            if (buf[j]) return HC_INTEGRITY;
        uint32_t start = 0u;
        if (s == 0u) {
            if (memcmp(buf, "HCS8", 4) != 0) return HC_INTEGRITY;
            clip_rate = fb_be32(buf + 4);
            clip_frames = fb_be32(buf + 8);
            const uint16_t clip_flags = fb_be16(buf + 12);
            if (clip_rate != expected_rate || clip_flags != expected_flags ||
                clip_rate < 4000u || clip_rate > 44100u ||
                !clip_frames || clip_frames > 65535u || (clip_frames & 1u) != 0u ||
                16u + clip_frames != length)
                return HC_INTEGRITY;
            const uint32_t aligned = (clip_frames + 31u) & ~UINT32_C(31);
            if (aligned > pcm_end - *cursor) return HC_OK; /* Graceful skip if tight range */
            start = 16u;
        }
        uint32_t p = start;
        if (has_carry && p < bytes) {
            dest[written >> 1] = (uint16_t)(((uint16_t)carry << 8) | buf[p]);
            written += 2u;
            ++p;
            has_carry = false;
        }
        const uint32_t pairs = (bytes - p) & ~UINT32_C(1);
        if (pairs) {
            write_scsp_be16(dest + (written >> 1), buf + p, pairs >> 1);
            written += pairs;
            p += pairs;
        }
        if (p < bytes) {
            carry = buf[p];
            has_carry = true;
        }
    }
    if (~crc != expected_crc || has_carry || written != clip_frames) return HC_INTEGRITY;

    const uint32_t aligned = (clip_frames + 31u) & ~UINT32_C(31);
    *out = (jo_sound){
        .resident = *cursor + 1u,
        .data_length = clip_frames,
        .sample_rate = (unsigned short)clip_rate,
        .volume = FEEDBACK_SHIELD_VOLUME,
        .mode = JoSoundMono8Bit
    };
    *cursor += aligned;
    *loaded = true;
    return HC_OK;
}

__attribute__((optimize("Os"), noinline))
static HcStatus load_powerup_hca_slot(HcSaturnDiscFile *file, HcBuffer work,
                                      uint32_t offset, uint32_t length, uint32_t expected_crc,
                                      uint32_t *cursor, uint32_t pcm_end,
                                      jo_sound *out, bool *loaded)
{
    *loaded = false;
    if (!offset || !length) return HC_OK;
    if (offset < HC_DISC_SECTOR_BYTES || (offset % HC_DISC_SECTOR_BYTES) != 0u ||
        length < 36u || offset > file->bytes || length > file->bytes - offset)
        return HC_INTEGRITY;
    const uint32_t sectors = (length + HC_DISC_SECTOR_BYTES - 1u) / HC_DISC_SECTOR_BYTES;
    if (sectors > (file->bytes - offset) / HC_DISC_SECTOR_BYTES) return HC_INTEGRITY;

    uint32_t crc = UINT32_MAX;
    HcAudioPcmView clip = {0};
    PowerupDownsampler ds = {0};
    uint32_t out_frames = 0u, aligned = 0u, chan_bytes = 0u, stream_pos = 0u;
    bool skip_upload = false;

    for (uint32_t s = 0u; s < sectors; ++s) {
        HcBuffer sec = {work.data, HC_DISC_SECTOR_BYTES, 0u};
        HcStatus status = hc_saturn_disc_read(file, offset + s * HC_DISC_SECTOR_BYTES, HC_DISC_SECTOR_BYTES, &sec);
        if (status != HC_OK) return status;
        const uint8_t *buf = (const uint8_t *)work.data;
        uint32_t bytes = length - s * HC_DISC_SECTOR_BYTES;
        if (bytes > HC_DISC_SECTOR_BYTES) bytes = HC_DISC_SECTOR_BYTES;
        crc = hc_map_crc32_update(crc, buf, bytes);
        for (uint32_t j = bytes; j < HC_DISC_SECTOR_BYTES; ++j)
            if (buf[j]) return HC_INTEGRITY;
        uint32_t start = 0u;
        if (s == 0u) {
            status = hc_audio_pcm_header_open(buf, HC_DISC_SECTOR_BYTES, length, &clip);
            if (status != HC_OK) return status;
            if (clip.channels < 1u || clip.channels > 2u || clip.sample_rate < FEEDBACK_POWERUP_RATE)
                return HC_UNSUPPORTED_VERSION;
            out_frames = (uint32_t)(((uint64_t)clip.frames * FEEDBACK_POWERUP_RATE + clip.sample_rate / 2u) / clip.sample_rate);
            out_frames = (out_frames + 1u) & ~UINT32_C(1);
            if (!out_frames || out_frames > 65535u) return HC_CAPACITY;
            aligned = (out_frames + 31u) & ~UINT32_C(31);
            if (aligned > pcm_end - *cursor) {
                skip_upload = true;
            } else {
                ds = (PowerupDownsampler){
                    .dest = (volatile uint16_t *)(JO_SOUND_RAM + *cursor),
                    .src_rate = clip.sample_rate,
                    .dst_rate = FEEDBACK_POWERUP_RATE,
                    .out_limit = out_frames,
                    .blend_right = false
                };
            }
            chan_bytes = clip.frames * 2u;
            start = 32u;
        }
        if (skip_upload || bytes <= start) continue;
        const uint32_t pcm_in = bytes - start;
        if ((pcm_in & 1u) != 0u) return HC_INTEGRITY;
        for (uint32_t p = start; p < bytes; p += 2u) {
            const int16_t sample = (int16_t)((uint16_t)buf[p] << 8 | buf[p + 1u]);
            if (stream_pos == chan_bytes && clip.channels == 2u) {
                powerup_ds_flush(&ds);
                ds.acc = 0u;
                ds.sum = 0;
                ds.sum_cnt = 0u;
                ds.out_idx = 0u;
                ds.blend_right = true;
            }
            if (stream_pos < chan_bytes * clip.channels)
                powerup_ds_feed(&ds, sample);
            stream_pos += 2u;
        }
    }
    if (~crc != expected_crc) return HC_INTEGRITY;
    if (skip_upload) return HC_OK;
    powerup_ds_flush(&ds);

    *out = (jo_sound){
        .resident = *cursor + 1u,
        .data_length = out_frames,
        .sample_rate = FEEDBACK_POWERUP_RATE,
        .volume = FEEDBACK_POWERUP_VOLUME,
        .mode = JoSoundMono8Bit
    };
    *cursor += aligned;
    *loaded = true;
    return HC_OK;
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_feedback_audio_prepare(HcSaturnFeedbackAudio *out, unsigned map, HcBuffer work,
                                          uint32_t pcm_begin, uint32_t pcm_end)
{
    if (!out || out->ready || map >= HC_MAPS || !work.data || ((uintptr_t)work.data & 31u) ||
        work.capacity < HC_DISC_SECTOR_BYTES ||
        pcm_begin < HC_SATURN_GAME_PCM_BEGIN || pcm_end <= pcm_begin || pcm_end > HC_SATURN_PCM_END ||
        ((pcm_begin | pcm_end) & 31u))
        return HC_INVALID_ARGUMENT;
#if defined(JO_COMPILE_WITH_AUDIO_DRIVER_SUPPORT) || defined(JO_COMPILE_WITH_AUDIO_DSP_SUPPORT)
    return HC_UNSUPPORTED_VERSION;
#endif
    HcSaturnFeedbackAudio audio = {0};
    uint32_t cursor = pcm_begin;
    bool any_bank = false;

    /* 1. Load SHIELD.HCA (shield_hit, shield_low, shield_depleted, shield_recharge, blood_splatter). */
    HcSaturnDiscFile sfile = {0};
    HcStatus status = hc_saturn_disc_open(&sfile, "SHIELD.HCA");
    if (status == HC_OK) {
        any_bank = true;
        HcBuffer hdr = {work.data, HC_DISC_SECTOR_BYTES, 0u};
        status = hc_saturn_disc_read(&sfile, 0u, HC_DISC_SECTOR_BYTES, &hdr);
        if (status == HC_OK) {
            const uint8_t *p = (const uint8_t *)work.data;
            if (memcmp(p, "HCSB", 4) != 0 || fb_be32(p + 4) != 1u ||
                fb_be32(p + 8) != HC_MAPS || fb_be32(p + 12) != FEEDBACK_SHIELD_SLOTS ||
                16u + (uint32_t)HC_MAPS * FEEDBACK_SHIELD_SLOTS * 16u > HC_DISC_SECTOR_BYTES)
                status = HC_INTEGRITY;
        }
        if (status == HC_OK) {
            uint32_t row_off[FEEDBACK_SHIELD_SLOTS], row_len[FEEDBACK_SHIELD_SLOTS], row_crc[FEEDBACK_SHIELD_SLOTS];
            uint16_t row_rate[FEEDBACK_SHIELD_SLOTS], row_flags[FEEDBACK_SHIELD_SLOTS];
            const uint8_t *rows = (const uint8_t *)work.data + 16u + map * FEEDBACK_SHIELD_SLOTS * 16u;
            for (unsigned i = 0u; i < FEEDBACK_SHIELD_SLOTS; ++i) {
                const uint8_t *r = rows + i * 16u;
                row_off[i] = fb_be32(r);
                row_len[i] = fb_be32(r + 4);
                row_crc[i] = fb_be32(r + 8);
                row_rate[i] = fb_be16(r + 12);
                row_flags[i] = fb_be16(r + 14);
            }
            /* Load compact high-priority cues first; shield_recharge last in case caller passed a tight range. */
            static const uint8_t order[FEEDBACK_SHIELD_SLOTS] = {
                HC_FEEDBACK_SHIELD_HIT, HC_FEEDBACK_SHIELD_LOW, HC_FEEDBACK_SHIELD_DEPLETED,
                HC_FEEDBACK_BLOOD_SPLATTER, HC_FEEDBACK_SHIELD_RECHARGE
            };
            for (unsigned k = 0u; status == HC_OK && k < FEEDBACK_SHIELD_SLOTS; ++k) {
                const unsigned slot = order[k];
                bool loaded = false;
                status = load_shield_hca_slot(&sfile, work, row_off[slot], row_len[slot], row_crc[slot],
                                              row_rate[slot], row_flags[slot], &cursor, pcm_end,
                                              &audio.clips[slot], &loaded);
                if (status == HC_OK && loaded) {
                    audio.loaded_mask |= (uint8_t)(1u << slot);
                    if (slot == HC_FEEDBACK_SHIELD_LOW || slot == HC_FEEDBACK_SHIELD_DEPLETED)
                        audio.clips[slot].volume = FEEDBACK_LOOP_VOLUME;
                    else if (slot == HC_FEEDBACK_BLOOD_SPLATTER)
                        audio.clips[slot].volume = FEEDBACK_BLOOD_VOLUME;
                }
            }
        }
        hc_saturn_disc_close(&sfile);
        if (status != HC_OK) return status;
    } else if (status != HC_MISSING_SOURCE) {
        return status;
    }

    /* 2. Load POWERUP.HCA (health_pack, overshield, active_camouflage) -> 8-bit 8000 Hz mono. */
    HcSaturnDiscFile pfile = {0};
    status = hc_saturn_disc_open(&pfile, "POWERUP.HCA");
    if (status == HC_OK) {
        any_bank = true;
        HcBuffer hdr = {work.data, HC_DISC_SECTOR_BYTES, 0u};
        status = hc_saturn_disc_read(&pfile, 0u, HC_DISC_SECTOR_BYTES, &hdr);
        if (status == HC_OK) {
            const uint8_t *p = (const uint8_t *)work.data;
            if (memcmp(p, "HCPU", 4) != 0 || fb_be32(p + 4) != 1u ||
                fb_be32(p + 8) != HC_MAPS || fb_be32(p + 12) != FEEDBACK_POWERUP_SLOTS ||
                16u + (uint32_t)HC_MAPS * FEEDBACK_POWERUP_SLOTS * 12u > HC_DISC_SECTOR_BYTES)
                status = HC_INTEGRITY;
        }
        if (status == HC_OK) {
            uint32_t p_off[FEEDBACK_POWERUP_SLOTS], p_len[FEEDBACK_POWERUP_SLOTS], p_crc[FEEDBACK_POWERUP_SLOTS];
            const uint8_t *rows = (const uint8_t *)work.data + 16u + map * FEEDBACK_POWERUP_SLOTS * 12u;
            for (unsigned i = 0u; i < FEEDBACK_POWERUP_SLOTS; ++i) {
                const uint8_t *r = rows + i * 12u;
                p_off[i] = fb_be32(r);
                p_len[i] = fb_be32(r + 4);
                p_crc[i] = fb_be32(r + 8);
            }
            /* Prioritize overshield and camo chimes first, then health pack. */
            static const uint8_t porder[FEEDBACK_POWERUP_SLOTS] = { 1u, 2u, 0u };
            for (unsigned k = 0u; status == HC_OK && k < FEEDBACK_POWERUP_SLOTS; ++k) {
                const unsigned ps = porder[k];
                const unsigned slot = HC_FEEDBACK_PICKUP_HEALTH + ps;
                bool loaded = false;
                status = load_powerup_hca_slot(&pfile, work, p_off[ps], p_len[ps], p_crc[ps],
                                               &cursor, pcm_end, &audio.clips[slot], &loaded);
                if (status == HC_OK && loaded)
                    audio.loaded_mask |= (uint8_t)(1u << slot);
            }
        }
        hc_saturn_disc_close(&pfile);
        if (status != HC_OK) return status;
    } else if (status != HC_MISSING_SOURCE) {
        return status;
    }

    if (!any_bank || !audio.loaded_mask) return HC_MISSING_SOURCE;
    audio.resident_bytes = cursor - pcm_begin;
    audio.ready = 1u;
    *out = audio;
    return HC_OK;
}

static bool play_feedback_oneshot(const HcSaturnFeedbackAudio *audio, unsigned slot,
                                  HcCollisionPoint position, bool local, bool high_priority)
{
    if (slot >= HC_SATURN_FEEDBACK_CLIPS || !(audio->loaded_mask & (1u << slot))) return false;
    jo_sound sound = audio->clips[slot];
    if (!local) {
        spatial_attenuate(position, sound.volume, &sound.volume, &sound.pan);
        if (!sound.volume) return false;
    }
    /* Pick first idle channel without ever disturbing weapons/charge (0..6), vehicle (7),
       announcer (8), or shield/respawn loop (13). */
    static const unsigned char candidates[] = { 11u, 10u, 9u, 12u };
    for (unsigned i = 0u; i < sizeof(candidates); ++i) {
        const unsigned char ch = candidates[i];
        if (!jo_audio_is_channel_playing(ch)) {
            jo_audio_play_sound_on_channel(&sound, ch);
            return true;
        }
    }
    if (high_priority) {
        jo_audio_stop_channel(12u);
        jo_audio_play_sound_on_channel(&sound, 12u);
        return true;
    }
    return false;
}

HcStatus hc_saturn_feedback_audio_update(HcSaturnFeedbackAudio *audio, const HcMatch *match,
                                         const HcMatchEvents *events)
{
    if (!audio || !match || !match->config.rules) return HC_INVALID_ARGUMENT;
    if (!audio->ready) return HC_NOT_READY;
    const unsigned humans = match->config.roster.humans <= HC_HUMANS ? match->config.roster.humans : HC_HUMANS;

    /* 1. Process discrete match events (powerups, shield hit, flesh blood splatter). */
    bool respawn_triggered = false;
    if (events && events->items && events->count <= events->capacity) {
        bool hit_played = false;
        bool blood_played = false;
        for (size_t i = 0u; i < events->count; ++i) {
            const HcMatchEvent *ev = &events->items[i];
            if (ev->kind == HC_MATCH_SPAWNED && ev->actor < humans &&
                match->actors[ev->actor].kind == HC_HUMAN) {
                respawn_triggered = true;
            } else if (ev->kind == HC_MATCH_POWERUP_PICKUP) {
                unsigned slot = HC_SATURN_FEEDBACK_CLIPS;
                if (ev->pickup_kind == HC_PICKUP_HEALTH) slot = HC_FEEDBACK_PICKUP_HEALTH;
                else if (ev->pickup_kind == HC_PICKUP_OVERSHIELD) slot = HC_FEEDBACK_PICKUP_OVERSHIELD;
                else if (ev->pickup_kind == HC_PICKUP_CAMO) slot = HC_FEEDBACK_PICKUP_CAMO;
                if (slot < HC_SATURN_FEEDBACK_CLIPS) {
                    const bool local = ev->actor < humans;
                    if (play_feedback_oneshot(audio, slot, ev->position, local, local))
                        ++audio->played_powerup;
                }
            } else if (ev->kind == HC_MATCH_DAMAGED && ev->target < HC_ACTORS) {
                const bool local_target = ev->target < humans && match->actors[ev->target].kind == HC_HUMAN;
                const bool shield_dmg = (ev->damage_flags & (HC_MATCH_SHIELD_HIT | HC_MATCH_SHIELD_DEPLETED)) != 0u;
                if (local_target && shield_dmg && !hit_played) {
                    if (play_feedback_oneshot(audio, HC_FEEDBACK_SHIELD_HIT, ev->position, true, true)) {
                        ++audio->played_shield_hit;
                        hit_played = true;
                    }
                }
                if (!shield_dmg && match->actors[ev->target].shields <= 0 && !blood_played) {
                    const bool local = local_target || (sfx_listener.active && ev->actor == sfx_listener.human_slot);
                    if (play_feedback_oneshot(audio, HC_FEEDBACK_BLOOD_SPLATTER, ev->position, local, false)) {
                        ++audio->played_blood;
                        blood_played = true;
                    }
                }
            }
        }
    }

    /* 2. Continuous local human shield warning / depleted / recharge state on channel 13. */
    const int32_t max_shields = match->config.rules->biped.shields;
    if (max_shields <= 0) return HC_OK;

    const unsigned tick_hz = match->config.rules->tick_hz ? match->config.rules->tick_hz : 30u;
    uint8_t desired = FEEDBACK_LOOP_NONE;
    bool start_recharge = false;
    bool any_alive = false;
    bool any_damaged_wait = false;
    for (unsigned eye = 0u; eye < humans; ++eye) {
        const HcMatchActor *a = &match->actors[eye];
        if (a->kind != HC_HUMAN || !a->alive) {
            if (a->kind == HC_HUMAN && !a->alive && a->respawn_at > match->tick) {
                const uint32_t rem = a->respawn_at - match->tick;
                if (rem <= 3u * tick_hz && (rem % tick_hz) == 0u)
                    respawn_triggered = true;
            }
            audio->prev_alive[eye] = 0u;
            audio->prev_shields[eye] = 0;
            continue;
        }
        any_alive = true;
        if (a->shield_wait > 0u) any_damaged_wait = true;
        const bool was_alive = audio->prev_alive[eye] != 0u;
        const int32_t prev = was_alive ? audio->prev_shields[eye] : a->shields;
        const bool recharging = was_alive && prev < max_shields && a->shields > prev &&
                                a->shields <= max_shields && a->shield_wait == 0u;
        if (recharging) start_recharge = true;

        if (a->shields <= 0) {
            desired = FEEDBACK_LOOP_DEPLETED;
        } else if (recharging) {
            if (desired < FEEDBACK_LOOP_DEPLETED) desired = FEEDBACK_LOOP_RECHARGE;
        } else if (a->shields * 4 < max_shields) {
            if (desired == FEEDBACK_LOOP_NONE) desired = FEEDBACK_LOOP_LOW;
        }
        audio->prev_alive[eye] = 1u;
        audio->prev_shields[eye] = a->shields;
    }

    /* If RESPAWN_CHANNEL (Ch 13) just preempted this channel, yield without cutting it off. */
    if (respawn_triggered) {
        audio->loop_mode = FEEDBACK_LOOP_NONE;
        return HC_OK;
    }
    if ((audio->loop_mode == FEEDBACK_LOOP_DEPLETED || audio->loop_mode == FEEDBACK_LOOP_LOW) &&
        !jo_audio_is_channel_playing(FEEDBACK_LOOP_CHANNEL)) {
        audio->loop_mode = FEEDBACK_LOOP_NONE;
    }

    if (desired == FEEDBACK_LOOP_DEPLETED) {
        if (audio->loop_mode != FEEDBACK_LOOP_DEPLETED) {
            if (audio->loop_mode != FEEDBACK_LOOP_NONE) jo_audio_stop_channel(FEEDBACK_LOOP_CHANNEL);
            if ((audio->loaded_mask & (1u << HC_FEEDBACK_SHIELD_DEPLETED)) &&
                !jo_audio_is_channel_playing(FEEDBACK_LOOP_CHANNEL)) {
                jo_audio_play_sound_loop_on_channel(&audio->clips[HC_FEEDBACK_SHIELD_DEPLETED], FEEDBACK_LOOP_CHANNEL);
                audio->loop_mode = FEEDBACK_LOOP_DEPLETED;
            } else {
                audio->loop_mode = FEEDBACK_LOOP_NONE;
            }
        }
    } else if (desired == FEEDBACK_LOOP_LOW) {
        if (audio->loop_mode != FEEDBACK_LOOP_LOW) {
            if (audio->loop_mode != FEEDBACK_LOOP_NONE) jo_audio_stop_channel(FEEDBACK_LOOP_CHANNEL);
            if ((audio->loaded_mask & (1u << HC_FEEDBACK_SHIELD_LOW)) &&
                !jo_audio_is_channel_playing(FEEDBACK_LOOP_CHANNEL)) {
                jo_audio_play_sound_loop_on_channel(&audio->clips[HC_FEEDBACK_SHIELD_LOW], FEEDBACK_LOOP_CHANNEL);
                audio->loop_mode = FEEDBACK_LOOP_LOW;
            } else {
                audio->loop_mode = FEEDBACK_LOOP_NONE;
            }
        }
    } else if (desired == FEEDBACK_LOOP_RECHARGE) {
        if (audio->loop_mode == FEEDBACK_LOOP_LOW || audio->loop_mode == FEEDBACK_LOOP_DEPLETED) {
            jo_audio_stop_channel(FEEDBACK_LOOP_CHANNEL);
            audio->loop_mode = FEEDBACK_LOOP_NONE;
        }
        if (start_recharge && audio->loop_mode != FEEDBACK_LOOP_RECHARGE &&
            (audio->loaded_mask & (1u << HC_FEEDBACK_SHIELD_RECHARGE)) &&
            !jo_audio_is_channel_playing(FEEDBACK_LOOP_CHANNEL)) {
            jo_audio_play_sound_on_channel(&audio->clips[HC_FEEDBACK_SHIELD_RECHARGE], FEEDBACK_LOOP_CHANNEL);
            audio->loop_mode = FEEDBACK_LOOP_RECHARGE;
        }
    } else {
        if (audio->loop_mode == FEEDBACK_LOOP_LOW || audio->loop_mode == FEEDBACK_LOOP_DEPLETED) {
            jo_audio_stop_channel(FEEDBACK_LOOP_CHANNEL);
            audio->loop_mode = FEEDBACK_LOOP_NONE;
        } else if (audio->loop_mode == FEEDBACK_LOOP_RECHARGE) {
            if (!any_alive || any_damaged_wait) {
                jo_audio_stop_channel(FEEDBACK_LOOP_CHANNEL);
                audio->loop_mode = FEEDBACK_LOOP_NONE;
            } else if (!jo_audio_is_channel_playing(FEEDBACK_LOOP_CHANNEL)) {
                audio->loop_mode = FEEDBACK_LOOP_NONE;
            }
        }
    }
    return HC_OK;
}

void hc_saturn_feedback_audio_stop(HcSaturnFeedbackAudio *audio)
{
    if (!audio || !audio->ready) return;
    if (audio->loop_mode != FEEDBACK_LOOP_NONE) {
        jo_audio_stop_channel(FEEDBACK_LOOP_CHANNEL);
        audio->loop_mode = FEEDBACK_LOOP_NONE;
    }
    audio->ready = 0u;
}

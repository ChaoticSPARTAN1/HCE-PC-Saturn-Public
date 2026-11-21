#include <jo/jo.h>
#include "game_sfx_player.h"

HcStatus hc_saturn_sfx_disc_read(void *file, uint32_t first_sector, uint32_t sectors, void *destination)
{
    if (first_sector > UINT32_MAX/HC_GAME_SFX_SECTOR || sectors > UINT32_MAX/HC_GAME_SFX_SECTOR)
        return HC_CAPACITY;
    HcBuffer buffer = {destination,sectors*HC_GAME_SFX_SECTOR,0};
    return hc_saturn_disc_read(file,first_sector*HC_GAME_SFX_SECTOR,buffer.capacity,&buffer);
}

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

static HcStatus upload_sound(const HcSaturnSfxPlayer *player, const HcGameSfxBinding *binding,
                             uint32_t destination, uint32_t capacity, jo_sound *sound) {
    uint32_t read_sectors = (binding->bytes + HC_GAME_SFX_SECTOR - 1) / HC_GAME_SFX_SECTOR;
    uint32_t read_bytes = read_sectors * HC_GAME_SFX_SECTOR;
    uint32_t pcm_bytes, dma_bytes;
    HcAudioPcmView clip;
    HcStatus status;
    if (read_bytes > player->scratch_bytes || binding->bytes - 32 > capacity)
        return HC_CAPACITY;
    status = player->read(player->context, binding->offset / HC_GAME_SFX_SECTOR, read_sectors, player->scratch);
    if (status != HC_OK) return status;
    status = hc_game_sfx_clip_open(binding, player->scratch, read_bytes, &clip);
    if (status != HC_OK) return status;
    pcm_bytes = clip.frames * clip.channels * 2;
    dma_bytes = (pcm_bytes + 3) & ~UINT32_C(3);
    /* Sector padding covers a rounded DMA transfer. */
    if (dma_bytes > capacity || 32 + dma_bytes > read_bytes) return HC_CAPACITY;
    jo_dma_copy(clip.samples, (void *)(JO_SOUND_RAM + destination), dma_bytes);
    sound->resident = destination + 1;
    sound->data_length = pcm_bytes;
    sound->sample_rate = (unsigned short)clip.sample_rate;
    sound->mode = clip.channels == 2 ? JoSoundStereo16Bit : JoSoundMono16Bit;
    return HC_OK;
}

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

enum { WEAPON_VOLUME = JO_MAX_AUDIO_VOLUME-32, PLASMA_CHARGED = 0, PLASMA_DRY = 1, PLASMA_MISFIRE = 2 };
enum {
    SHOTGUN_RELOAD_ENTER, SHOTGUN_RELOAD_INSERT, SHOTGUN_RELOAD_EXIT_EMPTY, SHOTGUN_RELOAD_EXIT_FULL,
    SHOTGUN_DRY, SHOTGUN_MELEE
};
_Static_assert(HC_SATURN_WEAPON_CHANNEL+HC_SATURN_WEAPON_CHANNELS <= HC_SATURN_GRENADE_CHANNEL,
               "Weapon voices must be disjoint from grenade voices");
_Static_assert(HC_SATURN_WEAPON_CHANNELS <= 8, "Weapon voice masks must fit in one byte");

static HcStatus weapon_clip(HcSaturnWeaponAudio *audio, const HcSaturnSfxPlayer *source,
                            HcGameSfxBinding *loaded, const HcGameSfxBinding *binding, uint8_t *out)
{
    for (unsigned i = 0; i < audio->clip_count; ++i) {
        if (binding->offset != loaded[i].offset) continue;
        if (binding->bytes != loaded[i].bytes || binding->crc32 != loaded[i].crc32) return HC_INTEGRITY;
        *out = (uint8_t)i;
        return HC_OK;
    }
    uint32_t size = (binding->bytes-32+31u) & ~UINT32_C(31);
    if (audio->clip_count == HC_SATURN_WEAPON_CLIPS ||
        size > HC_SATURN_PORTAL_PCM_BEGIN-HC_SATURN_GAME_PCM_BEGIN-audio->resident_bytes)
        return HC_CAPACITY;
    if (HC_SATURN_GAME_PCM_BEGIN + audio->resident_bytes + size > HC_SATURN_MATCH_GRENADE_PCM_BEGIN) {
        for (unsigned i = 0; i < HC_SATURN_GRENADE_CHANNELS; ++i)
            if (jo_audio_is_channel_playing((unsigned char)(HC_SATURN_GRENADE_CHANNEL+i))) return HC_NOT_READY;
    }
    unsigned slot = audio->clip_count;
    HcStatus status = upload_sound(source,binding,HC_SATURN_GAME_PCM_BEGIN+audio->resident_bytes,
                                  size,&audio->clips[slot]);
    if (status != HC_OK) return status;
    audio->clips[slot].volume = WEAPON_VOLUME;
    loaded[slot] = *binding;
    audio->resident_bytes += size;
    ++audio->clip_count;
    *out = (uint8_t)slot;
    return HC_OK;
}

static HcStatus prepare_weapon_cue(HcSaturnWeaponAudio *audio, const HcSaturnSfxPlayer *source,
                                   HcGameSfxBinding *loaded, HcSaturnWeaponCue *cue, unsigned weapon,
                                   HcGameSfxEvent event, unsigned trigger)
{
    uint32_t first, count;
    HcSaturnSfxSelection selection = {0};
    uint32_t last_part = 0;
    HcStatus status = hc_game_sfx_range(source->map,weapon,event,&first,&count);
    if (status != HC_OK) return status;
    for (uint32_t i = 0; i < count; ++i) {
        HcGameSfxBinding binding;
        status = hc_game_sfx_binding_at(source->map,first+i,&binding);
        if (status != HC_OK) return status;
        if ((trigger != UINT32_MAX && binding.trigger != trigger) ||
            (weapon == HC_SHOTGUN && binding.source_frame)) continue;
        if (!cue->parts) selection = (HcSaturnSfxSelection){.trigger = binding.trigger,
            .effect = binding.effect,.pitch_range = binding.pitch_range,
            .permutation = binding.permutation,.source_frame = binding.source_frame};
        if (!matches(&binding,&selection)) continue;
        if (cue->parts == HC_SATURN_WEAPON_PARTS) return HC_CAPACITY;
        if (cue->parts && binding.part <= last_part) return HC_INTEGRITY;
        status = weapon_clip(audio,source,loaded,&binding,&cue->clips[cue->parts]);
        if (status != HC_OK) return status;
        last_part = binding.part;
        ++cue->parts;
    }
    return cue->parts ? HC_OK : HC_MISSING_SOURCE;
}

HcStatus hc_saturn_weapon_audio_prepare(HcSaturnWeaponAudio *out, const HcSaturnSfxPlayer *source,
                                        uint16_t weapons)
{
    HcSaturnWeaponAudio audio = {0};
    HcGameSfxBinding loaded[HC_SATURN_WEAPON_CLIPS];
    if (!out || !source || !source->map || !source->read || !source->scratch ||
        ((uintptr_t)source->scratch & 31u) || !weapons || (weapons >> HC_WEAPONS))
        return HC_INVALID_ARGUMENT;
    if (out->ready) return HC_NOT_READY;
#if defined(JO_COMPILE_WITH_AUDIO_DRIVER_SUPPORT) || defined(JO_COMPILE_WITH_AUDIO_DSP_SUPPORT)
    return HC_UNSUPPORTED_VERSION;
#endif
    for (unsigned channel = 0; channel < HC_SATURN_WEAPON_CHANNELS; ++channel)
        if (jo_audio_is_channel_playing(HC_SATURN_WEAPON_CHANNEL+channel)) return HC_NOT_READY;
    for (unsigned weapon = 0; weapon < HC_WEAPONS; ++weapon) {
        if (!(weapons & (1u << weapon))) continue;
        HcGameSfxEvent fire = weapon == HC_SHOTGUN ? HC_SFX_ANIMATION_FIRE : HC_SFX_FIRE;
        HcStatus status = prepare_weapon_cue(&audio,source,loaded,&audio.fire[weapon],weapon,fire,
                                             weapon == HC_PLASMA_PISTOL ? 0 : UINT32_MAX);
        if (status != HC_OK) return status;
        if (weapon == HC_SHOTGUN) {
            static const HcGameSfxEvent roles[] = {HC_SFX_RELOAD_ENTER, HC_SFX_RELOAD_EMPTY, HC_SFX_RELOAD_EXIT_EMPTY,
                HC_SFX_RELOAD_EXIT_FULL, HC_SFX_DRY, HC_SFX_MELEE};
            _Static_assert(sizeof(roles)/sizeof(*roles) == HC_SATURN_SHOTGUN_EXTRA_CUES,
                           "Shotgun source cue inventory differs");
            for (unsigned i = 0; i < HC_SATURN_SHOTGUN_EXTRA_CUES; ++i) {
                status = prepare_weapon_cue(&audio,source,loaded,&audio.shotgun[i],weapon,roles[i],0);
                if (status != HC_OK) return status;
            }
        }
        if (weapon != HC_PLASMA_PISTOL) continue;
        status = prepare_weapon_cue(&audio,source,loaded,&audio.plasma[PLASMA_CHARGED],weapon,HC_SFX_FIRE,1);
        if (status == HC_OK)
            status = prepare_weapon_cue(&audio,source,loaded,&audio.plasma[PLASMA_DRY],weapon,HC_SFX_DRY,0);
        if (status == HC_OK)
            status = prepare_weapon_cue(&audio,source,loaded,&audio.plasma[PLASMA_MISFIRE],weapon,HC_SFX_MISFIRE,0);
        if (status != HC_OK) return status;
    }
    audio.ready = 1;
    *out = audio;
    return HC_OK;
}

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

HcStatus hc_saturn_weapon_audio_events(HcSaturnWeaponAudio *audio, const HcMatchEvents *events)
{
    if (!audio || !events || events->count > events->capacity || (events->count && !events->items))
        return HC_INVALID_ARGUMENT;
    if (!audio->ready) return HC_NOT_READY;
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->kind != HC_MATCH_FIRED &&
            !(event->weapon == HC_PLASMA_PISTOL && (event->kind == HC_MATCH_DRY || event->kind == HC_MATCH_MISFIRE)) &&
            !(event->weapon == HC_SHOTGUN &&
              (event->kind == HC_MATCH_RELOAD || event->kind == HC_MATCH_DRY || event->kind == HC_MATCH_MELEE))) continue;
        if (event->actor >= HC_ACTORS || event->weapon >= HC_WEAPONS) return HC_INTEGRITY;
        const HcSaturnWeaponCue *cue = &audio->fire[event->weapon];
        if (event->weapon == HC_PLASMA_PISTOL) {
            if (event->effect_variant > 1) return HC_INTEGRITY;
            if (event->kind == HC_MATCH_MISFIRE && event->effect_variant) continue;
            if (event->kind == HC_MATCH_MISFIRE) cue = &audio->plasma[PLASMA_MISFIRE];
            else if (event->kind == HC_MATCH_DRY) cue = &audio->plasma[PLASMA_DRY];
            else if (event->effect_variant) cue = &audio->plasma[PLASMA_CHARGED];
        } else if (event->weapon == HC_SHOTGUN) {
            if (event->kind == HC_MATCH_DRY) cue = &audio->shotgun[SHOTGUN_DRY];
            else if (event->kind == HC_MATCH_MELEE) cue = &audio->shotgun[SHOTGUN_MELEE];
            else if (event->kind == HC_MATCH_RELOAD) {
                if (event->effect_variant < HC_RELOAD_ENTER || event->effect_variant > HC_RELOAD_EXIT_FULL)
                    return HC_INTEGRITY;
                cue = &audio->shotgun[SHOTGUN_RELOAD_ENTER + event->effect_variant - HC_RELOAD_ENTER];
            }
        }
        unsigned parts = cue->parts;
        if (!parts) {
            ++audio->missing;
            continue;
        }
        if (parts > HC_SATURN_WEAPON_PARTS) return HC_INTEGRITY;
        const unsigned starts = HC_SATURN_WEAPON_CHANNELS - parts + 1u;
        unsigned first = audio->next_channel % starts;
        unsigned scanned = 0;
        while (scanned < starts && (weapon_channels_protected(audio,first,parts) || weapon_channels_playing(first,parts))) {
            first = (first+1u)%starts;
            ++scanned;
        }
        if (scanned == starts) {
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
        /* A completed part can be reused while the old cue's tail still plays. */
        for (unsigned i = 0; i < HC_SATURN_WEAPON_CHANNELS; ++i)
            audio->voice_group[i] &= (uint8_t)~assigned;
        for (unsigned part = 0; part < parts; ++part) {
            audio->voice_group[first+part] = (uint8_t)assigned;
            jo_audio_play_sound_on_channel(&audio->clips[cue->clips[part]],
                                           (unsigned char)(channel+part));
        }
        audio->next_channel = (uint8_t)((first+parts)%HC_SATURN_WEAPON_CHANNELS);
        if (event->kind == HC_MATCH_FIRED) {
            ++audio->fired[event->actor][event->weapon];
            if (event->weapon == HC_PLASMA_PISTOL && event->effect_variant)
                ++audio->plasma_charged[event->actor];
        }
    }
    return HC_OK;
}

void hc_saturn_weapon_audio_stop(HcSaturnWeaponAudio *audio)
{
    if (!audio || !audio->ready) return;
    for (unsigned i = 0; i < HC_SATURN_WEAPON_CHANNELS; ++i)
        jo_audio_stop_channel((unsigned char)(HC_SATURN_WEAPON_CHANNEL+i));
    audio->ready = 0;
}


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

static HcStatus resident_grenade_cue(HcSaturnGrenadeAudio *audio, const HcSaturnSfxPlayer *source,
    uint32_t offsets[HC_SATURN_GRENADE_CLIPS], unsigned subject, HcGameSfxEvent event,
    unsigned material, unsigned variant, uint8_t *route, bool required, uint32_t pcm_begin, uint32_t pcm_end) {
    HcGameSfxBinding selected = {0};
    uint32_t first, count, size;
    HcStatus status = hc_game_sfx_range(source->map,subject,event,&first,&count);
    if (status != HC_OK) return status;
    for (uint32_t i = 0; i < count; ++i) {
        HcGameSfxBinding binding;
        status = hc_game_sfx_binding_at(source->map,first+i,&binding);
        if (status != HC_OK) return status;
        if (binding.trigger != material || binding.effect != variant) continue;
        if (selected.bytes && selected.part != binding.part) {
            if (required) return HC_UNSUPPORTED_VERSION;
            *route = GRENADE_DEFERRED;
            return HC_OK;
        }
        if (!selected.bytes || binding.bytes < selected.bytes) selected = binding;
    }
    if (!selected.bytes) return required ? HC_MISSING_SOURCE : HC_OK;
    for (unsigned i = 0; i < audio->clip_count; ++i) {
        if (offsets[i] == selected.offset) {
            *route = (uint8_t)(i+1);
            return HC_OK;
        }
    }
    size = (selected.bytes-32+31u) & ~UINT32_C(31);
    if (audio->clip_count == HC_SATURN_GRENADE_CLIPS ||
        size > pcm_end-pcm_begin-audio->resident_bytes) {
        if (required) return HC_CAPACITY;
        *route = GRENADE_DEFERRED;
        return HC_OK;
    }
    jo_sound *sound = &audio->clips[audio->clip_count];
    status = upload_sound(source,&selected,pcm_begin+audio->resident_bytes,size,sound);
    if (status != HC_OK) return status;
    sound->volume = GRENADE_VOLUME;
    offsets[audio->clip_count++] = selected.offset;
    audio->resident_bytes += size;
    *route = audio->clip_count;
    return HC_OK;
}

HcStatus hc_saturn_grenade_audio_prepare_range(HcSaturnGrenadeAudio *out, const HcSaturnSfxPlayer *source,
                                               uint64_t material_mask, uint32_t pcm_begin, uint32_t pcm_end) {
    HcSaturnGrenadeAudio audio = {0};
    uint32_t offsets[HC_SATURN_GRENADE_CLIPS];
    if (!out || !source || !source->map || !source->read || !source->scratch ||
        ((uintptr_t)source->scratch & 31u) || source->scratch_bytes < HC_GAME_SFX_SECTOR ||
        (pcm_begin != HC_SATURN_GRENADE_PCM_BEGIN &&
         pcm_begin < HC_SATURN_MATCH_GRENADE_PCM_BEGIN) ||
        pcm_end <= pcm_begin || pcm_end > HC_SATURN_EXPANDED_VOICE_PCM_BEGIN ||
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
    for (unsigned type = 0; type < HC_GRENADES; ++type) {
        unsigned subject = HC_SFX_GRENADE_BASE + type;
        HcStatus status = resident_grenade_cue(&audio,source,offsets,subject,HC_SFX_GRENADE_THROW,
                                              0,0,&audio.launch[type],true,pcm_begin,pcm_end);
        if (status == HC_OK)
            status = resident_grenade_cue(&audio,source,offsets,subject,HC_SFX_GRENADE_DETONATE,
                                           0,0,&audio.detonate[type],true,pcm_begin,pcm_end);
        if (status != HC_OK) return status;
    }
    for (unsigned material = 0; material < HC_MATCH_MATERIAL_TYPES; ++material) {
        if (!(material_mask & (UINT64_C(1) << material))) continue;
        for (unsigned type = 0; type < HC_GRENADES; ++type) {
            unsigned subject = HC_SFX_GRENADE_BASE + type;
            for (unsigned variant = 0; variant < 2; ++variant) {
                HcStatus status = resident_grenade_cue(&audio,source,offsets,subject,HC_SFX_GRENADE_CONTACT,
                    material,variant,&audio.contact[type][variant][material],false,pcm_begin,pcm_end);
                if (status != HC_OK) return status;
            }
        }
    }
    for (unsigned material = 0; material < HC_MATCH_MATERIAL_TYPES; ++material) {
        if (!(material_mask & (UINT64_C(1) << material))) continue;
        for (unsigned type = 0; type < HC_GRENADES; ++type) {
            HcStatus status = resident_grenade_cue(&audio,source,offsets,HC_SFX_GRENADE_BASE+type,
                HC_SFX_GRENADE_SURFACE_DETONATE,material,0,&audio.surface[type][material],false,pcm_begin,pcm_end);
            if (status != HC_OK) return status;
        }
    }
    audio.ready = 1;
    *out = audio;
    return HC_OK;
}

HcStatus hc_saturn_grenade_audio_prepare_at(HcSaturnGrenadeAudio *out, const HcSaturnSfxPlayer *source,
                                            uint64_t material_mask, uint32_t pcm_begin) {
    return hc_saturn_grenade_audio_prepare_range(out,source,material_mask,pcm_begin,HC_SATURN_PORTAL_PCM_BEGIN);
}

HcStatus hc_saturn_grenade_audio_prepare(HcSaturnGrenadeAudio *out, const HcSaturnSfxPlayer *source,
                                        uint64_t material_mask) {
    return hc_saturn_grenade_audio_prepare_at(out,source,material_mask,HC_SATURN_GRENADE_PCM_BEGIN);
}

static bool play_grenade_cue(HcSaturnGrenadeAudio *audio, unsigned route, unsigned priority) {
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
    jo_audio_play_sound_on_channel(&audio->clips[route-1],channel);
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
            if (play_grenade_cue(audio,audio->launch[event->grenade],2)) ++audio->launched;
        } else if (event->kind == HC_MATCH_GRENADE_CONTACT && event->material < HC_MATCH_MATERIAL_TYPES &&
                   event->effect_variant < 2) {
            if (play_grenade_cue(audio,audio->contact[event->grenade][event->effect_variant][event->material],1))
                ++audio->contacted;
        } else if (event->kind == HC_MATCH_GRENADE_DETONATED) {
            if (play_grenade_cue(audio,audio->detonate[event->grenade],3)) ++audio->detonated;
            if (event->material < HC_MATCH_MATERIAL_TYPES)
                play_grenade_cue(audio,audio->surface[event->grenade][event->material],2);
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

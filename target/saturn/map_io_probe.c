#include <jo/jo.h>
#include <string.h>
#include "runtime_map.h"
#include "hc/collision_materials.h"
#ifdef HC_MAP_PROBE_ANNOUNCER
#include "match_voice_audio.h"
#include "sound_layout.h"
#endif

typedef struct { uint32_t leaf, plane; HcCollisionPoint point; uint8_t material; } ContactCase;
#include "map_io_inputs.h"

#ifdef HC_MAP_PROBE_CONTACT
volatile uint32_t map_contact_export[3];

static HcStatus check_contact(unsigned map, const HcCollisionMaterials *materials) {
    for (unsigned i = map ? contact_ends[map-1] : 0; i < contact_ends[map]; ++i) {
        const ContactCase *test = &contact_cases[i];
        uint8_t material = 255;
        HcStatus status = hc_collision_material_at(materials, test->leaf, test->plane, test->point, &material);
        if (status != (test->material == 255 ? HC_MISSING_SOURCE : HC_OK) || material != test->material)
            return HC_INTEGRITY;
        ++map_contact_export[0];
    }
    return HC_OK;
}

#ifndef HC_MAP_PROBE_CONTACT_RESIDENT
static HcStatus check_detached_contact(unsigned map, uint32_t planes, uint32_t leaves) {
    HcSaturnDiscFile file = {0};
    HcCollisionMaterials materials;
    HcBuffer buffer = {(void *)JO_WORK_RAM_LOW, 1024u * 1024u, 0};
    char name[] = "C00B00.HCI";
    HcStatus status;
    name[1] += map / 10;
    name[2] += map % 10;
    status = hc_saturn_disc_open(&file, name);
    if (status == HC_OK) status = hc_saturn_disc_read(&file, 0, file.bytes, &buffer);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    status = hc_collision_materials_open(buffer.data, buffer.used, &materials);
    if (status != HC_OK) return status;
    if (materials.plane_count != planes || materials.leaf_count != leaves) return HC_INTEGRITY;
    return check_contact(map, &materials);
}
#endif
#endif
#ifdef HC_MAP_PROBE_SFX
#include "game_sfx_player.h"
#ifdef HC_MAP_PROBE_PORTAL_AUDIO
volatile uint32_t map_portal_audio_export;
static HcMatchEvent portal_event;
#endif

#ifdef HC_MAP_PROBE_GRENADE_RESIDENT
#include "hc/grenade_vfx.h"
enum { GRENADE_PAGE_BYTES = 48u * 1024u };
static uint8_t grenade_work[128u * 1024u] __attribute__((aligned(32)));
static HcSaturnGrenadeAudio grenade_audio;
enum { RESIDENT_MAPS, RESIDENT_BYTES, LIVE_THROW, LIVE_CONTACT, LIVE_DETONATION,
       LIVE_DEFERRED, LIVE_PAD, LIVE_CAPTURE, LIVE_VFX_TICK, LIVE_WORDS };
volatile uint32_t map_live_grenade_export[LIVE_WORDS];
static HcGrenadeVfx pad_grenade_vfx;

static HcStatus prepare_grenade_audio(const HcSaturnRuntimeMap *map, unsigned index,
                                      const HcGrenadePhysics *physics) {
    HcSaturnDiscFile file = {0};
    HcGameSfxMap sound_map;
    HcStatus status = hc_saturn_disc_open(&file, "MATCHSFX.HCA");
    if (status == HC_OK)
        status = hc_saturn_sfx_read_map(&file,index,(HcBuffer){grenade_work,GRENADE_PAGE_BYTES,0},&sound_map);
    if (status == HC_OK) {
        const HcSaturnSfxPlayer source = {&sound_map, hc_saturn_sfx_disc_read, &file, grenade_work + GRENADE_PAGE_BYTES,
            sizeof(grenade_work) - GRENADE_PAGE_BYTES, HC_SATURN_GAME_PCM_BEGIN,
            (HC_SATURN_GRENADE_PCM_BEGIN - HC_SATURN_GAME_PCM_BEGIN) / 2, 7, 2};
        uint64_t mask = hc_collision_materials_mask(&map->contact_materials) |
            (UINT64_C(1) << physics->body_material) | (UINT64_C(1) << physics->shield_material);
        status = hc_saturn_grenade_audio_prepare(&grenade_audio, &source, mask);
    }
    hc_saturn_disc_close(&file);
    if (status == HC_OK) {
        ++map_live_grenade_export[RESIDENT_MAPS];
        if (grenade_audio.resident_bytes > map_live_grenade_export[RESIDENT_BYTES])
            map_live_grenade_export[RESIDENT_BYTES] = grenade_audio.resident_bytes;
    }
    return status;
}

static void capture_grenade_audio(void) {
    unsigned field = jo_core_get_vblank_count();
    while (jo_core_get_vblank_count() - field < 3) { }
}
#endif

#ifdef HC_MAP_PROBE_GRENADE_AUDIO
volatile uint32_t map_grenade_audio_export;

static HcStatus check_grenade_pcm(const HcSaturnSfxPlayer *config) {
    static const struct { unsigned type; HcGameSfxEvent event; unsigned material; } cases[] = {
        {HC_FRAG, HC_SFX_GRENADE_THROW, 0}, {HC_FRAG, HC_SFX_GRENADE_CONTACT, 7},
        {HC_FRAG, HC_SFX_GRENADE_DETONATE, 0}, {HC_PLASMA_GRENADE, HC_SFX_GRENADE_CONTACT, 7},
        {HC_PLASMA_GRENADE, HC_SFX_GRENADE_DETONATE, 0}
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        unsigned subject = HC_SFX_GRENADE_BASE + cases[i].type;
        uint32_t first, count;
        HcGameSfxBinding binding;
        HcSaturnSfxPlayer player = {0};
        HcStatus status = hc_game_sfx_range(config->map,subject,cases[i].event,&first,&count);
        if (status != HC_OK) return status;
        for (uint32_t j = 0; j < count; ++j) {
            status = hc_game_sfx_binding_at(config->map,first+j,&binding);
            if (status != HC_OK) return status;
            if (binding.trigger == cases[i].material && !binding.effect) break;
            if (j+1 == count) return HC_MISSING_SOURCE;
        }
        if (!count) return HC_MISSING_SOURCE;
        const HcSaturnSfxSelection selection = {subject,cases[i].event,binding.trigger,binding.effect,
            binding.pitch_range,binding.permutation,binding.source_frame,JO_MAX_AUDIO_VOLUME,0};
        status = hc_saturn_sfx_player_init(&player,config);
        if (status == HC_OK) status = hc_saturn_sfx_play(&player,&selection);
        if (status == HC_OK)
            status = config->read(config->context,binding.offset/HC_GAME_SFX_SECTOR,
                (binding.bytes+HC_GAME_SFX_SECTOR-1)/HC_GAME_SFX_SECTOR,config->scratch);
        if (status == HC_OK && memcmp(config->scratch+32,
            (const void *)(JO_SOUND_RAM+config->sound_offset),binding.bytes-32)) status = HC_INTEGRITY;
        hc_saturn_sfx_stop(&player);
        if (status != HC_OK) return status;
        ++map_grenade_audio_export;
    }
    return HC_OK;
}
#endif

#ifdef HC_MAP_PROBE_PLASMA_AUDIO
#ifdef HC_MAP_PROBE_CHARGE_AUDIO
#include "charge_audio.h"
static HcStatus check_charge_audio_map(const HcSaturnSfxPlayer *, unsigned);
#endif
volatile uint32_t map_plasma_audio_export[4];
static HcMatchEvent plasma_fire_events[2][2];

static HcStatus check_plasma_audio_map(const HcSaturnSfxPlayer *source, unsigned edition) {
    static const struct { HcMatchEventKind kind; HcGameSfxEvent role; uint8_t trigger; } cues[] = {
        {HC_MATCH_FIRED, HC_SFX_FIRE, 0}, {HC_MATCH_FIRED, HC_SFX_FIRE, 1},
        {HC_MATCH_DRY, HC_SFX_DRY, 0}, {HC_MATCH_MISFIRE, HC_SFX_MISFIRE, 0}
    };
    HcSaturnWeaponAudio audio = {0};
    HcSaturnGrenadeAudio grenades = {0};
    uint16_t weapons = (1u << HC_PLASMA_PISTOL) | (1u << HC_ASSAULT_RIFLE);
    HcStatus status = hc_saturn_weapon_audio_prepare(&audio, source, weapons);
    if (status != HC_OK) return status;
    uint32_t grenade_begin = HC_SATURN_GAME_PCM_BEGIN + audio.resident_bytes;
    if (grenade_begin < HC_SATURN_MATCH_GRENADE_PCM_BEGIN) grenade_begin = HC_SATURN_MATCH_GRENADE_PCM_BEGIN;
    status = hc_saturn_grenade_audio_prepare_at(&grenades,source,0,grenade_begin);
    if (status == HC_OK && (audio.clip_count != 5 || !grenades.resident_bytes)) status = HC_INTEGRITY;
    for (unsigned i = 0; status == HC_OK && i < sizeof(cues)/sizeof(cues[0]); ++i) {
        uint32_t first, count;
        HcGameSfxBinding binding;
        unsigned clip = 0;
        status = hc_game_sfx_range(source->map, HC_PLASMA_PISTOL, cues[i].role, &first, &count);
        if (status != HC_OK) break;
        unsigned row = 0;
        for (; row < count; ++row) {
            status = hc_game_sfx_binding_at(source->map, first + row, &binding);
            if (status != HC_OK || binding.trigger == cues[i].trigger) break;
        }
        if (status != HC_OK) break;
        if (row == count) { status = HC_MISSING_SOURCE; break; }
        status = source->read(source->context,binding.offset/HC_GAME_SFX_SECTOR,
            (binding.bytes+HC_GAME_SFX_SECTOR-1)/HC_GAME_SFX_SECTOR,source->scratch);
        if (status != HC_OK) break;
        for (; clip < audio.clip_count; ++clip)
            if (audio.clips[clip].data_length == binding.bytes-32 &&
                !memcmp(source->scratch+32, (const void *)(JO_SOUND_RAM+audio.clips[clip].resident-1),
                        binding.bytes-32)) break;
        if (clip == audio.clip_count) { status = HC_INTEGRITY; break; }
        for (unsigned j = 0; j < audio.clip_count; ++j) audio.clips[j].current_playing_channel = 255;
        HcMatchEvent event = {.kind=cues[i].kind,.weapon=HC_PLASMA_PISTOL,.effect_variant=cues[i].trigger};
        if (i < 2) {
            event = plasma_fire_events[edition][i];
            if (event.kind != HC_MATCH_FIRED || event.weapon != HC_PLASMA_PISTOL ||
                event.effect_variant != cues[i].trigger) { status = HC_INTEGRITY; break; }
        }
        HcMatchEvents events = {&event,1,1};
        map_plasma_audio_export[0] = edition*4+i+1;
        status = hc_saturn_weapon_audio_events(&audio,&events);
        unsigned channel = audio.clips[clip].current_playing_channel;
        if (status == HC_OK && (channel >= HC_SATURN_WEAPON_CHANNELS || !jo_audio_is_channel_playing(channel)))
            status = HC_INTEGRITY;
        if (status == HC_OK) {
            unsigned field = jo_core_get_vblank_count();
            while (jo_core_get_vblank_count() - field < 70) { }
            jo_audio_stop_channel((unsigned char)channel);
            ++map_plasma_audio_export[1];
        }
        map_plasma_audio_export[0] = 0;
    }
    if (status == HC_OK) {
        HcMatchEvent event = {.kind=HC_MATCH_MISFIRE,.weapon=HC_PLASMA_PISTOL,.effect_variant=1};
        HcMatchEvents events = {&event,1,1};
        unsigned next = audio.next_channel;
        status = hc_saturn_weapon_audio_events(&audio,&events);
        if (status == HC_OK && (audio.next_channel != next || audio.missing ||
            audio.fired[0][HC_PLASMA_PISTOL] != 2 || audio.plasma_charged[0] != 1))
            status = HC_INTEGRITY;
        if (status == HC_OK) {
            ++map_plasma_audio_export[2];
            map_plasma_audio_export[3] = audio.resident_bytes;
        }
    }
    if (status == HC_OK) {
        HcMatchEvent event = {.kind=HC_MATCH_FIRED,.weapon=HC_ASSAULT_RIFLE};
        HcMatchEvents events = {&event,1,1};
        unsigned channel = HC_SATURN_WEAPON_CHANNEL+audio.next_channel;
        status = hc_saturn_weapon_audio_events(&audio,&events);
        if (status == HC_OK && (audio.fired[0][HC_ASSAULT_RIFLE] != 1 ||
            !jo_audio_is_channel_playing((unsigned char)channel) ||
            !jo_audio_is_channel_playing((unsigned char)(channel+1)))) status = HC_INTEGRITY;
    }
    if (status == HC_OK) {
        hc_saturn_weapon_audio_stop(&audio);
        status = hc_saturn_weapon_audio_prepare(&audio,source,weapons);
        HcMatchEvent event = {.kind=HC_MATCH_FIRED,.weapon=HC_PLASMA_PISTOL};
        HcMatchEvents events = {&event,1,1};
        for (unsigned i = 0; status == HC_OK && i < HC_SATURN_WEAPON_CHANNELS; ++i)
            status = hc_saturn_weapon_audio_events(&audio,&events);
        if (status == HC_OK && audio.replaced) status = HC_INTEGRITY;
        for (unsigned i = 0; status == HC_OK && i < HC_SATURN_WEAPON_CHANNELS; ++i)
            if (!jo_audio_is_channel_playing((unsigned char)(HC_SATURN_WEAPON_CHANNEL+i))) status = HC_INTEGRITY;
        event.weapon = HC_ASSAULT_RIFLE;
        if (status == HC_OK) status = hc_saturn_weapon_audio_events(&audio,&events);
        if (status == HC_OK && (audio.replaced != 1 || audio.voice_group[0] != 3 || audio.voice_group[1] != 3))
            status = HC_INTEGRITY;
        event.weapon = HC_PLASMA_PISTOL;
        for (unsigned i = 0; status == HC_OK && i < HC_SATURN_WEAPON_CHANNELS-1; ++i)
            status = hc_saturn_weapon_audio_events(&audio,&events);
        if (status == HC_OK && (!jo_audio_is_channel_playing(HC_SATURN_WEAPON_CHANNEL) ||
            jo_audio_is_channel_playing(HC_SATURN_WEAPON_CHANNEL+1))) status = HC_INTEGRITY;
        if (status == HC_OK) status = hc_saturn_weapon_audio_events(&audio,&events);
        if (status == HC_OK && (!jo_audio_is_channel_playing(HC_SATURN_WEAPON_CHANNEL) ||
            !jo_audio_is_channel_playing(HC_SATURN_WEAPON_CHANNEL+1))) status = HC_INTEGRITY;
    }
    hc_saturn_grenade_audio_stop(&grenades);
    hc_saturn_weapon_audio_stop(&audio);
    return status;
}

static HcStatus plasma_audio_flow(void) {
    HcSaturnDiscFile file = {0};
    HcGameSfxMap map;
    uint8_t *work = (void *)(JO_WORK_RAM_LOW + 16384u);
    HcStatus status = hc_saturn_disc_open(&file,"MATCHSFX.HCA");
    for (unsigned edition = 0; status == HC_OK && edition < 2; ++edition) {
        status = hc_saturn_sfx_read_map(&file,edition ? 13 : 0,(HcBuffer){work,65536u,0},&map);
        if (status != HC_OK) break;
        const HcSaturnSfxPlayer source = {.map=&map,.read=hc_saturn_sfx_disc_read,.context=&file,
            .scratch=work+65536u,.scratch_bytes=128u*1024u,.sound_offset=HC_SATURN_GAME_PCM_BEGIN};
        status = check_plasma_audio_map(&source,edition);
#ifdef HC_MAP_PROBE_CHARGE_AUDIO
        if (status == HC_OK) status = check_charge_audio_map(&source,edition ? 13 : 0);
#endif
    }
    hc_saturn_disc_close(&file);
    return status;
}
#endif

static HcStatus sfx_flow(void) {
    HcSaturnDiscFile file = {0};
    HcGameSfxMap map;
    HcGameSfxBinding binding;
    HcSaturnSfxPlayer player;
    uint32_t first, count;
    uint8_t *work = (void *)(JO_WORK_RAM_LOW + 16384u);
    HcStatus status = hc_saturn_disc_open(&file, "MATCHSFX.HCA");
    if (status != HC_OK) return status;
    status = hc_saturn_sfx_read_map(&file,0,(HcBuffer){work,65536u,0},&map);
    if (status == HC_OK) status = hc_game_sfx_range(&map, HC_ASSAULT_RIFLE, HC_SFX_FIRE, &first, &count);
    if (status == HC_OK) status = count ? hc_game_sfx_binding_at(&map, first, &binding) : HC_MISSING_SOURCE;
    if (status == HC_OK) {
        const HcSaturnSfxPlayer config = {&map, hc_saturn_sfx_disc_read, &file, work + 65536u, 128u * 1024u,
                                         HC_SATURN_GAME_PCM_BEGIN, 98304u, 8, 2};
        const HcSaturnSfxSelection select = {HC_ASSAULT_RIFLE, HC_SFX_FIRE, binding.trigger, binding.effect,
            binding.pitch_range, binding.permutation, binding.source_frame, JO_MAX_AUDIO_VOLUME, 0};
        unsigned parts = 0;
        status = hc_saturn_sfx_player_init(&player, &config);
        if (status == HC_OK) status = hc_saturn_sfx_play(&player, &select);
        for (uint32_t i = 0; status == HC_OK && i < count; ++i) {
            HcGameSfxBinding part;
            status = hc_game_sfx_binding_at(&map, first + i, &part);
            if (status != HC_OK) break;
            if (part.trigger != select.trigger || part.effect != select.effect || part.pitch_range != select.pitch_range ||
                part.permutation != select.permutation || part.source_frame != select.source_frame) continue;
            status = hc_saturn_sfx_disc_read(&file, part.offset / HC_GAME_SFX_SECTOR,
                              (part.bytes + HC_GAME_SFX_SECTOR - 1u) / HC_GAME_SFX_SECTOR, config.scratch);
            if (status == HC_OK && memcmp(config.scratch + 32u, (const void *)(JO_SOUND_RAM + config.sound_offset +
                                          parts * config.slot_bytes), part.bytes - 32u)) status = HC_INTEGRITY;
            ++parts;
        }
        if (status == HC_OK && parts != config.channels) status = HC_INTEGRITY;
#ifdef HC_MAP_PROBE_GRENADE_AUDIO
        if (status == HC_OK) {
            hc_saturn_sfx_stop(&player);
            status = check_grenade_pcm(&config);
        }
#endif
#ifdef HC_MAP_PROBE_PORTAL_AUDIO
        if (status == HC_OK) {
            HcSaturnPortalAudio portal = {0};
            HcMatchEvent bot = portal_event;
            HcMatchEvents events = {&bot, 1, 1};
            hc_saturn_sfx_stop(&player);
            status = hc_saturn_portal_audio_prepare(&portal, &config);
            if (status == HC_OK && (portal_event.kind != HC_MATCH_TELEPORTED ||
                memcmp(config.scratch + 32u, (const void *)(JO_SOUND_RAM + HC_SATURN_PORTAL_PCM_BEGIN),
                       portal.sound.data_length))) status = HC_INTEGRITY;
            hc_saturn_disc_close(&file);
            bot.actor = 1;
            if (status == HC_OK) status = hc_saturn_portal_audio_events(&portal, &events, 1);
            if (status == HC_OK && jo_audio_is_channel_playing(HC_SATURN_PORTAL_CHANNEL)) status = HC_INTEGRITY;
            events.items = &portal_event;
            if (status == HC_OK) status = hc_saturn_portal_audio_events(&portal, &events, 1);
            if (status == HC_OK) map_portal_audio_export = portal.sound.data_length;
        }
#endif
    }
    hc_saturn_disc_close(&file);
    return status;
}
#endif
#ifdef HC_MAP_PROBE_VIEWMODEL
#include "scene_transaction.h"
#include "viewmodel_layer.h"
static uint32_t viewmodel_index[HC_FP_SPRITE_INDEX_MAX / 4];
static uint32_t viewmodel_scratch[65536 / 4];

#ifdef HC_MAP_PROBE_PLASMA_VIEWMODEL
volatile uint32_t map_plasma_pose_export[12];

static HcStatus plasma_viewmodel_flow(void) {
    static const HcFpPose poses[] = {HC_FP_OVERCHARGED, HC_FP_SECONDARY_FIRE, HC_FP_OVERHEATING,
        HC_FP_OVERHEATED, HC_FP_OVERHEATED_EXIT, HC_FP_OVERHEATED_RECOIL};
    const HcBuffer index = {viewmodel_index, sizeof(viewmodel_index), 0};
#ifdef HC_MAP_PROBE_PLASMA_PACKED
    const HcBuffer work = {(void *)(JO_WORK_RAM_LOW + 131072u), 92160u, 0};
#else
    const HcBuffer work = {(void *)(JO_WORK_RAM_LOW + 131072u), 147456u, 0};
#endif
    for (unsigned layout = 0; layout < 3; ++layout) {
        HcSaturnViewmodel layer = {0};
        unsigned views = layout ? 1 : 2;
        unsigned split = views == 2;
        unsigned height = 224 / views;
#ifdef HC_MAP_PROBE_PLASMA_BANDS
        size_t pool_bytes = split ? 36864u : 92160u;
#else
        size_t pool_bytes = split ? 65536u : work.capacity;
#endif
#ifdef HC_MAP_PROBE_PLASMA_PACKED
        HcStatus status = hc_saturn_viewmodel_open_packed(&layer,index,views,pool_bytes);
#else
        HcStatus status = hc_saturn_viewmodel_open(&layer,index,views,pool_bytes);
#endif
        for (unsigned i = 0; status == HC_OK && i < sizeof(poses)/sizeof(poses[0]); ++i) {
            unsigned field = jo_core_get_vblank_count();
            for (unsigned eye = 0; status == HC_OK && eye < views; ++eye) {
                HcEdition edition = (HcEdition)(layout ? layout-1 : eye);
                uint32_t bytes, commands;
                HcFpSprite sprite;
                status = hc_fp_sprite_find_pose(&layer.index,edition,split ? HC_FP_SPLIT : HC_FP_FULL,
                                                HC_PLASMA_PISTOL,poses[i],&sprite);
                if (status != HC_OK) break;
#ifdef HC_MAP_PROBE_PLASMA_BANDS
                status = hc_saturn_viewmodel_load_bands(&layer,eye,edition,HC_PLASMA_PISTOL,poses[i],work);
                bytes = layer.eye[eye].bands.bytes;
                commands = layer.eye[eye].bands.count;
#else
                status = hc_saturn_viewmodel_load_poses(&layer,eye,edition,HC_PLASMA_PISTOL,1u << poses[i],work,NULL);
                bytes = sprite.bytes;
                commands = 1;
#endif
                if (status != HC_OK) break;
                map_plasma_pose_export[10+split] += (sprite.bytes+HC_FP_SPRITE_SECTOR-1u)/HC_FP_SPRITE_SECTOR;
                if (bytes > map_plasma_pose_export[2+split]) map_plasma_pose_export[2+split] = bytes;
                if (commands > map_plasma_pose_export[4+split]) map_plasma_pose_export[4+split] = commands;
            }
            map_plasma_pose_export[6+split] += jo_core_get_vblank_count() - field;
            field = jo_core_get_vblank_count();
            if (status == HC_OK) status = hc_saturn_scene_begin();
            for (unsigned eye = 0; status == HC_OK && eye < views; ++eye) {
                int top = (int)(eye * height);
                jo_3d_select_window(eye);
                if (!jo_3d_window(0,top,319,top+(int)height-1,32000,160,top+(int)height/2))
                    status = HC_INTEGRITY;
                else status = hc_saturn_viewmodel_stage(&layer,eye,poses[i]);
            }
            if (status == HC_OK) status = hc_saturn_scene_submit();
            if (status == HC_OK) status = hc_saturn_scene_wait_published();
            if (status != HC_OK) break;
            map_plasma_pose_export[8+split] += jo_core_get_vblank_count() - field;
            map_plasma_pose_export[0] = layout*6+i+1;
            ++map_plasma_pose_export[1];
            field = jo_core_get_vblank_count();
            while (jo_core_get_vblank_count() - field < 4) { }
            map_plasma_pose_export[0] = 0;
        }
        hc_saturn_scene_abort();
        if (layer.file.handle) {
            HcStatus closed = hc_saturn_viewmodel_close(&layer);
            if (status == HC_OK) status = closed;
        }
        if (status != HC_OK) return status;
    }
    return HC_OK;
}
#endif

static HcStatus viewmodel_flow(void) {
    HcSaturnViewmodel layer = {0};
    HcBuffer work = {viewmodel_scratch, sizeof(viewmodel_scratch), 0};
    HcFpPose poses[] = {HC_FP_FIRE, HC_FP_RELOAD_FULL};
    HcStatus status = hc_saturn_scene_enable((void *)JO_WORK_RAM_LOW, hc_saturn_scene_workspace(16), 16);
#ifdef HC_MAP_PROBE_PLASMA_VIEWMODEL
    if (status == HC_OK) status = plasma_viewmodel_flow();
#endif
    if (status == HC_OK)
        status = hc_saturn_viewmodel_open(&layer, (HcBuffer){viewmodel_index, sizeof(viewmodel_index), 0},
                                        2, sizeof(viewmodel_scratch));
    if (status == HC_OK) status = hc_saturn_viewmodel_load(&layer, 0, HC_XBOX, HC_PISTOL, work, NULL);
    if (status == HC_OK) {
        status = hc_saturn_viewmodel_load_poses(&layer, 1, HC_PC, HC_SHOTGUN, 1u << poses[1], work, NULL);
        if (status == HC_MISSING_SOURCE) {
            poses[1] = HC_FP_IDLE;
            status = hc_saturn_viewmodel_load(&layer, 1, HC_PC, HC_SNIPER_RIFLE, work, NULL);
        }
    }
    if (status == HC_OK) {
        work.capacity = 0;
        if (hc_saturn_viewmodel_load(&layer, 0, HC_PC, HC_SNIPER_RIFLE, work, NULL) != HC_CAPACITY)
            status = HC_INTEGRITY;
    }
    if (status == HC_OK) status = hc_saturn_scene_begin();
    for (unsigned eye = 0; status == HC_OK && eye < 2; ++eye) {
        int top = (int)eye * 112;
        jo_3d_select_window(eye);
        if (!jo_3d_window(0, top, 319, top + 111, 32000, 160, top + 56)) status = HC_INTEGRITY;
        else status = hc_saturn_viewmodel_stage(&layer, eye, poses[eye]);
    }
    if (status == HC_OK) status = hc_saturn_scene_submit();
    if (status == HC_OK) status = hc_saturn_scene_wait_published();
    hc_saturn_scene_abort();
    if (layer.file.handle) {
        HcStatus close = hc_saturn_viewmodel_close(&layer);
        if (status == HC_OK) status = close;
    }
    return status;
}
#endif
#ifdef HC_MAP_PROBE_MATCH
#include "game_runtime.h"
#include "gameplay_rules.h"
#ifdef HC_MAP_PROBE_CHARGE_AUDIO
volatile uint32_t map_charge_audio_export[4];

static HcStatus present_thermal_cues(HcSaturnChargeAudio *audio, HcMatchEventKind kind)
{
    HcMatchEvent items[HC_ACTORS];
    for (unsigned i = 0; i < HC_ACTORS; ++i)
        items[i] = (HcMatchEvent){.kind=kind,.actor=i,.weapon=HC_PLASMA_PISTOL,
                                  .effect_variant=1,.weapon_presented=1};
    HcMatchEvents events = {items,HC_ACTORS,HC_ACTORS};
    return hc_saturn_charge_audio_events(audio,&events);
}

static HcStatus check_charge_audio_map(const HcSaturnSfxPlayer *source, unsigned map)
{
    HcSaturnWeaponAudio weapons = {0};
    HcSaturnGrenadeAudio grenades = {0};
    HcSaturnPortalAudio portal = {0};
    HcSaturnChargeAudio charge = {0};
    static HcMatch held;
    memset(&held,0,sizeof(held));
    held.config.rules = &hc_gameplay_rules[map];
    for (unsigned actor = 0; actor < HC_ACTORS; ++actor) {
        held.actors[actor].alive = 1;
        held.actors[actor].weapons[0].id = HC_PLASMA_PISTOL;
        held.actors[actor].weapons[0].charge_ticks = held.config.rules->plasma_trigger->charge_ticks+1;
    }
    HcStatus status = hc_saturn_weapon_audio_prepare(&weapons,source,1u<<HC_PLASMA_PISTOL);
    uint32_t charge_begin = HC_SATURN_GAME_PCM_BEGIN+weapons.resident_bytes;
    uint32_t grenade_begin = charge_begin+HC_CHARGE_RESIDENT_BYTES;
    if (grenade_begin < HC_SATURN_MATCH_GRENADE_PCM_BEGIN) grenade_begin = HC_SATURN_MATCH_GRENADE_PCM_BEGIN;
    if (status == HC_OK) status = hc_saturn_grenade_audio_prepare_at(&grenades,source,0,grenade_begin);
    if (status == HC_OK) status = hc_saturn_portal_audio_prepare(&portal,source);
    if (status == HC_OK) status = hc_saturn_charge_audio_open(&charge,source,&weapons,charge_begin,(HcBuffer){0},NULL);
    if (status == HC_OK) status = hc_saturn_charge_audio_update(&charge,&held,true);
    if (status == HC_OK && (charge.started != HC_ACTORS || weapons.protected_channels != 0xc0)) status = HC_INTEGRITY;
    bool thermal = charge.clips[2].frames != 0;
    if (status == HC_OK) {
        HcMatchEvent event = {.kind=HC_MATCH_TELEPORTED,.actor=0};
        HcMatchEvents events = {&event,1,1};
        status = hc_saturn_portal_audio_events(&portal,&events,HC_HUMANS);
        if (status == HC_OK && thermal)
            status = present_thermal_cues(&charge,HC_MATCH_WEAPON_OVERHEATED);
        event.kind = HC_MATCH_FIRED;
        event.weapon = HC_PLASMA_PISTOL;
        for (unsigned i = 0; status == HC_OK && i < 12; ++i)
            status = hc_saturn_weapon_audio_events(&weapons,&events);
        if (status == HC_OK && (!jo_audio_is_channel_playing(6) || !jo_audio_is_channel_playing(7) ||
            !jo_audio_is_channel_playing(HC_SATURN_PORTAL_CHANNEL) ||
            (thermal && weapons.protected_channels != 0xfc))) status = HC_INTEGRITY;
    }
    if (status == HC_OK) {
        uint32_t start = jo_core_get_vblank_count();
        while (jo_core_get_vblank_count()-start < 660) { }
        status = hc_saturn_charge_audio_update(&charge,&held,false);
        if (status == HC_OK && thermal)
            status = present_thermal_cues(&charge,HC_MATCH_WEAPON_RECOVERED);
        start = jo_core_get_vblank_count();
        while (jo_core_get_vblank_count()-start < (thermal ? 60u : 8u)) { }
        if (status == HC_OK && (charge.fault || charge.underruns || charge.stopped != HC_ACTORS ||
            weapons.protected_channels || charge.loop_refills < 150*HC_ACTORS)) status = HC_INTEGRITY;
        if (status == HC_OK && thermal && (charge.thermal_finished != 2*HC_ACTORS ||
            charge.thermal_replaced)) status = HC_INTEGRITY;
    }
    if (status == HC_OK) {
        ++map_charge_audio_export[0];
        map_charge_audio_export[1] += charge.started;
        map_charge_audio_export[2] += charge.loop_refills;
        map_charge_audio_export[3] += charge.thermal_finished;
    }
    hc_saturn_charge_audio_close(&charge);
    hc_saturn_portal_audio_stop(&portal);
    hc_saturn_grenade_audio_stop(&grenades);
    hc_saturn_weapon_audio_stop(&weapons);
    return status;
}
#endif
#endif

enum { EXPORT_HEADER = 8, EXPORT_STRIDE = 4 };
volatile uint32_t map_io_export[EXPORT_HEADER + HC_MAPS * EXPORT_STRIDE];
static uint32_t scratch[8192];

#ifdef HC_MAP_PROBE_ANNOUNCER
volatile uint32_t map_announcer_export[5];
static uint8_t announcer_work[98304] __attribute__((aligned(32)));
static HcSaturnMatchVoice announcer;

static HcStatus check_announcer(void) {
    HcStatus status = hc_saturn_match_voice_open_stream(&announcer,0,
        (HcBuffer){announcer_work,sizeof(announcer_work),0},
        (HcBuffer){announcer_work,HC_MATCH_ANNOUNCER_BLOCK_BYTES,0},
        HC_SATURN_EXPANDED_VOICE_PCM_BEGIN,HC_SATURN_THERMAL_PCM_BEGIN);
    if (status != HC_OK) return status;
    const HcMatchVoiceEvent events[] = {
        {.cue=HC_VOICE_CAPTURE_THE_FLAG,.listeners=1},
        {.cue=HC_VOICE_RED_FLAG_TAKEN,.listeners=1},
        {.cue=HC_VOICE_COUNTDOWN_TIMER_END,.listeners=1},
        {.cue=HC_VOICE_DOUBLE_KILL,.listeners=1},
        {.cue=HC_VOICE_SLAYER,.listeners=1}
    };
    for (unsigned i = 0; i < sizeof(events)/sizeof(*events); ++i)
        hc_saturn_match_voice_emit(&announcer,&events[i]);
    uint32_t first = jo_core_get_vblank_count(), last = first - 1;
    map_announcer_export[0] = 1;
    while (jo_core_get_vblank_count() - first < 750 && (announcer.stream_active || announcer.stream_count)) {
        uint32_t field = jo_core_get_vblank_count();
        if (field == last) continue;
        hc_saturn_match_voice_service(&announcer);
        last = field;
    }
    map_announcer_export[1] = announcer.stream_started;
    map_announcer_export[2] = announcer.stream_finished;
    map_announcer_export[3] = announcer.stream_refills;
    map_announcer_export[4] = announcer.stream_failures;
    hc_saturn_match_voice_stop(&announcer);
    map_announcer_export[0] = 2;
    return announcer.stream_started == 5 && announcer.stream_finished == 5 &&
        announcer.stream_refills > 0 && !announcer.stream_failures ? HC_OK : HC_INTEGRITY;
}
#endif

#ifdef HC_MAP_PROBE_MATCH
static HcSaturnGame game;
#ifdef HC_MAP_PROBE_PLACEMENTS
volatile uint32_t map_teleport_export[6];
volatile uint32_t map_ladder_export[8];
volatile uint32_t map_match_finish_export[3];
volatile uint32_t map_roster_export[5];
volatile uint32_t map_bot_combat_export[HC_MAPS][5][7];
volatile uint32_t map_ctf_export[6];
static HcMatch teleport_match;

static HcStatus check_ladders(const HcMatch *initial) {
    HcActions input[HC_ACTORS] = {{0}};
    const HcMatchConfig *config = &initial->config;
    HcSweepBody body = {config->rules->biped.radius, config->rules->biped.height[0]};
    const HcMapTable *table = &config->ladders;
    if (!table->count) return HC_OK;
    ++map_ladder_export[1];
    for (uint32_t i = 0; i < table->count; ++i) {
        HcMapLadder ladder;
        HcStatus status = hc_map_ladder_at(table, i, &ladder);
        if (status != HC_OK) return status;
        ++map_ladder_export[0];
        if (ladder.top - ladder.bottom < 65536 / 2) continue;
        int32_t depth = body.radius + 65536 / 32;
        HcCollisionPoint start = {
            ladder.x + (int32_t)((int64_t)ladder.normal_x * depth / 16384),
            ladder.y + (int32_t)((int64_t)ladder.normal_y * depth / 16384),
            ladder.bottom + 65536 / 4
        };
        HcSweepHit hit;
        status = hc_collision_sweep(config->collision, start, start, body, config->collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        ++map_ladder_export[2];
        teleport_match = *initial;
        teleport_match.config.classic_ladders = 0;
        teleport_match.config.teleporter_count = 0;
        teleport_match.config.grenade_site_count = 0;
        teleport_match.actors[0].position = start;
        teleport_match.actors[0].velocity = (HcCollisionPoint){0};
        status = hc_match_tick(&teleport_match, input, NULL);
        if (status != HC_OK) return status;
        const HcMatchActor *actor = &teleport_match.actors[0];
        if (actor->ladder == UINT16_MAX || actor->position.z <= start.z) continue;
        ++map_ladder_export[3];
        for (unsigned tick = 0; tick < 160 && actor->position.z < ladder.top; ++tick) {
            status = hc_match_tick(&teleport_match, input, NULL);
            if (status != HC_OK) return status;
        }
        if (actor->position.z >= ladder.top) ++map_ladder_export[4];
        if (actor->ladder_exit_x || actor->ladder_exit_y) ++map_ladder_export[5];
        teleport_match = *initial;
        teleport_match.config.classic_ladders = 1;
        teleport_match.config.teleporter_count = 0;
        teleport_match.config.grenade_site_count = 0;
        teleport_match.actors[0].position = start;
        teleport_match.actors[0].velocity = (HcCollisionPoint){0};
        if (ladder.normal_x >= 11585) teleport_match.actors[0].yaw = 32768;
        else if (ladder.normal_x <= -11585) teleport_match.actors[0].yaw = 0;
        else teleport_match.actors[0].yaw = ladder.normal_y > 0 ? 49152 : 16384;
        status = hc_match_tick(&teleport_match, input, NULL);
        if (status != HC_OK) return status;
        if (actor->ladder == UINT16_MAX || actor->position.z != start.z) return HC_INTEGRITY;
        ++map_ladder_export[6];
        input[0].move_y = HC_AXIS_ONE;
        status = hc_match_tick(&teleport_match, input, NULL);
        input[0].move_y = 0;
        if (status != HC_OK) return status;
        if (actor->position.z > start.z) ++map_ladder_export[7];
    }
    return HC_OK;
}

static HcStatus check_teleporters(const HcMatch *initial) {
    const HcActions input[HC_ACTORS] = {{0}};
    const HcMatchBipedRules *biped = &initial->config.rules->biped;
    HcMatchEvent event;
    HcMatchEvents events = {&event, 1, 0};
    for (size_t i = 0; i < initial->config.teleporter_count; ++i) {
        const HcMapTeleporter *link = &initial->config.teleporters[i];
        HcCollisionPoint exit = {link->exit[0], link->exit[1], link->exit[2]};
        HcSweepHit hit;
        HcStatus status = hc_collision_sweep(initial->config.collision, exit, exit,
            (HcSweepBody){biped->radius, biped->height[0]}, initial->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        teleport_match = *initial;
        teleport_match.config.teleporters = link;
        teleport_match.config.teleporter_count = 1;
        teleport_match.config.teleporter_landings = initial->config.teleporter_landings + i;
        teleport_match.config.grenade_site_count = 0;
        teleport_match.actors[0].position = (HcCollisionPoint){link->entrance[0], link->entrance[1], link->entrance[2]};
        uint16_t yaw = (uint16_t)(teleport_match.actors[0].yaw + link->yaw_delta);
        unsigned field = jo_core_get_vblank_count();
        status = hc_match_tick(&teleport_match, input, &events);
        unsigned elapsed = jo_core_get_vblank_count() - field;
        if (status != HC_OK) return status;
        if (!events.count || (events.count == 1 && event.kind == HC_MATCH_TELEPORT_BLOCKED)) {
            if (!hit.hit) return HC_INTEGRITY;
            ++map_teleport_export[2];
        } else {
            HcCollisionPoint actual = teleport_match.actors[0].position;
            if (events.count != 1 || event.kind != HC_MATCH_TELEPORTED || teleport_match.actors[0].yaw != yaw)
                return HC_INTEGRITY;
            if (hit.hit) {
                int64_t x = (int64_t)actual.x - exit.x, y = (int64_t)actual.y - exit.y, z = (int64_t)actual.z - exit.z;
                int64_t limit = (int64_t)2 * biped->radius;
                if (z < 0 || x*x + y*y + z*z > limit*limit) return HC_INTEGRITY;
                status = hc_collision_sweep(initial->config.collision, actual, actual,
                    (HcSweepBody){biped->radius, biped->height[0]}, initial->config.collision_scratch, &hit);
                if (status != HC_OK || hit.hit) return status == HC_OK ? HC_INTEGRITY : status;
                status = hc_collision_sweep(initial->config.collision, exit, actual,
                    (HcSweepBody){0, 0}, initial->config.collision_scratch, &hit);
                if (status != HC_OK || hit.hit) return status == HC_OK ? HC_INTEGRITY : status;
                ++map_teleport_export[3];
                if (elapsed > map_teleport_export[4]) map_teleport_export[4] = elapsed;
            } else if (actual.x != exit.x || actual.y != exit.y || actual.z != exit.z) return HC_INTEGRITY;
#ifdef HC_MAP_PROBE_PORTAL_AUDIO
            if (!map_teleport_export[1]) portal_event = event;
#endif
            ++map_teleport_export[1];
        }
        ++map_teleport_export[0];
    }
    return HC_OK;
}

static HcStatus check_rosters(const HcMatch *initial, unsigned map_index) {
    HcMatchConfig config = initial->config;
    config.score_limit = UINT16_MAX;
    unsigned bot_roster = 0;
    for (uint8_t humans = 1; humans <= HC_HUMANS; ++humans) {
        for (uint8_t bots = 0; bots <= HC_ACTORS - humans; ++bots) {
            HcActions input[HC_ACTORS] = {{0}};
            HcCollisionPoint spawn[HC_ACTORS];
            uint8_t moved = 0, fired = 0;
            uint32_t first_shot = 0, bot_shots = 0, acquired = 0, teleported = 0, climbed = 0;
            config.time_limit_ticks = (bots ? HC_MAP_PROBE_BOT_SECONDS : 3u) * config.rules->tick_hz;
            config.roster = (HcRoster){humans, bots, HC_GAMEPLAY};
            HcStatus status = hc_match_begin(&teleport_match, &config);
            if (status != HC_OK) return status;
            for (unsigned i = 0; i < HC_ACTORS; ++i) {
                HcActorKind kind = i < humans ? HC_HUMAN : i < humans + bots ? HC_BOT : HC_EMPTY;
                if (teleport_match.actors[i].kind != kind || teleport_match.actors[i].alive != (kind != HC_EMPTY))
                    return HC_INTEGRITY;
                spawn[i] = teleport_match.actors[i].position;
            }
            for (unsigned tick = 0; tick < config.time_limit_ticks; ++tick) {
                HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
                HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
                for (unsigned i = 0; i < humans; ++i) {
                    input[i].move_y = tick < 12 ? HC_AXIS_ONE : 0;
                    input[i].look_x = tick >= 12 && tick < 23 ? HC_AXIS_ONE : 0;
                    input[i].held = tick >= 23 && tick < 41 ? HC_ACTION_BIT(HC_FIRE) : 0;
                }
                status = hc_match_tick(&teleport_match, input, &events);
                if (status != HC_OK) return status;
                for (size_t i = 0; i < events.count; ++i) {
                    const HcMatchEvent *event = &items[i];
                    if (event->kind == HC_MATCH_FIRED && event->actor < HC_ACTORS) {
                        fired |= (uint8_t)(1u << event->actor);
                        if (event->actor >= humans && event->actor < humans + bots) {
                            ++bot_shots;
                            if (!first_shot) first_shot = teleport_match.tick;
                        }
                    }
                    if (event->kind == HC_MATCH_TELEPORTED && event->actor >= humans &&
                        event->actor < humans + bots) ++teleported;
                }
                for (unsigned i = humans; i < humans + bots; ++i) {
                    const HcMatchActor *actor = &teleport_match.actors[i];
                    if (actor->position.x != spawn[i].x || actor->position.y != spawn[i].y)
                        moved |= (uint8_t)(1u << i);
                    if (actor->alive && teleport_match.bots[i].enemy < HC_ACTORS)
                        acquired |= 1u << i;
                    if (actor->alive && actor->ladder != UINT16_MAX)
                        climbed |= 1u << i;
                }
            }
            if (teleport_match.phase != HC_MATCH_FINISHED || teleport_match.end_reason != HC_MATCH_TIME)
                return HC_INTEGRITY;
            const uint8_t humans_mask = (uint8_t)((1u << humans) - 1);
            const uint8_t bots_mask = (uint8_t)(((1u << bots) - 1) << humans);
            if (!(fired & humans_mask) || (bots && !moved)) return HC_INTEGRITY;
            ++map_roster_export[0];
            map_roster_export[1] += bots != 0;
            map_roster_export[2] += moved == bots_mask && bots != 0;
            map_roster_export[3] += (fired & bots_mask) != 0;
            map_roster_export[4] += config.time_limit_ticks;
            if (bots) {
                volatile uint32_t *combat = map_bot_combat_export[map_index][bot_roster++];
                combat[0] = moved;
                combat[1] = fired & bots_mask;
                combat[2] = acquired;
                combat[3] = first_shot;
                combat[4] = bot_shots;
                combat[5] = teleported;
                combat[6] = climbed;
            }
        }
    }
    return HC_OK;
}

static HcStatus check_ctf(const HcSaturnRuntimeMap *map, const HcMatch *initial) {
    if (!map->ctf_available) return HC_MISSING_SOURCE;
    HcMatchConfig config = initial->config;
    config.mode = HC_GAME_CTF;
    config.source_spawns = map->source_spawns;
    config.ctf_bases = map->ctf_bases;
    config.roster = (HcRoster){2,2,HC_GAMEPLAY};
    config.bots_enabled = 0;
    config.score_limit = 1;
    config.teleporter_count = config.grenade_site_count = 0;
    HcStatus status = hc_match_begin(&teleport_match,&config);
    if (status != HC_OK) return status;
    for (unsigned actor = 0; actor < HC_ACTORS; ++actor) {
        if (teleport_match.actors[actor].team != actor % HC_CTF_TEAMS ||
            !teleport_match.actors[actor].alive) return HC_INTEGRITY;
    }
    ++map_ctf_export[0];
    HcActions input[HC_ACTORS] = {{0}};
    HcMatchEvent items[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {items, HC_MATCH_EVENT_CAPACITY, 0};
    HcMatchFlag *red = &teleport_match.flags[0], *blue = &teleport_match.flags[1];
    HcMatchActor *runner = &teleport_match.actors[0];
    runner->position = blue->base;
    status = hc_match_tick(&teleport_match,input,&events);
    if (status != HC_OK) return status;
    if (blue->carrier != 0 || blue->state != HC_FLAG_CARRIED || !events.count ||
        items[0].kind != HC_MATCH_FLAG_TAKEN || items[0].team != 0) return HC_INTEGRITY;
    ++map_ctf_export[1];
    /* The stock variant allows scoring with your team's flag away. */
    red->state = HC_FLAG_CARRIED;
    red->carrier = 1;
    teleport_match.actors[1].position = red->base;
    runner->position = red->base;
    status = hc_match_tick(&teleport_match,input,&events);
    if (status != HC_OK) return status;
    if (teleport_match.phase != HC_MATCH_FINISHED || teleport_match.winning_team != 0 ||
        teleport_match.team_score[0] != 1 || blue->state != HC_FLAG_AT_BASE ||
        !events.count || items[0].kind != HC_MATCH_FLAG_CAPTURED) return HC_INTEGRITY;
    ++map_ctf_export[2];
    status = hc_match_begin(&teleport_match,&config);
    if (status != HC_OK) return status;
    red->state = HC_FLAG_DROPPED;
    red->position = runner->position;
    status = hc_match_tick(&teleport_match,input,&events);
    if (status != HC_OK) return status;
    if (red->state != HC_FLAG_AT_BASE || !events.count || items[0].kind != HC_MATCH_FLAG_RETURNED)
        return HC_INTEGRITY;
    ++map_ctf_export[3];
    /* Expire a dropped flag after its original 17 seconds. */
    red->state = HC_FLAG_DROPPED;
    red->position.x += 32 * 65536;
    teleport_match.tick = 17 * config.rules->tick_hz;
    status = hc_match_tick(&teleport_match,input,&events);
    if (status != HC_OK) return status;
    if (red->state != HC_FLAG_AT_BASE || !events.count || items[events.count-1].kind != HC_MATCH_FLAG_RETURNED)
        return HC_INTEGRITY;
    ++map_ctf_export[4];
    /* The simulator suppresses weapon input while carrying the flag. */
    blue->state = HC_FLAG_CARRIED;
    blue->carrier = 0;
    runner->position = blue->base;
    input[0].held = input[0].pressed = HC_ACTION_BIT(HC_FIRE);
    status = hc_match_tick(&teleport_match,input,&events);
    if (status != HC_OK) return status;
    for (size_t i = 0; i < events.count; ++i)
        if (items[i].kind == HC_MATCH_FIRED && items[i].actor == 0) return HC_INTEGRITY;
    ++map_ctf_export[5];
    return HC_OK;
}
#ifdef HC_MAP_PROBE_GRENADES
volatile uint32_t map_grenade_export[3];

static HcStatus check_grenades(const HcMatch *initial) {
    const HcActions input[HC_ACTORS] = {{0}};
    HcMatchEvent event;
    HcMatchEvents events = {&event, 1, 0};
    for (unsigned type = 0; type < HC_GRENADES; ++type)
        if (initial->actors[0].grenades[type] != initial->config.rules->grenades[type].initial)
            return HC_INTEGRITY;
    for (size_t i = 0; i < initial->config.grenade_site_count; ++i) {
        const HcMatchGrenadeSite *site = &initial->config.grenade_sites[i];
        teleport_match = *initial;
        teleport_match.config.teleporter_count = 0;
        teleport_match.config.grenade_sites = site;
        teleport_match.config.grenade_site_count = 1;
        teleport_match.actors[0].position = site->position;
        teleport_match.actors[0].grenades[site->grenade] = 0;
        HcStatus status = hc_match_tick(&teleport_match, input, &events);
        if (status != HC_OK) return status;
        if (events.count) {
            if (events.count != 1 || event.kind != HC_MATCH_GRENADE_PICKUP || event.grenade != site->grenade ||
                teleport_match.actors[0].grenades[site->grenade] != 1 ||
                teleport_match.grenade_available_at[0] != site->respawn_period) return HC_INTEGRITY;
            ++map_grenade_export[1];
        }
        ++map_grenade_export[0];
    }
    ++map_grenade_export[2];
    return HC_OK;
}
#endif
#endif
static HcGameMenuBatch menu_events;
static HcMatchEvent game_events[HC_MATCH_EVENT_CAPACITY];
static HcSweepInterval intervals[256];
static HcCapturedPads sample;
static uint64_t observation_us;
static uint32_t shots;

static HcStatus observe(uint32_t buttons) {
    const HcUseIntent intents[HC_HUMANS] = {HC_INTENT_RELOAD, HC_INTENT_RELOAD};
    HcMatchEvents events = {game_events, HC_MATCH_EVENT_CAPACITY, 0};
    ++sample.sequence;
    sample.pads[0].sequence = sample.sequence;
    sample.pads[1].sequence = sample.sequence;
    sample.pads[1].buttons = buttons;
    observation_us += 16667;
    HcStatus status = hc_saturn_game_observe(&game, &sample, observation_us, intents, &menu_events, &events);
    for (size_t i = 0; i < events.count; ++i) shots += events.items[i].kind == HC_MATCH_FIRED;
    return status;
}

static HcStatus tap(uint32_t buttons) {
    HcStatus status = observe(buttons);
    return status == HC_OK ? observe(0) : status;
}

#ifdef HC_MAP_PROBE_PLASMA_BOLTS
static HcMatch bolt_probe;

static HcStatus check_plasma_bolts(const HcMatch *live) {
    const HcActions controls[HC_ACTORS] = {{0}};
    HcCollisionPoint origin;
    HcStatus status = hc_match_camera(live, 0, &origin);
    if (status != HC_OK) return status;
    for (unsigned type = HC_BOLT_PLASMA_TAP; type < HC_BOLT_COUNT; ++type) {
        const HcMatchBoltRules *rules = &live->config.rules->plasma_bolts[type];
        unsigned observed = 0;
        for (unsigned direction = 0; direction < 4 && !observed; ++direction) {
            HcMatchProjectile *shot = &bolt_probe.projectiles[0];
            int32_t speed = direction & 1 ? -rules->speed : rules->speed;
            bolt_probe = *live;
            *shot = (HcMatchProjectile){
                .position = origin, .velocity = {direction < 2 ? speed : 0, direction < 2 ? 0 : speed, 0},
                .range_left = rules->range - (type == HC_BOLT_PLASMA_CHARGED ? rules->drag_start : 0),
                .owner_generation = live->actors[0].generation, .active = 1,
                .weapon = HC_PLASMA_PISTOL, .bolt = (uint8_t)type
            };
            status = hc_match_tick(&bolt_probe, controls, NULL);
            if (status != HC_OK) return status;
            if (!shot->active) continue;
            int32_t velocity = direction < 2 ? shot->velocity.x : shot->velocity.y;
            if (direction & 1) velocity = -velocity;
            if (shot->position.z != origin.z - rules->gravity/2 || shot->velocity.z != -rules->gravity ||
                (type == HC_BOLT_PLASMA_TAP ? velocity != rules->speed :
                 (velocity >= rules->speed || velocity < rules->final_speed))) return HC_INTEGRITY;
            observed = 1;
            shot->range_left = 1;
            status = hc_match_tick(&bolt_probe, controls, NULL);
            if (status != HC_OK) return status;
            if (shot->active) return HC_INTEGRITY;
        }
        if (!observed) return HC_INTEGRITY;
    }
    return HC_OK;
}

#ifdef HC_MAP_PROBE_PLASMA_TRIGGER
volatile uint32_t map_plasma_trigger_export[4];

static const HcMatchEvent *plasma_shot_event(const HcMatchEvents *events) {
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->weapon == HC_PLASMA_PISTOL &&
            (event->kind == HC_MATCH_FIRED || event->kind == HC_MATCH_DRY || event->kind == HC_MATCH_MISFIRE))
            return event;
    }
    return NULL;
}

static HcStatus check_plasma_trigger(const HcMatch *live, unsigned map_index) {
    const uint32_t fire = HC_ACTION_BIT(HC_FIRE);
    HcMatchConfig config = live->config;
    HcActions controls[HC_ACTORS] = {{0}};
    const HcActions edges[] = {{.pressed=fire,.held=fire},{.released=fire}};
    HcMatchInput input = {.actors=controls, .transitions={edges}, .transition_counts={2}};
    HcMatchEvents events = {game_events, HC_MATCH_EVENT_CAPACITY, 0};
    config.weapon_primary = HC_PLASMA_PISTOL;
    config.weapon_secondary = -1;
    config.plasma_preview = 1;
    config.teleporter_count = 0;
    config.grenade_site_count = 0;
    map_plasma_trigger_export[0] = 1;
    HcStatus status = hc_match_begin(&bolt_probe, &config);
    if (status != HC_OK) return status;
    map_plasma_trigger_export[0] = 2;
    status = hc_match_tick_inputs(&bolt_probe, &input, &events);
    if (status != HC_OK) return status;
    const HcMatchEvent *shot = plasma_shot_event(&events);
    if (!shot || shot->kind != HC_MATCH_FIRED || shot->effect_variant ||
        bolt_probe.projectiles[0].bolt != HC_BOLT_PLASMA_TAP) return HC_INTEGRITY;
#ifdef HC_MAP_PROBE_PLASMA_AUDIO
    if (map_index == 0 || map_index == 13) plasma_fire_events[map_index == 13][0] = *shot;
#else
    (void)map_index;
#endif
    map_plasma_trigger_export[0] = 3;
    controls[0] = (HcActions){.pressed=fire,.held=fire};
    status = hc_match_tick(&bolt_probe, controls, &events);
    if (status != HC_OK) return status;
    if (plasma_shot_event(&events)) return HC_INTEGRITY;
    map_plasma_trigger_export[0] = 4;
    controls[0].pressed = 0;
    for (unsigned i = 0; i < config.rules->plasma_trigger->charge_ticks; ++i) {
        status = hc_match_tick(&bolt_probe, controls, &events);
        if (status != HC_OK) return status;
        if (plasma_shot_event(&events)) return HC_INTEGRITY;
    }
    map_plasma_trigger_export[0] = 5;
    controls[0] = (HcActions){.released=fire};
    status = hc_match_tick(&bolt_probe, controls, &events);
    if (status != HC_OK) return status;
    shot = plasma_shot_event(&events);
    if (!shot || shot->kind != HC_MATCH_FIRED || shot->effect_variant != 1)
        return HC_INTEGRITY;
#ifdef HC_MAP_PROBE_PLASMA_AUDIO
    if (map_index == 0 || map_index == 13) plasma_fire_events[map_index == 13][1] = *shot;
#endif
    const HcMatchWeaponThermal *thermal = &config.rules->weapon_thermal[HC_PLASMA_PISTOL];
    unsigned starts = 0, recoveries = 0;
    controls[0] = (HcActions){0};
    for (unsigned tick = 0; tick < 300 && !recoveries; ++tick) {
        const HcMatchWeapon *weapon = &bolt_probe.actors[0].weapons[0];
        uint32_t previous_heat = weapon->heat;
        status = hc_match_tick(&bolt_probe, controls, &events);
        if (status != HC_OK) return status;
        if (plasma_shot_event(&events)) return HC_INTEGRITY;
        for (size_t i = 0; i < events.count; ++i) {
            const HcMatchEvent *event = &events.items[i];
            if (event->kind != HC_MATCH_WEAPON_OVERHEATED && event->kind != HC_MATCH_WEAPON_RECOVERED)
                continue;
            if (event->actor || event->weapon != HC_PLASMA_PISTOL || event->weapon_slot ||
                event->effect_variant != 1) return HC_INTEGRITY;
            if (event->kind == HC_MATCH_WEAPON_OVERHEATED) {
                if (tick || previous_heat < thermal->overheat) return HC_INTEGRITY;
                ++starts;
            } else {
                if (!starts || previous_heat < thermal->recovery || weapon->heat >= thermal->recovery)
                    return HC_INTEGRITY;
                ++recoveries;
            }
        }
    }
    if (starts != 1 || recoveries != 1) return HC_INTEGRITY;
    ++map_plasma_trigger_export[3];
    map_plasma_trigger_export[0] = 6;
    ++map_plasma_trigger_export[1];
    return HC_OK;
}

#ifdef HC_MAP_PROBE_PLASMA_AIM
static HcStatus check_plasma_steering(const HcMatch *live) {
    const HcMatchBoltRules *rules = &live->config.rules->plasma_bolts[HC_BOLT_PLASMA_CHARGED];
    const HcActions controls[HC_ACTORS] = {{0}};
    HcCollisionPoint origin;
    HcStatus status = hc_match_camera(live, 0, &origin);
    if (status != HC_OK) return status;
    for (unsigned placement = 0; placement < 24; ++placement) {
        unsigned direction = placement & 3u;
        int32_t sign = (direction & 1u) ? -1 : 1;
        int32_t side = (placement & 4u) ? -32768 : 32768;
        int32_t ahead = 131072 - 32768 * (int32_t)(placement / 8);
        HcSweepHit hit;
        bolt_probe = *live;
        bolt_probe.config.teleporter_count = bolt_probe.config.grenade_site_count = 0;
        HcMatchActor *target = &bolt_probe.actors[1];
        *target = bolt_probe.actors[0];
        target->position.x += direction < 2 ? sign * ahead : side;
        target->position.y += direction < 2 ? side : sign * ahead;
        status = hc_collision_sweep(live->config.collision, target->position, target->position,
            (HcSweepBody){live->config.rules->biped.radius, live->config.rules->biped.height[0]},
            live->config.collision_scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        HcMatchProjectile *shot = &bolt_probe.projectiles[0];
        *shot = (HcMatchProjectile){
            .position = origin, .velocity = {direction < 2 ? sign * rules->speed : 0,
                                            direction < 2 ? 0 : sign * rules->speed, 0},
            .range_left = rules->range, .owner_generation = live->actors[0].generation, .active = 1,
            .weapon = HC_PLASMA_PISTOL, .bolt = HC_BOLT_PLASMA_CHARGED,
            .guidance_slot = 2, .guidance_generation = target->generation
        };
        status = hc_match_tick(&bolt_probe, controls, NULL);
        if (status != HC_OK) return status;
        if (!shot->active) continue;
        int32_t transverse = direction < 2 ? shot->velocity.y : shot->velocity.x;
        int32_t vertical = shot->velocity.z;
        int32_t turn = (int32_t)((int64_t)rules->guidance_turn *
            live->config.rules->plasma_aim->player_guidance / 65536);
        /* The tested turn is small enough to compare against sin(x) ~= x. */
        int32_t expected = (int32_t)((int64_t)rules->speed * turn * 628 / 6553600);
        int64_t squared = (int64_t)transverse * transverse + (int64_t)vertical * vertical;
        if (shot->guidance_slot != 2 || (int64_t)transverse * side <= 0 ||
            squared < (int64_t)(expected - 5) * (expected - 5) ||
            squared > (int64_t)(expected + 5) * (expected + 5))
            return HC_INTEGRITY;
        ++map_plasma_trigger_export[2];
        return HC_OK;
    }
    return HC_NOT_READY;
}
#endif
#endif
#endif

#ifdef HC_MAP_PROBE_CONTACT_RESIDENT
static HcMatch impact_match;

static HcStatus check_impact(unsigned map_index, const HcMatch *live) {
    HcActions controls[HC_ACTORS] = {{0}};
    HcMatchEvent items[4];
    HcMatchEvents events = {items, 4, 0};
    for (unsigned i = map_index ? contact_ends[map_index-1] : 0; i < contact_ends[map_index]; ++i) {
        const ContactCase *test = &contact_cases[i];
        HcCollisionPlane plane;
        HcStatus status;
        if (test->material == 255) continue;
        status = hc_collision_wire_plane_at(live->config.collision, test->plane, &plane);
        if (status != HC_OK) return status;
        for (int sign = -1; sign <= 1; sign += 2) {
            HcCollisionPoint offset = {sign*(plane.normal[0]/8192), sign*(plane.normal[1]/8192),
                                       sign*(plane.normal[2]/8192)};
            HcCollisionPoint start = {test->point.x+offset.x, test->point.y+offset.y, test->point.z+offset.z};
            HcCollisionPoint end = {test->point.x-offset.x, test->point.y-offset.y, test->point.z-offset.z};
            HcSweepHit hit;
            HcPointContact contact;
            uint8_t material;
            status = hc_collision_sweep(live->config.collision, start, end, (HcSweepBody){0,0},
                                        live->config.collision_scratch, &hit);
            if (status != HC_OK) return status;
            status = hc_collision_point_contact(live->config.collision, start, end, &hit, &contact);
            if (status == HC_NOT_READY) continue;
            if (status != HC_OK) return status;
            if (contact.plane != test->plane || contact.leaf != test->leaf) continue;
            status = hc_collision_contact_material(live->config.contact_materials, &contact, &material);
            if (status == HC_NOT_READY || status == HC_MISSING_SOURCE) continue;
            if (status != HC_OK) return status;
            if (material != test->material) continue;
            impact_match = *live;
            impact_match.projectiles[0] = (HcMatchProjectile){
                .position=start, .velocity={-2*offset.x,-2*offset.y,-2*offset.z},
                .range_left=live->config.rules->weapons[HC_PISTOL].range,
                .owner_generation=impact_match.actors[0].generation,
                .active=1, .owner=0, .weapon=HC_PISTOL
            };
            unsigned begin = jo_core_get_vblank_count();
            status = hc_match_tick(&impact_match, controls, &events);
            unsigned fields = jo_core_get_vblank_count()-begin;
            if (status != HC_OK) return status;
            for (unsigned j = 0; j < events.count; ++j) {
                const HcMatchEvent *event = &items[j];
                if (event->kind != HC_MATCH_WORLD_IMPACT) continue;
                if (event->weapon != HC_PISTOL || event->material != test->material || event->actor ||
                    event->position.x != contact.position.x || event->position.y != contact.position.y ||
                    event->position.z != contact.position.z || impact_match.projectiles[0].active)
                    return HC_INTEGRITY;
                for (unsigned axis = 0; axis < 3; ++axis)
                    if (event->impact_normal[axis] != (int64_t)hit.normal[axis]*32767/(1L<<30))
                        return HC_INTEGRITY;
                ++map_contact_export[1];
                if (fields > map_contact_export[2]) map_contact_export[2] = fields;
                return HC_OK;
            }
            return HC_INTEGRITY;
        }
    }
    return HC_MISSING_SOURCE;
}
#endif

#ifdef HC_MAP_PROBE_GRENADE_FLIGHT
volatile uint32_t map_grenade_flight_export[6];

static HcStatus check_grenade_stick(const HcMatch *live) {
    const HcMatchBipedRules *biped = &live->config.rules->biped;
    const HcGrenadePhysics *physics = live->config.rules->grenade_physics;
    const HcSweepBody body = {biped->radius,biped->height[0]};
    static const int8_t axes[4][2] = {{1,0},{0,1},{-1,0},{0,-1}};
    for (unsigned axis = 0; axis < 4; ++axis) {
        HcActions controls[HC_ACTORS] = {{0}};
        HcMatchEvents events = {game_events,HC_MATCH_EVENT_CAPACITY,0};
        HcCollisionPoint origin = live->actors[0].position;
        int32_t separation = 2*biped->radius + physics->velocity;
        HcCollisionPoint target = {origin.x+separation*axes[axis][0],origin.y+separation*axes[axis][1],origin.z};
        HcSweepHit hit;
        HcStatus status = hc_collision_sweep(live->config.collision,origin,target,body,
                                            live->config.collision_scratch,&hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        impact_match = *live;
        impact_match.config.grenade_site_count = 0;
        impact_match.config.teleporter_count = 0;
        impact_match.config.roster.humans = 2;
        impact_match.actors[0].selected_grenade = HC_PLASMA_GRENADE;
        impact_match.actors[0].grenades[HC_PLASMA_GRENADE] = 1;
        impact_match.actors[0].pitch = 0;
        impact_match.actors[0].yaw = (uint16_t)(axis*16384u);
        impact_match.actors[1] = impact_match.actors[0];
        impact_match.actors[1].position = target;
        controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_THROW_GRENADE);
        uint32_t attached = 0;
        HcCollisionPoint stuck = {0};
        bool followed = false;
        for (unsigned frame = 0; frame < 115; ++frame) {
            status = hc_match_tick(&impact_match,controls,&events);
            if (status != HC_OK) return status;
            controls[0].pressed = controls[0].held = 0;
            for (size_t i = 0; i < events.count; ++i) {
                const HcMatchEvent *event = &game_events[i];
                if (event->grenade != HC_PLASMA_GRENADE || event->target != 1) continue;
                if (event->kind == HC_MATCH_GRENADE_STUCK) {
                    attached = impact_match.tick;
                    stuck = event->position;
                    if (event->material != physics->shield_material &&
                        event->material != physics->body_material) return HC_INTEGRITY;
                } else if (event->kind == HC_MATCH_GRENADE_DETONATED && attached) {
                    if (impact_match.tick-attached != physics->projectiles[HC_PLASMA_GRENADE].fuse_ticks)
                        return HC_INTEGRITY;
                    if (followed) {
                        ++map_grenade_flight_export[5];
                        return HC_OK;
                    }
                    break;
                }
            }
            controls[1].move_y = attached && impact_match.tick-attached < 4 ? HC_AXIS_ONE : 0;
            if (attached && impact_match.thrown[0].state == HC_GRENADE_ATTACHED &&
                (impact_match.thrown[0].position.x != stuck.x || impact_match.thrown[0].position.y != stuck.y))
                followed = true;
        }
    }
    return HC_NOT_READY;
}

static HcStatus check_grenade_flight(const HcMatch *live) {
    for (unsigned type = 0; type < HC_GRENADES; ++type) {
        HcActions controls[HC_ACTORS] = {{0}};
        HcMatchEvents events = {game_events, HC_MATCH_EVENT_CAPACITY, 0};
        unsigned contacts = 0, throws = 0, detonations = 0;
        impact_match = *live;
        impact_match.config.grenade_site_count = 0;
        impact_match.config.teleporter_count = 0;
        impact_match.actors[0].selected_grenade = (uint8_t)type;
        impact_match.actors[0].grenades[type] = 1;
        impact_match.actors[0].pitch = -14000;
        controls[0].pressed = controls[0].held = HC_ACTION_BIT(HC_THROW_GRENADE);
#ifdef HC_MAP_PROBE_GRENADE_RESIDENT
        for (unsigned i = 0; i < HC_SATURN_GRENADE_CHANNELS; ++i)
            jo_audio_stop_channel((unsigned char)(HC_SATURN_GRENADE_CHANNEL+i));
#endif
        for (unsigned frame = 0; frame < 200 && !detonations; ++frame) {
            HcStatus status = hc_match_tick(&impact_match,controls,&events);
            if (status != HC_OK) return status;
#ifdef HC_MAP_PROBE_GRENADE_RESIDENT
            status = hc_saturn_grenade_audio_events(&grenade_audio, &events);
            if (status != HC_OK) return status;
#endif
            controls[0].pressed = controls[0].held = 0;
            for (size_t i = 0; i < events.count; ++i) {
                const HcMatchEvent *event = &game_events[i];
                if (event->grenade != type) continue;
                if (event->kind == HC_MATCH_GRENADE_THROWN) {
                    if (impact_match.actors[0].grenades[type] ||
                        impact_match.actors[0].throw_frame != live->config.rules->grenade_physics->release_frame)
                        return HC_INTEGRITY;
                    ++throws;
                    ++map_grenade_flight_export[0];
                } else if (event->kind == HC_MATCH_GRENADE_CONTACT && event->material != HC_MATCH_NO_SLOT) {
                    ++contacts;
                    ++map_grenade_flight_export[1];
                } else if (event->kind == HC_MATCH_GRENADE_DETONATED) {
                    ++detonations;
                    ++map_grenade_flight_export[2+type];
                }
            }
        }
        if (throws != 1 || !contacts || detonations != 1) return HC_INTEGRITY;
    }
    ++map_grenade_flight_export[4];
    return HC_OK;
}
#endif

static HcStatus match_flow(const HcSaturnRuntimeMap *map, unsigned index) {
    const HcCalibrationPolicy policy = {12, 3, 3600, 6, 2, 2, 24, 32, 512, 64, 128};
    HcSweepScratch trace = {.intervals=intervals,.interval_capacity=256,.visit_limit=32768};
    HcProfile profiles[HC_HUMANS] = {{.name = "PLAYER"}, {.name = "PLAYER"}};
    HcStatus status;

    memset(&sample, 0, sizeof(sample));
    sample.flags = HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    sample.pads[0].family = HC_PAD_REGULAR;
    sample.pads[1].family = HC_PAD_REGULAR;
    sample.pads[1].physical_port = 1;
    observation_us = shots = 0;
    for (unsigned port = 0; port < HC_HUMANS; ++port) {
        status = hc_input_make_profile(HC_PRESET_DIGITAL_CLASSIC, &profiles[port].controls);
        if (status != HC_OK) return status;
    }
    status = hc_saturn_game_init(&game, profiles, 0, &policy);
    if (status == HC_OK) status = observe(0);
    if (status == HC_OK) status = observe(0);
    if (status == HC_OK) status = tap(HC_BUTTON_START);
    if (status == HC_OK) status = tap(HC_BUTTON_DOWN);
    if (status == HC_OK) status = tap(HC_BUTTON_A);
    if (status == HC_OK) status = tap(HC_BUTTON_DOWN);
    if (status == HC_OK) status = tap(HC_BUTTON_A);
    if (status == HC_OK) status = tap(HC_BUTTON_DOWN);
    if (status == HC_OK) status = tap(HC_BUTTON_DOWN);
    for (unsigned i = 0; status == HC_OK && i < index; ++i) status = tap(HC_BUTTON_RIGHT);
    if (status == HC_OK) status = tap(HC_BUTTON_DOWN);
    if (status == HC_OK) status = tap(HC_BUTTON_DOWN);
    for (unsigned i = 0; status == HC_OK && i < 3; ++i) status = tap(HC_BUTTON_LEFT);
    if (status == HC_OK) status = tap(HC_BUTTON_START);
    if (status != HC_OK) return status;
    if (game.session.phase != HC_SESSION_LOADING || game.session.launch.options.map != index ||
        game.session.launch.options.roster.bots || game.session.launch.human_port[0] != 1) return HC_INTEGRITY;
#ifdef HC_MAP_PROBE_PLACEMENTS
    unsigned before_load = jo_core_get_vblank_count();
#endif
    status = hc_saturn_game_load(&game, map, hc_gameplay_rules, &trace, game.session.launch.generation, 0, observation_us);
    if (status != HC_OK) return status;
#ifdef HC_MAP_PROBE_PLASMA_BOLTS
    status = check_plasma_bolts(&game.match);
    if (status != HC_OK) return status;
#ifdef HC_MAP_PROBE_PLASMA_TRIGGER
    status = check_plasma_trigger(&game.match,index);
    if (status != HC_OK) return status;
#ifdef HC_MAP_PROBE_PLASMA_AIM
    status = check_plasma_steering(&game.match);
    if (status != HC_OK) return status;
#endif
#endif
#endif
#ifdef HC_MAP_PROBE_PLACEMENTS
    unsigned load_fields = jo_core_get_vblank_count() - before_load;
    if (load_fields > map_teleport_export[5]) map_teleport_export[5] = load_fields;
    status = check_teleporters(&game.match);
    if (status != HC_OK) return status;
    status = check_ladders(&game.match);
    if (status != HC_OK) return status;
    status = check_rosters(&game.match, index);
    if (status != HC_OK) return status;
    status = check_ctf(map,&game.match);
    if (status != HC_OK) return status;
#endif
#ifdef HC_MAP_PROBE_GRENADES
    status = check_grenades(&game.match);
    if (status != HC_OK) return status;
#endif
#ifdef HC_MAP_PROBE_CONTACT_RESIDENT
    status = check_impact(index, &game.match);
    if (status != HC_OK) return status;
#endif
#ifdef HC_MAP_PROBE_GRENADE_FLIGHT
#ifdef HC_MAP_PROBE_GRENADE_RESIDENT
    status = prepare_grenade_audio(map, index, game.match.config.rules->grenade_physics);
    if (status != HC_OK) return status;
    map_live_grenade_export[LIVE_CAPTURE] = 1;
#endif
    status = check_grenade_flight(&game.match);
#ifdef HC_MAP_PROBE_GRENADE_RESIDENT
    if (!index && status == HC_OK) capture_grenade_audio();
    map_live_grenade_export[LIVE_CAPTURE] = 0;
    map_live_grenade_export[LIVE_THROW] += grenade_audio.launched;
    map_live_grenade_export[LIVE_CONTACT] += grenade_audio.contacted;
    map_live_grenade_export[LIVE_DETONATION] += grenade_audio.detonated;
    map_live_grenade_export[LIVE_DEFERRED] += grenade_audio.deferred;
    if (!index && status == HC_OK) game.grenade_audio = &grenade_audio;
    else hc_saturn_grenade_audio_stop(&grenade_audio);
#endif
    if (status == HC_OK) status = check_grenade_stick(&game.match);
    if (status != HC_OK) return status;
#endif
    if (game.match.config.time_limit_ticks != 600u * hc_gameplay_rules[index].tick_hz) return HC_INTEGRITY;
    HcCollisionPoint start = game.match.actors[0].position;
    observation_us += UINT64_C(1000000);
    status = observe(0);
    if (status == HC_OK && game.match.tick != 0) return HC_INTEGRITY;
    for (unsigned i = 0; status == HC_OK && i < 90; ++i) status = observe(HC_BUTTON_R | HC_BUTTON_UP);
    if (status == HC_OK && game.match.actors[0].position.x == start.x && game.match.actors[0].position.y == start.y) {
        for (unsigned i = 0; status == HC_OK && i < 60; ++i) status = observe(HC_BUTTON_DOWN);
        if (status == HC_OK && game.match.actors[0].position.x == start.x && game.match.actors[0].position.y == start.y)
            status = HC_INTEGRITY;
    }
#ifdef HC_MAP_PROBE_GRENADE_RESIDENT
    if (!index && status == HC_OK) {
        const uint16_t one_tick[HC_GRENADES] = {1,1};
        uint32_t before = grenade_audio.launched;
        status = hc_grenade_vfx_init(&pad_grenade_vfx, one_tick);
        if (status != HC_OK) return status;
        pad_grenade_vfx.tick = game.match.tick;
        game.grenade_vfx = &pad_grenade_vfx;
        game.match.actors[0].selected_grenade = HC_FRAG;
        game.match.actors[0].grenades[HC_FRAG] = 1;
        status = tap(HC_BUTTON_L);
        for (unsigned i = 0; i < 120 && status == HC_OK && grenade_audio.launched == before; ++i)
            status = observe(0);
        if (status == HC_OK && grenade_audio.launched == before) status = HC_INTEGRITY;
        map_live_grenade_export[LIVE_PAD] = grenade_audio.launched - before;
        for (unsigned i = 0; i < 300 && status == HC_OK && !pad_grenade_vfx.count; ++i)
            status = observe(0);
        if (status == HC_OK && (pad_grenade_vfx.count != 1 || pad_grenade_vfx.flashes[0].grenade != HC_FRAG ||
                               pad_grenade_vfx.flashes[0].born != game.match.tick)) status = HC_INTEGRITY;
        if (status == HC_OK) map_live_grenade_export[LIVE_VFX_TICK] = pad_grenade_vfx.flashes[0].born;
    }
#endif
    if (status == HC_OK) status = tap(HC_BUTTON_START);
    for (unsigned i = 0; status == HC_OK && i < 4; ++i) status = observe(0);
    if (status != HC_OK) return status;
    if (!shots || game.session.phase != HC_SESSION_PAUSED || game.session.pause_port != 1) return HC_INTEGRITY;
    uint32_t paused_tick = game.match.tick;
    for (unsigned i = 0; status == HC_OK && i < 16; ++i) status = observe(0);
    if (status != HC_OK) return status;
    if (game.match.tick != paused_tick) return HC_INTEGRITY;
    if (index == 0) {
        uint32_t generation = game.session.launch.generation;
        status = tap(HC_BUTTON_DOWN);
        if (status == HC_OK) status = tap(HC_BUTTON_A);
        if (status == HC_OK && (game.session.phase != HC_SESSION_LOADING || !game.session.restarting ||
                                game.session.launch.generation != generation + 1u)) status = HC_INTEGRITY;
        if (status == HC_OK) {
            if (hc_saturn_game_load_failed(&game, generation, HC_IO_ERROR) != HC_NOT_READY ||
                hc_saturn_game_load_failed(&game, generation + 1u, HC_IO_ERROR) != HC_IO_ERROR ||
                game.session.phase != HC_SESSION_PAUSED || game.match.tick != paused_tick) return HC_INTEGRITY;
            status = observe(0);
            if (status == HC_OK) status = tap(HC_BUTTON_A);
        }
        if (status == HC_OK)
            status = hc_saturn_game_load(&game, map, hc_gameplay_rules, &trace, generation + 2u, 0, observation_us);
        if (status == HC_OK && (game.match.tick || game.session.phase != HC_SESSION_PLAYING)) status = HC_INTEGRITY;
        if (status == HC_OK) status = observe(0);
        if (status == HC_OK) status = tap(HC_BUTTON_START);
        for (unsigned i = 0; status == HC_OK && i < 4; ++i) status = observe(0);
        if (status != HC_OK) return status;
        if (game.session.phase != HC_SESSION_PAUSED || game.session.pause_row != 0) return HC_INTEGRITY;
    }
#ifdef HC_MAP_PROBE_PLACEMENTS
    if (index == 0 || index == HC_MAPS - 1) {
        /* Exercise score and time termination without waiting out a retail match. */
        if (index == 0) game.match.actors[0].score = game.match.config.score_limit;
        else game.match.config.time_limit_ticks = game.match.tick + 1;
        status = tap(HC_BUTTON_START);
        for (unsigned i = 0; status == HC_OK && i < 4 && game.session.phase == HC_SESSION_PLAYING; ++i)
            status = observe(0);
        if (status != HC_OK) return status;
        if (game.session.phase != HC_SESSION_RESULTS || game.match.phase != HC_MATCH_FINISHED ||
            game.match.winner != 0 || game.match.end_reason != (index == 0 ? HC_MATCH_SCORE : HC_MATCH_TIME))
            return HC_INTEGRITY;
        uint32_t finished_tick = game.match.tick;
        status = observe(0);
        if (status != HC_OK) return status;
        if (game.match.tick != finished_tick) return HC_INTEGRITY;
        ++map_match_finish_export[index == 0 ? 0 : 1];
        status = tap(HC_BUTTON_A);
        if (status == HC_OK) status = hc_saturn_game_leave(&game, 1);
        if (status != HC_OK) return status;
        if (game.session.phase != HC_SESSION_MENU || game.session.menu.screen != HC_MAIN ||
            game.match.phase != HC_MATCH_IDLE) return HC_INTEGRITY;
        ++map_match_finish_export[2];
        return HC_OK;
    }
#endif
    status = tap(HC_BUTTON_UP);
    if (status == HC_OK) status = tap(HC_BUTTON_A);
    if (status == HC_OK) status = hc_saturn_game_leave(&game, 1);
    if (status == HC_OK && (game.session.phase != HC_SESSION_MENU || game.session.menu.screen != HC_MAIN ||
                           game.match.phase != HC_MATCH_IDLE)) status = HC_INTEGRITY;
    return status;
}
#endif

static HcStatus count_service(void *context) {
    unsigned *calls = context;
    ++*calls;
    return HC_OK;
}

static HcStatus check_page(HcSaturnRuntimeMap *map, uint32_t ordinal) {
    HcMapEntry entry;
    HcMapGeometryPage page;
    HcBuffer buffer = {scratch, sizeof(scratch), 0};
    unsigned services = 0;
    HcSaturnDiscStream stream = {&map->geometry_file, count_service, &services, 4};
    HcStatus status = hc_map_find(&map->bank, HC_MAP_GEOMETRY, 0, ordinal, &entry);
    if (status == HC_OK) status = hc_saturn_disc_stream_read(&stream, entry.offset, entry.bytes, &buffer);
    if (status == HC_OK && services != (entry.bytes + 8191u) / 8192u) status = HC_INTEGRITY;
    if (status == HC_OK) status = hc_map_geometry_open(&entry, scratch, buffer.used, &page);
    return status;
}

static HcStatus check_world_only(const HcMapBankLimits *limits, HcBuffer work, unsigned index,
                                 size_t expected, uint32_t spawns) {
    HcSaturnRuntimeMap map = {0};
    HcBuffer arena = {(void *)JO_WORK_RAM_LOW, 1024u * 1024u, 0};
    unsigned services = 0;
    HcSaturnDiscStream stream = {NULL, count_service, &services, 16};
    HcStatus status = hc_saturn_runtime_map_open_world(&map, index, &map_sources[index], limits, &arena, work, &stream);
    if (status == HC_OK && (arena.used != expected || map.spawn_count != spawns ||
                            map.texture_file.handle || services < 5)) status = HC_INTEGRITY;
#ifdef HC_MAP_PROBE_PLACEMENTS
    if (status == HC_OK) {
        HcSaturnMapPlacements placements = {0};
        HcBuffer short_arena = {work.data, 1, 0};
        if (hc_saturn_runtime_map_placements(&map, &short_arena, &stream, &placements) != HC_CAPACITY ||
            short_arena.used || placements.pickups.pickups) {
            hc_saturn_runtime_map_close(&map);
            return HC_INTEGRITY;
        }
        status = hc_saturn_runtime_map_placements(&map, &work, &stream, &placements);
        if (status == HC_OK && (placements.pickups.count != placement_counts[index][0] ||
            placements.pickups.item_count != placement_counts[index][1] ||
            placements.flags.count != placement_counts[index][2] ||
            placements.objects.count != placement_counts[index][3])) status = HC_INTEGRITY;
    }
#endif
    hc_saturn_runtime_map_close(&map);
    return status;
}

static void draw(void) {
    jo_printf(1, 2, "SATURN MAP DATA IO PROBE");
    jo_printf(1, 4, "VERIFIED %u/%u ERROR %u", (unsigned)map_io_export[2], HC_MAPS, (unsigned)map_io_export[4]);
#ifdef HC_MAP_PROBE_CONTACT
    jo_printf(1, 10, "SOURCE MATERIAL CASES %u", (unsigned)map_contact_export[0]);
#ifdef HC_MAP_PROBE_CONTACT_RESIDENT
    jo_printf(1, 12, "MATCH IMPACTS %u/%u", (unsigned)map_contact_export[1], HC_MAPS);
    jo_printf(1, 14, "MAP LOW WRAM PEAK %u", (unsigned)map_io_export[5]);
#ifdef HC_MAP_PROBE_GRENADE_FLIGHT
    jo_printf(1, 16, "FRAG / PLASMA DETONATIONS %u / %u", (unsigned)map_grenade_flight_export[2],
              (unsigned)map_grenade_flight_export[3]);
    jo_printf(1, 18, "PLASMA ATTACH / FOLLOW %u/%u", (unsigned)map_grenade_flight_export[5], HC_MAPS);
#endif
#endif
#endif
#ifdef HC_MAP_PROBE_GRENADES
    jo_printf(1, 6, "GRENADE PICKUPS %u/%u", (unsigned)map_grenade_export[1], (unsigned)map_grenade_export[0]);
#elif defined(HC_MAP_PROBE_PORTAL_AUDIO)
    jo_printf(1, 6, "PORTAL CUE PCM %u BYTES", (unsigned)map_portal_audio_export);
#else
    jo_printf(1, 6, "RESIDENT HIGH %u", (unsigned)map_io_export[5]);
#endif
#if defined(HC_MAP_PROBE_MATCH) && defined(HC_MAP_PROBE_PLACEMENTS)
    jo_printf(1, 8, "PORTALS %u/%u   RECOVERED %u", (unsigned)map_teleport_export[1],
              (unsigned)map_teleport_export[0], (unsigned)map_teleport_export[3]);
#endif
}

void jo_main(void) {
    const HcMapBankLimits limits = {64u * 1024u, 128u * 1024u * 1024u, 8192, 1};
    const HcBuffer work = {scratch, sizeof(scratch), 0};
    jo_core_init(JO_COLOR_Black);
    map_io_export[0] = UINT32_C(0x48434d49);
    map_io_export[1] = 1;
    for (unsigned i = 0; i < HC_MAPS; ++i) {
        HcSaturnRuntimeMap map = {0};
        HcBuffer arena = {(void *)JO_WORK_RAM_LOW, 1024u * 1024u, 0};
        unsigned out = EXPORT_HEADER + i * EXPORT_STRIDE;
        map_io_export[3] = i;
        HcStatus status = hc_saturn_runtime_map_open(&map, i, &map_sources[i], &limits, &arena, work);
        if (status == HC_OK && (map.bank.triangles != map_counts[i][0] || map.spawn_count != map_counts[i][1] ||
                                map.teleporter_count != map_counts[i][3]))
            status = HC_INTEGRITY;
        if (status == HC_OK) status = check_page(&map, map_counts[i][2] - 1);
        if (status == HC_OK) status = check_page(&map, 0);
#ifdef HC_MAP_PROBE_CONTACT_RESIDENT
        if (status == HC_OK) status = check_contact(i, &map.contact_materials);
#endif
#ifdef HC_MAP_PROBE_MATCH
        if (status == HC_OK) status = match_flow(&map, i);
        if (status == HC_OK) ++map_io_export[7];
#endif
#ifdef HC_MAP_PROBE_GRENADE_RESIDENT
        hc_saturn_grenade_audio_stop(&grenade_audio);
#endif
        if (status != HC_OK) {
            map_io_export[4] = status;
            hc_saturn_runtime_map_close(&map);
            break;
        }
        map_io_export[out] = map.bank.triangles;
        map_io_export[out + 1] = (uint32_t)map.spawn_count;
        map_io_export[out + 2] = (uint32_t)arena.used;
        map_io_export[out + 3] = map.textures.entries;
        if (arena.used > map_io_export[5]) map_io_export[5] = (uint32_t)arena.used;
        size_t world_bytes = arena.used - map.textures.index_bytes;
#if defined(HC_MAP_PROBE_CONTACT) && !defined(HC_MAP_PROBE_CONTACT_RESIDENT)
        uint32_t planes = map.collision.plane_count, leaves = map.collision.leaf_count;
#endif
        hc_saturn_runtime_map_close(&map);
        status = check_world_only(&limits, work, i, world_bytes, map_io_export[out + 1]);
#if defined(HC_MAP_PROBE_CONTACT) && !defined(HC_MAP_PROBE_CONTACT_RESIDENT)
        if (status == HC_OK) status = check_detached_contact(i, planes, leaves);
#endif
        if (status != HC_OK) {
            map_io_export[4] = status;
            break;
        }
        ++map_io_export[2];
    }
#ifdef HC_MAP_PROBE_VIEWMODEL
    if (!map_io_export[4]) map_io_export[4] = viewmodel_flow();
#endif
#ifdef HC_MAP_PROBE_SFX
#ifdef HC_MAP_PROBE_PLASMA_AUDIO
    if (!map_io_export[4]) map_io_export[4] = plasma_audio_flow();
#endif
    if (!map_io_export[4]) map_io_export[4] = sfx_flow();
#endif
#ifdef HC_MAP_PROBE_ANNOUNCER
    if (!map_io_export[4]) map_io_export[4] = check_announcer();
#endif
    map_io_export[6] = 1;
    jo_core_add_callback(draw);
    jo_core_run();
}

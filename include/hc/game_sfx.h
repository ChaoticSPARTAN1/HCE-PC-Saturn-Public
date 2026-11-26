#ifndef HC_GAME_SFX_H
#define HC_GAME_SFX_H
#include "hc/audio_pcm.h"

enum { HC_GAME_SFX_SECTOR = 2048, HC_SFX_WORLD = HC_WEAPONS, HC_SFX_GRENADE_BASE = HC_WEAPONS + 1,
       HC_SFX_VEHICLE = HC_SFX_GRENADE_BASE + HC_GRENADES };
typedef enum { HC_SFX_FIRE, HC_SFX_RELOAD, HC_SFX_DRY, HC_SFX_CHAMBER, HC_SFX_MISFIRE,
    HC_SFX_RELOAD_EMPTY, HC_SFX_RELOAD_FULL, HC_SFX_READY, HC_SFX_MELEE,
    HC_SFX_ANIMATION_FIRE, HC_SFX_ANIMATION_CHAMBER, HC_SFX_DETONATE, HC_SFX_TELEPORT,
    HC_SFX_GRENADE_THROW, HC_SFX_GRENADE_CONTACT, HC_SFX_GRENADE_DETONATE, HC_SFX_GRENADE_SURFACE_DETONATE,
    HC_SFX_CHARGE_START, HC_SFX_CHARGE_LOOP, HC_SFX_OVERHEAT_EXIT, HC_SFX_OVERHEAT_RECOIL,
    HC_SFX_RELOAD_ENTER, HC_SFX_RELOAD_EXIT_EMPTY, HC_SFX_RELOAD_EXIT_FULL,
    HC_SFX_SUPERCOMBINE,
    HC_SFX_VEH_CHAINGUN_FIRE, HC_SFX_VEH_SCORPION_RUMBLE,
    HC_SFX_VEH_SCORPION_ENGINE, HC_SFX_VEH_WARTHOG_ENGINE, HC_SFX_VEH_GHOST_ENGINE,
    HC_SFX_VEH_BANSHEE_ENGINE, HC_SFX_VEH_TURRET_LOOP } HcGameSfxEvent;

typedef struct {
    const uint8_t *index;
    uint32_t file_bytes, clips_start, row_bytes, version;
} HcGameSfxIndex;

typedef struct { uint32_t offset, bytes, entries, crc32; } HcGameSfxSection;
typedef struct { const uint8_t *rows; uint32_t count, file_bytes, clips_start, row_bytes; } HcGameSfxMap;

typedef struct {
    uint32_t weapon, event, trigger, effect, part, pitch_range, permutation;
    uint32_t offset, bytes, crc32, source_frame;
} HcGameSfxBinding;

/* Caller reads and retains the first sector. Map pages and complete clips
   start at sector boundaries and can be requested independently. Exact file
   identity and immutable memory ownership belong to the caller. */
HcStatus hc_game_sfx_index_open(const void *index, size_t bytes, size_t file_bytes, HcGameSfxIndex *);
HcStatus hc_game_sfx_map_section(const HcGameSfxIndex *, unsigned map, HcGameSfxSection *);
HcStatus hc_game_sfx_map_open(const HcGameSfxIndex *, unsigned map,
    const void *page, size_t bytes, HcGameSfxMap *);
/* The section must have been copied from a validated index before reusing its buffer. */
HcStatus hc_game_sfx_page_open(const HcGameSfxIndex *, const HcGameSfxSection *,
    const void *page, size_t bytes, HcGameSfxMap *);
/* Subject is a weapon ID, HC_SFX_WORLD, or HC_SFX_GRENADE_BASE plus a grenade ID. */
HcStatus hc_game_sfx_range(const HcGameSfxMap *, unsigned subject, HcGameSfxEvent, uint32_t *first, uint32_t *count);
HcStatus hc_game_sfx_binding_at(const HcGameSfxMap *, uint32_t, HcGameSfxBinding *);
/* Buffer must include the complete sector-rounded clip. PCM frame count
   remains original, and physical trailing bytes safely cover Jo DMA rounding. */
HcStatus hc_game_sfx_clip_open(const HcGameSfxBinding *, const void *, size_t, HcAudioPcmView *);

/* Deterministic 7-tap binomial low-pass filter [1,6,15,20,15,6,1]/64 with
   edge extension and 2:1 decimation on big-endian 16-bit mono source PCM.
   Preserves original duration and 16-bit range without persistent Work RAM. */
typedef struct {
    int16_t window[7];
    uint32_t total_frames, fed_frames, emitted_frames;
    uint8_t filled;
} HcGameSfxHalfRate;

uint32_t hc_game_sfx_half_rate_frames(uint32_t total_frames);
HcStatus hc_game_sfx_half_rate_init(HcGameSfxHalfRate *, uint32_t total_frames);
HcStatus hc_game_sfx_half_rate_step(HcGameSfxHalfRate *, const uint8_t *be16_in, uint32_t in_frames,
                                    uint8_t *be16_out, uint32_t out_capacity, uint32_t *out_written);
HcStatus hc_game_sfx_half_rate_finish(HcGameSfxHalfRate *, uint8_t *be16_out, uint32_t out_capacity,
                                      uint32_t *out_written);

enum {
    HC_GAME_SFX_TIER_FULL = 0,
    HC_GAME_SFX_TIER_AUX_HALF = 1,
    HC_GAME_SFX_TIER_ALL_HALF = 2,
    HC_GAME_SFX_TIER_ALL_HALF_8BIT = 3,
    HC_GAME_SFX_TIER_COMPACT_8BIT = 4
};

typedef struct {
    uint32_t weapon_bytes_full, weapon_bytes_aux_half, weapon_bytes_all_half;
    uint32_t weapon_bytes_selected, weapon_clips;
    uint32_t charge_bytes_full, charge_bytes_half;
    uint32_t grenade_required_bytes, grenade_required_shared_bytes, grenade_required_half_bytes;
    uint8_t weapon_tier;
} HcGameSfxArenaPlan;

/* Compute exact 32-byte-aligned SCSP sound RAM footprints for a weapon mask,
   optional Plasma Pistol charge/thermal clips, and required grenade cues from
   verified map metadata without reading clip payloads. */
HcStatus hc_game_sfx_plan_arena(const HcGameSfxMap *, uint16_t weapons, int include_plasma_charge,
                                uint32_t weapon_budget_bytes, HcGameSfxArenaPlan *out);

#endif

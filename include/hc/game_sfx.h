#ifndef HC_GAME_SFX_H
#define HC_GAME_SFX_H
#include "hc/audio_pcm.h"

enum { HC_GAME_SFX_SECTOR = 2048, HC_SFX_WORLD = HC_WEAPONS, HC_SFX_GRENADE_BASE = HC_WEAPONS + 1 };
typedef enum { HC_SFX_FIRE, HC_SFX_RELOAD, HC_SFX_DRY, HC_SFX_CHAMBER, HC_SFX_MISFIRE,
    HC_SFX_RELOAD_EMPTY, HC_SFX_RELOAD_FULL, HC_SFX_READY, HC_SFX_MELEE,
    HC_SFX_ANIMATION_FIRE, HC_SFX_ANIMATION_CHAMBER, HC_SFX_DETONATE, HC_SFX_TELEPORT,
    HC_SFX_GRENADE_THROW, HC_SFX_GRENADE_CONTACT, HC_SFX_GRENADE_DETONATE, HC_SFX_GRENADE_SURFACE_DETONATE,
    HC_SFX_CHARGE_START, HC_SFX_CHARGE_LOOP, HC_SFX_OVERHEAT_EXIT, HC_SFX_OVERHEAT_RECOIL,
    HC_SFX_RELOAD_ENTER, HC_SFX_RELOAD_EXIT_EMPTY, HC_SFX_RELOAD_EXIT_FULL } HcGameSfxEvent;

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

#endif

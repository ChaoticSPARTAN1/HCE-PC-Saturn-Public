#ifndef HC_SATURN_GAME_SFX_PLAYER_H
#define HC_SATURN_GAME_SFX_PLAYER_H
#include <jo/jo.h>
#include "hc/game_sfx.h"
#include "hc/sim.h"
#include "sound_layout.h"
#include "disc_io.h"

typedef HcStatus (*HcSaturnSfxSectorRead)(void *context, uint32_t first_sector,
    uint32_t sectors, void *aligned_destination);

typedef struct {
    const HcGameSfxMap *map;
    HcSaturnSfxSectorRead read;
    void *context;
    uint8_t *scratch;
    size_t scratch_bytes;
    uint32_t sound_offset, slot_bytes;
    uint8_t first_channel, channels;
} HcSaturnSfxPlayer;

typedef struct {
    unsigned subject;
    HcGameSfxEvent event;
    uint32_t trigger, effect, pitch_range, permutation, source_frame;
    uint8_t volume;
    int8_t pan;
} HcSaturnSfxSelection;

typedef struct { jo_sound sound; uint8_t ready; } HcSaturnPortalAudio;

enum { HC_SATURN_GRENADE_CLIPS = 16 };
typedef struct {
    jo_sound clips[HC_SATURN_GRENADE_CLIPS];
    uint8_t launch[HC_GRENADES], detonate[HC_GRENADES];
    uint8_t contact[HC_GRENADES][2][HC_MATCH_MATERIAL_TYPES];
    uint8_t surface[HC_GRENADES][HC_MATCH_MATERIAL_TYPES];
    uint8_t priority[HC_SATURN_GRENADE_CHANNELS], ready, clip_count;
    uint32_t resident_bytes, launched, contacted, detonated, deferred;
} HcSaturnGrenadeAudio;

enum { HC_SATURN_WEAPON_PARTS = 2, HC_SATURN_PLASMA_EXTRA_CUES = 3,
       HC_SATURN_SHOTGUN_EXTRA_CUES = 6,
       HC_SATURN_WEAPON_CLIPS = (HC_WEAPONS+HC_SATURN_PLASMA_EXTRA_CUES)*HC_SATURN_WEAPON_PARTS+
           HC_SATURN_SHOTGUN_EXTRA_CUES };
typedef struct { uint8_t clips[HC_SATURN_WEAPON_PARTS], parts; } HcSaturnWeaponCue;
typedef struct {
    jo_sound clips[HC_SATURN_WEAPON_CLIPS];
    HcSaturnWeaponCue fire[HC_WEAPONS], plasma[HC_SATURN_PLASMA_EXTRA_CUES];
    HcSaturnWeaponCue shotgun[HC_SATURN_SHOTGUN_EXTRA_CUES];
    uint8_t voice_group[HC_SATURN_WEAPON_CHANNELS];
    uint8_t ready, clip_count, next_channel, protected_channels;
    uint32_t resident_bytes, fired[HC_ACTORS][HC_WEAPONS], plasma_charged[HC_ACTORS], replaced, missing;
} HcSaturnWeaponAudio;

HcStatus hc_saturn_sfx_disc_read(void *, uint32_t first_sector, uint32_t sectors, void *destination);
HcStatus hc_saturn_sfx_read_map(HcSaturnDiscFile *, unsigned map, HcBuffer, HcGameSfxMap *);
HcStatus hc_saturn_weapon_audio_prepare(HcSaturnWeaponAudio *, const HcSaturnSfxPlayer *, uint16_t weapons);
HcStatus hc_saturn_weapon_audio_events(HcSaturnWeaponAudio *, const HcMatchEvents *);
void hc_saturn_weapon_audio_stop(HcSaturnWeaponAudio *);

/* Prepare a zero-initialized or stopped cache before match play. Select one
   complete original permutation per admitted route. Place the grenade arena
   after the prepared weapon bytes when both caches are active. */
HcStatus hc_saturn_grenade_audio_prepare(HcSaturnGrenadeAudio *, const HcSaturnSfxPlayer *,
                                        uint64_t material_mask);
HcStatus hc_saturn_grenade_audio_prepare_at(HcSaturnGrenadeAudio *, const HcSaturnSfxPlayer *,
                                           uint64_t material_mask, uint32_t pcm_begin);
HcStatus hc_saturn_grenade_audio_prepare_range(HcSaturnGrenadeAudio *, const HcSaturnSfxPlayer *,
                                              uint64_t material_mask, uint32_t pcm_begin, uint32_t pcm_end);
/* Consumes committed tick events without reading the disc or allocating. */
HcStatus hc_saturn_grenade_audio_events(HcSaturnGrenadeAudio *, const HcMatchEvents *);
void hc_saturn_grenade_audio_stop(HcSaturnGrenadeAudio *);

/* Reserve these logical channels and gameplay PCM range while initialized.
   Caller stops any prior voices on these channels before init. Menu resident
   PCM and CDDA have separate ownership. Release these slots with stop. */
HcStatus hc_saturn_sfx_player_init(HcSaturnSfxPlayer *, const HcSaturnSfxPlayer *config);
/* Resolve exact original event parts. Validate and upload all parts before
   keying on any voice; failure leaves currently playing voices untouched. */
HcStatus hc_saturn_sfx_play(HcSaturnSfxPlayer *, const HcSaturnSfxSelection *);
void hc_saturn_sfx_stop(HcSaturnSfxPlayer *);

/* Load while the CD drive is available. Playback borrows no disc or Work RAM. */
HcStatus hc_saturn_portal_audio_prepare(HcSaturnPortalAudio *, const HcSaturnSfxPlayer *);
/* One shared cue per tick containing a local human teleport. */
HcStatus hc_saturn_portal_audio_events(HcSaturnPortalAudio *, const HcMatchEvents *, unsigned humans);
void hc_saturn_portal_audio_stop(HcSaturnPortalAudio *);

#endif

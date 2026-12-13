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

HcStatus hc_saturn_upload_charge8(const HcSaturnSfxPlayer *, const HcGameSfxBinding *,
                                  uint32_t destination, uint32_t capacity, jo_sound *);

typedef struct {
    unsigned subject;
    HcGameSfxEvent event;
    uint32_t trigger, effect, pitch_range, permutation, source_frame;
    uint8_t volume;
    int8_t pan;
} HcSaturnSfxSelection;

typedef struct { jo_sound sound; uint8_t ready; } HcSaturnPortalAudio;

enum {
    /* Packed match SCSP layout inside 512 KiB sound RAM when menu PCM is inactive:
       0x00000..0x01000: Jo idle sound CPU (4,096 B / 4 KiB)
       0x01000..0x54400: weapons + optional plasma charge + grenades (340,992 B / 333 KiB)
       0x54400..0x67400: shield/blood/powerup 8-bit feedback bank (77,824 B / 76 KiB)
       0x67400..0x78000: resident match voice (68,608 B: countdown + respawn + 5 half-rate deaths)
       0x78000..0x80000: announcer 32 KiB stereo streaming ring (32,768 B) */
    HC_SATURN_PACKED_VOICE_PCM_BEGIN = 0x67400,
    HC_SATURN_PACKED_VOICE_PCM_END = HC_SATURN_PCM_END,
    HC_SATURN_PACKED_FEEDBACK_PCM_BYTES = 0x13000,
    HC_SATURN_PACKED_FEEDBACK_PCM_BEGIN = HC_SATURN_PACKED_VOICE_PCM_BEGIN - HC_SATURN_PACKED_FEEDBACK_PCM_BYTES,
    HC_SATURN_PACKED_FEEDBACK_PCM_END = HC_SATURN_PACKED_VOICE_PCM_BEGIN,
    HC_SATURN_PACKED_GAME_PCM_END = HC_SATURN_PACKED_FEEDBACK_PCM_BEGIN,
    HC_SATURN_REQUIRED_GRENADE_BYTES = 156032,
    HC_SATURN_REQUIRED_GRENADE_ROCKET_SHARED_BYTES = 94976,
    HC_SATURN_REQUIRED_GRENADE_HALF_BYTES = 78016,
    HC_SATURN_REQUIRED_GRENADE_8BIT_BYTES = 39040,
    HC_SATURN_REQUIRED_GRENADE_8BIT_SHARED_BYTES = 24576,
    HC_SATURN_CHARGE_DIRECT_HALF_BYTES = 139136
};

typedef struct {
    uint32_t weapon_begin, weapon_end;
    uint32_t charge_reserve, grenade_reserve;
    uint32_t feedback_begin, feedback_end;
    uint32_t voice_begin, voice_end;
} HcSaturnMatchSfxLayout;

enum {
    HC_FEEDBACK_SHIELD_HIT = 0,
    HC_FEEDBACK_SHIELD_LOW = 1,
    HC_FEEDBACK_SHIELD_DEPLETED = 2,
    HC_FEEDBACK_SHIELD_RECHARGE = 3,
    HC_FEEDBACK_BLOOD_SPLATTER = 4,
    HC_FEEDBACK_PICKUP_HEALTH = 5,
    HC_FEEDBACK_PICKUP_OVERSHIELD = 6,
    HC_FEEDBACK_PICKUP_CAMO = 7,
    HC_SATURN_FEEDBACK_CLIPS = 8
};

typedef struct {
    jo_sound clips[HC_SATURN_FEEDBACK_CLIPS];
    int32_t prev_shields[HC_HUMANS];
    uint32_t resident_bytes, played_shield_hit, played_blood, played_powerup;
    uint8_t prev_alive[HC_HUMANS];
    uint8_t loaded_mask, loop_mode, ready;
} HcSaturnFeedbackAudio;

enum { HC_SATURN_GRENADE_CLIPS = 16 };
typedef struct {
    jo_sound clips[HC_SATURN_GRENADE_CLIPS];
    uint8_t launch[HC_GRENADES], detonate[HC_GRENADES];
    uint8_t contact[HC_GRENADES][2][HC_MATCH_MATERIAL_TYPES];
    uint8_t surface[HC_GRENADES][HC_MATCH_MATERIAL_TYPES];
    uint8_t priority[HC_SATURN_GRENADE_CHANNELS], ready, clip_count;
    uint8_t half_rate_clips, shared_clips;
    uint32_t resident_bytes, launched, contacted, detonated, deferred;
} HcSaturnGrenadeAudio;

enum { HC_SATURN_WEAPON_PARTS = 2, HC_SATURN_PLASMA_EXTRA_CUES = 3,
       HC_SATURN_SHOTGUN_EXTRA_CUES = 6,
       HC_SATURN_VEH_SFX_CHAINGUN = 0,
       HC_SATURN_VEH_SFX_SCORPION_RUMBLE = 1,
       HC_SATURN_VEH_SFX_SCORPION_ENGINE = 2,
       HC_SATURN_VEH_SFX_WARTHOG_ENGINE = 3,
       HC_SATURN_VEH_SFX_GHOST_ENGINE = 4,
       HC_SATURN_VEH_SFX_BANSHEE_ENGINE = 5,
       HC_SATURN_VEH_SFX_TURRET_LOOP = 6,
       HC_SATURN_VEH_SFX_COUNT = 7,
       HC_SATURN_WEAPON_CLIPS = 48 };
typedef struct { uint8_t clips[HC_SATURN_WEAPON_PARTS], parts; } HcSaturnWeaponCue;
typedef struct {
    jo_sound clips[HC_SATURN_WEAPON_CLIPS];
    uint32_t clip_offsets[HC_SATURN_WEAPON_CLIPS];
    HcSaturnWeaponCue fire[HC_WEAPONS], plasma[HC_SATURN_PLASMA_EXTRA_CUES];
    HcSaturnWeaponCue shotgun[HC_SATURN_SHOTGUN_EXTRA_CUES];
    uint32_t action_base;
    uint16_t action_stride;
    uint8_t action_slots, action_humans;
    HcSaturnWeaponCue rocket_detonate;
    HcSaturnWeaponCue shotgun_pump;
    HcSaturnWeaponCue needler_detonate, needler_supercombine, fuel_rod_detonate, plasma_rifle_overheat;
    HcSaturnWeaponCue vehicle[HC_SATURN_VEH_SFX_COUNT];
    HcCollisionPoint shotgun_pump_pos[HC_ACTORS];
    uint8_t voice_group[HC_SATURN_WEAPON_CHANNELS];
    uint8_t shotgun_pump_wait[HC_ACTORS];
    uint8_t flamethrower_wait[HC_ACTORS];
    uint8_t veh_loop_active, veh_loop_slot, veh_rumble_wait, upload_tier;
    uint16_t veh_prev_turret_yaw, veh_last_rate;
    uint8_t ready, clip_count, next_channel, protected_channels, half_rate_clips, blast_mask;
    uint32_t pcm_begin, resident_bytes, fired[HC_ACTORS][HC_WEAPONS], plasma_charged[HC_ACTORS], replaced, missing;
} HcSaturnWeaponAudio;

HcStatus hc_saturn_sfx_disc_read(void *, uint32_t first_sector, uint32_t sectors, void *destination);
HcStatus hc_saturn_sfx_read_map(HcSaturnDiscFile *, unsigned map, HcBuffer, HcGameSfxMap *);
/* Set the active 3D audio listener for world weapon/grenade attenuation and pan. */
void hc_saturn_sfx_set_listener(HcCollisionPoint position, uint16_t yaw, uint8_t human_slot, bool active);
HcStatus hc_saturn_match_sfx_plan(uint16_t weapons, bool plasma_charge, bool streamed_voice,
                                  HcSaturnMatchSfxLayout *out);
HcStatus hc_saturn_weapon_audio_prepare(HcSaturnWeaponAudio *, const HcSaturnSfxPlayer *, uint16_t weapons);
HcStatus hc_saturn_weapon_audio_prepare_range(HcSaturnWeaponAudio *, const HcSaturnSfxPlayer *,
                                              uint16_t weapons, uint32_t pcm_begin, uint32_t pcm_end);
HcStatus hc_saturn_action_cache_open(HcSaturnWeaponAudio *, HcBuffer *, unsigned, unsigned);
HcStatus hc_saturn_weapon_audio_events(HcSaturnWeaponAudio *, const HcMatchEvents *);
/* Loop and pitch-modulate the seated vehicle's engine/turret cue on a protected SCSP channel. */
void hc_saturn_vehicle_audio_tick(HcSaturnWeaponAudio *audio, const HcMatch *match, unsigned viewer_slot);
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
HcStatus hc_saturn_grenade_audio_prepare_shared(HcSaturnGrenadeAudio *, const HcSaturnSfxPlayer *,
                                               const HcSaturnWeaponAudio *shared_weapons,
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

/* Prepare resident 8-bit signed PCM shield, blood splatter (SHIELD.HCA) and powerup
   chime (POWERUP.HCA) bank inside [pcm_begin, pcm_end) <= 512 KiB SCSP RAM.
   Work buffer needs at least 2048 bytes (32-byte aligned). */
HcStatus hc_saturn_feedback_audio_prepare(HcSaturnFeedbackAudio *out, unsigned map, HcBuffer work,
                                          uint32_t pcm_begin, uint32_t pcm_end);
/* Drive shield hit, shield low/depleted loops, shield recharge, flesh blood splatter,
   and health/overshield/active-camo pickup chimes from match state and events. */
HcStatus hc_saturn_feedback_audio_update(HcSaturnFeedbackAudio *audio, const HcMatch *match,
                                         const HcMatchEvents *events);
void hc_saturn_feedback_audio_stop(HcSaturnFeedbackAudio *audio);

#endif

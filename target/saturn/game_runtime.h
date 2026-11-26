#ifndef HC_SATURN_GAME_RUNTIME_H
#define HC_SATURN_GAME_RUNTIME_H

#include "game_input.h"
#include "runtime_map.h"
#include "hc/timing.h"
#include "hc/grenade_vfx.h"
#ifdef HC_SATURN_WEAPON_VENT
#include "hc/weapon_vent.h"
typedef void (*HcSaturnVentEmit)(void *, const HcMatch *, const HcVentBatch *);
#endif
#ifdef JO_COMPILE_WITH_AUDIO_SUPPORT
#include "game_sfx_player.h"
#ifdef HC_SATURN_MATCH_VOICE
#include "match_voice_audio.h"
#endif
#ifdef HC_SATURN_CHARGE_AUDIO
#include "charge_audio.h"
#endif
#endif

enum { HC_SATURN_PORTAL_LANDINGS = 64 };

typedef struct {
    HcSession session;
    HcMatch match;
    HcGameInput controls;
    HcRuntime input_runtime;
    HcTickClock clock;
    HcMatchPortalLanding portal_landings[HC_SATURN_PORTAL_LANDINGS];
    HcMatchGrenadeSite grenade_sites[HC_MATCH_GRENADE_SITES];
    HcMatchWeaponSite weapon_sites[HC_MATCH_WEAPON_SITES];
    uint64_t input_tick;
    HcStatus fault;
    uint16_t test_weapon_mask;
    uint8_t plasma_preview, scoreboard_mask, scoreboard_toggle_mask;
    /* Attach an initialized presentation timeline after loading a match. */
    HcGrenadeVfx *grenade_vfx;
#ifdef HC_SATURN_WEAPON_VENT
    const uint8_t (*vent_periods)[HC_WEAPONS];
    HcVentSchedule vent_schedule;
    HcSaturnVentEmit vent_emit;
    void *vent_context;
#endif
#ifdef JO_COMPILE_WITH_AUDIO_SUPPORT
    /* Attach after loading and keep the resident cache alive until leave. */
    HcSaturnGrenadeAudio *grenade_audio;
    HcSaturnWeaponAudio *weapon_audio;
#ifdef HC_SATURN_MATCH_VOICE
    HcMatchVoiceState voice_state;
    HcSaturnMatchVoice *voice_audio;
#endif
#ifdef HC_SATURN_CHARGE_AUDIO
    HcSaturnChargeAudio *charge_audio;
#endif
#endif
} HcSaturnGame;

HcStatus hc_saturn_game_init(HcSaturnGame *, const HcProfile [HC_HUMANS], uint8_t owner,
                             const HcCalibrationPolicy *);
/* Map storage and source rules remain immutable until the match is released.
   Rejected match setup resolves the pending load and leaves a paused match intact. */
HcStatus hc_saturn_game_load(HcSaturnGame *, const HcSaturnRuntimeMap *, const HcMatchRules [HC_MAPS],
                             HcSweepScratch *, uint32_t generation, uint32_t seed, uint64_t now_us);
/* Resolve a terminal resource failure before committing any new resources.
   Acknowledged failures return the supplied cause and preserve a paused match. */
HcStatus hc_saturn_game_load_failed(HcSaturnGame *, uint32_t generation, HcStatus cause);
/* Supply the monotonic time of each captured pair, including paused reports.
   Newly captured input is latched before advancing play_tick() so actions take
   effect on the current simulation tick. A capture must arrive at least once
   per simulation tick. */
HcStatus hc_saturn_game_observe(HcSaturnGame *, const HcCapturedPads *, uint64_t now_us,
                                const HcUseIntent [HC_HUMANS], HcGameMenuBatch *, HcMatchEvents *);
/* Invoke after presentation/audio fences and before releasing the map arena. */
HcStatus hc_saturn_game_leave(HcSaturnGame *, uint8_t port);
/* Release a match after its scene has been fenced, and report the failure in the menu. */
HcStatus hc_saturn_game_abort(HcSaturnGame *, HcStatus cause);

#endif

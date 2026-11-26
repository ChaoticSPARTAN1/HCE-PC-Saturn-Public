#ifndef HC_SATURN_SOUND_LAYOUT_H
#define HC_SATURN_SOUND_LAYOUT_H

/* The Jo idle sound CPU occupies the first 4 KiB. Direct resident PCM
   allocations for the menu and the match use disjoint sound RAM ranges. */
enum {
    HC_SATURN_GAME_PCM_BEGIN = 0x1000,
    HC_SATURN_GRENADE_PCM_BEGIN = 0x18000,
    HC_SATURN_MATCH_GRENADE_PCM_BEGIN = 0x1c000,
    HC_SATURN_PORTAL_PCM_BEGIN = 0x52400,
    HC_SATURN_EXPANDED_VOICE_PCM_BEGIN = 0x62000,
    HC_SATURN_MENU_PCM_BEGIN = 0x70000,
    HC_SATURN_THERMAL_PCM_BEGIN = 0x7e000,
    HC_SATURN_PCM_END = 0x80000,
    /* Disjoint logical SCSP channels (0..13):
       Ch 0..6:  Weapon fire pool (+ dynamic plasma charge/thermal via protected_channels)
       Ch 7:     Vehicle engine/turret loop (protected in WeaponAudio)
       Ch 8:     Announcer (MATCHVOX / MATCHANN streaming ring)
       Ch 9..11: Grenades (+ idle feedback oneshots; thermal overflow slot 3 on Ch 11)
       Ch 12:    Death voice / Portal / high-priority feedback oneshot fallback
       Ch 13:    Shield warning/depleted/recharge loop + Respawn countdown/beep */
    HC_SATURN_WEAPON_CHANNEL = 0,
    HC_SATURN_WEAPON_CHANNELS = 8,
    HC_SATURN_VEHICLE_LOOP_CHANNEL = 7,
    HC_SATURN_ANNOUNCER_CHANNEL = 8,
    HC_SATURN_GRENADE_CHANNEL = 9,
    HC_SATURN_GRENADE_CHANNELS = 3,
    HC_SATURN_PORTAL_CHANNEL = 12,
    HC_SATURN_DEATH_CHANNEL = 12,
    HC_SATURN_FEEDBACK_LOOP_CHANNEL = 13,
    HC_SATURN_RESPAWN_CHANNEL = 13
};

#endif

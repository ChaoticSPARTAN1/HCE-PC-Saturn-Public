#ifndef HC_MENU_H
#define HC_MENU_H
#include "hc/ui.h"

enum { HC_MENU_COLORS=18, HC_MENU_KEYS=41, HC_MENU_SCREEN_COUNT=HC_MULTIPLAYER+1 };
typedef enum { HC_MENU_NO_REQUEST, HC_MENU_START_MATCH, HC_MENU_SAVE_PROFILE,
    HC_MENU_CALIBRATE_PAD } HcMenuRequestKind;
typedef enum { HC_MENU_NOTE_NONE, HC_MENU_NOTE_UNAVAILABLE, HC_MENU_NOTE_SOURCE_PENDING,
    HC_MENU_NOTE_SOLO_ONLY, HC_MENU_NOTE_SAVE_PENDING, HC_MENU_NOTE_VEHICLE_CAPACITY } HcMenuNote;
typedef enum {
    HC_MENU_GAME_SLAYER = 0,
    HC_MENU_GAME_CTF = 1,
    HC_MENU_GAME_TEAM_SLAYER = 2,
    HC_MENU_GAME_KOTH = 3,
    HC_MENU_GAME_ODDBALL = 4,
    HC_MENU_GAME_COUNT = 5
} HcMenuGameVariant;
typedef struct {
    uint8_t map, qualified, custom_qualified;
    uint8_t allowed[2][HC_VEHICLE_COUNT], defaults[2][HC_VEHICLE_COUNT];
    uint8_t custom_sites[2][HC_VEHICLE_COUNT];
} HcMenuVehiclePolicy;
typedef struct { uint8_t vehicle_detail, reference_view_scale, surface_detail,
    effects, decals; } HcMenuPresentation;
typedef struct { uint8_t aim_slowdown, auto_vertical; } HcMenuControlOptions;
typedef struct HcMenuResult { HcMenuRequestKind request; uint8_t player, screen_changed,
    controls_changed, options_changed, row_changed; } HcMenuResult;
typedef struct HcMenuState {
    uint32_t signature, revision;
    HcScreen screen, controls_return, credits_return;
    uint8_t owner, player, row[HC_MENU_SCREEN_COUNT], keyboard_key;
    HcProfile profiles[HC_HUMANS], draft;
    HcMenuControlOptions control_options[HC_HUMANS];
    HcMatchOptions options;
    HcMenuVehiclePolicy vehicle_policy;
    uint8_t vehicle_side, vehicle_custom[2][HC_VEHICLE_COUNT];
    HcMenuPresentation presentation;
    HcMenuRequestKind pending;
    HcMenuNote note;
    uint8_t game_variant;
} HcMenuState;

/* Logical menu operations only: no source UI art, disk writes or game launch.
   Caller serializes ownership and retains pending requests until acknowledged.
   Every failure preserves state/result. Zero-human sessions stay separate. */
HcStatus hc_menu_defaults(HcMenuState *,const HcProfile [HC_HUMANS],uint8_t owner);
HcStatus hc_menu_open(HcMenuState *,HcScreen);
HcStatus hc_menu_select_map(HcMenuState *, uint8_t map);
HcStatus hc_menu_select_variant(HcMenuState *, HcMenuGameVariant variant);
const char *hc_menu_game_label(HcMenuGameVariant variant);
const char *hc_menu_weapon_label(int8_t weapon);
/* Explicit title-screen ownership claim; profiles/options remain intact. */
HcStatus hc_menu_set_owner(HcMenuState *,uint8_t owner);
HcStatus hc_menu_action(HcMenuState *,uint8_t owner,HcMenuAction,HcMenuResult *);
HcStatus hc_menu_ack_profile_save(HcMenuState *,HcStatus);
HcStatus hc_menu_clear_request(HcMenuState *);
unsigned hc_menu_row_count(HcScreen);
const char *hc_menu_row_label(HcScreen,unsigned);
unsigned hc_menu_quality(const HcMenuPresentation *);
HcStatus hc_menu_set_vehicle_policy(HcMenuState *, const HcMenuVehiclePolicy *);
unsigned hc_menu_vehicle_custom_capacity(const HcMenuState *, unsigned row);
unsigned hc_menu_vehicle_custom_count(const HcMenuState *, unsigned row);
int hc_menu_vehicle_available(const HcMenuState *);
const char *hc_menu_vehicle_set_label(HcVehicleSet);
const char *hc_menu_vehicle_respawn_label(uint16_t seconds);
#endif

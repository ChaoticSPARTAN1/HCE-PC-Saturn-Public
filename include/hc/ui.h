#ifndef HC_UI_H
#define HC_UI_H
#include "hc/core.h"
#include "hc/input.h"
typedef enum { HC_TITLE, HC_MAIN, HC_QUICK_BATTLE, HC_VEHICLE_OPTIONS,
    HC_CUSTOM_VEHICLES, HC_SETTINGS, HC_PLAYER_PROFILE, HC_CONTROLS,
    HC_PERFORMANCE, HC_SANDBOX, HC_SYSTEM_LINK, HC_CREDITS, HC_LOADING,
    HC_PAUSE_SCREEN, HC_ENDGAME, HC_NAME_KEYBOARD, HC_BUTTON_GUIDE, HC_MULTIPLAYER } HcScreen;
typedef struct { char name[HC_PROFILE_NAME+1]; uint8_t color;
    HcInputProfile controls; } HcProfile;
typedef enum { HC_VEHICLE_SET_DEFAULT, HC_VEHICLE_SET_NONE, HC_VEHICLE_SET_WARTHOGS,
    HC_VEHICLE_SET_GHOSTS, HC_VEHICLE_SET_SCORPIONS, HC_VEHICLE_SET_ROCKET_HOGS,
    HC_VEHICLE_SET_BANSHEES, HC_VEHICLE_SET_TURRETS, HC_VEHICLE_SET_CUSTOM,
    HC_VEHICLE_SET_COUNT } HcVehicleSet;
typedef struct { HcRoster roster; uint8_t map, difficulty, score_limit;
    HcGameMode mode;
    HcWeaponId gun1; int8_t gun2; uint8_t suicide, ladders, pistol_mode;
    uint8_t vehicles[2][HC_VEHICLE_COUNT]; uint16_t respawn_seconds;
    uint8_t radial_solo_diagnostic; uint16_t time_limit_seconds;
    uint8_t vehicle_set[2]; } HcMatchOptions;
struct HcMenuState;
struct HcMenuResult;
typedef struct { HcScreen screen; uint8_t player; const HcMenuAction *events; size_t event_count;
    HcProfile *profile; HcMatchOptions *options; struct HcMenuState *state;
    struct HcMenuResult *result; } HcUiRequest;
/* open/navigate/edit_profile/cancel implement logical menu state only.
   navigate accepts exactly one ordered menu action per call, avoiding loss of
   queued actions when a persistence/launch/calibration request blocks input.
   Drawing, persistence, loading, pause and score operations remain unavailable. */
HcStatus hc_ui_open(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_navigate(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_draw(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_edit_profile(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_save_profile(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_cancel(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_load_overview(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_pause(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_scoreboard(HcRuntime *, const HcUiRequest *);
HcStatus hc_ui_capabilities(HcRuntime *, const HcUiRequest *);
#endif

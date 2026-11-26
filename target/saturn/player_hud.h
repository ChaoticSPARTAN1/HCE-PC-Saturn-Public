#ifndef HC_SATURN_PLAYER_HUD_H
#define HC_SATURN_PLAYER_HUD_H

#include <stdbool.h>
#include "hc/sim.h"
#include "viewmodel_layer.h"

enum { HC_SATURN_PLAYER_HUD_BYTES = 56u << 10, HC_SATURN_PLAYER_HUD_ELEMENTS = 30 };

typedef struct {
    const uint8_t *samples;
    uint32_t minimum_color, maximum_color, flash_color, empty_color;
    int16_t x, y;
    uint16_t width, height, value_scale;
    int8_t alpha_multiplier, alpha_bias;
    uint8_t anchor, minimum_value, translucency, low_cutoff, high_cutoff;
} HcSaturnHudElement;

typedef struct {
    int16_t x, y;
    uint32_t color;
} HcSaturnHudBlip;

typedef enum {
    HC_HUD_USE_RELOAD = 0,
    HC_HUD_USE_PICKUP = 1,
    HC_HUD_USE_BOARD = 2,
    HC_HUD_USE_EXIT = 3
} HcSaturnHudUseLabel;

typedef struct {
    uint8_t open;
    uint8_t slot;
    uint8_t chord_flash;
    uint8_t use_label;
    uint8_t crouched;
    uint8_t zoomed;
    uint8_t next_plasma;
    uint8_t sandbox;
} HcSaturnHudWheel;

typedef struct {
    const HcSaturnHudElement *elements;
    const HcSaturnFpArmMask *arm_mask;
    HcSaturnHudBlip blips[HC_ACTORS + HC_CTF_TEAMS];
    uint32_t arm_fx_tick;
    uint16_t shields, grenade_flash_age, shield_trail;
    int16_t waypoint_x, waypoint_y;
    uint8_t health, blip_count, alive, eye, grenade, grenades;
    uint8_t waypoint;
    uint8_t battery_weapon, battery_pct, weapon_heat, battery_flags;
    uint8_t hit_flash_ticks, flash_phase, damage_dir_mask;
    uint8_t arm_fx_mode, arm_fx_weapon, arm_fx_pose, arm_fx_recharge_q8;
    uint8_t views;
} HcSaturnHudPaint;

typedef struct {
    HcSaturnHudElement elements[HC_SATURN_PLAYER_HUD_ELEMENTS];
    HcSaturnHudPaint eyes[HC_HUMANS];
    const HcSaturnFpArmMask *fp_arm_mask;
    uint32_t sensor_range, grenade_flash_start[HC_HUMANS], last_tick;
    uint16_t sensor_velocity, sensor_radius, shield_trail[HC_HUMANS];
    int16_t sensor_x, sensor_y;
    uint8_t hit_flash_ticks[HC_HUMANS];
    uint8_t damage_dir_ticks[HC_HUMANS][4];
    uint8_t screen_flash_ticks[HC_HUMANS], screen_flash_max[HC_HUMANS];
    int8_t screen_flash_rgb[HC_HUMANS][3];
    uint8_t prev_shields_zero[HC_HUMANS];
    uint8_t arm_deplete_ticks[HC_HUMANS], arm_recharge_ticks[HC_HUMANS];
    uint8_t fp_weapon[HC_HUMANS], fp_pose[HC_HUMANS], fp_pose_set[HC_HUMANS], fp_hidden[HC_HUMANS];
    HcSaturnHudWheel wheel[HC_HUMANS];
    uint8_t views;
    bool grenade_hud, objective_hud;
} HcSaturnPlayerHud;

HcStatus hc_saturn_player_hud_open(HcSaturnPlayerHud *, HcEdition, unsigned views, HcBuffer);
void hc_saturn_player_hud_bind_fp_arm_mask(HcSaturnPlayerHud *hud, const HcSaturnFpArmMask *mask);
void hc_saturn_player_hud_set_fp_pose(HcSaturnPlayerHud *hud, unsigned eye,
                                      HcWeaponId weapon, HcFpPose pose, bool hidden);
void hc_saturn_player_hud_set_wheel(HcSaturnPlayerHud *hud, unsigned eye,
                                    const HcSaturnHudWheel *wheel);
void hc_saturn_player_hud_observe(HcSaturnPlayerHud *hud, const HcMatch *match, const HcMatchEvents *events);
HcStatus hc_saturn_player_hud_stage(HcSaturnPlayerHud *, const HcMatch *, unsigned eye);
bool hc_saturn_player_hud_battery(const HcSaturnPlayerHud *hud, unsigned eye,
                                  uint8_t *battery_pct, uint8_t *heat_u8, bool *overheated);
#ifdef HC_RENDER_PROBE_COMBINED
#include "menu_runtime.h"
HcStatus hc_saturn_player_hud_present(HcSaturnPlayerHud *, const HcMatch *, const HcSession *,
                                      const HcSaturnMenuAssets *, uint8_t scoreboard_mask, uint32_t scene_tag);
void hc_saturn_player_hud_hide(void);
#endif

#endif

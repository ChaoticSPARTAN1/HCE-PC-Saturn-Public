#ifndef HC_SATURN_PLAYER_HUD_H
#define HC_SATURN_PLAYER_HUD_H

#include <stdbool.h>
#include "hc/sim.h"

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

typedef struct {
    const HcSaturnHudElement *elements;
    HcSaturnHudBlip blips[HC_ACTORS + HC_CTF_TEAMS];
    uint16_t shields, grenade_flash_age;
    int16_t waypoint_x, waypoint_y;
    uint8_t health, blip_count, alive, eye, grenade, grenades;
    uint8_t waypoint;
} HcSaturnHudPaint;

typedef struct {
    HcSaturnHudElement elements[HC_SATURN_PLAYER_HUD_ELEMENTS];
    HcSaturnHudPaint eyes[HC_HUMANS];
    uint32_t sensor_range, grenade_flash_start[HC_HUMANS];
    uint16_t sensor_velocity, sensor_radius;
    int16_t sensor_x, sensor_y;
    bool grenade_hud, objective_hud;
} HcSaturnPlayerHud;

HcStatus hc_saturn_player_hud_open(HcSaturnPlayerHud *, HcEdition, unsigned views, HcBuffer);
HcStatus hc_saturn_player_hud_stage(HcSaturnPlayerHud *, const HcMatch *, unsigned eye);
#ifdef HC_RENDER_PROBE_COMBINED
#include "menu_runtime.h"
HcStatus hc_saturn_player_hud_present(HcSaturnPlayerHud *, const HcMatch *, const HcSession *,
                                      const HcSaturnMenuAssets *, uint8_t scoreboard_mask, uint32_t scene_tag);
void hc_saturn_player_hud_hide(void);
#endif

#endif

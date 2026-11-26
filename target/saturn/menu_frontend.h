#ifndef HC_SATURN_MENU_FRONTEND_H
#define HC_SATURN_MENU_FRONTEND_H

#include "game_input.h"
#include "menu_runtime.h"

typedef struct {
    HcSaturnMenuAssets assets;
    HcSaturnMenuAudio audio;
    HcSaturnTitleScene scene;
    HcSaturnMenuCardIndex card_index;
    HcSaturnMenuCard card;
    HcBuffer scratch;
    const uint8_t *cards;
    uint16_t *pixels;
    HcSessionPhase drawn_phase;
    HcCalibrationPhase drawn_calibration;
    uint32_t drawn_revision, drawn_scene_frame, scene_draws;
} HcSaturnFrontend;

/* Supply aligned work RAM after releasing match rendering and all PCM voices.
   The title uses match PCM RAM until the frontend closes. */
HcStatus hc_saturn_frontend_open(HcSaturnFrontend *, void *arena, size_t arena_bytes);
HcStatus hc_saturn_frontend_draw(HcSaturnFrontend *, const HcSession *, const HcGameInput *, uint32_t field);
void hc_saturn_frontend_close(HcSaturnFrontend *);

typedef struct {
    uint32_t font_storage[HC_SATURN_MATCH_MENU_FONT_BYTES / sizeof(uint32_t)];
    HcSaturnMenuAssets font;
    uint32_t revision, draws;
    HcSessionPhase phase;
    HcCalibrationPhase calibration;
    uint8_t pause_row, radial_choice;
    bool visible;
} HcSaturnMatchMenu;

HcStatus hc_saturn_match_menu_open(HcSaturnMatchMenu *, const HcSaturnMenuAssets *);
HcStatus hc_saturn_match_menu_update(HcSaturnMatchMenu *, const HcSession *, const HcMatch *, const HcGameInput *);
void hc_saturn_match_menu_close(HcSaturnMatchMenu *);
void hc_saturn_menu_set_diag(uint8_t boot_stage, uint8_t frame_phase, uint8_t subcode);

#endif

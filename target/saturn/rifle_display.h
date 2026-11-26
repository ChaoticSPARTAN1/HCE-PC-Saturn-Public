#ifndef HC_SATURN_RIFLE_DISPLAY_H
#define HC_SATURN_RIFLE_DISPLAY_H

#include "hc/effect_blend.h"
#include "hc/fp_sprite.h"

enum { HC_SATURN_RIFLE_DISPLAY_BYTES = 96*1024, HC_RIFLE_DISPLAY_PARTS = 5,
       HC_SATURN_RIFLE_DISPLAY_SOLO_BYTES = 32*1024, HC_SATURN_RIFLE_DISPLAY_SPLIT_BYTES = 12*1024 };
typedef struct {
    const uint8_t *patch[HC_RIFLE_DISPLAY_PARTS];
    const uint8_t *data;
    uint16_t viewport_height;
    int16_t dx, dy;
    uint8_t compass, initialized;
} HcSaturnRifleEye;
typedef struct {
    const uint8_t *data,*rows;
    uint16_t count,north;
    uint8_t edition,layout;
    HcSaturnRifleEye eyes[HC_VIEWS];
} HcSaturnRifleDisplay;

HcStatus hc_saturn_rifle_display_open(HcSaturnRifleDisplay *, HcEdition, unsigned views,
                                     unsigned map, HcBuffer);
HcStatus hc_saturn_rifle_display_open_compact(HcSaturnRifleDisplay *, HcEdition, unsigned views,
                                             unsigned map, HcBuffer storage, HcBuffer scratch);
HcStatus hc_saturn_rifle_display_stage(HcSaturnRifleDisplay *, unsigned eye, HcFpPose,
                                       unsigned loaded, uint16_t yaw, int16_t pitch);
#endif


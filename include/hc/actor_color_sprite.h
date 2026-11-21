#ifndef HC_ACTOR_COLOR_SPRITE_H
#define HC_ACTOR_COLOR_SPRITE_H

#include "hc/session.h"

enum { HC_ACTOR_TEAM_COLORS = 2 };

typedef struct {
    const uint8_t *pixels[2];
    uint16_t width[2], height[2];
} HcActorColorBank;

typedef struct { HcBytes pixels; uint16_t width, height; } HcActorColorSprite;

HcStatus hc_actor_color_dimensions(const uint8_t [4], uint16_t *width, uint16_t *height);
HcStatus hc_actor_color_version(const uint8_t [8], uint16_t *version);
HcStatus hc_actor_color_bank_open(const void *, size_t, HcActorColorBank *);
/* The menu keeps only the Xbox preview prefix resident. */
HcStatus hc_actor_color_preview_open(const void *, size_t, HcActorColorBank *);
HcStatus hc_actor_color_sprite(const HcActorColorBank *, HcEdition, uint8_t color, HcActorColorSprite *);
HcStatus hc_actor_profile_sprite(const HcActorColorBank *, HcEdition, const HcSession *, uint8_t actor,
                                 HcActorColorSprite *);
#endif

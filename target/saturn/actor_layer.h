#ifndef HC_SATURN_ACTOR_LAYER_H
#define HC_SATURN_ACTOR_LAYER_H

#include "hc/actor_color_sprite.h"
#include "hc/sim.h"

typedef struct {
    uint16_t address[HC_ACTORS], width, height;
    int first_sprite, end_sprite;
    uint8_t humans, count;
} HcSaturnActorLayer;

HcStatus hc_saturn_actor_texture_budget(HcEdition, unsigned count, HcGameMode, HcBuffer scratch, size_t *bytes);
HcStatus hc_saturn_actors_open(HcSaturnActorLayer *, HcEdition, const HcSession *, const HcMatch *, HcBuffer scratch);
HcStatus hc_saturn_actors_close(HcSaturnActorLayer *);
HcStatus hc_saturn_actors_stage(const HcSaturnActorLayer *, const HcMatch *, uint8_t viewer,
                               uint32_t *staged_mask);
#endif

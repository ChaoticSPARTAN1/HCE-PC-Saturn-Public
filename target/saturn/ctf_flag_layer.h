#ifndef HC_SATURN_CTF_FLAG_LAYER_H
#define HC_SATURN_CTF_FLAG_LAYER_H

#include <stdbool.h>
#include "hc/grenade_vfx.h"

typedef struct {
    HcBillboardExtent extent;
    uint16_t address, width, height;
} HcSaturnCtfFlagSprite;

typedef struct {
    HcSaturnCtfFlagSprite sprites[HC_CTF_TEAMS];
    int first_sprite, end_sprite;
    bool ready;
} HcSaturnCtfFlagLayer;

HcStatus hc_saturn_ctf_flags_open(HcSaturnCtfFlagLayer *, HcEdition, HcBuffer scratch);
HcStatus hc_saturn_ctf_flags_budget(HcEdition, HcBuffer scratch, size_t *bytes);
HcStatus hc_saturn_ctf_flags_close(HcSaturnCtfFlagLayer *);
HcStatus hc_saturn_ctf_flags_stage(const HcSaturnCtfFlagLayer *, const HcMatch *,
                                  uint8_t viewer, uint32_t *staged_mask);
#endif

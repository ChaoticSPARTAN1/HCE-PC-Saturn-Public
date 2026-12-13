#ifndef HC_SATURN_CTF_FLAG_LAYER_H
#define HC_SATURN_CTF_FLAG_LAYER_H

#include <stdbool.h>
#include "hc/grenade_vfx.h"
#include "hc/actor_color_sprite.h"

typedef struct {
    HcBillboardExtent extent;
    uint16_t address, width, height;
} HcSaturnCtfFlagSprite;

typedef struct HcSaturnCtfFlagLayer {
    HcSaturnCtfFlagSprite sprites[HC_CTF_TEAMS], first_person;
    int32_t anchor_x[HC_CTF_TEAMS], anchor_y[HC_CTF_TEAMS];
    uint8_t grips[HC_ACTOR_V4_TILES * 4];
    uint8_t motion[476];
    uint16_t motion_address;
    int first_sprite, end_sprite;
    uint8_t attached_mask;
    bool ready, oddball, split;
} HcSaturnCtfFlagLayer;

/* Oddball shares flag slot zero with CTF, never the second team slot. */
static inline unsigned hc_saturn_objective_count(const HcMatchConfig *config)
{
    if (config->variant == HC_MODE_ODDBALL) return 1;
    return config->variant == HC_MODE_CTF ||
        (config->variant == HC_MODE_DEFAULT && config->mode == HC_GAME_CTF) ? HC_CTF_TEAMS : 0;
}

static inline bool hc_saturn_objective_carrier(const HcMatch *match, unsigned slot)
{
    const unsigned count = hc_saturn_objective_count(&match->config);
    for (unsigned i = 0; i < count; ++i)
        if (match->flags[i].state == HC_FLAG_CARRIED && match->flags[i].carrier == slot) return true;
    return false;
}

#ifdef HC_RENDER_HILL
enum { HC_HILL_BYTES=24*416 };
HcStatus hc_saturn_hill_open(HcSaturnCtfFlagLayer *, HcEdition, HcBuffer);
HcStatus hc_saturn_hill_stage(const HcSaturnCtfFlagLayer *, const HcMatch *, unsigned, unsigned);
#endif
HcStatus hc_saturn_ctf_flags_open(HcSaturnCtfFlagLayer *, HcEdition, bool oddball, bool split, HcBuffer scratch);
HcStatus hc_saturn_ctf_flags_budget(HcEdition, bool oddball, bool split, HcBuffer scratch, size_t *bytes);
int hc_saturn_objective_pose(const HcSaturnCtfFlagLayer *, const HcMatch *, unsigned actor, bool first);
HcStatus hc_saturn_ctf_flags_close(HcSaturnCtfFlagLayer *);
HcStatus hc_saturn_ctf_flags_stage_actor(HcSaturnCtfFlagLayer *, const HcMatch *, uint8_t actor,
                                        HcEffectRect, int32_t body_height, unsigned pose,
                                        unsigned angle, bool flip, uint16_t actor_key);
HcStatus hc_saturn_ctf_flags_stage(const HcSaturnCtfFlagLayer *, const HcMatch *,
                                  uint8_t viewer, uint32_t *staged_mask);
#endif

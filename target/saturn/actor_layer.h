#ifndef HC_SATURN_ACTOR_LAYER_H
#define HC_SATURN_ACTOR_LAYER_H

#include "hc/actor_color_sprite.h"
#include "hc/sim.h"

#ifndef HC_SATURN_ACTOR_VISUAL_FX_DEFINED
#define HC_SATURN_ACTOR_VISUAL_FX_DEFINED
enum {
    HC_ACTOR_FX_SHIELD_HIT = 1u << 0,
    HC_ACTOR_FX_SHIELD_DEPLETED = 1u << 1,
    HC_ACTOR_FX_OVERSHIELD = 1u << 2,
    HC_ACTOR_FX_CAMO = 1u << 3,
    HC_ACTOR_FX_SHIELD_RECHARGE = 1u << 4,
    HC_ACTOR_FX_FLESH_HIT = 1u << 5
};

typedef struct {
    uint8_t flags;           /* HC_ACTOR_FX_* bits including HC_ACTOR_FX_FLESH_HIT (1u<<5) */
    uint8_t hit_ticks;       /* countdown ticks remaining on shield hit */
    uint8_t deplete_ticks;   /* countdown ticks remaining on shield break */
    uint8_t recharge_q8;     /* 0..255 bottom-to-top wipe progress during recharge */
    uint8_t flesh_hit_ticks; /* countdown ticks remaining on unshielded blood spray */
} HcSaturnActorVisualFx;
#endif

enum {
    HC_ACTOR_CLUT_NORMAL = 0,
    HC_ACTOR_CLUT_HIT_0 = 1,
    HC_ACTOR_CLUT_HIT_1 = 2,
    HC_ACTOR_CLUT_HIT_2 = 3,
    HC_ACTOR_CLUT_HIT_3 = 4,
    HC_ACTOR_CLUT_DEPLETE_0 = 5,
    HC_ACTOR_CLUT_DEPLETE_1 = 6,
    HC_ACTOR_CLUT_DEPLETE_2 = 7,
    HC_ACTOR_CLUT_RECHARGE_0 = 8,
    HC_ACTOR_CLUT_RECHARGE_1 = 9,
    HC_ACTOR_CLUT_OVERSHIELD_0 = 10,
    HC_ACTOR_CLUT_OVERSHIELD_1 = 11,
    HC_ACTOR_CLUT_CAMO = 12,
    HC_ACTOR_CLUT_SLOTS = 13
};

typedef enum {
    HC_ACTOR_CAMO_HALF = 0, /* Default: VDP1 50% RGB half-transparency (luminous refractive glass) */
    HC_ACTOR_CAMO_MESH = 1  /* Optional diagnostic screen-door mesh */
} HcSaturnActorCamoBlend;

typedef struct {
    uint16_t address[HC_ACTORS], width, height, ref_height;
    /* Legacy v1/v2/v3 per-actor sprite addresses and CLUTs. */
#ifndef HC_RENDER_PROBE_COMBINED
    uint16_t pose_addr[HC_ACTORS][HC_ACTOR_MAX_POSES];
    uint16_t pose_lut[HC_ACTORS][HC_ACTOR_MAX_POSES];
#endif
    /* v4 shared-geometry tile addresses (1 Jo sprite ID) + per-actor dynamic CLUTs. */
    uint16_t tile_addr[HC_ACTOR_V4_POSES][HC_ACTOR_V4_ANGLES];
    uint16_t actor_clut[HC_ACTORS][HC_ACTOR_CLUT_SLOTS];
    uint16_t pose_w[HC_ACTOR_V4_POSES], pose_h[HC_ACTOR_V4_POSES];
    HcSaturnActorVisualFx visual_fx[HC_ACTORS];
#ifdef HC_SATURN_ACTOR_DEATH_POSE
    uint16_t dead_address[HC_ACTORS], dead_width, dead_height;
#endif
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    struct HcSaturnCtfFlagLayer *objectives;
#endif
    int first_sprite, end_sprite;
    uint8_t humans, count, camo_blend, shield_hit_mask;
    uint8_t pose_count, angle_count, is_clut4, is_shared_clut4, visual_fx_set;
} HcSaturnActorLayer;

HcStatus hc_saturn_actor_texture_budget(HcEdition, unsigned count, HcGameMode, HcBuffer scratch, size_t *bytes);
HcStatus hc_saturn_actors_open(HcSaturnActorLayer *, HcEdition, const HcSession *, const HcMatch *, HcBuffer scratch);
HcStatus hc_saturn_actors_close(HcSaturnActorLayer *);
void hc_saturn_actors_set_camo_blend(HcSaturnActorLayer *layer, HcSaturnActorCamoBlend blend);
void hc_saturn_actors_set_shield_hit_mask(HcSaturnActorLayer *layer, uint8_t hit_mask);
void hc_saturn_actors_set_visual_fx(HcSaturnActorLayer *layer, const HcSaturnActorVisualFx fx[HC_ACTORS]);
/* Observe every committed sim tick's events to latch HC_MATCH_FIRED per actor for 2 rendered frames. */
void hc_saturn_actors_observe_events(const HcMatchEvents *events);
HcStatus hc_saturn_actors_stage(const HcSaturnActorLayer *, const HcMatch *, uint8_t viewer,
                                uint32_t *staged_mask);
#endif

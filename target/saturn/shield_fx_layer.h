#ifndef HC_SATURN_SHIELD_FX_LAYER_H
#define HC_SATURN_SHIELD_FX_LAYER_H

#include <jo/jo.h>
#include "hc/effect_blend.h"
#include "hc/grenade_vfx.h"
#include "hc/sim.h"

enum {
    HC_SATURN_SHIELD_FX_MAX_FRAMES = 32,
    HC_SATURN_FX_MAX_PARTICLES = 12,
    HC_SATURN_FX_MAX_PARTICLES_SPLIT = 8,
    HC_SATURN_SCOPE_SLOTS = 6,
    HC_SATURN_SHIELD_HIT_TICKS = 15,
    HC_SATURN_SHIELD_DEPLETE_TICKS = 24,
    HC_SATURN_SHIELD_RECHARGE_TICKS = 18,
    HC_SATURN_FLESH_HIT_TICKS = 14,
    HC_SATURN_ZOOM_1X_Q8 = 256,
    HC_SATURN_ZOOM_2X_Q8 = 512,
    HC_SATURN_ZOOM_10X_Q8 = 2560,
    HC_SATURN_ZOOM_MAX_Q8 = 3072,
    HC_SATURN_ZOOM_MAX_DISPLAY_LEVEL = 11
};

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

typedef enum {
    HC_SHIELD_FX_SPARK = 0,      /* Radiating shield hit spark (4 frames, 16x16 CLUT4) */
    HC_SHIELD_FX_DEPLETE = 1,    /* Shield depletion crackling burst (4 frames, 16x16 CLUT4) */
    HC_SHIELD_FX_BLOOD = 2,      /* Unshielded flesh hit crimson blood spray (6 frames, 16x16 CLUT4) */
    HC_SHIELD_FX_COUNT = 3
} HcSaturnShieldFxKind;

typedef enum {
    HC_SHIELD_TEX_RGB555 = 0,
    HC_SHIELD_TEX_CLUT4 = 1
} HcSaturnShieldTexFormat;

typedef enum {
    HC_SHIELD_BLEND_HALF = 0,
    HC_SHIELD_BLEND_MESH = 1,
    HC_SHIELD_BLEND_OPAQUE = 2
} HcSaturnShieldBlend;

typedef enum {
    HC_CAMO_BLEND_MESH = 0, /* VDP1 screen-door mesh (works over all VDP1/VDP2 surfaces) */
    HC_CAMO_BLEND_HALF = 1  /* VDP1 50% RGB half-transparency */
} HcSaturnCamoBlend;

typedef enum {
    HC_SCOPE_MASK_NONE = 0,
    HC_SCOPE_MASK_SPRITE_RGB555 = 1,
    HC_SCOPE_MASK_SPRITE_CLUT4 = 2,
    HC_SCOPE_MASK_HUD_RGBA = 3
} HcSaturnScopeMaskFormat;

/* One source-cooked spark / depletion / blood animation frame derived from owned Halo CE
   bitmaps. Never populate with synthetic pixels. */
typedef struct {
    const void *pixels;     /* RGB555 (w*h*2 B) or packed 4-bit CLUT (w*h/2 B) */
    const jo_color *palette;/* 16 RGB555 colors when format == HC_SHIELD_TEX_CLUT4, else NULL */
    uint16_t width;         /* 8..64, multiple of 8 */
    uint16_t height;        /* 8..64 */
    uint8_t format;         /* HcSaturnShieldTexFormat */
} HcSaturnShieldSourceFrame;

typedef struct {
    const HcSaturnShieldSourceFrame *frames;
    uint16_t frame_count;   /* 1..16 */
    uint8_t frame_ticks;    /* Simulation ticks per step (1..30) */
    uint8_t blend_mode;     /* HcSaturnShieldBlend */
    uint16_t scale_q8;      /* Size relative to actor body height in Q8.8 (256 = 1.0x) */
} HcSaturnShieldSourceSlot;

/* Source-cooked scope vignette / reticle mask for one weapon and layout (0=solo, 1=split).
   Never populate with fabricated bars or synthetic crosshairs. */
typedef struct {
    const void *pixels;     /* RGB555, CLUT4, or RGBA8888 (when HC_SCOPE_MASK_HUD_RGBA) */
    const jo_color *palette;/* 16 RGB555 colors when HC_SCOPE_MASK_SPRITE_CLUT4, else NULL */
    uint16_t width;         /* 8..320 (multiple of 8 for VDP1 sprites) */
    uint16_t height;        /* 8..224 */
    int16_t offset_x;       /* Offset from viewport center for HUD RGBA masks */
    int16_t offset_y;
    uint8_t format;         /* HcSaturnScopeMaskFormat */
    uint8_t blend_mode;     /* HcSaturnShieldBlend (sprites) or HcEffectBlend (HUD RGBA) */
    uint8_t fullscreen;     /* 1 = stretch sprite to viewport bounds; 0 = native size centered */
} HcSaturnScopeSourceMask;

typedef struct {
    const HcSaturnShieldSourceSlot *effects[HC_SHIELD_FX_COUNT];
    /* Optional source scope masks indexed by [layout (0=solo,1=split)][weapon]. */
    const HcSaturnScopeSourceMask *scopes[HC_VIEWS][HC_WEAPONS];
} HcSaturnShieldFxSourceBank;

typedef struct {
    uint16_t address;
    uint16_t lut;
    uint16_t size;
    uint16_t pmod;
} HcSaturnShieldSprite;

typedef struct {
    uint16_t first_frame;
    uint16_t frame_count;
    uint16_t scale_q8;
    uint8_t frame_ticks;
    uint8_t ready;
} HcSaturnShieldSlotState;

typedef struct {
    union {
        HcSaturnShieldSprite sprite;
        HcEffectFrame hud_frame;
    } data;
    int16_t offset_x;
    int16_t offset_y;
    uint8_t layout;
    uint8_t weapon;
    uint8_t format;
    uint8_t fullscreen;
} HcSaturnScopeSlotState;

typedef struct {
    uint32_t hit_tick;
    uint32_t deplete_tick;
    uint32_t flesh_hit_tick;
    int32_t prev_vitality;
    uint8_t hit_active;
    uint8_t deplete_active;
    uint8_t flesh_hit_active;
    uint8_t recharge_ticks;
    uint8_t prev_shields_zero;
    uint8_t prev_alive;
} HcSaturnActorShieldState;

typedef struct {
    HcCollisionPoint pos;
    HcCollisionPoint vel;
    uint16_t diameter_q14; /* world diameter in Q14 (diameter_q16 >> 2) */
    uint8_t kind;          /* HC_SHIELD_FX_SPARK / DEPLETE / BLOOD */
    uint8_t age;
    uint8_t lifetime;
    uint8_t frame_seed;
    uint8_t gravity;       /* 0 = energy spark, 1 = blood puff arc */
    uint8_t active;
} HcSaturnFxParticle;

typedef struct {
    HcSaturnShieldSprite frames[HC_SATURN_SHIELD_FX_MAX_FRAMES];
    HcSaturnShieldSlotState slots[HC_SHIELD_FX_COUNT];
#ifndef HC_RENDER_PROBE_COMBINED
    HcSaturnScopeSlotState scopes[HC_SATURN_SCOPE_SLOTS];
#endif
    HcSaturnActorShieldState actors[HC_ACTORS];
    HcSaturnFxParticle particles[HC_SATURN_FX_MAX_PARTICLES];
    uint32_t command_budget;
    uint32_t vram_bytes;
    uint32_t last_tick;
    uint32_t rng_state;
    int first_sprite;
    int end_sprite;
    uint16_t frame_total;
#ifndef HC_RENDER_PROBE_COMBINED
    uint8_t scope_count;
#endif
    uint8_t particle_cursor;
    uint8_t camo_blend;
    bool ready;
} HcSaturnShieldFxLayer;

typedef struct {
    jo_fixed projection_distance;
    jo_fixed near_z;
    jo_angle fov_angle;
    uint16_t display_level;
    uint16_t zoom_factor_q8;
    uint8_t active;
} HcSaturnZoomState;

/* Query VRAM byte and sprite-ID budget before reserving map patch-cache VRAM slots. */
HcStatus hc_saturn_shield_fx_budget_bank(const HcSaturnShieldFxSourceBank *bank,
                                         size_t *bytes, unsigned *sprites);
HcStatus hc_saturn_shield_fx_budget_disc(HcEdition edition, HcBuffer scratch,
                                         size_t *bytes, unsigned *sprites);

/* Upload verified source-cooked spark / depletion / blood / scope sprites to VRAM.
   Fails closed with zero partial VRAM leaks on missing or corrupt inputs. */
HcStatus hc_saturn_shield_fx_open_bank(HcSaturnShieldFxLayer *out,
                                       const HcSaturnShieldFxSourceBank *bank);
HcStatus hc_saturn_shield_fx_open_disc(HcSaturnShieldFxLayer *out, HcEdition edition,
                                       HcBuffer scratch);
HcStatus hc_saturn_shield_fx_close(HcSaturnShieldFxLayer *layer);

void hc_saturn_shield_fx_set_command_budget(HcSaturnShieldFxLayer *layer, uint32_t command_budget);
void hc_saturn_shield_fx_set_camo_blend(HcSaturnShieldFxLayer *layer, HcSaturnCamoBlend blend);
void hc_saturn_shield_fx_reset(HcSaturnShieldFxLayer *layer);

/* Record shield hit, depletion, recharge, and flesh blood spray events from match simulation. */
void hc_saturn_shield_fx_observe(HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                 const HcMatchEvents *events);
void hc_saturn_shield_fx_record_damage(HcSaturnShieldFxLayer *layer, uint8_t target,
                                       uint8_t damage_flags, uint32_t tick,
                                       HcCollisionPoint position);

/* Actor visual state query for Fresnel CLUT swaps in actor_layer. */
void hc_saturn_shield_fx_get_visual(const HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                    uint8_t actor, HcSaturnActorVisualFx *out);
uint8_t hc_saturn_shield_fx_actor_flags(const HcSaturnShieldFxLayer *layer,
                                        const HcMatch *match, uint8_t actor);
uint16_t hc_saturn_shield_fx_actor_pmod(uint8_t actor_fx_flags, uint8_t camo_blend,
                                        uint16_t base_pmod);

/* Depth-sorted world staging for radiating shield sparks, depletion bursts, and flesh blood spray.
   Never draws shield bubble billboards around actors or 1P visor side rings. */
HcStatus hc_saturn_shield_fx_stage_world(const HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                         uint8_t viewer, unsigned *staged_count);
HcStatus hc_saturn_shield_fx_stage_first_person(const HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                                uint8_t viewer, unsigned *staged_count);
HcStatus hc_saturn_shield_fx_stage_actor(const HcSaturnShieldFxLayer *layer, uint8_t actor_fx_flags,
                                         HcCollisionPoint position, int32_t body_height,
                                         uint32_t tick, uint32_t hit_age, uint32_t deplete_age,
                                         uint8_t view, unsigned *staged_count);

/* Pure Sniper 2x/10x & Pistol 2x zoom FOV/projection helpers (safe within SH-2 fixed bounds). */
uint16_t hc_saturn_zoom_factor_for_weapon(const HcMatchWeaponRules *rules, uint8_t zoom_level);
HcStatus hc_saturn_zoom_compute(uint16_t base_fov_deg, uint16_t base_display_level,
                                uint16_t zoom_factor_q8, HcSaturnZoomState *out);
void hc_saturn_zoom_apply(const HcSaturnZoomState *state);
void hc_saturn_zoom_restore(uint16_t base_fov_deg, uint16_t base_display_level);

/* Source-cooked scope mask/vignette overlay staging (solo & split-screen).
   Fail-closed: draws nothing when unzoomed or when no source mask is registered. */
HcStatus hc_saturn_scope_overlay_stage(HcSaturnShieldFxLayer *layer, HcWeaponId weapon,
                                       uint8_t zoom_level, uint16_t zoom_factor_q8,
                                       uint8_t view, uint8_t active_views,
                                       unsigned *staged_count);

#endif

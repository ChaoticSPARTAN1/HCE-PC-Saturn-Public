#ifndef HC_SATURN_TRACER_LAYER_H
#define HC_SATURN_TRACER_LAYER_H

#include <jo/jo.h>
#include "hc/grenade_vfx.h"
#include "hc/sim.h"

typedef struct { HcCollisionPoint from, to, velocity; } HcSaturnTracerPath;

enum {
    HC_SATURN_FLAME_MAX_FRAMES = 60,
    HC_SATURN_PROJ_TOTAL_FRAMES = 112,
    HC_SATURN_PROJ_MAX_PER_VIEW = 32,
    HC_SATURN_PROJ_DEFAULT_PER_VIEW = 24,
    HC_SATURN_PROJ_DEFAULT_FLAMES_PER_VIEW = 12
};

/* Distinct in-flight projectile visual slots across the full multiplayer arsenal.
   AR / Pistol / Shotgun / Sniper ballistic & contrail ribbons remain driven by
   hc_saturn_tracers_observe + hc_saturn_tracers_stage. */
typedef enum {
    HC_PROJ_VISUAL_PLASMA_PISTOL_TAP = 0,
    HC_PROJ_VISUAL_PLASMA_PISTOL_CHARGED = 1,
    HC_PROJ_VISUAL_PLASMA_RIFLE = 2,
    HC_PROJ_VISUAL_NEEDLER = 3,
    HC_PROJ_VISUAL_FUEL_ROD = 4,
    HC_PROJ_VISUAL_FLAMETHROWER = 5,
    HC_PROJ_VISUAL_ROCKET = 6,
    HC_PROJ_VISUAL_TANK_SHELL = 7,
    HC_PROJ_VISUAL_GUN_TURRET = 8,
    HC_PROJ_VISUAL_COUNT = 9
} HcSaturnProjectileVisualKind;

typedef enum {
    HC_PROJ_TEX_RGB555 = 0,
    HC_PROJ_TEX_CLUT4 = 1
} HcSaturnProjectileTexFormat;

typedef enum {
    HC_PROJ_BLEND_OPAQUE = 0,
    HC_PROJ_BLEND_HALF = 1,
    HC_PROJ_BLEND_MESH = 2
} HcSaturnProjectileBlend;

enum {
    /* Map projectile age across 0..frame_count-1 (used by the 60-frame flamethrower sequence). */
    HC_PROJ_FLAG_AGE_INDEXED = 1u << 0,
    /* Orient a distorted textured streak along the projectile velocity vector. */
    HC_PROJ_FLAG_STREAK = 1u << 1,
    /* Draw a centered head billboard orb/flare (frame 0) alongside the tail streak (frames 1..N-1). */
    HC_PROJ_FLAG_HEAD_ORB = 1u << 2
};

/* One source-cooked projectile or flame animation frame derived from owned Halo CE
   bitmap / particle / contrail tags. Never populate with synthetic pixels. */
typedef struct {
    const void *pixels;     /* RGB555 (w*h*2 B) or packed 4-bit CLUT (w*h/2 B) */
    const jo_color *palette;/* 16 RGB555 colors when format == HC_PROJ_TEX_CLUT4, else NULL */
    uint16_t width;         /* 8..64, multiple of 8 */
    uint16_t height;        /* 8..64 */
    uint8_t format;         /* HcSaturnProjectileTexFormat */
} HcSaturnProjectileSourceFrame;

typedef struct {
    const HcSaturnProjectileSourceFrame *frames;
    uint16_t frame_count;     /* 1..60 for Flamethrower; 1..16 for other projectiles */
    uint8_t frame_ticks;      /* Simulation ticks per frame when cycling (1..30) */
    uint8_t blend_mode;       /* HcSaturnProjectileBlend */
    uint8_t flags;            /* HC_PROJ_FLAG_* */
    uint16_t scale_end_q8;    /* Optional end-of-life size scale in Q8.8 (256 = constant; 0 = 256) */
    int32_t trail_length_q16; /* World-space streak length in Halo Q16.16 when HC_PROJ_FLAG_STREAK */
    HcBillboardExtent extent; /* Authored billboard size and center anchor in Halo Q16.16 */
} HcSaturnProjectileSourceSlot;

typedef struct {
    const HcSaturnProjectileSourceSlot *slots[HC_PROJ_VISUAL_COUNT];
} HcSaturnProjectileSourceBank;

typedef struct {
    uint16_t address;
    uint16_t lut;
    uint16_t size;
    uint16_t pmod;
} HcSaturnProjectileSprite;

typedef struct {
    HcBillboardExtent extent;
    int32_t trail_length_q16;
    uint16_t first_frame;
    uint16_t frame_count;
    uint16_t scale_end_q8;
    uint8_t frame_ticks;
    uint8_t flags;
    uint8_t ready;
} HcSaturnProjectileSlotState;

typedef struct {
    HcSaturnProjectileSprite frames[HC_SATURN_PROJ_TOTAL_FRAMES];
    HcSaturnProjectileSlotState slots[HC_PROJ_VISUAL_COUNT];
    uint32_t command_budget;
    uint32_t vram_bytes;
    int first_sprite;
    int end_sprite;
    uint16_t frame_total;
    uint8_t max_per_view;
    uint8_t max_flames_per_view;
    bool ready;
} HcSaturnProjectileLayer;

/* Existing AR & Sniper ribbon tracer API (100% preserved). */
void hc_saturn_tracers_reset(void);
void hc_saturn_tracers_observe(const HcMatch *match);
HcStatus hc_saturn_tracers_stage(const HcSaturnTracerPath paths[HC_ACTORS], unsigned active,
                                HcEdition edition, unsigned view, uint32_t tick, unsigned *staged);
unsigned hc_saturn_tracers_pixels(unsigned view);

/* Source-textured in-flight projectile & 60-frame flamethrower flipbook layer.
   Fail-closed per weapon: any slot without verified source art is cleanly skipped. */
HcStatus hc_saturn_projectiles_budget_disc(HcEdition edition, HcBuffer scratch,
                                           size_t *bytes, unsigned *sprites);
HcStatus hc_saturn_projectiles_budget_bank(const HcSaturnProjectileSourceBank *bank,
                                           size_t *bytes, unsigned *sprites);
HcStatus hc_saturn_projectiles_open_disc(HcSaturnProjectileLayer *out, HcEdition edition,
                                         HcBuffer scratch);
HcStatus hc_saturn_projectiles_open_bank(HcSaturnProjectileLayer *out,
                                         const HcSaturnProjectileSourceBank *bank);
HcStatus hc_saturn_projectiles_close(HcSaturnProjectileLayer *layer);
void hc_saturn_projectiles_set_limits(HcSaturnProjectileLayer *layer,
                                      uint8_t max_per_view,
                                      uint8_t max_flames_per_view,
                                      uint32_t command_budget);
HcStatus hc_saturn_projectiles_stage(const HcSaturnProjectileLayer *layer, const HcMatch *match,
                                     uint8_t view, unsigned *staged_count);

#endif

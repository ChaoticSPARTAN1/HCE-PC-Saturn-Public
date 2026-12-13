#ifndef HC_SATURN_TELEPORTER_LAYER_H
#define HC_SATURN_TELEPORTER_LAYER_H

#include <jo/jo.h>
#include "hc/grenade_vfx.h"
#include "hc/sim.h"

enum {
    HC_SATURN_TELEPORTER_MAX_FRAMES = 24,
    HC_RECEIVER_ROWS = 8,
    HC_RECEIVER_SITES = 4,
    HC_SATURN_TELEPORTER_MAX_PORTALS = 64,
    HC_SATURN_TELEPORTER_MAX_PER_VIEW = 16,
    HC_SATURN_TELEPORTER_DEFAULT_MAX_PER_VIEW = 12,
    HC_SATURN_TELEPORTER_DEFAULT_MAX_DIST_Q16 = 32 * 65536
};

typedef enum {
    HC_TELEPORTER_TEX_RGB555 = 0,
    HC_TELEPORTER_TEX_CLUT4 = 1
} HcSaturnTeleporterFormat;

typedef enum {
    HC_TELEPORTER_BLEND_HALF = 0,   /* VDP1 hardware 50% half-transparency */
    HC_TELEPORTER_BLEND_MESH = 1,   /* VDP1 screen-door mesh transparency */
    HC_TELEPORTER_BLEND_OPAQUE = 2  /* Color-keyed opaque pixels */
} HcSaturnTeleporterBlend;

enum {
    /* Optional horizontal-flip ping-pong across cycles of source frames. */
    HC_TELEPORTER_FLAG_PINGPONG_FLIP = 1u << 0,
    /* Omit exit-only pads when source scenery places shields on entrances only. */
    HC_TELEPORTER_FLAG_ENTRANCES_ONLY = 1u << 1
};

/* One source-cooked animation frame derived from owned Halo CE teleporter_shield /
   shader_transparent_plasma bitmaps. Never populate with synthetic pixels. */
typedef struct {
    const void *pixels;     /* RGB555 (w*h*2 bytes) or packed 4-bit CLUT (w*h/2 bytes) */
    const jo_color *palette;/* 16 RGB555 colors when format == HC_TELEPORTER_TEX_CLUT4, else NULL */
    uint16_t width;         /* 8..64, multiple of 8 */
    uint16_t height;        /* 8..64 */
    uint8_t format;         /* HcSaturnTeleporterFormat */
} HcSaturnTeleporterSourceFrame;

typedef struct {
    const HcSaturnTeleporterSourceFrame *frames;
    uint8_t frame_count;    /* 1..HC_SATURN_TELEPORTER_MAX_FRAMES */
    uint8_t frame_ticks;    /* Simulation ticks per animation step (1..30) */
    uint8_t blend_mode;     /* HcSaturnTeleporterBlend */
    uint8_t flags;          /* HC_TELEPORTER_FLAG_* */
    HcBillboardExtent extent; /* Authored portal size and bottom-center anchor in Halo Q16.16 */
} HcSaturnTeleporterSourceBank;

typedef struct {
    uint16_t address;
    uint16_t lut;
    uint16_t size;
    uint16_t pmod;
} HcSaturnTeleporterSprite;

typedef struct {
    HcCollisionPoint position;
    uint8_t is_exit_only;
    uint8_t phase;
} HcSaturnTeleporterPad;

typedef struct {
    HcSaturnTeleporterSprite frames[HC_SATURN_TELEPORTER_MAX_FRAMES];
    HcBillboardExtent extent;
    HcBillboardExtent receiver_extent;
    struct { HcCollisionPoint exit, origin; } receivers[HC_RECEIVER_SITES];
    uint8_t receiver_count;
    uint8_t has_sites;
    HcSaturnTeleporterPad pads[HC_SATURN_TELEPORTER_MAX_PORTALS];
    const HcMapTeleporter *bound_source;
    size_t bound_count;
    uint32_t max_distance_q16;
    uint32_t command_budget;
    uint32_t vram_bytes;
    int first_sprite;
    int end_sprite;
    uint8_t pad_count;
    uint8_t frame_count;
    uint8_t frame_ticks;
    uint8_t flags;
    uint8_t max_per_view;
    bool ready;
} HcSaturnTeleporterLayer;

/* Query VRAM byte and sprite-ID budget for an owned-source disc pack ("TELEPORT.HCT")
   or an in-memory cooked bank before reserving map patch-cache VRAM slots. */
HcStatus hc_saturn_teleporters_budget_disc(HcEdition edition, unsigned map, HcBuffer scratch,
                                           size_t *bytes, unsigned *sprites);
HcStatus hc_saturn_teleporters_budget_bank(const HcSaturnTeleporterSourceBank *bank,
                                           size_t *bytes, unsigned *sprites);

/* Upload verified source-cooked teleporter shimmer frames to VDP1 VRAM.
   Fails closed without partial VRAM leaks on missing/corrupt source inputs. */
HcStatus hc_saturn_teleporters_open_disc(HcSaturnTeleporterLayer *out, HcEdition edition, unsigned map,
                                         HcBuffer scratch);
HcStatus hc_saturn_teleporters_open_bank(HcSaturnTeleporterLayer *out,
                                         const HcSaturnTeleporterSourceBank *bank);
HcStatus hc_saturn_teleporters_close(HcSaturnTeleporterLayer *layer);

/* Deduplicate and cache unique portal pads from the active map's HcMapTeleporter table. */
HcStatus hc_saturn_teleporters_bind_map(HcSaturnTeleporterLayer *layer,
                                        const HcMapTeleporter *teleporters, size_t count);

/* Optional runtime budget limits for Chiron TL-34 split-screen tuning. */
void hc_saturn_teleporters_set_limits(HcSaturnTeleporterLayer *layer,
                                      uint8_t max_per_view,
                                      uint32_t max_distance_q16,
                                      uint32_t command_budget);

/* Stage depth-sorted, viewport-clipped teleporter shimmer sprites for the current view.
   If layer is NULL or !layer->ready (no source bank loaded), safely skips drawing. */
HcStatus hc_saturn_teleporters_stage(HcSaturnTeleporterLayer *layer, const HcMatch *match,
                                     uint8_t view, HcCollisionPoint camera,
                                     unsigned *staged_count);

#endif

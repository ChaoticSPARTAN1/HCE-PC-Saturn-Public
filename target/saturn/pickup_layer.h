#ifndef HC_SATURN_PICKUP_LAYER_H
#define HC_SATURN_PICKUP_LAYER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <jo/jo.h>
#include "hc/grenade_vfx.h"
#include "hc/sim.h"

enum {
    HC_SATURN_PICKUP_SLOTS = 15,
    HC_SATURN_PICKUP_SLOT_FRAG = 10,
    HC_SATURN_PICKUP_SLOT_PLASMA = 11,
    HC_SATURN_PICKUP_SLOT_HEALTH = 12,
    HC_SATURN_PICKUP_SLOT_OVERSHIELD = 13,
    HC_SATURN_PICKUP_SLOT_CAMO = 14,
    HC_SATURN_PICKUP_MAX_VRAM_BYTES = 9600,
    HC_SATURN_PICKUP_MAX_SOLO = 24,
    HC_SATURN_PICKUP_MAX_SPLIT = 16,
    HC_SATURN_PICKUP_LOS_WORDS = 6
};

enum {
    HC_PICKUP_FLAG_PRESENT = 1u << 0,
    HC_PICKUP_FLAG_POWERUP = 1u << 1,
    HC_PICKUP_FLAG_HALF_TRANS = 1u << 2,
    HC_PICKUP_FLAG_GRENADE = 1u << 3
};

typedef struct {
    HcBillboardExtent extent;
    uint16_t srca;
    uint16_t lut;
    uint16_t size;
    uint16_t frame_stride;
    uint8_t frame_count;
    uint8_t flags;
    uint8_t pad[2];
} HcSaturnPickupSlot;

typedef struct {
    HcSaturnPickupSlot slots[HC_SATURN_PICKUP_SLOTS];
    uint32_t command_budget;
    uint32_t vram_bytes;
    int first_sprite;
    int end_sprite;
    uint8_t edition;
    bool ready;
    uint8_t los_ready_mask;
    uint8_t pad;
    HcCollisionPoint los_eye[HC_VIEWS];
    uint32_t los_valid[HC_VIEWS][HC_SATURN_PICKUP_LOS_WORDS];
    uint32_t los_vis[HC_VIEWS][HC_SATURN_PICKUP_LOS_WORDS];
    uint32_t los_tick[HC_VIEWS];
    const void *los_collision;
} HcSaturnPickupLayer;

/* Query exact VDP1 VRAM bytes (<= 9,600 B) and Jo sprite ID count (1) for PICKUPS.HCP. */
HcStatus hc_saturn_pickups_budget_disc(HcEdition edition, HcBuffer scratch,
                                       size_t *bytes, unsigned *sprites);

/* Stream-verify PICKUPS.HCP CRC32 and upload one edition's CLUT4 slab into VDP1 VRAM
   (1 Jo sprite ID, zero High WRAM heap allocation, fail-closed rollback on any error). */
HcStatus hc_saturn_pickups_open_disc(HcSaturnPickupLayer *out, HcEdition edition,
                                     HcBuffer scratch);

/* LIFO release of the single VDP1 sprite slab allocated by hc_saturn_pickups_open_disc. */
HcStatus hc_saturn_pickups_close(HcSaturnPickupLayer *layer);

/* Override VDP1 command-list headroom ceiling (e.g. PROBE_COMMAND_CAPACITY). */
void hc_saturn_pickups_set_command_budget(HcSaturnPickupLayer *layer, uint32_t command_budget);

/* Stage depth-sorted, distance-culled, BSP-LOS-occluded, nearest-first map pickups
   (weapon sites, health/overshield/camo powerups, grenade sites, and dropped weapons). */
HcStatus hc_saturn_pickups_stage(HcSaturnPickupLayer *layer, const HcMatch *match,
                                 uint8_t view, HcCollisionPoint camera,
                                 uint8_t split_screen, unsigned *staged_count);

#endif

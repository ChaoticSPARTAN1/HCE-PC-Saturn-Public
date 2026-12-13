#ifndef HC_RELIEF_H
#define HC_RELIEF_H
#include <stdbool.h>
#include "hc/sim.h"
#include "surface_light.h"
#ifdef HC_NEAR32
typedef struct {
    int16_t left, bottom, right, top, height;
    uint16_t patch, first, count;
} HcFloorRegion;
const HcFloorRegion *hc_relief_floor(unsigned view, const uint16_t **links);
const uint32_t *hc_near_lookup(uint16_t id);
bool hc_close_present(uint16_t id);
const uint32_t *hc_close_pixels(uint16_t id);
uint16_t hc_near_light(uint16_t id, uint16_t original, bool close_crop,
                       const PackedPatchCoord *corners, bool quad);
#endif

void hc_relief_load(unsigned map, unsigned patches, HcBuffer *arena);
void hc_relief_events(const HcMatchEvents *events, const HcMatch *match);
void hc_relief_projectile(const HcMatchProjectile *, HcCollisionPoint, uint32_t tick, bool terminal);
void hc_relief_camera(HcCollisionPoint eye, HcCollisionPoint reverse, uint32_t tick, unsigned view);
void hc_relief_batch(uint32_t offset);
uint16_t hc_relief_bind(uint16_t id, uint16_t original, uint16_t *destination);
#ifdef HC_NEAR32
void hc_relief_finish_batch(void);
#endif

#endif

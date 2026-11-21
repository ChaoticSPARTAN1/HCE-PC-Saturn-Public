#ifndef HC_COLLISION_MATERIALS_H
#define HC_COLLISION_MATERIALS_H

#include "hc/collision_sweep.h"

typedef struct {
    const uint8_t *projections, *leaves, *references, *nodes;
    uint32_t plane_count, leaf_count;
} HcCollisionMaterials;

/* The caller verifies source identity against the active collision BSP.
   The validated wire bytes stay immutable for the lifetime of the view. */
HcStatus hc_collision_materials_open(const void *, size_t bytes, HcCollisionMaterials *);
/* Materials 0 through 63 used by the validated source routing table. */
uint64_t hc_collision_materials_mask(const HcCollisionMaterials *);

/* Resolve the source BSP2D material candidate for the open-side leaf, unsigned
   plane and point. The caller handles surface containment and breakable state.
   MISSING_SOURCE and NOT_READY leave the output unchanged. */
HcStatus hc_collision_material_at(const HcCollisionMaterials *, uint32_t leaf, uint32_t plane,
                                  HcCollisionPoint impact, uint8_t *material);
HcStatus hc_collision_contact_material(const HcCollisionMaterials *, const HcPointContact *, uint8_t *);

#endif

#ifndef HC_COLLISION_LOADER_H
#define HC_COLLISION_LOADER_H
#include "hc/collision.h"
typedef struct { uint32_t node; uint8_t edge; } HcCollisionLoadFrame;
/* Restricted zero-copy HCCL path. Open requires every internal child index to
   be greater than its parent, proving all-component acyclicity in linear time.
   Other acyclic layouts can use the general decoder below. No source nodes
   are reordered. Do not construct/edit view fields or mutate retained bytes. */
typedef struct {
    const uint8_t *data; size_t bytes;
    uint32_t plane_count, node_count, leaf_count, node_offset;
} HcCollisionWireView;
typedef struct { size_t bytes; uint32_t planes,nodes,leaves; } HcCollisionWireLimits;
/* No caller scratch or decoded arrays. Encoded input can be byte-aligned;
   typed arguments require their natural alignment. Outputs are transactional.
   Nonforward layouts return HC_UNSUPPORTED_VERSION on this restricted path.
   View and encoded input remain resident for the lifetime of queries. */
HcStatus hc_collision_wire_open(const void *,size_t,const HcCollisionWireLimits *,HcCollisionWireView *);
HcStatus hc_collision_wire_locate(const HcCollisionWireView *,HcCollisionPoint,HcCollisionLocation *);
HcStatus hc_collision_wire_node_at(const HcCollisionWireView *,uint32_t,HcCollisionNode *);
HcStatus hc_collision_wire_plane_at(const HcCollisionWireView *,uint32_t,HcCollisionPlane *);
/* All supplied buffers and output view must be disjoint from each other and
   input. Typed outputs must have natural alignment. Counts are element capacities.
   Scratch requires node_count colors and
   frames. Scratch may change on failure; planes, nodes and view never do.
   Validates all nodes (including unreachable ones), arithmetic and acyclicity.
   Hash binding and render/collision leaf correspondence remain caller checks. */
HcStatus hc_collision_locator_load(const void *,size_t,
    HcCollisionPlane *,size_t,HcCollisionNode *,size_t,
    uint8_t *,size_t,HcCollisionLoadFrame *,size_t,HcCollisionView *);
#endif

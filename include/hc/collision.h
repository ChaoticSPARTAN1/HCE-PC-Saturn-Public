#ifndef HC_COLLISION_H
#define HC_COLLISION_H
#include "hc/core.h"

/* Original source units/axes. Points and distances are Q16.16, plane normals
   Q1.30. Conversion supplies a conservative Q46 plane error for the complete
   signed-32-bit point range; uncertain boundaries never choose a false leaf. */
typedef struct { int32_t normal[3], distance; uint64_t error_q46; } HcCollisionPlane;
typedef struct { uint32_t plane, back, front; } HcCollisionNode;
typedef struct { const HcCollisionPlane *planes; const HcCollisionNode *nodes;
    uint32_t plane_count, node_count, leaf_count; } HcCollisionView;
typedef struct { int32_t x,y,z; } HcCollisionPoint;
typedef enum { HC_COLLISION_SOLID, HC_COLLISION_LEAF, HC_COLLISION_BOUNDARY } HcCollisionLocationKind;
typedef struct { HcCollisionLocationKind kind; uint32_t index, visits; } HcCollisionLocation;
typedef enum { HC_COLLISION_BACK=-1, HC_COLLISION_ON_PLANE=0, HC_COLLISION_FRONT=1 } HcCollisionSide;
/* Shared arithmetic envelope and conservative point/plane classification.
   An uncertain plane returns ON_PLANE; invalid input preserves the output. */
HcStatus hc_collision_plane_validate(const HcCollisionPlane *);
HcStatus hc_collision_plane_classify(const HcCollisionPlane *,HcCollisionPoint,HcCollisionSide *);

/* Immutable validated source topology must remain alive for the call. Root is
   node zero. Checks every visited index/plane and bounds traversal by node_count;
   invalid data leaves output unchanged. Boundary index identifies its plane.
   This locates a point only; swept bodies/material behavior remain separate. */
HcStatus hc_collision_locate(const HcCollisionView *,HcCollisionPoint,HcCollisionLocation *);
#endif

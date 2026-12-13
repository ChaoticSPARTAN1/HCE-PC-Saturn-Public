#ifndef HC_COLLISION_SWEEP_H
#define HC_COLLISION_SWEEP_H
#include "hc/collision_loader.h"

enum { HC_SWEEP_ONE = 65536 };

/* Original BSP coordinates. The body is a vertical capsule extending height
   above its origin, with a sphere center at radius and at height minus radius.
   Zero dimensions trace a point. */
typedef struct { int32_t radius, height; } HcSweepBody;

typedef struct {
    uint32_t child, lower, upper, entry_plane;
    int8_t entry_normal_sign;
} HcSweepInterval;

typedef struct { uint32_t plane, ceiling; } HcSweepPlaneLength;

typedef struct {
    HcCollisionPoint origin;
    uint32_t node, child, edge, reach;
} HcSweepBranch;

typedef struct {
    uint32_t x, y, z, child, steps;
} HcSweepPrefix;

/* A version 3 plane has a 14-bit index and a 32-bit Q46 error.
   The rounded Q26 uncertainty is at most 1 + 2048 + 4096. */
enum { HC_SWEEP_RAY_COUNT = 128 };
typedef struct {
    uint32_t key;
    int32_t normal[3], distance;
    uint32_t back, front;
    uint16_t plane, margin;
} HcSweepRayNode;

typedef struct {
    HcSweepInterval *intervals;
    size_t interval_capacity;
    uint32_t visit_limit;
    HcSweepPlaneLength *plane_lengths;
    size_t plane_length_count;
    const uint8_t *plane_length_source;
    HcSweepBranch *branches;
    size_t branch_count;
    HcSweepPrefix *prefixes;
    HcSweepRayNode *ray_nodes;
    uint32_t sphere_scale_q10;
} HcSweepScratch;

typedef struct {
    /* Conservative lower bound on first possible contact in [0, HC_SWEEP_ONE].
       A nonzero hit fraction is exclusive for motion. A zero hit fraction
       admits no motion and may be an initial overlap or uncertain contact. */
    uint32_t fraction, visits, plane;
    int32_t normal[3];
    uint8_t hit, normal_valid;
} HcSweepHit;

/* Optional caller-owned memoization. Storage is disjoint from the immutable
   view and all other scratch. Count is a power of two. Rebind whenever the
   collision view is reopened, even if the backing address is reused. */
HcStatus hc_collision_sweep_cache_lengths(HcSweepScratch *, const HcCollisionWireView *,
    HcSweepPlaneLength *, size_t count);

/* Optional second cache, installed after binding the plane lengths.
   Rebinding the length cache detaches all previous branch entries. */
HcStatus hc_collision_sweep_cache_branches(HcSweepScratch *, HcSweepBranch *, size_t count);

/* Optional caller-owned table. Each entry proves a common path through
   the immutable tree. Bind again after changing the collision view. */
enum { HC_SWEEP_PREFIX_COUNT = 128 };
HcStatus hc_collision_sweep_cache_prefixes(HcSweepScratch *, HcSweepPrefix *);

/* Optional caller-owned decoded ray nodes, invalidated by rebinding lengths. */
HcStatus hc_collision_sweep_cache_rays(HcSweepScratch *, HcSweepRayNode *);

/* Wire view must be opened by hc_collision_wire_open and remain immutable.
   Scratch and output are disjoint. Scratch may change on error. The output is
   transactional, including when caller limits are exceeded. The BSP is static;
   dynamic objects and surface flags require separate collision handling.
   Expanded BSP half-spaces can conservatively reject motion near corners. */
HcStatus hc_collision_sweep(const HcCollisionWireView *view, HcCollisionPoint start,
    HcCollisionPoint end, HcSweepBody body, HcSweepScratch *scratch, HcSweepHit *out);

/* Optional vehicle broad phase. Accepts sphere feet, as in hc_collision_sweep.
   A zero result always requires the ordinary sweep. */
int hc_collision_sphere_empty(const HcCollisionWireView *, HcSweepScratch *,
                              HcCollisionPoint, HcCollisionPoint, int32_t radius);

/* Only a proven empty volume returns true. An inconclusive result
   requires ordinary component sweeps. Uses the same immutable wire view. */
int hc_collision_box_empty(const HcCollisionWireView *, HcSweepScratch *,
                           HcCollisionPoint low, HcCollisionPoint high);

typedef struct {
    HcCollisionPoint position;
    uint32_t leaf, plane, error_q16;
} HcPointContact;

/* Recover the nominal point and approach-side leaf for a zero-radius sweep.
   Ambiguous plane intersections return HC_NOT_READY without writing output. */
HcStatus hc_collision_point_contact(const HcCollisionWireView *, HcCollisionPoint start,
    HcCollisionPoint end, const HcSweepHit *, HcPointContact *);

/* Resolve a static overlap within a bounded distance by trying horizontal
   and upward directions. An empty point path and a clear full capsule are
   required. HC_NOT_READY leaves the output unchanged. */
HcStatus hc_collision_recover(const HcCollisionWireView *, HcCollisionPoint origin,
    HcSweepBody, int32_t distance, HcSweepScratch *, HcCollisionPoint *);

#endif

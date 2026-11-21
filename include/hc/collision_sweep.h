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

typedef struct {
    HcSweepInterval *intervals;
    size_t interval_capacity;
    uint32_t visit_limit;
} HcSweepScratch;

typedef struct {
    /* Conservative lower bound on first possible contact in [0, HC_SWEEP_ONE].
       A nonzero hit fraction is exclusive for motion. A zero hit fraction
       admits no motion and may be an initial overlap or uncertain contact. */
    uint32_t fraction, visits, plane;
    int32_t normal[3];
    uint8_t hit, normal_valid;
} HcSweepHit;

/* Wire view must be opened by hc_collision_wire_open and remain immutable.
   Scratch and output are disjoint. Scratch may change on error. The output is
   transactional, including when caller limits are exceeded. The BSP is static;
   dynamic objects and surface flags require separate collision handling.
   Expanded BSP half-spaces can conservatively reject motion near corners. */
HcStatus hc_collision_sweep(const HcCollisionWireView *view, HcCollisionPoint start,
    HcCollisionPoint end, HcSweepBody body, HcSweepScratch *scratch, HcSweepHit *out);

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

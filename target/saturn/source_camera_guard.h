#ifndef SOURCE_CAMERA_GUARD_H
#define SOURCE_CAMERA_GUARD_H
#include "hc/collision_loader.h"

/* Actual view matrix and requested eye in native scale16 Q16.16 coordinates.
   Radius is an L-infinity per-axis box in original source Q16.16 units. It
   covers optical-center residual, source eye rounding and source-point rounding.
   Rotation coefficients must fit +/-2; inverse infinity norm must be <=2.
   Outputs are transactional. No ideal camera angle is assumed. */
HcStatus source_camera_radius(const int32_t matrix[12],const int32_t eye[3],
    uint32_t *radius_source_q16,uint64_t *maximum_residual_q32);

/* Full immutable source mesh bounds in native scale16 Q16.16, min/max pairs
   per axis. Proves every vertex MAC/translation fits signed32 and the initial
   perspective quotient fits signed32 for every depth strictly beyond near. */
HcStatus source_projection_domain(const int32_t matrix[12],const int32_t bounds[6],
    int32_t projection_distance,int32_t near_z);

/* Bounds must be ordered and contained in a page that passed the projection
   domain check. Rejects only boxes wholly behind near or beyond a viewport edge. */
int source_projection_outside(const int32_t matrix[12],const int32_t bounds[6],
    int32_t projection_distance,int32_t near_z,const int32_t edge_distance[4]);

/* Input wire view must already be validated and remain immutable. Uncertain
   boxes return the first boundary plane; callers must fall back conservatively
   or fail rather than choose one PVS row. Runtime source-coordinate box radius,
   not a sphere. All point-box corners must stay inside signed Q16.16 domain. */
HcStatus source_camera_locate_box(const HcCollisionWireView *,HcCollisionPoint,
    uint32_t radius_source_q16,HcCollisionLocation *);
#endif

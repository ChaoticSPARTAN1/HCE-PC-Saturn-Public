#ifndef HC_POSE_H
#define HC_POSE_H
#include "hc/core.h"

/* Column-vector affine transforms. Q16.16 source units; no axis conversion.
 * Every signed component must lie in [-2^27,2^27]. Results outside this
 * bound fail without modifying output. Multiplication rounds nearest,
 * exact ties away from zero. These helpers do not choose animation time. */
typedef struct HcPoseTransform { int32_t m[3][4]; } HcPoseTransform;
typedef struct HcPosePoint { int32_t v[3]; } HcPosePoint;
HcStatus hc_pose_compose(const HcPoseTransform *parent,
                         const HcPoseTransform *local,
                         HcPoseTransform *out);
/* Original independent weights quantized to Q0.30, each <=1. Sum tolerance
 * is 2^-20 plus one quantization unit; no normalization or missing-bone fix.
 * Null bone (65535) is accepted only with zero weight. */
HcStatus hc_pose_skin(const HcPoseTransform *transforms, size_t count,
                     const HcPosePoint *position, const uint16_t bones[2],
                     const uint32_t weights[2], HcPosePoint *out);
#endif

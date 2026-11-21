#ifndef HC_POSE_DIRECTION_H
#define HC_POSE_DIRECTION_H
#include "hc/pose.h"
/* Magnitude-preserving direction transform for the qualified retail normal
 * path. Translation is excluded. Q16.16 inputs/outputs, original weights. */
HcStatus hc_pose_direction(const HcPoseTransform *transforms,size_t count,
                           const HcPosePoint *direction,const uint16_t bones[2],
                           const uint32_t weights[2],HcPosePoint *out);
/* Separate tangent-frame shader path; never silently invoked for the normal
 * path. Below 1/256 input length returns HC_NOT_READY without output changes.
 * Integer square root keeps three fractional guard bits; no zero fallback. */
HcStatus hc_pose_direction_normalize(const HcPosePoint *direction,HcPosePoint *out);
#endif

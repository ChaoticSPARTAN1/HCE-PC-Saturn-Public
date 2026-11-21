#ifndef HC_SATURN_WORLD_CLIP_H
#define HC_SATURN_WORLD_CLIP_H

#include <stdint.h>
#include "hc/render_patch_bank.h"

/* Source triangle barycentrics for the original baked A/B/C corners. */
typedef struct {
    uint16_t b, c;
} HcSaturnPatchCoordinate;

enum { HC_SATURN_PATCH_COORDINATE_ONE = 32768 };

typedef struct {
    int32_t x, y, z;
} HcSaturnClipPoint;

typedef struct {
    HcSaturnClipPoint point;
    HcSaturnPatchCoordinate texture;
} HcSaturnClipVertex;

/* Clip a camera-space triangle against positive near_z in the same units.
   Returns zero, three, or four corners in the original winding order. */
unsigned hc_saturn_clip_triangle(const HcSaturnClipPoint triangle[3], int32_t near_z,
    HcSaturnClipVertex output[4]);

/* A clipped VDP1 primitive uses the same 4-bit palette as its source patch.
   Reproject its texel centers into the source triangle before sampling. */
void hc_saturn_world_clip_patch(const uint8_t *original,
    const HcSaturnPatchCoordinate corners[4], uint8_t *pixels);

#endif

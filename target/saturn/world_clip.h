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

/* Clip a camera-space quad (TL, TR, BR, BL) against positive near_z.
   Assigns bilinear UV corners (0,0), (UNIT,0), (UNIT,UNIT), (0,UNIT)
   and returns zero or three to five corners in the original winding order. */
unsigned hc_saturn_clip_quad(const HcSaturnClipPoint quad[4], int32_t near_z,
    HcSaturnClipVertex output[8]);

#ifdef HC_NEAR32
void hc_saturn_world_clip_projective(const uint8_t *, const HcSaturnPatchCoordinate [4],
                                     uint8_t *, unsigned, const uint8_t [4], unsigned);
/* Long-axis hint 16 selects 32x64 and 64 selects 64x32. */
void hc_saturn_world_clip_long_triangle(const uint8_t *, const HcSaturnPatchCoordinate [4],
                                       uint8_t *, unsigned);
void hc_saturn_world_clip_close64(const uint8_t *, const HcSaturnPatchCoordinate [4], uint8_t *, unsigned);
void hc_saturn_world_clip_near32(const uint8_t *, const HcSaturnPatchCoordinate [4], uint8_t *, unsigned);
#endif

/* A clipped VDP1 primitive uses the same 4-bit palette as its source patch.
   Reproject its texel centers into the source triangle before sampling. */
void hc_saturn_world_clip_patch(const uint8_t *original,
    const HcSaturnPatchCoordinate corners[4], uint8_t *pixels);

/* Resample a 4-bit source quad patch across bilinear (u, v) corners stored
   in corners[i].b (u) and corners[i].c (v) in [0..HC_SATURN_PATCH_COORDINATE_ONE]. */
void hc_saturn_world_clip_quad_patch(const uint8_t *original,
    const HcSaturnPatchCoordinate corners[4], uint8_t *pixels);

#endif

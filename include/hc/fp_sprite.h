#ifndef HC_FP_SPRITE_H
#define HC_FP_SPRITE_H
#include "hc/core.h"

enum { HC_FP_SPRITE_SECTOR = 2048, HC_FP_SPRITE_INDEX_MAX = 3 * HC_FP_SPRITE_SECTOR };
enum { HC_FP_BAND_ROWS = 24, HC_FP_MAX_BANDS = 10 };
typedef enum { HC_FP_FULL, HC_FP_SPLIT } HcFpLayout;
typedef enum { HC_FP_IDLE = 0, HC_FP_FIRE = 2, HC_FP_RELOAD_EMPTY = 7,
    HC_FP_RELOAD_FULL = 8, HC_FP_OVERHEATED = 9, HC_FP_OVERCHARGED = 12, HC_FP_SECONDARY_FIRE = 14,
    HC_FP_OVERHEATING = 21, HC_FP_RELOAD_ENTER = 23, HC_FP_RELOAD_EXIT_EMPTY = 24, HC_FP_RELOAD_EXIT_FULL = 25,
    HC_FP_OVERHEATED_EXIT = 26, HC_FP_OVERHEATED_RECOIL = 27 } HcFpPose;
typedef struct { const uint8_t *rows; uint32_t file_bytes, count; } HcFpSpriteIndex;
typedef struct {
    uint32_t offset, bytes, crc32;
    uint16_t x, y, width, height, source_clip, source_frame;
} HcFpSprite;
typedef struct { uint16_t x, y, width, height; } HcFpBand;
typedef struct {
    HcFpBand bands[HC_FP_MAX_BANDS];
    uint32_t bytes;
    uint8_t count;
} HcFpBandPlan;

/* Read the first sector to determine the complete index length. */
HcStatus hc_fp_sprite_index_size(const void *, size_t, size_t file_bytes, uint32_t *);
/* The complete index remains immutable while the view is live. Coordinates are
   relative to the original 320x224 or 320x112 baked viewport. */
HcStatus hc_fp_sprite_index_open(const void *, size_t, size_t file_bytes, HcFpSpriteIndex *);
HcStatus hc_fp_sprite_find(const HcFpSpriteIndex *, HcEdition, HcFpLayout, HcWeaponId, HcFpSprite *);
HcStatus hc_fp_sprite_find_pose(const HcFpSpriteIndex *, HcEdition, HcFpLayout, HcWeaponId,
    HcFpPose, HcFpSprite *);
/* Returns native VDP1 bytes in big-endian BGR555 order, with transparent
   pixels zero. Buffer length includes zero-filled sector padding. */
HcStatus hc_fp_sprite_pixels_open(const HcFpSprite *, const void *, size_t, HcBytes *);
/* Plan disjoint horizontal bands in sprite-local coordinates. Empty rows and
   columns outside their opaque bounds need no texture memory. */
HcStatus hc_fp_sprite_band_plan(const HcFpSprite *, HcBytes, HcFpBandPlan *);
/* The packed plasma index occupies exactly one sector. The payload view
   excludes the band descriptors and can be uploaded directly to VDP1. */
HcStatus hc_fp_banded_index_open(const void *, size_t, size_t file_bytes, HcFpSpriteIndex *);
HcStatus hc_fp_banded_pixels_open(const HcFpSprite *, const void *, size_t, HcFpBandPlan *, HcBytes *);
#endif

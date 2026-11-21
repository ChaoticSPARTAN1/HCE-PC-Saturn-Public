#ifndef HC_EFFECT_BLEND_H
#define HC_EFFECT_BLEND_H

#include "hc/core.h"

typedef enum { HC_EFFECT_ALPHA = 0, HC_EFFECT_ADD = 3 } HcEffectBlend;

typedef struct {
    const uint8_t *rgba;
    size_t bytes;
    uint16_t width, height;
    HcEffectBlend blend;
} HcEffectFrame;

typedef struct { int16_t x, y; uint16_t width, height; } HcEffectRect;
typedef struct { uint32_t sampled, changed, non_rgb; } HcEffectBlendStats;
typedef struct { uint16_t x, lookup; } HcEffectSample;
enum { HC_EFFECT_PALETTE_LIMIT = 256, HC_EFFECT_LOOKUP_COLORS = 3 * 32 };
typedef struct {
    uint32_t *row_offsets;
    size_t row_capacity;
    HcEffectSample *samples;
    size_t sample_capacity;
    uint16_t *lookup;
    size_t lookup_capacity;
} HcEffectStorage;
typedef struct {
    const uint32_t *row_offsets;
    const HcEffectSample *samples;
    const uint16_t *lookup;
    uint16_t width, height, colors;
    uint32_t sample_count;
} HcPreparedEffect;

/* Color is already modulated by the caller. The target has RGB555 pixels
   with bit 15 set. Non-RGB pixels belong to the display processor. */
HcStatus hc_effect_blit(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                        HcEffectRect clip, HcEffectRect dest, const HcEffectFrame *frame,
                        HcEffectBlendStats *stats);
HcStatus hc_effect_blit_add_faded(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                                  HcEffectRect clip, HcEffectRect dest, const HcEffectFrame *frame,
                                  uint8_t opacity, HcEffectBlendStats *stats);
/* Add an overlay to the RGB scene and its transparent black clear value. */
HcStatus hc_effect_blit_hud(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                           HcEffectRect clip, HcEffectRect dest, const HcEffectFrame *frame,
                           HcEffectBlendStats *stats);

/* Build into idle storage. Publish only on success. Reuse across positions
   and viewports while the modulated source and projected dimensions agree. */
HcStatus hc_effect_prepare(const HcEffectFrame *frame, uint16_t width, uint16_t height,
                           const HcEffectStorage *storage, HcPreparedEffect *out);
HcStatus hc_effect_blit_prepared(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                                HcEffectRect clip, int16_t x, int16_t y,
                                const HcPreparedEffect *effect, HcEffectBlendStats *stats);

#endif

#include "hc/effect_blend.h"

static unsigned int expand(unsigned int c) {
    return (c << 3) | (c >> 2);
}

static unsigned int source_over(unsigned int src, unsigned int dst, unsigned int alpha) {
    unsigned int n = src * alpha + dst * (255u - alpha) + 128u;
    return (n + (n >> 8)) >> 11;
}

static unsigned int add_rgb555(unsigned int dst, const uint8_t *src) {
    /* Ten-bit lanes keep each expanded channel and its overflow separate. */
    unsigned int rgb = (dst & 31u) | (dst & 0x03e0u) << 5 | (dst & 0x7c00u) << 10;
    unsigned int expanded = (rgb << 3) | ((rgb >> 2) & 0x00701c07u);
    unsigned int sum = expanded + (src[0] | (unsigned int)src[1] << 10 | (unsigned int)src[2] << 20);
    unsigned int overflow = sum & 0x10040100u;
    sum = (sum | (overflow - (overflow >> 8))) & 0x0ff3fcffu;
    return ((sum >> 3) & 31u) | ((sum >> 8) & 0x03e0u) | ((sum >> 13) & 0x7c00u);
}

static int valid_frame(const HcEffectFrame *frame) {
    return frame && frame->rgba && frame->width && frame->width <= 512 &&
           frame->height && frame->height <= 256 &&
           frame->bytes == (size_t)frame->width * frame->height * 4 &&
           (frame->blend == HC_EFFECT_ALPHA || frame->blend == HC_EFFECT_ADD);
}

static int valid_target(volatile uint16_t *target, unsigned int stride, unsigned int rows, HcEffectRect clip) {
    return target && stride && stride <= 512 && rows && rows <= 256 && clip.x >= 0 && clip.y >= 0 &&
           clip.x + clip.width <= (int)stride && clip.y + clip.height <= (int)rows;
}

static int active_pixel(const uint8_t *p, HcEffectBlend blend) {
    return p[3] && (blend != HC_EFFECT_ADD || (p[0] | p[1] | p[2]));
}

static inline HcStatus blit(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                     HcEffectRect clip, HcEffectRect dest, const HcEffectFrame *frame,
                     HcEffectBlendStats *stats, int clear_as_black, uint8_t additive_opacity,
                     uint8_t sky_threshold) {
    if (!stats || !valid_frame(frame) || !valid_target(target,stride,rows,clip) ||
        !dest.width || dest.width > 512 || !dest.height || dest.height > 256)
        return HC_INVALID_ARGUMENT;
    *stats = (HcEffectBlendStats){0};
    int left = dest.x > clip.x ? dest.x : clip.x;
    int top = dest.y > clip.y ? dest.y : clip.y;
    int right = dest.x + dest.width < clip.x + clip.width ? dest.x + dest.width : clip.x + clip.width;
    int bottom = dest.y + dest.height < clip.y + clip.height ? dest.y + dest.height : clip.y + clip.height;
    if (left >= right || top >= bottom) return HC_OK;
    unsigned int x_step = ((unsigned int)frame->width << 16) / dest.width;
    unsigned int y_step = ((unsigned int)frame->height << 16) / dest.height;
    unsigned int y_uv = (unsigned int)(top - dest.y) * y_step + y_step / 2;
    unsigned int first_x = (unsigned int)(left - dest.x) * x_step + x_step / 2;
    stats->sampled = (uint32_t)(right - left) * (uint32_t)(bottom - top);
    for (int y = top; y < bottom; ++y, y_uv += y_step) {
        const uint8_t *source = frame->rgba + (size_t)(y_uv >> 16) * frame->width * 4;
        volatile uint16_t *pixels = target + (size_t)y * stride;
        unsigned int x_uv = first_x;
        for (int x = left; x < right; ++x, x_uv += x_step) {
            const uint8_t *p = source + (x_uv >> 16) * 4;
            unsigned int a = p[3];
            if (!active_pixel(p,frame->blend)) continue;
            unsigned int old = pixels[x];
            if (!(old & 0x8000u)) {
                if (old || (!clear_as_black && !sky_threshold)) {
                    ++stats->non_rgb;
                    continue;
                }
            }
            unsigned int rgb;
            if (frame->blend == HC_EFFECT_ADD) {
                if (additive_opacity == 255) {
                    if (!old && sky_threshold &&
                        p[0] < sky_threshold && p[1] < sky_threshold && p[2] < sky_threshold) {
                        ++stats->non_rgb;
                        continue;
                    }
                    rgb = add_rgb555(old,p);
                } else {
                    uint8_t modulated[3];
                    for (unsigned int c = 0; c < 3; ++c)
                        modulated[c] = (uint8_t)((p[c] * additive_opacity + 127u) / 255u);
                    if (!old && sky_threshold &&
                        modulated[0] < sky_threshold && modulated[1] < sky_threshold &&
                        modulated[2] < sky_threshold) {
                        ++stats->non_rgb;
                        continue;
                    }
                    rgb = add_rgb555(old,modulated);
                }
            } else {
                if (!old && !clear_as_black) {
                    ++stats->non_rgb;
                    continue;
                }
                rgb = source_over(p[0],expand(old & 31u),a) |
                      source_over(p[1],expand((old >> 5) & 31u),a) << 5 |
                      source_over(p[2],expand((old >> 10) & 31u),a) << 10;
            }
            if (!old && !rgb) continue;
            if ((0x8000u | rgb) != old) {
                pixels[x] = (uint16_t)(0x8000u | rgb);
                ++stats->changed;
            }
        }
    }
    return HC_OK;
}

HcStatus hc_effect_blit(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                        HcEffectRect clip, HcEffectRect dest, const HcEffectFrame *frame,
                        HcEffectBlendStats *stats) {
    return blit(target,stride,rows,clip,dest,frame,stats,0,255,0);
}

HcStatus hc_effect_blit_add_faded(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                                  HcEffectRect clip, HcEffectRect dest, const HcEffectFrame *frame,
                                  uint8_t opacity, HcEffectBlendStats *stats) {
    if (!frame || frame->blend != HC_EFFECT_ADD) return HC_INVALID_ARGUMENT;
    /* Bright additive pixels (max channel >= 56) draw over transparent skybox while dim fringe stays clear. */
    return blit(target,stride,rows,clip,dest,frame,stats,0,opacity,56);
}

HcStatus hc_effect_blit_hud(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                            HcEffectRect clip, HcEffectRect dest, const HcEffectFrame *frame,
                            HcEffectBlendStats *stats) {
    if (!stats || !valid_frame(frame) || frame->blend != HC_EFFECT_ADD ||
        !valid_target(target,stride,rows,clip)) return HC_INVALID_ARGUMENT;
    if (frame->width != dest.width || frame->height != dest.height)
        return blit(target,stride,rows,clip,dest,frame,stats,1,255,0);
    *stats = (HcEffectBlendStats){0};
    int left = dest.x > clip.x ? dest.x : clip.x;
    int top = dest.y > clip.y ? dest.y : clip.y;
    int right = dest.x+dest.width < clip.x+clip.width ? dest.x+dest.width : clip.x+clip.width;
    int bottom = dest.y+dest.height < clip.y+clip.height ? dest.y+dest.height : clip.y+clip.height;
    if (left >= right || top >= bottom) return HC_OK;
    stats->sampled = (uint32_t)(right-left)*(uint32_t)(bottom-top);
    for (int y = top; y < bottom; ++y) {
        const uint8_t *source = frame->rgba+((size_t)(y-dest.y)*frame->width+left-dest.x)*4;
        volatile uint16_t *pixel = target+(size_t)y*stride+left;
        for (int x = left; x < right; ++x,source += 4,++pixel) {
            if (!active_pixel(source,HC_EFFECT_ADD)) continue;
            unsigned int old = *pixel;
            if (old && !(old&0x8000u)) {
                ++stats->non_rgb;
                continue;
            }
            unsigned int rgb = add_rgb555(old,source);
            if (!old && !rgb) continue;
            if ((0x8000u|rgb) != old) {
                *pixel = (uint16_t)(0x8000u|rgb);
                ++stats->changed;
            }
        }
    }
    return HC_OK;
}

static void prepare_lookup(uint16_t *table, const uint8_t *pixel, HcEffectBlend mode) {
    for (unsigned int c = 0; c < 3; ++c) {
        for (unsigned int i = 0; i < 32; ++i) {
            unsigned int value;
            if (mode == HC_EFFECT_ADD) {
                unsigned int sum = pixel[c] + expand(i);
                value = sum > 255 ? 31 : sum >> 3;
            } else {
                value = source_over(pixel[c],expand(i),pixel[3]);
            }
            table[c*32+i] = (uint16_t)(value << (c*5));
        }
    }
}

HcStatus hc_effect_prepare(const HcEffectFrame *frame, uint16_t width, uint16_t height,
                           const HcEffectStorage *storage, HcPreparedEffect *out) {
    enum { HASH_SLOTS = 2 * HC_EFFECT_PALETTE_LIMIT };
    uint32_t keys[HASH_SLOTS] = {0};
    uint16_t values[HASH_SLOTS];
    uint32_t count = 0;
    uint16_t colors = 0;
    if (!out || !valid_frame(frame) || !width || width > 512 || !height || height > 256 ||
        !storage || !storage->row_offsets || !storage->samples || !storage->lookup)
        return HC_INVALID_ARGUMENT;
    if (storage->row_capacity <= height) return HC_CAPACITY;

    uint32_t x_step = ((uint32_t)frame->width << 16) / width;
    uint32_t y_step = ((uint32_t)frame->height << 16) / height;
    uint32_t y_uv = y_step / 2;
    for (unsigned int y = 0; y < height; ++y, y_uv += y_step) {
        const uint8_t *row = frame->rgba + (size_t)(y_uv >> 16) * frame->width * 4;
        uint32_t x_uv = x_step / 2;
        storage->row_offsets[y] = count;
        for (unsigned int x = 0; x < width; ++x, x_uv += x_step) {
            const uint8_t *p = row + (x_uv >> 16) * 4;
            if (!active_pixel(p,frame->blend)) continue;
            uint32_t key = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
                           (frame->blend == HC_EFFECT_ADD ? 255u : p[3]);
            unsigned int slot = (key * UINT32_C(2654435761)) >> 23;
            while (keys[slot] && keys[slot] != key) slot = (slot + 1) & (HASH_SLOTS - 1);
            if (!keys[slot]) {
                if (colors == HC_EFFECT_PALETTE_LIMIT ||
                    (colors + 1u) * HC_EFFECT_LOOKUP_COLORS > storage->lookup_capacity) return HC_CAPACITY;
                keys[slot] = key;
                values[slot] = (uint16_t)(colors++ * HC_EFFECT_LOOKUP_COLORS);
                prepare_lookup(storage->lookup + values[slot],p,frame->blend);
            }
            if (count == storage->sample_capacity) return HC_CAPACITY;
            storage->samples[count++] = (HcEffectSample){(uint16_t)x,values[slot]};
        }
    }
    storage->row_offsets[height] = count;
    *out = (HcPreparedEffect){storage->row_offsets,storage->samples,storage->lookup,width,height,colors,count};
    return HC_OK;
}

HcStatus hc_effect_blit_prepared(volatile uint16_t *target, unsigned int stride, unsigned int rows,
                                HcEffectRect clip, int16_t x, int16_t y,
                                const HcPreparedEffect *effect, HcEffectBlendStats *stats) {
    if (!effect || !effect->row_offsets || !effect->samples || !effect->lookup || !stats ||
        !valid_target(target,stride,rows,clip)) return HC_INVALID_ARGUMENT;
    *stats = (HcEffectBlendStats){0};
    int left = clip.x > x ? clip.x - x : 0;
    int top = clip.y > y ? clip.y - y : 0;
    int right = clip.x + clip.width - x;
    int bottom = clip.y + clip.height - y;
    if (right > effect->width) right = effect->width;
    if (bottom > effect->height) bottom = effect->height;
    if (left >= right || top >= bottom) return HC_OK;
    stats->sampled = (uint32_t)(right-left) * (uint32_t)(bottom-top);

    for (int row = top; row < bottom; ++row) {
        volatile uint16_t *pixels = target + (size_t)(y+row) * stride;
        const HcEffectSample *sample = effect->samples + effect->row_offsets[row];
        const HcEffectSample *end = effect->samples + effect->row_offsets[row+1];
        while (sample != end && sample->x < left) ++sample;
        while (sample != end && end[-1].x >= right) --end;
        for (; sample != end; ++sample) {
            int column = x + sample->x;
            unsigned int old = pixels[column];
            if (!(old & 0x8000u)) {
                ++stats->non_rgb;
                continue;
            }
            const uint16_t *lookup = effect->lookup + sample->lookup;
            unsigned int color = 0x8000u | lookup[old & 31u] |
                                 lookup[32+((old >> 5) & 31u)] | lookup[64+((old >> 10) & 31u)];
            if (color != old) {
                pixels[column] = (uint16_t)color;
                ++stats->changed;
            }
        }
    }
    return HC_OK;
}

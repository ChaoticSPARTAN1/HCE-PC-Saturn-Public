#include "world_clip.h"

#if defined(__sh__)
#include <jo/jo.h>
#endif

enum {
    WIDTH = HC_RENDER_PATCH_WIDTH,
    HEIGHT = HC_RENDER_PATCH_HEIGHT,
    UNIT = HC_SATURN_PATCH_COORDINATE_ONE
};

#define HC_WC_O2

static inline int32_t lerp_q30(int32_t start, int32_t end, int32_t q30)
{
    const int64_t delta = (int64_t)end - (int64_t)start;
    if (delta >= -INT32_MAX && delta <= INT32_MAX) {
        const int64_t prod = (int64_t)(int32_t)delta * (int64_t)q30;
        if (prod < 0)
            return start - (int32_t)((uint64_t)(-prod) >> 30);
        return start + (int32_t)((uint64_t)prod >> 30);
    }
    const int64_t prod = (int64_t)(int32_t)(delta >> 1) * (int64_t)q30;
    if (prod < 0)
        return start - (int32_t)((uint64_t)(-prod) >> 29);
    return start + (int32_t)((uint64_t)prod >> 29);
}

static HcSaturnClipVertex clip_edge(HcSaturnClipVertex inside, HcSaturnClipVertex outside,
    int32_t near_z)
{
    /* Measure from the visible endpoint so neighbouring faces round their
       shared intersection identically even when they traverse it backwards. */
    int64_t numerator = (int64_t)inside.point.z - (int64_t)near_z;
    int64_t denominator = (int64_t)inside.point.z - (int64_t)outside.point.z;
    if (denominator <= 0)
        return inside;
#if defined(__sh__)
    while (denominator > INT32_MAX) {
        numerator >>= 1;
        denominator >>= 1;
    }
    if (denominator <= 0)
        return inside;
    /* Single hardware 64/32 division in Q30 eliminates 4x 64-bit __divdi3 calls
       per clipped edge while preserving exact Q15 UVs and coordinates. */
    const uint32_t num = (uint32_t)numerator;
    const int32_t den = (int32_t)denominator;
    JO_SH2_DVSR = den;
    JO_SH2_DVDNTH = (int32_t)(num >> 2);
    JO_SH2_DVDNTL = (int32_t)(num << 30);
    const int32_t q30 = (int32_t)JO_SH2_DVDNTL;
    const int32_t rem = (int32_t)JO_SH2_DVDNTH;
    const int32_t q30_coord = q30 + (rem != 0);
    const uint32_t fraction = (uint32_t)q30 >> 15;
    const uint32_t complement = (uint32_t)UNIT - fraction;
    return (HcSaturnClipVertex){
        {
            lerp_q30(inside.point.x, outside.point.x, q30_coord),
            lerp_q30(inside.point.y, outside.point.y, q30_coord),
            near_z
        },
        {
            (uint16_t)((complement * inside.texture.b + fraction * outside.texture.b) >> 15),
            (uint16_t)((complement * inside.texture.c + fraction * outside.texture.c) >> 15)
        }
    };
#else
    if (denominator <= INT32_MAX) {
        const uint32_t num = (uint32_t)numerator;
        const int32_t den = (int32_t)denominator;
        const int64_t scaled = (int64_t)num << 30;
        const int32_t q30 = (int32_t)(scaled / den);
        const int32_t rem = (int32_t)(scaled % den);
        const int32_t q30_coord = q30 + (rem != 0);
        const uint32_t fraction = (uint32_t)q30 >> 15;
        const uint32_t complement = (uint32_t)UNIT - fraction;
        return (HcSaturnClipVertex){
            {
                lerp_q30(inside.point.x, outside.point.x, q30_coord),
                lerp_q30(inside.point.y, outside.point.y, q30_coord),
                near_z
            },
            {
                (uint16_t)((complement * inside.texture.b + fraction * outside.texture.b) >> 15),
                (uint16_t)((complement * inside.texture.c + fraction * outside.texture.c) >> 15)
            }
        };
    }
    const int32_t fraction = (int32_t)(numerator * UNIT / denominator);
    const int32_t complement = UNIT - fraction;
    return (HcSaturnClipVertex){
        {
            (int32_t)(inside.point.x + ((int64_t)outside.point.x - inside.point.x) * numerator / denominator),
            (int32_t)(inside.point.y + ((int64_t)outside.point.y - inside.point.y) * numerator / denominator),
            near_z
        },
        {
            (uint16_t)(((uint32_t)complement * inside.texture.b + (uint32_t)fraction * outside.texture.b) >> 15),
            (uint16_t)(((uint32_t)complement * inside.texture.c + (uint32_t)fraction * outside.texture.c) >> 15)
        }
    };
#endif
}

unsigned hc_saturn_clip_triangle(const HcSaturnClipPoint triangle[3], int32_t near_z,
    HcSaturnClipVertex output[4])
{
    if (near_z <= 0)
        return 0;
    const HcSaturnClipVertex source[] = {
        {triangle[0], {0, 0}}, {triangle[1], {UNIT, 0}}, {triangle[2], {0, UNIT}}
    };
    unsigned count = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const HcSaturnClipVertex a = source[i], b = source[(i + 1) % 3];
        if (a.point.z >= near_z)
            output[count++] = a;
        if (a.point.z > near_z && b.point.z < near_z)
            output[count++] = clip_edge(a, b, near_z);
        if (a.point.z < near_z && b.point.z > near_z)
            output[count++] = clip_edge(b, a, near_z);
    }
    return count >= 3 ? count : 0;
}

unsigned hc_saturn_clip_quad(const HcSaturnClipPoint quad[4], int32_t near_z,
    HcSaturnClipVertex output[8])
{
    if (near_z <= 0)
        return 0;
    const HcSaturnClipVertex source[4] = {
        {quad[0], {0, 0}},
        {quad[1], {UNIT, 0}},
        {quad[2], {UNIT, UNIT}},
        {quad[3], {0, UNIT}}
    };
    unsigned count = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const HcSaturnClipVertex a = source[i], b = source[(i + 1u) & 3u];
        if (a.point.z >= near_z)
            output[count++] = a;
        if (a.point.z > near_z && b.point.z < near_z)
            output[count++] = clip_edge(a, b, near_z);
        if (a.point.z < near_z && b.point.z > near_z)
            output[count++] = clip_edge(b, a, near_z);
    }
    return count >= 3 ? count : 0;
}

HC_WC_O2 void hc_saturn_world_clip_patch(const uint8_t *original,
    const HcSaturnPatchCoordinate corners[4], uint8_t *pixels)
{
    const uint32_t scale = 4u*WIDTH*HEIGHT*UNIT;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        const unsigned v = 2u*y + 1u;
        const unsigned w = 2u*HEIGHT - v;
        const uint32_t left_b = w*corners[0].b + v*corners[3].b;
        const uint32_t left_c = w*corners[0].c + v*corners[3].c;
        const uint32_t right_b = w*corners[1].b + v*corners[2].b;
        const uint32_t right_c = w*corners[1].c + v*corners[2].c;
        const int32_t delta_b = 2*((int32_t)right_b - (int32_t)left_b);
        const int32_t delta_c = 2*((int32_t)right_c - (int32_t)left_c);
        uint32_t b = (2u*WIDTH - 1u)*left_b + right_b;
        uint32_t c = (2u*WIDTH - 1u)*left_c + right_c;
        uint32_t span = scale - c;
        uint32_t horizontal = b * WIDTH;
        unsigned source_x = 0;
        if (span) {
#if defined(__sh__)
            source_x = (unsigned)jo_int_div((int)horizontal, (int)span);
#else
            source_x = horizontal/span;
#endif
        }
        int32_t remainder = (int32_t)(horizontal - source_x*span);
        int32_t step = delta_b*WIDTH + (int32_t)source_x*delta_c;
        for (unsigned x = 0; x < WIDTH; x += 2u) {
            const unsigned col0 = source_x < WIDTH ? source_x : WIDTH - 1u;
            const unsigned row0 = c < scale ? c >> 21 : HEIGHT - 1u;
            const uint8_t p0 = original[(row0 << 3) + (col0 >> 1)];
            const uint8_t hi = (col0 & 1u) ? (p0 & 15u) : (p0 >> 4);
            c += (uint32_t)delta_c;
            span = scale - c;
            remainder += step;
            if (span) {
                while (remainder < 0) {
                    remainder += (int32_t)span;
                    --source_x;
                    step -= delta_c;
                }
                while (remainder >= (int32_t)span) {
                    remainder -= (int32_t)span;
                    ++source_x;
                    step += delta_c;
                }
            }

            const unsigned col1 = source_x < WIDTH ? source_x : WIDTH - 1u;
            const unsigned row1 = c < scale ? c >> 21 : HEIGHT - 1u;
            const uint8_t p1 = original[(row1 << 3) + (col1 >> 1)];
            const uint8_t lo = (col1 & 1u) ? (p1 & 15u) : (p1 >> 4);
            *pixels++ = (uint8_t)((hi << 4) | lo);
            if (x + 2u < WIDTH) {
                c += (uint32_t)delta_c;
                span = scale - c;
                remainder += step;
                if (span) {
                    while (remainder < 0) {
                        remainder += (int32_t)span;
                        --source_x;
                        step -= delta_c;
                    }
                    while (remainder >= (int32_t)span) {
                        remainder -= (int32_t)span;
                        ++source_x;
                        step += delta_c;
                    }
                }
            }
        }
    }
}

typedef char hc_check_quad_patch_dims[(WIDTH == 16u && HEIGHT == 8u && UNIT == 32768u) ? 1 : -1];

HC_WC_O2 void hc_saturn_world_clip_quad_patch(const uint8_t *original,
    const HcSaturnPatchCoordinate corners[4], uint8_t *pixels)
{
    const uint32_t scale = 4u * WIDTH * HEIGHT * UNIT;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        const unsigned v = 2u * y + 1u;
        const unsigned w = 2u * HEIGHT - v;
        const uint32_t left_u = w * corners[0].b + v * corners[3].b;
        const uint32_t left_v = w * corners[0].c + v * corners[3].c;
        const uint32_t right_u = w * corners[1].b + v * corners[2].b;
        const uint32_t right_v = w * corners[1].c + v * corners[2].c;
        const int32_t delta_u = 2 * ((int32_t)right_u - (int32_t)left_u);
        const int32_t delta_v = 2 * ((int32_t)right_v - (int32_t)left_v);
        uint32_t u_acc = (2u * WIDTH - 1u) * left_u + right_u;
        uint32_t v_acc = (2u * WIDTH - 1u) * left_v + right_v;
        for (unsigned x = 0; x < WIDTH; x += 2u) {
            const unsigned col0 = u_acc < scale ? (u_acc >> 20) : (WIDTH - 1u);
            const unsigned row0 = v_acc < scale ? (v_acc >> 21) : (HEIGHT - 1u);
            const uint8_t p0 = original[(row0 << 3) + (col0 >> 1)];
            const uint8_t hi = (col0 & 1u) ? (p0 & 15u) : (p0 >> 4);
            u_acc += (uint32_t)delta_u;
            v_acc += (uint32_t)delta_v;

            const unsigned col1 = u_acc < scale ? (u_acc >> 20) : (WIDTH - 1u);
            const unsigned row1 = v_acc < scale ? (v_acc >> 21) : (HEIGHT - 1u);
            const uint8_t p1 = original[(row1 << 3) + (col1 >> 1)];
            const uint8_t lo = (col1 & 1u) ? (p1 & 15u) : (p1 >> 4);
            *pixels++ = (uint8_t)((hi << 4) | lo);
            u_acc += (uint32_t)delta_u;
            v_acc += (uint32_t)delta_v;
        }
    }
}

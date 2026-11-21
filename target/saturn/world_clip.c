#include "world_clip.h"

#if defined(__sh__)
#include <jo/jo.h>
#endif

enum {
    WIDTH = HC_RENDER_PATCH_WIDTH,
    HEIGHT = HC_RENDER_PATCH_HEIGHT,
    UNIT = HC_SATURN_PATCH_COORDINATE_ONE
};

static HcSaturnClipVertex clip_edge(HcSaturnClipVertex inside, HcSaturnClipVertex outside,
    int32_t near_z)
{
    /* Measure from the visible endpoint so neighbouring faces round their
       shared intersection identically even when they traverse it backwards. */
    const int64_t numerator = inside.point.z - near_z;
    const int64_t denominator = (int64_t)inside.point.z - outside.point.z;
    const int32_t fraction = (int32_t)(numerator * UNIT / denominator);
    const int32_t complement = UNIT - fraction;
    return (HcSaturnClipVertex){
        {
            (int32_t)(inside.point.x + ((int64_t)outside.point.x - inside.point.x) * numerator / denominator),
            (int32_t)(inside.point.y + ((int64_t)outside.point.y - inside.point.y) * numerator / denominator),
            near_z
        },
        {
            (uint16_t)((complement * inside.texture.b + fraction * outside.texture.b) / UNIT),
            (uint16_t)((complement * inside.texture.c + fraction * outside.texture.c) / UNIT)
        }
    };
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

void hc_saturn_world_clip_patch(const uint8_t *original,
    const HcSaturnPatchCoordinate corners[4], uint8_t *pixels)
{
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
        const uint32_t scale = 4u*WIDTH*HEIGHT*UNIT;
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
        uint8_t pair = 0;
        for (unsigned x = 0; x < WIDTH; ++x) {
            const unsigned column = source_x < WIDTH ? source_x : WIDTH - 1u;
            const unsigned row = c < scale ? c >> 21 : HEIGHT - 1u;
            const uint8_t packed = original[row*(WIDTH/2u) + column/2u];
            const uint8_t index = column & 1u ? packed & 15u : packed >> 4;
            if (x & 1u)
                *pixels++ = pair | index;
            else
                pair = (uint8_t)(index << 4);
            c += delta_c;
            span = scale - c;
            remainder += step;
            if (x + 1u < WIDTH && span) {
                while (remainder < 0) {
                    remainder += span;
                    --source_x;
                    step -= delta_c;
                }
                while (remainder >= (int32_t)span) {
                    remainder -= span;
                    ++source_x;
                    step += delta_c;
                }
            }
        }
    }
}

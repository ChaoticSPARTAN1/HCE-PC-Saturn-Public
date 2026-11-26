#include "hc/effect_blend.h"
#include <assert.h>
#include <string.h>

static unsigned int expected(unsigned int source, unsigned int dest, unsigned int alpha) {
    return ((source * alpha + dest * (255 - alpha) + 127) / 255) >> 3;
}

static void check_prepared(void) {
    enum { STRIDE = 16, HEIGHT = 8, SAMPLES = 11 * 7 };
    uint8_t rgba[6 * 4 * 4];
    uint16_t reference[STRIDE*HEIGHT], fast[STRIDE*HEIGHT], initial[STRIDE*HEIGHT];
    HcEffectSample samples[SAMPLES];
    uint32_t rows[8];
    uint16_t lookup[24 * HC_EFFECT_LOOKUP_COLORS];
    HcEffectStorage storage = {rows,8,samples,SAMPLES,lookup,24 * HC_EFFECT_LOOKUP_COLORS};
    HcEffectFrame frame = {rgba,sizeof(rgba),6,4,HC_EFFECT_ALPHA};
    HcPreparedEffect prepared = {0};
    HcEffectBlendStats slow_stats, fast_stats;
    for (unsigned int i = 0; i < sizeof(rgba); ++i)
        rgba[i] = (uint8_t)(i % 12 == 3 ? 0 : i * 131);
    for (unsigned int i = 0; i < STRIDE*HEIGHT; ++i)
        initial[i] = (uint16_t)((i % 11 ? 0x8000 : 0) | ((i*953) & 0x7fff));
    const HcEffectRect clips[] = {{0,0,STRIDE,HEIGHT}, {4,1,9,4}, {3,3,0,2}};
    const HcEffectRect destinations[] = {{2,1,11,7}, {-3,-2,11,7}, {9,5,11,7}, {40,30,11,7}};
    const HcEffectBlend modes[] = {HC_EFFECT_ALPHA, HC_EFFECT_ADD};
    for (unsigned int mode = 0; mode < sizeof(modes)/sizeof(*modes); ++mode) {
        frame.blend = modes[mode];
        assert(hc_effect_prepare(&frame,11,7,&storage,&prepared) == HC_OK);
        assert(prepared.sample_count && prepared.sample_count < SAMPLES && prepared.colors < 24);
        for (unsigned int c = 0; c < sizeof(clips)/sizeof(*clips); ++c) {
            for (unsigned int d = 0; d < sizeof(destinations)/sizeof(*destinations); ++d) {
                HcEffectRect dest = destinations[d];
                memcpy(reference,initial,sizeof(reference));
                memcpy(fast,initial,sizeof(fast));
                assert(hc_effect_blit(reference,STRIDE,HEIGHT,clips[c],dest,&frame,&slow_stats) == HC_OK);
                assert(hc_effect_blit_prepared(fast,STRIDE,HEIGHT,clips[c],dest.x,dest.y,&prepared,&fast_stats) == HC_OK);
                assert(!memcmp(reference,fast,sizeof(fast)));
                assert(slow_stats.sampled == fast_stats.sampled && slow_stats.changed == fast_stats.changed &&
                       slow_stats.non_rgb == fast_stats.non_rgb);
            }
        }
    }
    HcPreparedEffect rejected = {0};
    storage.lookup_capacity = HC_EFFECT_LOOKUP_COLORS;
    assert(hc_effect_prepare(&frame,11,7,&storage,&rejected) == HC_CAPACITY && !rejected.width);
    storage.lookup_capacity = sizeof(lookup)/sizeof(*lookup);
    storage.sample_capacity = 1;
    assert(hc_effect_prepare(&frame,11,7,&storage,&rejected) == HC_CAPACITY && !rejected.width);
}

int main(void) {
    uint8_t rgba[] = {0, 255, 0, 0};
    HcEffectFrame frame = {rgba, sizeof(rgba), 1, 1, HC_EFFECT_ALPHA};
    const HcEffectRect one = {0, 0, 1, 1};
    HcEffectBlendStats stats;
    uint16_t pixel;
    for (unsigned int d = 0; d < 32; ++d) {
        unsigned int expanded = (d << 3) | (d >> 2);
        for (unsigned int a = 0; a < 256; ++a) {
            for (unsigned int s = 0; s < 256; ++s) {
                rgba[0] = (uint8_t)s;
                rgba[3] = (uint8_t)a;
                pixel = (uint16_t)(0x8000 | d);
                assert(hc_effect_blit(&pixel,1,1,one,one,&frame,&stats) == HC_OK);
                assert((pixel & 31) == expected(s,expanded,a));
                assert((pixel & 0x03e0) == (a >> 3) << 5);
            }
        }
    }
    frame.blend = HC_EFFECT_ADD;
    rgba[3] = 255;
    for (unsigned int d = 0; d < 32; ++d) {
        for (unsigned int s = 0; s < 256; ++s) {
            unsigned int old[] = {d, (d + 13) & 31, (d + 23) & 31};
            rgba[0] = (uint8_t)s;
            rgba[1] = (uint8_t)(s + 103);
            rgba[2] = (uint8_t)(s + 211);
            pixel = (uint16_t)(0x8000 | old[0] | old[1] << 5 | old[2] << 10);
            assert(hc_effect_blit(&pixel,1,1,one,one,&frame,&stats) == HC_OK);
            for (unsigned int i = 0; i < 3; ++i) {
                unsigned int sum = rgba[i] + ((old[i] << 3) | (old[i] >> 2));
                assert(((pixel >> (5*i)) & 31) == (sum > 255 ? 31 : sum >> 3));
            }
        }
    }
    uint8_t colors[] = {255,0,0,255, 0,0,255,255};
    uint16_t target[4] = {0x83e0, 0x83e0, 0x83e0, 0x0010};
    frame = (HcEffectFrame){colors,sizeof(colors),2,1,HC_EFFECT_ADD};
    const HcEffectRect clip = {1,0,3,1}, scaled = {0,0,4,1};
    assert(hc_effect_blit(target,4,1,clip,scaled,&frame,&stats) == HC_OK);
    assert(target[0] == 0x83e0 && target[1] == 0x83ff && target[2] == 0xffe0 && target[3] == 0x0010);
    assert(stats.sampled == 3 && stats.changed == 2 && stats.non_rgb == 1);
    assert(hc_effect_blit(target,3,1,clip,scaled,&frame,&stats) == HC_INVALID_ARGUMENT);
    target[1] = target[2] = 0;
    assert(hc_effect_blit_hud(target,4,1,clip,scaled,&frame,&stats) == HC_OK);
    assert(target[0] == 0x83e0 && target[1] == 0x801f && target[2] == 0xfc00 && target[3] == 0x0010);
    assert(stats.sampled == 3 && stats.changed == 2 && stats.non_rgb == 1);
    uint16_t direct[2] = {0, 0x0010};
    const HcEffectRect two = {0,0,2,1};
    assert(hc_effect_blit_hud(direct,2,1,two,two,&frame,&stats) == HC_OK);
    assert(direct[0] == 0x801f && direct[1] == 0x0010);
    assert(stats.sampled == 2 && stats.changed == 1 && stats.non_rgb == 1);
    /* Verify hc_effect_blit_add_faded sky-aware bright pixel threshold over transparent skybox (0). */
    uint8_t sky_src[] = {248,0,0,255, 40,20,10,255, 64,0,0,255, 200,0,0,255};
    uint16_t sky_dst[4] = {0, 0, 0x0010, 0x83e0};
    HcEffectFrame sky_frame = {sky_src, sizeof(sky_src), 4, 1, HC_EFFECT_ADD};
    const HcEffectRect four = {0, 0, 4, 1};
    assert(hc_effect_blit_add_faded(sky_dst, 4, 1, four, four, &sky_frame, 255, &stats) == HC_OK);
    assert(sky_dst[0] == 0x801f && sky_dst[1] == 0 && sky_dst[2] == 0x0010 && sky_dst[3] == (0x83e0 | (200 >> 3)));
    assert(stats.sampled == 4 && stats.changed == 2 && stats.non_rgb == 2);
    /* Faded opacity bringing bright pixel below 56 stays transparent over skybox. */
    uint16_t faded_dst[4] = {0, 0, 0, 0};
    assert(hc_effect_blit_add_faded(faded_dst, 4, 1, four, four, &sky_frame, 40, &stats) == HC_OK);
    assert(faded_dst[0] == 0 && faded_dst[1] == 0 && faded_dst[2] == 0 && faded_dst[3] == 0);
    assert(stats.changed == 0 && stats.non_rgb == 4);
    check_prepared();
    return 0;
}

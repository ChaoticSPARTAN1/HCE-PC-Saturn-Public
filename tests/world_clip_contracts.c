#include "world_clip.h"

#include <assert.h>
#include <string.h>

enum { WIDTH = HC_RENDER_PATCH_WIDTH, HEIGHT = HC_RENDER_PATCH_HEIGHT,
       UNIT = HC_SATURN_PATCH_COORDINATE_ONE, BYTES = WIDTH * HEIGHT / 2 };

static void expect_point(HcSaturnClipVertex vertex, int32_t x, int32_t y, int32_t z,
    uint16_t b, uint16_t c)
{
    assert(vertex.point.x == x && vertex.point.y == y && vertex.point.z == z);
    assert(vertex.texture.b == b && vertex.texture.c == c);
}

static unsigned sample(const uint8_t *patch, unsigned x, unsigned y)
{
    uint8_t pair = patch[y * (WIDTH / 2) + x / 2];
    return x & 1u ? pair & 15u : pair >> 4;
}

static void expect_texture(const uint8_t *original, const HcSaturnClipVertex *vertices,
    unsigned count)
{
    HcSaturnPatchCoordinate corners[4];
    uint8_t clipped[BYTES];
    for (unsigned i = 0; i < 4; ++i)
        corners[i] = vertices[i < count ? i : count - 1].texture;
    hc_saturn_world_clip_patch(original, corners, clipped);

    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = 0; x < WIDTH; ++x) {
            const unsigned u = 2u * x + 1u, v = 2u * y + 1u;
            const unsigned a = 2u * WIDTH - u, b = 2u * HEIGHT - v;
            const unsigned weights[] = {a * b, u * b, u * v, a * v};
            uint64_t wb = 0, wc = 0;
            const uint64_t scale = 4u * WIDTH * HEIGHT * UNIT;
            for (unsigned i = 0; i < 4; ++i) {
                wb += weights[i] * corners[i].b;
                wc += weights[i] * corners[i].c;
            }
            const unsigned sx = wc == scale ? 0 : (unsigned)(wb * WIDTH / (scale - wc));
            const unsigned sy = (unsigned)(wc * HEIGHT / scale);
            assert(sample(clipped, x, y) == sample(original,
                sx < WIDTH ? sx : WIDTH - 1, sy < HEIGHT ? sy : HEIGHT - 1));
        }
    }
}

static void expect_quad_texture(const uint8_t *original, const HcSaturnPatchCoordinate corners[4])
{
    uint8_t clipped[BYTES];
    hc_saturn_world_clip_quad_patch(original, corners, clipped);

    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = 0; x < WIDTH; ++x) {
            const unsigned u = 2u * x + 1u, v = 2u * y + 1u;
            const unsigned a = 2u * WIDTH - u, b = 2u * HEIGHT - v;
            const unsigned weights[] = {a * b, u * b, u * v, a * v};
            uint64_t wu = 0, wv = 0;
            const uint64_t scale = 4u * WIDTH * HEIGHT * UNIT;
            for (unsigned i = 0; i < 4; ++i) {
                wu += weights[i] * corners[i].b;
                wv += weights[i] * corners[i].c;
            }
            const unsigned sx = (unsigned)(wu * WIDTH / scale);
            const unsigned sy = (unsigned)(wv * HEIGHT / scale);
            assert(sample(clipped, x, y) == sample(original,
                sx < WIDTH ? sx : WIDTH - 1, sy < HEIGHT ? sy : HEIGHT - 1));
        }
    }
}

static void expect_quad_fan_textures(const uint8_t *original, const HcSaturnClipVertex *vertices,
    unsigned count)
{
    for (unsigned first = 1; first + 1 < count; ) {
        const unsigned a = 0;
        const unsigned b = first;
        const unsigned c = first + 1;
        const unsigned d = (first + 2 < count) ? (first + 2) : c;
        const HcSaturnPatchCoordinate corners[4] = {
            vertices[a].texture, vertices[b].texture, vertices[c].texture, vertices[d].texture
        };
        expect_quad_texture(original, corners);
        first += (d != c) ? 2u : 1u;
    }
}

int main(void)
{
    HcSaturnClipPoint triangle[] = {{-12, -6, 10}, {12, -6, 14}, {0, 10, 2}};
    HcSaturnClipVertex vertices[4];
    uint8_t patch[BYTES];
    for (unsigned i = 0; i < BYTES; ++i)
        patch[i] = (uint8_t)(i * 71u + i / 3u);

    assert(hc_saturn_clip_triangle(triangle, 1, vertices) == 3);
    expect_point(vertices[2], 0, 10, 2, 0, UNIT);
    const HcSaturnPatchCoordinate identity[] = {{0, 0}, {UNIT, 0}, {0, UNIT}, {0, UNIT}};
    uint8_t identical[BYTES];
    hc_saturn_world_clip_patch(patch, identity, identical);
    assert(memcmp(patch, identical, BYTES) == 0);

    assert(hc_saturn_clip_triangle(triangle, 6, vertices) == 4);
    expect_point(vertices[0], -12, -6, 10, 0, 0);
    expect_point(vertices[1], 12, -6, 14, UNIT, 0);
    expect_point(vertices[2], 4, 4, 6, 10923, 21845);
    expect_point(vertices[3], -6, 2, 6, 0, UNIT / 2);
    expect_texture(patch, vertices, 4);

    const HcSaturnClipPoint reversed[] = {triangle[2], triangle[1], triangle[0]};
    assert(hc_saturn_clip_triangle(reversed, 6, vertices) == 4);
    expect_point(vertices[0], 4, 4, 6, 10923, 0);
    expect_point(vertices[3], -6, 2, 6, 0, UNIT / 2);
    expect_texture(patch, vertices, 4);

    assert(hc_saturn_clip_triangle(triangle, 10, vertices) == 3);
    expect_point(vertices[0], -12, -6, 10, 0, 0);
    expect_point(vertices[2], 8, -1, 10, 21846, 10922);
    expect_texture(patch, vertices, 3);
    assert(hc_saturn_clip_triangle(triangle, 12, vertices) == 3);
    expect_texture(patch, vertices, 3);
    assert(hc_saturn_clip_triangle(triangle, 14, vertices) == 0);
    assert(hc_saturn_clip_triangle(triangle, 15, vertices) == 0);
    assert(hc_saturn_clip_triangle(triangle, 0, vertices) == 0);

    const HcSaturnClipPoint extreme[] = {{INT32_MIN, INT32_MAX, INT32_MAX},
        {INT32_MAX, INT32_MIN, INT32_MIN}, {0, 0, INT32_MAX}};
    assert(hc_saturn_clip_triangle(extreme, 1, vertices) == 4);
    assert(vertices[1].point.z == 1 && vertices[1].point.x == -2 && vertices[1].point.y == 1);
    expect_texture(patch, vertices, 4);

    /* Quad clipping and bilinear quad patch resampling contracts. */
    const HcSaturnPatchCoordinate quad_identity[] = {
        {0, 0}, {UNIT, 0}, {UNIT, UNIT}, {0, UNIT}
    };
    hc_saturn_world_clip_quad_patch(patch, quad_identity, identical);
    assert(memcmp(patch, identical, BYTES) == 0);

    const HcSaturnClipPoint quad[4] = {
        {-16, -8, 12}, {16, -8, 16}, {16, 8, 8}, {-16, 8, 4}
    };
    HcSaturnClipVertex qverts[8];
    /* All 4 corners in front of near_z -> 4 corners unchanged. */
    assert(hc_saturn_clip_quad(quad, 2, qverts) == 4);
    expect_point(qverts[0], -16, -8, 12, 0, 0);
    expect_point(qverts[1], 16, -8, 16, UNIT, 0);
    expect_point(qverts[2], 16, 8, 8, UNIT, UNIT);
    expect_point(qverts[3], -16, 8, 4, 0, UNIT);
    expect_quad_fan_textures(patch, qverts, 4);

    /* 1 corner (BL, z=4) behind near_z=6 -> pentagon (5 vertices). */
    assert(hc_saturn_clip_quad(quad, 6, qverts) == 5);
    expect_point(qverts[0], -16, -8, 12, 0, 0);
    expect_point(qverts[1], 16, -8, 16, UNIT, 0);
    expect_point(qverts[2], 16, 8, 8, UNIT, UNIT);
    expect_point(qverts[3], 0, 8, 6, UNIT / 2, UNIT);
    expect_point(qverts[4], -16, 4, 6, 0, (UNIT * 3) / 4);
    expect_quad_fan_textures(patch, qverts, 5);

    /* 2 corners (BR z=8, BL z=4) behind near_z=10 -> clipped quad (4 vertices). */
    assert(hc_saturn_clip_quad(quad, 10, qverts) == 4);
    expect_point(qverts[0], -16, -8, 12, 0, 0);
    expect_point(qverts[1], 16, -8, 16, UNIT, 0);
    expect_point(qverts[2], 16, 4, 10, UNIT, (UNIT * 3) / 4);
    expect_point(qverts[3], -16, -4, 10, 0, UNIT / 4);
    expect_quad_fan_textures(patch, qverts, 4);

    /* 3 corners behind near_z=14 -> clipped triangle (3 vertices). */
    assert(hc_saturn_clip_quad(quad, 14, qverts) == 3);
    expect_point(qverts[0], 0, -8, 14, UNIT / 2, 0);
    expect_point(qverts[1], 16, -8, 16, UNIT, 0);
    expect_point(qverts[2], 16, -4, 14, UNIT, UNIT / 4);
    expect_quad_fan_textures(patch, qverts, 3);

    /* All behind or non-positive near_z -> rejected (0 vertices). */
    assert(hc_saturn_clip_quad(quad, 16, qverts) == 0);
    assert(hc_saturn_clip_quad(quad, 20, qverts) == 0);
    assert(hc_saturn_clip_quad(quad, 0, qverts) == 0);

    /* Extreme 32-bit quad coordinates -> no overflow. */
    const HcSaturnClipPoint quad_extreme[4] = {
        {INT32_MIN, INT32_MAX, INT32_MAX},
        {INT32_MAX, INT32_MAX, INT32_MAX},
        {INT32_MAX, INT32_MIN, INT32_MIN},
        {0, 0, INT32_MAX}
    };
    assert(hc_saturn_clip_quad(quad_extreme, 1, qverts) == 5);
    assert(qverts[2].point.z == 1 && qverts[3].point.z == 1);
    expect_quad_fan_textures(patch, qverts, 5);

    return 0;
}

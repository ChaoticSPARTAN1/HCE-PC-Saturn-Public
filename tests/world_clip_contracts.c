#include "world_clip.h"
#include "surface_light.h"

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

#ifdef HC_NEAR32
/* Evaluate each shared node from scratch, independent of the incremental
   span stepping, packed byte offsets and fetch paths in the renderer. */
static unsigned reference_node(unsigned x, unsigned y, const HcSaturnPatchCoordinate c[4],
                               const uint8_t depth[4], unsigned axis)
{
    const unsigned weights[4]={(4-x)*(4-y), x*(4-y), x*y, (4-x)*y};
    unsigned numerator=0,denominator=0;
    for (unsigned j=0;j<4;++j) {
        const unsigned weight=weights[j]*depth[j];
        numerator+=weight*(axis ? c[j].c : c[j].b);
        denominator+=weight;
    }
    const unsigned q=numerator*2048u/denominator;
    return q>=262144u ? 262143u : q;
}

static void check_projection(void)
{
    uint8_t source[2048],guarded[1026];
    for (unsigned i=0;i<sizeof(source);++i) source[i]=(uint8_t)(11u*i+(i>>6));
    uint32_t seed=212u;
    for (unsigned n=0;n<160;++n) {
        uint8_t depth[4];
        HcSaturnPatchCoordinate c[4];
        for (unsigned j=0;j<4;++j) {
            seed=seed*1664525u+1013904223u;
            c[j].b=n<2 ? n*128u : ((seed>>8)%129);
            c[j].c=n<4 ? (n&1u)*128u : ((seed>>16)%129);
            depth[j]=n<8 ? (j==0 ? 1 : 255) : 1+seed%255u;
        }
        if (n%7u==0u) { c[3]=c[2]; depth[3]=depth[2]; }
        if ((n%5u)==0u) {
            for (unsigned j=0;j<4;++j) depth[j]=(n%10u) ? 255 : 1;
        }
        for (unsigned side=32;side<=64;side*=2)
        for (unsigned shape=16;shape<=64;shape*=2) {
            if (side==32 && shape!=32) continue;
            const unsigned width=shape==64 ? 64 : 32, height=shape==16 ? 64 : 32;
            const unsigned dxs=width/4, dys=height/4, limit=1+width*height/2;
            guarded[0]=0x5a; guarded[limit]=0xa5;
            hc_saturn_world_clip_projective(source,c,guarded+1,side,depth,shape);
            assert(guarded[0]==0x5a && guarded[limit]==0xa5);
            for (unsigned y=0;y<height;++y) for (unsigned x=0;x<width;++x) {
                unsigned s=(x%dxs)*2+1,t=(y%dys)*2+1;
                unsigned index=0;
                for (unsigned axis=0;axis<2;++axis) {
                    unsigned sum=0;
                    for (unsigned j=0;j<4;++j) {
                        unsigned dx=j&1u,dy=j>>1;
                        sum+=(dx?s:2*dxs-s)*(dy?t:2*dys-t)*(reference_node(x/dxs+dx,y/dys+dy,c,depth,axis)>>(shape!=32));
                    }
                    const unsigned texel=sum/(67108864u/side);
                    assert(texel<side);
                    index+=axis ? side*texel : texel;
                }
                unsigned want=source[index/2]>>((index&1)?0:4);
                unsigned got=guarded[1+y*(width/2)+x/2]>>((x&1)?0:4);
                assert((got&15u)==(want&15u));
            }
        }
    }
}

static void check_near_coordinates(void)
{
    uint8_t src[2048], result[512], guarded[1026];
    for (unsigned i=0;i<2048;++i) src[i]=(uint8_t)((i*137u)^(i>>3));
    uint32_t seed=112;
    for (unsigned n=0;n<1024;++n) {
        /* Dense, empty, isolated and alternating rows all use the same
           independent per-pixel reference, including reversed V spans. */
        if (n>=512u) for (unsigned j=0;j<512;++j) {
            unsigned row=j>>4;
            unsigned mask=(n>>1)%4u==0 ? 0u : (n>>1)%4u==1 ? 0x55555555u :
                          (n>>1)%4u==2 ? 1u<<((n>>3)&31u) : 0xf000001fu;
            src[j]=((mask>>row)&1u) ? (uint8_t)(j*137u^(j>>3)) : 0;
        }
        const unsigned quad=n&1;
        HcSaturnPatchCoordinate c[4];
        for (unsigned j=0;j<4;++j) {
            seed=1664525u*seed+1013904223u;
            unsigned u=(seed>>16)%129u;
            seed=1664525u*seed+1013904223u;
            unsigned v=(seed>>16)%(quad?129u:129u-u);
            /* Exact endpoints and a collapsed apex exercise both clamp paths. */
            if (n==1u || n==5u) u=128u;
            if (n==0u || n==3u || n==5u) v=128u;
            if (n==0u) u=0;
            /* All points on b+c=1, including a repeated apex. Then
               move one endpoint inward by the smallest packed step. */
            if (n==2u || n==4u || n==6u || n==8u) {
                u=n==6u ? 128u : (j==0u ? 1u : j==1u ? 128u : 0u);
                v=128u-u;
                if (j==0u && n==4u) --u;
                if (n==8u) { u=0u; v=j==0u ? 127u : 128u; }
            }
            c[j]=(HcSaturnPatchCoordinate){(uint16_t)u,(uint16_t)v};
        }
        PackedPatchCoord packed[4];
        unsigned s=0,t=0;
        for (unsigned j=0;j<4;++j) {
            packed[j]=(PackedPatchCoord){c[j].b,c[j].c};
            s+=c[j].b;
            t+=c[j].c;
        }
        HcLightGeometry plane={{{0,0,256},{512,0,256},{quad ? 512 : 0,512,256},{0,512,256}}};
        int16_t center[3];
        assert(hc_crop_center(&plane,packed,quad,center));
        assert(center[0]==(int)(quad ? (s+1)&~1u : s));
        assert(center[1]==(int)(quad ? (t+1)&~1u : t));
        assert(center[2]==256);
        plane.vertex[0][0]=INT16_MIN;
        assert(!hc_crop_center(&plane,packed,quad,center));
        if (!quad) for (unsigned hint=16;hint<=64;hint*=4) {
            unsigned width=hint==64 ? 64 : 32, height=2048/width;
            guarded[0]=0x5a; guarded[1025]=0xa5;
            hc_saturn_world_clip_long_triangle(src,c,guarded+1,hint);
            assert(guarded[0]==0x5a && guarded[1025]==0xa5);
            for (unsigned y=0;y<height;++y) for (unsigned x=0;x<width;++x) {
                unsigned u=2*x+1,v=2*y+1,r=2*width-u,d=2*height-v;
                const unsigned w[]={r*d,u*d,u*v,r*v};
                unsigned b=0,t=0;
                for (unsigned j=0;j<4;++j) { b+=w[j]*c[j].b; t+=w[j]*c[j].c; }
                unsigned denom=1048576u-t;
                unsigned sx=denom ? 64*b/denom : 0, sy=64*t/1048576u;
                if (sx>=64) sx=63;
                if (sy>=64) sy=63;
                unsigned got=guarded[1+y*width/2+x/2]>>((x&1)?0:4);
                unsigned want=src[sy*32+sx/2]>>((sx&1)?0:4);
                assert((got&15)==(want&15));
            }
        }
        for (unsigned side=32;side<=64;side*=2) {
            if (side==64) hc_saturn_world_clip_close64(src,c,result,quad);
            else hc_saturn_world_clip_near32(src,c,result,quad);
            for (unsigned y=0;y<32;++y) for (unsigned x=0;x<32;++x) {
                const unsigned u=2*x+1, v=2*y+1;
                const unsigned w[]={ (64-u)*(64-v), u*(64-v), u*v, (64-u)*v };
                unsigned b=0,t=0;
                for (unsigned j=0;j<4;++j) { b+=w[j]*c[j].b; t+=w[j]*c[j].c; }
                unsigned den=quad ? 524288u : 524288u-t;
                unsigned sx=den ? side*b/den : 0, sy=side*t/524288u;
                if (sx>=side) sx=side-1;
                if (sy>=side) sy=side-1;
                unsigned actual=result[y*16+x/2]>>((x&1)?0:4);
                unsigned expected=src[sy*(side/2)+sx/2]>>((sx&1)?0:4);
                assert((actual&15)==(expected&15));
            }
        }
    }
}
#endif

int main(void)
{
    /* Light selection is independent of admission order. A stronger
       attachment behind a wall must not hide a weaker one in front. */
    {
        const HcSurfaceLamp a = {{0,0,-128},{245,232,175},1};
        const HcSurfaceLamp b = {{0,0,64},{21,255,15},2};
        const HcSurfaceLamp c = {{0,0,96},{248,86,236},4};
        const HcSurfaceLamp first[] = {a,b,c}, reverse[] = {c,b,a};
        const int8_t normal[] = {0,0,127};
        unsigned x[3], y[3];
        assert(!hc_surface_energy(first,0,normal,x) && !(x[0]|x[1]|x[2]));
        assert(!hc_surface_energy(first,1,normal,x));
        assert(hc_surface_energy(first,2,normal,x)==2);
        for (unsigned i=0;i<3;i++) assert(x[i]==127*64*b.rgb[i]);
        assert(hc_surface_energy(first,3,normal,x)==6);
        assert(hc_surface_energy(reverse,3,normal,y)==6);
        for (unsigned i=0;i<3;i++) {
            assert(x[i]==127*(64*b.rgb[i]+96*c.rgb[i]));
            assert(x[i]==y[i]);
        }
    }
    /* A missed short pulse gets one shared sample, then follows source
       time. A moving attachment and an old event must never reappear. */
    assert(hc_light_gain(0, 0, false, 7) == 256);
    assert(hc_light_gain(1, 0, false, 7) == 0);
    assert(hc_light_gain(6, 0, true, 7) == 256);
    assert(hc_light_gain(7, 0, true, 7) == 0);
    assert(hc_light_gain(6, 3, true, 7) == 256);
    assert(hc_light_gain(6, 3, false, 7) == 0);
    assert(hc_light_gain(2, 5, false, 7) == 153);
    assert(hc_light_gain(5, 5, false, 7) == 0);
    assert(hc_light_gain(7, 5, true, 7) == 0);
    assert(hc_light_gain(15, 30, true, 7) == 128);
    assert(hc_light_gain(UINT32_MAX, 45, false, 7) == 0);
#ifdef HC_NEAR32
    check_near_coordinates();
    check_projection();
#endif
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

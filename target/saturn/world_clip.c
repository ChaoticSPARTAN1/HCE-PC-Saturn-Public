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
#if defined(__GNUC__)
#define HC_RESAMPLE_INLINE static inline __attribute__((always_inline))
#else
#define HC_RESAMPLE_INLINE static inline
#endif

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

HC_RESAMPLE_INLINE void sample_patch(const uint8_t *original,
    const HcSaturnPatchCoordinate corners[4], uint8_t *pixels,
    unsigned pw, unsigned ph, unsigned unit, unsigned source_width, unsigned source_height, unsigned sy)
{
    const uint32_t scale = 4u*pw*ph*unit;
    for (unsigned y = 0; y < ph; ++y) {
        const unsigned v = 2u*y + 1u;
        const unsigned w = 2u*ph - v;
        const uint32_t left_b = w*corners[0].b + v*corners[3].b;
        const uint32_t left_c = w*corners[0].c + v*corners[3].c;
        const uint32_t right_b = w*corners[1].b + v*corners[2].b;
        const uint32_t right_c = w*corners[1].c + v*corners[2].c;
        const int32_t delta_b = 2*((int32_t)right_b - (int32_t)left_b);
        const int32_t delta_c = 2*((int32_t)right_c - (int32_t)left_c);
        uint32_t b = (2u*pw - 1u)*left_b + right_b;
        uint32_t c = (2u*pw - 1u)*left_c + right_c;
        uint32_t span = scale - c;
        uint32_t horizontal = b * source_width;
        unsigned source_x = 0;
        if (span) {
#if defined(__sh__)
            source_x = (unsigned)jo_int_div((int)horizontal, (int)span);
#else
            source_x = horizontal/span;
#endif
        }
        int32_t remainder = (int32_t)(horizontal - source_x*span);
        int32_t step = delta_b*source_width + (int32_t)source_x*delta_c;
        for (unsigned x = 0; x < pw; x += 2u) {
            const unsigned col0 = source_x < source_width ? source_x : source_width - 1u;
            const unsigned row0 = c < scale ? c >> sy : source_height - 1u;
            const uint8_t p0 = original[(row0 * (source_width/2)) + (col0 >> 1)];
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

            const unsigned col1 = source_x < source_width ? source_x : source_width - 1u;
            const unsigned row1 = c < scale ? c >> sy : source_height - 1u;
            const uint8_t p1 = original[(row1 * (source_width/2)) + (col1 >> 1)];
            const uint8_t lo = (col1 & 1u) ? (p1 & 15u) : (p1 >> 4);
            *pixels++ = (uint8_t)((hi << 4) | lo);
            if (x + 2u < pw) {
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



HC_RESAMPLE_INLINE void sample_quad_patch(const uint8_t *original,
    const HcSaturnPatchCoordinate corners[4], uint8_t *pixels,
    unsigned pw, unsigned ph, unsigned unit, unsigned source_width, unsigned source_height, unsigned sx, unsigned sy)
{
    const uint32_t scale = 4u * pw * ph * unit;
    for (unsigned y = 0; y < ph; ++y) {
        const unsigned v = 2u * y + 1u;
        const unsigned w = 2u * ph - v;
        const uint32_t left_u = w * corners[0].b + v * corners[3].b;
        const uint32_t left_v = w * corners[0].c + v * corners[3].c;
        const uint32_t right_u = w * corners[1].b + v * corners[2].b;
        const uint32_t right_v = w * corners[1].c + v * corners[2].c;
        const int32_t delta_u = 2 * ((int32_t)right_u - (int32_t)left_u);
        const int32_t delta_v = 2 * ((int32_t)right_v - (int32_t)left_v);
        uint32_t u_acc = (2u * pw - 1u) * left_u + right_u;
        uint32_t v_acc = (2u * pw - 1u) * left_v + right_v;
        for (unsigned x = 0; x < pw; x += 2u) {
            const unsigned col0 = u_acc < scale ? (u_acc >> sx) : (source_width - 1u);
            const unsigned row0 = v_acc < scale ? (v_acc >> sy) : (source_height - 1u);
            const uint8_t p0 = original[(row0 * (source_width/2)) + (col0 >> 1)];
            const uint8_t hi = (col0 & 1u) ? (p0 & 15u) : (p0 >> 4);
            u_acc += (uint32_t)delta_u;
            v_acc += (uint32_t)delta_v;

            const unsigned col1 = u_acc < scale ? (u_acc >> sx) : (source_width - 1u);
            const unsigned row1 = v_acc < scale ? (v_acc >> sy) : (source_height - 1u);
            const uint8_t p1 = original[(row1 * (source_width/2)) + (col1 >> 1)];
            const uint8_t lo = (col1 & 1u) ? (p1 & 15u) : (p1 >> 4);
            *pixels++ = (uint8_t)((hi << 4) | lo);
            u_acc += (uint32_t)delta_u;
            v_acc += (uint32_t)delta_v;
        }
    }
}

_Static_assert(WIDTH==16 && HEIGHT==8 && UNIT==32768, "Clip grid");
void hc_saturn_world_clip_patch(const uint8_t *src, const HcSaturnPatchCoordinate c[4], uint8_t *out)
{
    sample_patch(src,c,out,16,8,32768,16,8,21);
}
void hc_saturn_world_clip_quad_patch(const uint8_t *src, const HcSaturnPatchCoordinate c[4], uint8_t *out)
{
    sample_quad_patch(src,c,out,16,8,32768,16,8,20,21);
}

#ifdef HC_NEAR32
/* Evaluate perspective at the shared boundaries of a four by four block grid.
   Each node is a weighted average of the clipped corners in Q7.11.
   The largest numerator is 16 * 255 * 128 * 2048, below INT32_MAX. */
static inline unsigned node_coord(unsigned sum, unsigned weight)
{
#if defined(__sh__)
    unsigned q=(unsigned)jo_int_div((int32_t)(sum<<11),(int32_t)weight);
#else
    unsigned q=(sum<<11)/weight;
#endif
    return q<262144u ? q : 262143u;
}

HC_RESAMPLE_INLINE void project_grid(const uint8_t *src, unsigned u[5][5], unsigned v[5][5],
                                    uint8_t *out, unsigned side, unsigned width)
{
    /* A double-length axis doubles the interpolation denominator.
       Halve the node scale once so the pixel loop retains Q26 offsets.
       16 selects tall, 64 selects wide and 32 keeps the square footprint. */
    const unsigned sx=width==64 ? 32u : 16u, sy=width==16 ? 32u : 16u;
    /* Carry U three bits higher so the inner loop can use a 24-bit
       shift on SH-2. The packed row offset needs a 16-bit shift with
       V raised by one bit. The extra precision is only a change of
       units after rounding, and every weighted coordinate fits in Q29. */
    const unsigned reduce=width!=32;
    for (unsigned y=0;y<5;++y) for (unsigned x=0;x<5;++x) {
        u[y][x]=(u[y][x]>>reduce)<<3;
        v[y][x]=(v[y][x]>>reduce)<<(side==64);
    }
    for (unsigned y=0;y<4;++y) for (unsigned t=1;t<sy;t+=2) {
        unsigned lu=(sy-t)*u[y][0]+t*u[y+1][0];
        unsigned lv=(sy-t)*v[y][0]+t*v[y+1][0];
        for (unsigned x=1;x<=4;++x) {
            unsigned ru=(sy-t)*u[y][x]+t*u[y+1][x];
            unsigned rv=(sy-t)*v[y][x]+t*v[y+1][x];
            unsigned h=(sx-1)*lu+ru,k=(sx-1)*lv+rv;
            const unsigned dh=2*(ru-lu),dk=2*(rv-lv);
            for (unsigned n=0;n<sx/4;++n) {
                unsigned hi,lo;
                if (side==64) {
                    unsigned p=src[((k>>16)&2016u)+(h>>24)];
                    hi=(h&8388608u) ? p<<4 : p&240u;
                    h+=dh;k+=dk;
                    unsigned q=src[((k>>16)&2016u)+(h>>24)];
                    lo=(h&8388608u) ? q&15u : q>>4;
                } else {
                    hi=src[((k>>16)&992u)+(h>>24)]<<4;
                    h+=dh;k+=dk;
                    lo=src[((k>>16)&992u)+(h>>24)];
                }
                *out++=(uint8_t)(hi|lo);
                h+=dh;k+=dk;
            }
            lu=ru;lv=rv;
        }
    }
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O2"),noinline))
#endif
void hc_saturn_world_clip_projective(const uint8_t *src, const HcSaturnPatchCoordinate c[4],
                                      uint8_t *out, unsigned side, const uint8_t depth[4], unsigned width)
{
    unsigned u[5][5],v[5][5];
    const int flat=depth[0]==depth[1] && depth[0]==depth[2] && depth[0]==depth[3];
    for (unsigned y=0;y<=4;++y) for (unsigned x=0;x<=4;++x) {
        if (!((x|y)&3u)) {
            const unsigned j=y ? (3u-x/4u) : x/4u;
            u[y][x]=c[j].b==128 ? 262143u : (unsigned)c[j].b<<11;
            v[y][x]=c[j].c==128 ? 262143u : (unsigned)c[j].c<<11;
            continue;
        }
        if (flat) {
            /* The common depth cancels and the four weights sum to 16. */
            unsigned a=(4-x)*(4-y), b=x*(4-y), d=(4-x)*y, e=x*y;
            unsigned s=(a*c[0].b+b*c[1].b+e*c[2].b+d*c[3].b)<<7;
            unsigned t=(a*c[0].c+b*c[1].c+e*c[2].c+d*c[3].c)<<7;
            u[y][x]=s<262144u ? s : 262143u;
            v[y][x]=t<262144u ? t : 262143u;
            continue;
        }
        const unsigned a=(4-x)*(4-y)*depth[0], b=x*(4-y)*depth[1];
        const unsigned d=(4-x)*y*depth[3], e=x*y*depth[2];
        const unsigned w=a+b+d+e;
        u[y][x]=node_coord(a*c[0].b+b*c[1].b+e*c[2].b+d*c[3].b,w);
        v[y][x]=node_coord(a*c[0].c+b*c[1].c+e*c[2].c+d*c[3].c,w);
    }
    if (side==32) {
        uint8_t local[1024];
        for (unsigned j=0;j<512;++j) {
            unsigned p=src[j];
            local[2*j]=p>>4;
            local[2*j+1]=p&15u;
        }
        project_grid(local,u,v,out,32,32);
    } else project_grid(src,u,v,out,64,width);
}

/* A texel center has four positive weights. In a normalized triangle
   c can reach the apex or b+c can reach the right edge only when all
   four corners lie there. Use the generic sampler for those rare cases. */
HC_RESAMPLE_INLINE void sample_near_triangle(const uint8_t *src,
    const HcSaturnPatchCoordinate c[4], uint8_t *out, unsigned side, unsigned shift)
{
    unsigned sum=0;
    for (unsigned j=0;j<4;++j) sum+=c[j].b+c[j].c;
    if (sum==4u*128u) {
        sample_patch(src,c,out,32,32,128,side,side,shift);
        return;
    }
    /* Prefix counts let us prove an entire output row is index zero.
       Inspect the actual packed pixels, independent of material or palette. */
    uint8_t counts[33];
    uint32_t local[128];
    if (side==32) {
        /* The bank aligns each 16-byte row. Batch its reads and gather
           from this local copy instead of hitting cartridge RAM per texel. */
        counts[0]=0;
#if defined(__sh__)
        src=__builtin_assume_aligned(src,4);
#endif
        for (unsigned j=0;j<32;++j) {
            uint32_t *p=local+4*j;
            __builtin_memcpy(p,src+16*j,16);
            counts[j+1]=(uint8_t)(counts[j]+((p[0]|p[1]|p[2]|p[3])!=0));
        }
        src=(const uint8_t *)local;
    }
    for (unsigned y=1;y<64;y+=2u) {
        unsigned a=64u-y;
        unsigned lb=a*c[0].b+y*c[3].b, rb=a*c[1].b+y*c[2].b;
        unsigned lc=a*c[0].c+y*c[3].c, rc=a*c[1].c+y*c[2].c;
        int h=(int)((63u*lb+rb)*side);
        int v=(int)(63u*lc+rc);
        int dv=2*((int)rc-(int)lc);
        if (side==32) {
            /* The V interpolation is linear along a row. Check the first
               and last pixel centers, inclusive, in either winding. */
            unsigned u0=(unsigned)v>>14, u1=(lc+63u*rc)>>14;
            unsigned first=u0<u1 ? u0 : u1, last=u0<u1 ? u1 : u0;
            if (counts[first]==counts[last+1]) {
                for (unsigned i=0;i<16;++i) *out++=0;
                continue;
            }
        }
        int span=524288-v;
#if defined(__sh__)
        int column=jo_int_div(h,span);
#else
        int column=h/span;
#endif
        int rem=h-column*span;
        int step=2*((int)rb-(int)lb)*(int)side+column*dv;
        unsigned pixel=0;
        for (unsigned x=0;;++x) {
            unsigned pair=src[((unsigned)v>>shift)*(side/2u)+((unsigned)column>>1)];
            unsigned nibble=column&1 ? pair&15u : pair>>4;
            if (x&1) *out++=(uint8_t)(pixel|nibble);
            else pixel=nibble<<4;
            if (x==31) break;
            span-=dv;
            v+=dv;
            rem+=step;
            if (rem<0) {
                do { rem+=span; --column; step-=dv; } while (rem<0);
            } else {
                while (rem>=span) { rem-=span; ++column; step+=dv; }
            }
        }
    }
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O2"),noinline))
#endif
void hc_saturn_world_clip_long_triangle(const uint8_t *src, const HcSaturnPatchCoordinate c[4],
                                       uint8_t *out, unsigned hint)
{
    /* Both shapes have 2048 texels. Row scaling is therefore the same
       for either orientation, even when the apex is duplicated. */
    sample_patch(src,c,out,hint==64 ? 64u : 32u,hint==64 ? 32u : 64u,128,64,64,14);
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O2"),noinline))
#endif
void hc_saturn_world_clip_close64(const uint8_t *src, const HcSaturnPatchCoordinate c[4],
                                  uint8_t *out, unsigned quad)
{
    if (!quad) {
        sample_near_triangle(src,c,out,64,13);
        return;
    }
    const unsigned bias_u=(c[0].b & c[1].b & c[2].b & c[3].b)>>7;
    const unsigned bias_v=(c[0].c & c[1].c & c[2].c & c[3].c)>>7;
    for (unsigned y=1;y<64;y+=2u) {
        unsigned a=64u-y;
        unsigned lu=a*c[0].b+y*c[3].b, ru=a*c[1].b+y*c[2].b;
        unsigned lv=a*c[0].c+y*c[3].c, rv=a*c[1].c+y*c[2].c;
        unsigned u=63u*lu+ru-bias_u, v=63u*lv+rv-bias_v;
        unsigned du=2u*(ru-lu), dv=2u*(rv-lv);
        for (unsigned x=0;x<16;++x) {
            unsigned p=src[((v>>8)&2016u)+(u>>14)];
            unsigned hi=(u&8192u) ? p<<4 : p&240u;
            u+=du; v+=dv;
            unsigned q=src[((v>>8)&2016u)+(u>>14)];
            unsigned lo=(u&8192u) ? q&15u : q>>4;
            *out++=(uint8_t)(hi|lo);
            u+=du; v+=dv;
        }
    }
}

/* Use the renderer's packed Q7 coordinates directly. The 32-wide triangle
   numerator stays below 2^25, including vertices close to the apex. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O2"),noinline))
#endif
void hc_saturn_world_clip_near32(const uint8_t *src, const HcSaturnPatchCoordinate c[4],
                                 uint8_t *out, unsigned quad)
{
    if (!quad) {
        sample_near_triangle(src,c,out,32,14);
        return;
    }
    /* Unpack once in sequential order. All subsequent gathers use local
       bytes and are independent of expansion RAM bus latency. */
    uint8_t local[32*32];
    for (unsigned j=0;j<sizeof(local)/2u;++j) {
        const unsigned pair=src[j];
        local[j*2]=pair>>4;
        local[j*2+1]=pair&15u;
    }
    /* All four weights are strictly positive at texel centers. Only a
       constant right or bottom edge can reach UNIT. Bias that axis by
       one subtexel before shifting so neither inner gather needs a clamp. */
    const unsigned bias_u=(c[0].b & c[1].b & c[2].b & c[3].b)>>7;
    const unsigned bias_v=(c[0].c & c[1].c & c[2].c & c[3].c)>>7;
    for (unsigned y=1;y<64;y+=2u) {
        unsigned a=64u-y;
        unsigned lu=a*c[0].b+y*c[3].b, ru=a*c[1].b+y*c[2].b;
        unsigned lv=a*c[0].c+y*c[3].c, rv=a*c[1].c+y*c[2].c;
        unsigned u=63u*lu+ru-bias_u, v=63u*lv+rv-bias_v;
        unsigned du=2u*(ru-lu), dv=2u*(rv-lv);
        for (unsigned x=0;x<16;++x) {
            unsigned hi=local[((v>>9)&992u)+(u>>14)];
            u+=du; v+=dv;
            unsigned lo=local[((v>>9)&992u)+(u>>14)];
            u+=du; v+=dv;
            *out++=(uint8_t)((hi<<4)|lo);
        }
    }
}
#endif

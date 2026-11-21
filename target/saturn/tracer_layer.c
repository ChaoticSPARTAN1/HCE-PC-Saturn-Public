#include <jo/jo.h>
#include "tracer_layer.h"
#include "scene_transaction.h"
#include "tracer_source.h"

enum { ONE = 65536, SUBPIXEL = 4, PAINT_LIMIT = HC_ACTORS };
typedef struct { int32_t x,y,z,u,v,alpha; } Corner;
typedef struct { int32_t x,y,u,v,alpha,reciprocal; } Pixel;
typedef struct { Pixel points[5]; const uint8_t *texture; unsigned count, view; } Strip;
static Strip strips[HC_VIEWS][PAINT_LIMIT];
static unsigned pixels[HC_VIEWS];

static int minimum(int a, int b) { return a < b ? a : b; }
static int maximum(int a, int b) { return a > b ? a : b; }

static int32_t lerp(int32_t a, int32_t b, int64_t factor)
{
    return (int32_t)(a + ((int64_t)b - a)*factor/ONE);
}

static Corner intersection(Corner a, Corner b, int32_t near)
{
    const int64_t factor = ((int64_t)near-a.z)*ONE/((int64_t)b.z-a.z);
    return (Corner){lerp(a.x,b.x,factor),lerp(a.y,b.y,factor),near,
                    lerp(a.u,b.u,factor),lerp(a.v,b.v,factor),lerp(a.alpha,b.alpha,factor)};
}

static int eye_inside_width(const int32_t a[3], const int32_t b[3])
{
    int32_t origin[3], direction[3];
    int64_t dot = 0, length = 0;
    for (unsigned axis = 0; axis < 3; ++axis) {
        origin[axis] = a[axis]/256;
        direction[axis] = b[axis]/256-origin[axis];
        dot += (int64_t)origin[axis]*direction[axis];
        length += (int64_t)direction[axis]*direction[axis];
    }
    if (!length) return 1;
    int64_t closest = -dot*ONE/length;
    int64_t distance = 0;
    for (unsigned axis = 0; axis < 3; ++axis) {
        int64_t offset = origin[axis] + (int64_t)direction[axis]*closest/ONE;
        distance += offset*offset;
    }
    const int64_t width = TRACER_HALF_WIDTH_NATIVE/256;
    return distance <= width*width;
}

static int view_point(const jo_fixed matrix[12], HcCollisionPoint p, int32_t result[3])
{
    const int64_t source[] = {(int64_t)p.x*16,-(int64_t)p.z*16,(int64_t)p.y*16};
    for (unsigned axis = 0; axis < 3; ++axis) {
        int64_t sum = 0;
        for (unsigned i = 0; i < 3; ++i) sum += source[i]*matrix[3*i+axis];
        sum = sum/ONE + matrix[9+axis];
        if (sum < INT32_MIN/2 || sum > INT32_MAX/2) return 0;
        result[axis] = (int32_t)sum;
    }
    return 1;
}

static int offset_vector(const int32_t a[3], const int32_t b[3], int32_t normal[3])
{
    int64_t cross[3];
    int64_t scale = 0;
    for (unsigned i = 0; i < 3; ++i) {
        unsigned j = (i+1)%3, k = (i+2)%3;
        cross[i] = (int64_t)a[j]*b[k] - (int64_t)a[k]*b[j];
        int64_t magnitude = cross[i] < 0 ? -cross[i] : cross[i];
        if (magnitude > scale) scale = magnitude;
    }
    if (!scale) return 0;
    while (scale > 16383) {
        scale >>= 1;
        for (unsigned i = 0; i < 3; ++i) cross[i] /= 2;
    }
    unsigned length = jo_sqrt((unsigned)(cross[0]*cross[0]+cross[1]*cross[1]+cross[2]*cross[2]));
    if (!length) return 0;
    for (unsigned i = 0; i < 3; ++i) normal[i] = (int32_t)(cross[i]*TRACER_HALF_WIDTH_NATIVE/length);
    return 1;
}

static int project(Strip *strip, const int32_t a[3], const int32_t b[3],
                   const int32_t normal[3], unsigned tail_alpha, uint16_t *depth)
{
    const jo_vdp1_window *w = &__jo_vdp1_windows[strip->view];
    const int32_t near = __jo_vdp1_near_z + 1;
    Corner input[] = {
        {a[0]-normal[0],a[1]-normal[1],a[2]-normal[2],ONE,0,(int32_t)tail_alpha},
        {a[0]+normal[0],a[1]+normal[1],a[2]+normal[2],ONE,ONE,(int32_t)tail_alpha},
        {b[0]+normal[0],b[1]+normal[1],b[2]+normal[2],0,ONE,TRACER_ALPHA},
        {b[0]-normal[0],b[1]-normal[1],b[2]-normal[2],0,0,TRACER_ALPHA}
    };
    Corner clipped[5];
    unsigned count = 0;
    Corner previous = input[3];
    for (unsigned i = 0; i < 4; ++i) {
        Corner p = input[i];
        if ((p.z >= near) != (previous.z >= near)) clipped[count++] = intersection(previous,p,near);
        if (p.z >= near) clipped[count++] = p;
        previous = p;
    }
    if (count < 3) return 0;
    int64_t z = 0;
    const int64_t focal = (int64_t)__jo_vdp1_projection_distance*SUBPIXEL;
    for (unsigned i = 0; i < count; ++i) {
        Corner p = clipped[i];
        int64_t x = w->center_x*SUBPIXEL + focal*p.x/p.z/ONE;
        int64_t y = w->center_y*SUBPIXEL + focal*p.y/p.z/ONE;
        if (x < -8192 || x > 8192 || y < -8192 || y > 8192) return 0;
        const int reciprocal = maximum(1,(int)((int64_t)near*ONE/p.z));
        strip->points[i] = (Pixel){(int32_t)x,(int32_t)y,p.u,p.v,p.alpha,reciprocal};
        z += p.z;
    }
    int key = (int)(z/count/ONE) + __jo_vdp1_depth_bias;
    *depth = key < 0 ? 0 : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key;
    strip->count = count;
    return 1;
}

static int edge(Pixel a, Pixel b, int x, int y)
{
    return (b.x-a.x)*(y-a.y) - (b.y-a.y)*(x-a.x);
}

static int edge_bias(Pixel a, Pixel b)
{
    return b.y < a.y || (b.y == a.y && b.x > a.x) ? 0 : -1;
}

static int clip_span(int value, int step, int *first, int *last)
{
    if (value < 0) {
        if (step <= 0) return 0;
        *first = maximum(*first,(-value+step-1)/step);
    } else if (step < 0) {
        *last = minimum(*last,value/-step);
    }
    return *first <= *last;
}

static unsigned channel(unsigned previous, unsigned added)
{
    unsigned sum = ((previous<<3) | (previous>>2)) + added;
    return sum > 255 ? 31 : sum>>3;
}

typedef struct { int64_t weight, opacity, u, v; } TraceSample;

static TraceSample sample(Pixel a, Pixel b, Pixel c, int wa, int wb, int wc)
{
    const int64_t qa = (int64_t)wa*a.reciprocal;
    const int64_t qb = (int64_t)wb*b.reciprocal;
    const int64_t qc = (int64_t)wc*c.reciprocal;
    return (TraceSample){qa+qb+qc,qa*a.alpha+qb*b.alpha+qc*c.alpha,
                         qa*a.u+qb*b.u+qc*c.u,qa*a.v+qb*b.v+qc*c.v};
}

static unsigned ratio(uint64_t numerator, uint64_t denominator)
{
    if ((numerator | denominator) <= UINT32_MAX)
        return (uint32_t)numerator/(uint32_t)denominator;
    return (unsigned)(numerator/denominator);
}

static unsigned triangle(Pixel a, Pixel b, Pixel c, const jo_vdp1_window *w, const uint8_t *texture)
{
    _Static_assert(TRACER_WIDTH == 32 && TRACER_HEIGHT == 32, "Tracer atlas must be 32 by 32");
    int area = edge(a,b,c.x,c.y);
    if (!area) return 0;
    if (area < 0) {
        Pixel swap = b;
        b = c;
        c = swap;
        area = -area;
    }
    int left = maximum(w->left, minimum(a.x,minimum(b.x,c.x))/SUBPIXEL);
    int right = minimum(w->right, maximum(a.x,maximum(b.x,c.x))/SUBPIXEL);
    int top = maximum(w->top, minimum(a.y,minimum(b.y,c.y))/SUBPIXEL);
    int bottom = minimum(w->bottom, maximum(a.y,maximum(b.y,c.y))/SUBPIXEL);
    if (left > right || top > bottom) return 0;
    int ax = edge_bias(b,c), bx = edge_bias(c,a), cx = edge_bias(a,b);
    int ad = (b.y-c.y)*SUBPIXEL, bd = (c.y-a.y)*SUBPIXEL, cd = (a.y-b.y)*SUBPIXEL;
    const TraceSample step = sample(a,b,c,ad,bd,cd);
    unsigned changed = 0;
    for (int y = top; y <= bottom; ++y) {
        const int sx = left*SUBPIXEL+SUBPIXEL/2, sy = y*SUBPIXEL+SUBPIXEL/2;
        int wa = edge(b,c,sx,sy), wb = edge(c,a,sx,sy), wc = edge(a,b,sx,sy);
        volatile uint16_t *out = (volatile uint16_t *)JO_VDP1_FB + y*512;
        int first = 0, last = right-left;
        if (!clip_span(wa+ax,ad,&first,&last) || !clip_span(wb+bx,bd,&first,&last) ||
            !clip_span(wc+cx,cd,&first,&last)) continue;
        TraceSample point = sample(a,b,c,wa+first*ad,wb+first*bd,wc+first*cd);
        for (int x = left+first; x <= left+last; ++x,
                point.weight += step.weight, point.opacity += step.opacity, point.u += step.u, point.v += step.v) {
            unsigned old = out[x];
            if (!(old & 0x8000u) && old) continue;
            if (point.opacity < 8*point.weight) continue;
            const unsigned alpha = ratio(point.opacity,point.weight);
            /* Reduce Q16.16 coordinates to exact nearest texel indices before dividing. */
            const unsigned u = minimum(ratio(point.u >> 11,point.weight),TRACER_WIDTH-1);
            const unsigned v = minimum(ratio(point.v >> 11,point.weight),TRACER_HEIGHT-1);
            const unsigned at = 4*(v*TRACER_WIDTH + u);
            const uint8_t *texel = texture + at;
            unsigned opacity = (alpha*texel[3]+127)/255;
            unsigned red = channel(old&31u,(texel[0]*opacity+127)/255);
            unsigned green = channel((old>>5)&31u,(texel[1]*opacity+127)/255);
            unsigned blue = channel((old>>10)&31u,(texel[2]*opacity+127)/255);
            unsigned result = red | green<<5 | blue<<10;
            if ((old & 0x7fffu) != result) {
                out[x] = (uint16_t)(0x8000u | result);
                ++changed;
            }
        }
    }
    return changed;
}

static HcStatus paint_strip(void *context, const jo_vdp1_window *window)
{
    const Strip *strip = context;
    for (unsigned i = 1; i+1 < strip->count; ++i)
        pixels[strip->view] += triangle(strip->points[0],strip->points[i],strip->points[i+1],window,strip->texture);
    return HC_OK;
}

static int64_t absolute(int64_t x) { return x < 0 ? -x : x; }

static unsigned path_intervals(const HcSaturnTracerPath *path)
{
    int64_t delta[] = {(int64_t)path->to.x-path->from.x,(int64_t)path->to.y-path->from.y,
                       (int64_t)path->to.z-path->from.z};
    const int32_t velocity[] = {path->velocity.x,path->velocity.y,path->velocity.z};
    unsigned axis = 0;
    for (unsigned i = 1; i < 3; ++i)
        if (absolute(velocity[i]) > absolute(velocity[axis])) axis = i;
    int64_t speed = absolute(velocity[axis]);
    if (!speed) return 1;
    int64_t samples = (absolute(delta[axis])*TRACER_POINTS_PER_TICK+speed-1)/speed;
    return samples > TRACER_POINTS_PER_TICK ? TRACER_POINTS_PER_TICK : samples < 1 ? 1 : (unsigned)samples;
}

HcStatus hc_saturn_tracers_stage(const HcSaturnTracerPath paths[HC_ACTORS], unsigned active,
                                HcEdition edition, unsigned view, unsigned *staged)
{
    if (!paths || !staged || view >= HC_VIEWS || (unsigned)edition > HC_PC) return HC_INVALID_ARGUMENT;
    *staged = pixels[view] = 0;
    if (!active) return HC_OK;
    const uint8_t *texture = tracer_textures[edition];
    if (!texture) return HC_MISSING_SOURCE;
    const unsigned interval_us = 1000000/(30*TRACER_POINTS_PER_TICK);
    const unsigned tail_alpha = interval_us >= TRACER_LIFETIME_US ? 0 :
        (TRACER_LIFETIME_US-interval_us)*TRACER_ALPHA/TRACER_LIFETIME_US;
    jo_fixed matrix[12];
    jo_3d_get_matrix(matrix);
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        if (!(active & (1u<<i))) continue;
        const HcSaturnTracerPath *path = &paths[i];
        int32_t a[3], b[3], normal[3];
        if (!view_point(matrix,path->from,a) || !view_point(matrix,path->to,b)) continue;
        /* The strip basis is singular at the firing camera on the shot axis. */
        if ((i == view && eye_inside_width(a,b)) || !offset_vector(a,b,normal)) continue;
        const unsigned intervals = path_intervals(path);
        for (unsigned axis = 0; axis < 3; ++axis)
            a[axis] = lerp(a[axis],b[axis],ONE*(intervals-1)/intervals);
        Strip *strip = &strips[view][*staged];
        strip->view = view;
        strip->texture = texture;
        uint16_t depth;
        if (!project(strip,a,b,normal,tail_alpha,&depth)) continue;
        HcStatus status = hc_saturn_scene_paint(paint_strip,strip,depth);
        if (status != HC_OK) return status;
        ++*staged;
    }
    return HC_OK;
}

unsigned hc_saturn_tracers_pixels(unsigned view)
{
    return pixels[view];
}

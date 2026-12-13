#include <jo/jo.h>
#include <string.h>
#include "disc_io.h"
#include "hc/map_bank.h"
#include "tracer_layer.h"
#ifdef HC_RENDER_PROBE_SKYBOX
#include "skybox_layer.h"
#endif
#include "scene_transaction.h"

typedef struct { unsigned hold_us, transition_us; int32_t half_width; uint8_t rgba[4]; } SniperState;
typedef struct { const uint8_t *indices, *palette; } IndexedTrail;
#include "tracer_source.h"

typedef char hc_tracer_atlas_size_check[(TRACER_WIDTH == 32 && TRACER_HEIGHT == 32) ? 1 : -1];

#if defined(__GNUC__) && !defined(__clang__)
#define HC_TRACER_COLD __attribute__((optimize("Os")))
#define HC_TRACER_COLD_NOINLINE __attribute__((optimize("Os"), noinline))
#else
#define HC_TRACER_COLD
#define HC_TRACER_COLD_NOINLINE
#endif

enum {
    ONE = 65536,
    SUBPIXEL = 4,
    PAINT_LIMIT = 2,
    BALLISTIC_RIBBON_LIMIT = 8,
    MAX_TRACE_HALF_WIDTH_PX = 3,
    HCPF_HEADER_BYTES = 16,
    HCPF_SLOT_BYTES = 36,
    HCPF_FRAME_BYTES = 20,
    HCPF_CLUT_BYTES = 32,
    PROJ_HEADROOM_COMMANDS = 24
};

typedef struct { int32_t x,y,z,u,v,alpha; } Corner;
typedef struct { int32_t x,y,u,v,alpha,reciprocal; } Pixel;
typedef struct {
    Pixel points[5];
    const uint8_t *texture, *indices;
    uint16_t shaded[16][3];
    uint8_t inverse_opacity[16];
    unsigned count, view;
} Strip;
typedef struct {
    HcCollisionPoint from, to;
    uint32_t began, last, generation;
    unsigned projectile;
    bool valid;
} SniperPath;
typedef struct {
    HcSaturnTracerPath path;
    uint8_t owner;
} BallisticRibbon;
static Strip strips[HC_VIEWS][PAINT_LIMIT];
static SniperPath sniper_paths[HC_ACTORS];
static BallisticRibbon ballistic_ribbons[BALLISTIC_RIBBON_LIMIT];
static uint32_t ballistic_observed_tick;
static uint8_t ballistic_ribbon_count;
static bool ballistic_observed;
static unsigned pixels[HC_VIEWS];

static int minimum(int a, int b) { return a < b ? a : b; }
static int maximum(int a, int b) { return a > b ? a : b; }

static unsigned div255(unsigned x)
{
    const unsigned t = x + 128u;
    return (t + (t >> 8)) >> 8;
}

static uint32_t div64_u32(uint64_t num, uint64_t den)
{
    while ((num | den) > UINT32_MAX) {
        num >>= 4;
        den >>= 4;
    }
    return den ? (uint32_t)num / (uint32_t)den : 0u;
}

static int32_t div64_s32(int64_t num, int64_t den)
{
    if (!den) return 0;
    const bool neg = (num < 0) != (den < 0);
    const uint64_t anum = num < 0 ? (uint64_t)(-num) : (uint64_t)num;
    const uint64_t aden = den < 0 ? (uint64_t)(-den) : (uint64_t)den;
    const uint32_t q = div64_u32(anum, aden);
    return neg ? -(int32_t)q : (int32_t)q;
}

static int32_t lerp(int32_t a, int32_t b, int64_t factor)
{
    return (int32_t)(a + ((int64_t)b - a)*factor/ONE);
}

static Corner intersection(Corner a, Corner b, int32_t near)
{
    const int32_t factor = div64_s32(((int64_t)near - a.z) * ONE, (int64_t)b.z - a.z);
    return (Corner){lerp(a.x,b.x,factor),lerp(a.y,b.y,factor),near,
                    lerp(a.u,b.u,factor),lerp(a.v,b.v,factor),lerp(a.alpha,b.alpha,factor)};
}

static int eye_inside_width(const int32_t a[3], const int32_t b[3], int32_t half_width)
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
    const int64_t closest = div64_s32(-dot * ONE, length);
    int64_t distance = 0;
    for (unsigned axis = 0; axis < 3; ++axis) {
        int64_t offset = origin[axis] + (int64_t)direction[axis]*closest/ONE;
        distance += offset*offset;
    }
    const int64_t width = half_width/256;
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

static int offset_vector(const int32_t a[3], const int32_t b[3], int32_t half_width, int32_t normal[3])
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
    for (unsigned i = 0; i < 3; ++i) normal[i] = div64_s32(cross[i] * half_width, (int64_t)length);
    return 1;
}

static void limit_normal(const int32_t normal[3], int32_t width, int32_t z, int32_t near, int32_t out[3])
{
    /* A ribbon entering the eye can otherwise cover the viewport. Limit its
       angular width near the camera while retaining the source width at range. */
    const int64_t screen_limit = div64_s32((int64_t)maximum(z, near) * MAX_TRACE_HALF_WIDTH_PX * ONE,
                                           __jo_vdp1_projection_distance);
    for (unsigned i = 0; i < 3; ++i)
        out[i] = screen_limit < width ? div64_s32((int64_t)normal[i] * screen_limit, width) : normal[i];
}

static int project(Strip *strip, const int32_t a[3], const int32_t b[3], const int32_t normal[3],
                   int32_t width, int32_t tail_alpha, int32_t head_alpha, uint16_t *depth)
{
    const jo_vdp1_window *w = &__jo_vdp1_windows[strip->view];
    const int32_t near = __jo_vdp1_near_z + 1;
    int32_t an[3], bn[3];
    limit_normal(normal,width,a[2],near,an);
    limit_normal(normal,width,b[2],near,bn);
    Corner input[] = {
        {a[0]-an[0],a[1]-an[1],a[2]-an[2],ONE,0,tail_alpha},
        {a[0]+an[0],a[1]+an[1],a[2]+an[2],ONE,ONE,tail_alpha},
        {b[0]+bn[0],b[1]+bn[1],b[2]+bn[2],0,ONE,head_alpha},
        {b[0]-bn[0],b[1]-bn[1],b[2]-bn[2],0,0,head_alpha}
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
    const int32_t focal_sub = __jo_vdp1_projection_distance * SUBPIXEL;
    for (unsigned i = 0; i < count; ++i) {
        Corner p = clipped[i];
        const int32_t inv_z = jo_fixed_div(focal_sub, p.z);
        const int32_t x = w->center_x * SUBPIXEL + (int32_t)(((int64_t)p.x * inv_z) >> 32);
        const int32_t y = w->center_y * SUBPIXEL + (int32_t)(((int64_t)p.y * inv_z) >> 32);
        if (x < -8192 || x > 8192 || y < -8192 || y > 8192) return 0;
        const int reciprocal = maximum(1, (int)jo_fixed_div(near, p.z));
        strip->points[i] = (Pixel){x, y, p.u, p.v, p.alpha, reciprocal};
        z += p.z;
    }
    int key = (int)((uint32_t)(z >> 16) / count) + __jo_vdp1_depth_bias;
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

static unsigned alpha_channel(unsigned previous, unsigned shaded, unsigned inverse_opacity)
{
    const unsigned expanded = (previous << 3) | (previous >> 2);
    const unsigned mixed = shaded + expanded*inverse_opacity + 128;
    return (mixed + (mixed >> 8)) >> 11;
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
    return div64_u32(numerator, denominator);
}

static unsigned triangle(Pixel a, Pixel b, Pixel c, const jo_vdp1_window *w, const Strip *strip)
{
    (void)sizeof(hc_tracer_atlas_size_check);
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
            if (!strip->indices && point.opacity < 8*point.weight) continue;
            /* Reduce Q16.16 coordinates to exact nearest texel indices before dividing. */
            const unsigned u = strip->indices ? ratio((point.u >> 11)*SNIPER_TRAIL_REPEATS,point.weight)&31u :
                (unsigned)minimum(ratio(point.u >> 11,point.weight),TRACER_WIDTH-1);
            const unsigned v = minimum(ratio(point.v >> 11,point.weight),TRACER_HEIGHT-1);
            const unsigned at = v*TRACER_WIDTH + u;
            unsigned old, result;
            if (strip->indices) {
                const unsigned pair = strip->indices[at/2];
                const unsigned index = at&1u ? pair&15u : pair>>4;
                const unsigned inverse = strip->inverse_opacity[index];
                if (inverse == 255) continue;
                old = out[x];
                if (!(old & 0x8000u) && old) continue;
                /* Skip faint outer alpha edge pixels over transparent VDP2 skybox. */
                if (!old && inverse > 192u) continue;
                const uint16_t *shaded = strip->shaded[index];
                unsigned red = alpha_channel(old&31u,shaded[0],inverse);
                unsigned green = alpha_channel((old>>5)&31u,shaded[1],inverse);
                unsigned blue = alpha_channel((old>>10)&31u,shaded[2],inverse);
                result = red | green<<5 | blue<<10;
            } else {
                old = out[x];
                if (!(old & 0x8000u) && old) continue;
                const uint8_t *texel = strip->texture + 4*at;
                const unsigned alpha = ratio(point.opacity,point.weight);
                unsigned opacity = div255(alpha * texel[3]);
                /* Skip dim additive fringe over transparent VDP2 skybox. */
                if (!old && opacity < 64u) continue;
                unsigned red = channel(old&31u, div255(texel[0] * opacity));
                unsigned green = channel((old>>5)&31u, div255(texel[1] * opacity));
                unsigned blue = channel((old>>10)&31u, div255(texel[2] * opacity));
                result = red | green<<5 | blue<<10;
            }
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
        pixels[strip->view] += triangle(strip->points[0],strip->points[i],strip->points[i+1],window,strip);
    return HC_OK;
}

static int64_t absolute(int64_t x) { return x < 0 ? -x : x; }

static unsigned rifle_tail(const HcSaturnTracerPath *path, int32_t a[3], const int32_t b[3])
{
    const int64_t delta[] = {(int64_t)path->to.x-path->from.x,(int64_t)path->to.y-path->from.y,
                            (int64_t)path->to.z-path->from.z};
    const int32_t velocity[] = {path->velocity.x,path->velocity.y,path->velocity.z};
    unsigned axis = 0;
    for (unsigned i = 1; i < 3; ++i)
        if (absolute(velocity[i]) > absolute(velocity[axis])) axis = i;
    const int64_t speed = absolute(velocity[axis]), distance = absolute(delta[axis]);
    if (!speed || !distance) return 0;
    const unsigned interval_us = 1000000/(30*TRACER_POINTS_PER_TICK);
    unsigned elapsed_us = interval_us < TRACER_LIFETIME_US ? interval_us : TRACER_LIFETIME_US;
    const int64_t span = div64_u32((uint64_t)speed * (30u * elapsed_us), 1000000u);
    if (span < distance) {
        const int64_t trim = div64_u32((uint64_t)(distance - span) * ONE, (uint64_t)distance);
        for (unsigned i = 0; i < 3; ++i) a[i] = lerp(a[i],b[i],trim);
    } else {
        elapsed_us = div64_u32((uint64_t)distance * 1000000u, (uint64_t)speed * 30u);
    }
    return (TRACER_LIFETIME_US-elapsed_us)*TRACER_ALPHA/TRACER_LIFETIME_US;
}

HC_TRACER_COLD void hc_saturn_tracers_reset(void)
{
    memset(sniper_paths,0,sizeof(sniper_paths));
    memset(ballistic_ribbons,0,sizeof(ballistic_ribbons));
    ballistic_observed_tick = 0u;
    ballistic_ribbon_count = 0u;
    ballistic_observed = false;
}

void hc_saturn_tracers_observe(const HcMatch *match)
{
    const bool track_sniper = sniper_textures[HC_XBOX].indices || sniper_textures[HC_PC].indices;
    ballistic_ribbon_count = 0u;
    ballistic_observed_tick = match->tick;
    ballistic_observed = true;
    for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
        const HcMatchProjectile *p = &match->projectiles[i];
        if (!p->trace_segment || p->owner >= HC_ACTORS) continue;
        if (p->weapon == HC_SNIPER_RIFLE) {
            if (!track_sniper) continue;
            SniperPath *path = &sniper_paths[p->owner];
            const HcCollisionPoint start = p->trace_start;
            if (!path->valid || path->projectile != i || path->generation != p->owner_generation ||
                    match->tick-path->last != 1 || path->to.x != start.x || path->to.y != start.y ||
                    path->to.z != start.z) {
                *path = (SniperPath){.from=start,.began=match->tick,.generation=p->owner_generation,
                                     .projectile=i,.valid=true};
            }
            path->last = match->tick;
            path->to = p->position;
        } else if ((p->weapon == HC_ASSAULT_RIFLE || p->weapon == HC_PISTOL) &&
                   ballistic_ribbon_count < BALLISTIC_RIBBON_LIMIT) {
            ballistic_ribbons[ballistic_ribbon_count++] = (BallisticRibbon){
                .path = {p->trace_start, p->position, p->velocity},
                .owner = p->owner
            };
        }
    }
}

static unsigned sniper_state(uint32_t age, int32_t *width, uint8_t tint[3])
{
    if (age > 60) return 0;
    unsigned elapsed = age*1000000u/30;
    for (unsigned i = 0; i+1 < sizeof(sniper_states)/sizeof(*sniper_states); ++i) {
        const SniperState *state = &sniper_states[i], *next = state+1;
        const unsigned duration = state->hold_us + state->transition_us;
        if (elapsed >= duration) {
            elapsed -= duration;
            continue;
        }
        const unsigned blend = elapsed <= state->hold_us ? 0 :
            (elapsed-state->hold_us)*256u/state->transition_us;
        *width = state->half_width+(next->half_width-state->half_width)*(int32_t)blend/256;
        for (unsigned channel = 0; channel < 3; ++channel)
            tint[channel] = (uint8_t)((state->rgba[channel]*(256-blend)+next->rgba[channel]*blend)/256);
        return (state->rgba[3]*(256-blend)+next->rgba[3]*blend)/256;
    }
    return 0;
}

static void shade_sniper_palette(Strip *strip, unsigned alpha, const uint8_t tint[3])
{
    for (unsigned i = 0; i < 16; ++i) {
        const uint8_t *texel = strip->texture + 4*i;
        const unsigned opacity = (alpha*texel[3]+127)/255;
        strip->inverse_opacity[i] = (uint8_t)(255-opacity);
        for (unsigned c = 0; c < 3; ++c)
            strip->shaded[i][c] = (uint16_t)(((texel[c]*tint[c]+127)/255)*opacity);
    }
}

static HcStatus stage_one_ribbon(const jo_fixed matrix[12], unsigned view, unsigned owner,
                                 bool rifle, const HcSaturnTracerPath *rifle_path,
                                 HcCollisionPoint from, HcCollisionPoint to,
                                 int32_t half_width, unsigned sniper_alpha, const uint8_t tint[3],
                                 const uint8_t *rifle_tex, HcEdition edition,
                                 unsigned *staged, bool *queue_full)
{
    if (*staged >= PAINT_LIMIT) return HC_OK;
    int32_t a[3], b[3], normal[3];
    if (!view_point(matrix, from, a) || !view_point(matrix, to, b)) return HC_OK;
    /* First-person bullets originate at the eye for collision; offset the visual
       strip origin to the right/lower weapon barrel so the firing player sees their
       own AR, Pistol, and Sniper trails cleanly without a singular view-axis strip. */
    if (owner == view && absolute(a[0]) < 262144 && absolute(a[1]) < 262144 && absolute(a[2]) < 262144) {
        a[0] = 73728;   /* +0.07 wu right */
        a[1] = 81920;   /* +0.08 wu down */
        a[2] = 393216;  /* +0.375 wu forward */
        if (b[2] <= a[2] + 32768) return HC_OK;
    }
    const unsigned tail_alpha = rifle ? rifle_tail(rifle_path, a, b) : sniper_alpha;
    /* The strip basis is singular at the firing camera on the shot axis. */
    if ((owner == view && eye_inside_width(a, b, half_width)) || !offset_vector(a, b, half_width, normal))
        return HC_OK;
    Strip *strip = &strips[view][*staged];
    strip->view = view;
    strip->texture = rifle ? rifle_tex : sniper_textures[edition].palette;
    strip->indices = rifle ? NULL : sniper_textures[edition].indices;
    if (!strip->texture) return HC_MISSING_SOURCE;
    uint16_t depth;
    if (!project(strip, a, b, normal, half_width, tail_alpha, rifle ? TRACER_ALPHA : sniper_alpha, &depth))
        return HC_OK;
    if (!rifle) shade_sniper_palette(strip, sniper_alpha, tint);
    HcStatus status = hc_saturn_scene_paint(paint_strip, strip, depth);
    if (status == HC_CAPACITY) {
        *queue_full = true;
        return HC_OK;
    }
    if (status != HC_OK) return status;
    ++*staged;
    return HC_OK;
}

HcStatus hc_saturn_tracers_stage(const HcSaturnTracerPath paths[HC_ACTORS], unsigned active,
                                HcEdition edition, unsigned view, uint32_t tick, unsigned *staged)
{
    if (!paths || !staged || view >= HC_VIEWS || (unsigned)edition > HC_PC) return HC_INVALID_ARGUMENT;
    *staged = pixels[view] = 0;
    const uint8_t *texture = tracer_textures[edition];
    if (!texture) return HC_MISSING_SOURCE;
    jo_fixed matrix[12];
    bool matrix_ready = false;
    bool queue_full = false;
    const bool use_ring = ballistic_observed && ballistic_observed_tick == tick && ballistic_ribbon_count > 0u;

    /* 1. Stage active ballistic tracer ribbons (up to 8 concurrent across AR/Pistol/Warthog MG). */
    if (use_ring) {
        for (unsigned r = 0; r < ballistic_ribbon_count && *staged < PAINT_LIMIT && !queue_full; ++r) {
            if (!matrix_ready) {
                jo_3d_get_matrix(matrix);
                matrix_ready = true;
            }
            const BallisticRibbon *br = &ballistic_ribbons[r];
            HcStatus status = stage_one_ribbon(matrix, view, br->owner, true, &br->path,
                                               br->path.from, br->path.to, TRACER_HALF_WIDTH_NATIVE,
                                               0u, NULL, texture, edition, staged, &queue_full);
            if (status != HC_OK) return status;
        }
    } else {
        for (unsigned i = 0; i < HC_ACTORS && *staged < PAINT_LIMIT && !queue_full; ++i) {
            if (!(active & (1u << i))) continue;
            if (!matrix_ready) {
                jo_3d_get_matrix(matrix);
                matrix_ready = true;
            }
            HcStatus status = stage_one_ribbon(matrix, view, i, true, &paths[i],
                                               paths[i].from, paths[i].to, TRACER_HALF_WIDTH_NATIVE,
                                               0u, NULL, texture, edition, staged, &queue_full);
            if (status != HC_OK) return status;
        }
    }

    /* 2. Stage active Sniper Rifle contrail ribbons. */
    if (sniper_textures[edition].indices) {
        for (unsigned i = 0; i < HC_ACTORS && *staged < PAINT_LIMIT && !queue_full; ++i) {
            const SniperPath *sniper = &sniper_paths[i];
            int32_t half_width = TRACER_HALF_WIDTH_NATIVE;
            uint8_t tint[3];
            unsigned alpha = (sniper->valid && tick >= sniper->began)
                             ? sniper_state(tick - sniper->began, &half_width, tint) : 0u;
            if (!alpha) continue;
            if (!matrix_ready) {
                jo_3d_get_matrix(matrix);
                matrix_ready = true;
            }
            HcStatus status = stage_one_ribbon(matrix, view, i, false, NULL,
                                               sniper->from, sniper->to, half_width,
                                               alpha, tint, texture, edition, staged, &queue_full);
            if (status != HC_OK) return status;
        }
    }
    return HC_OK;
}

unsigned hc_saturn_tracers_pixels(unsigned view)
{
    return pixels[view];
}

/* ============================================================================
   Source-Textured In-Flight Projectile & 60-Frame Flamethrower Flipbook Layer
   ============================================================================ */

typedef struct {
    uint16_t first_frame;
    uint16_t frame_count;
    uint16_t scale_end_q8;
    uint8_t kind;
    uint8_t frame_ticks;
    uint8_t blend_mode;
    uint8_t flags;
    int32_t trail_length_q16;
    HcBillboardExtent extent;
} DiscProjSlot;

typedef struct {
    uint16_t width;
    uint16_t height;
    uint8_t format;
    uint8_t blend;
    uint32_t offset;
    uint32_t bytes;
    uint32_t crc;
} DiscProjFrame;

typedef struct {
    uint16_t depth;
    uint16_t sprite_index;
    uint8_t is_streak;
    uint8_t flip_bits;
    int16_t xa, ya, xb, yb, xc, yc, xd, yd;
} StagedProjectile;

static uint16_t proj_u16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t proj_u32(const uint8_t *p)
{
    return ((uint32_t)proj_u16(p) << 16) | proj_u16(p + 2);
}

static bool valid_proj_extent(HcBillboardExtent e)
{
    return e.width > 0 && e.height > 0 &&
           e.width <= 4 * ONE && e.height <= 4 * ONE &&
           e.anchor_x >= 0 && e.anchor_x <= e.width &&
           e.anchor_y >= 0 && e.anchor_y <= e.height;
}

static bool valid_proj_dims(uint16_t width, uint16_t height, uint8_t format)
{
    if (width < 8u || width > 64u || (width & 7u) || height < 8u || height > 64u)
        return false;
    return format == HC_PROJ_TEX_RGB555 || format == HC_PROJ_TEX_CLUT4;
}

static uint16_t proj_max_frames_for(unsigned kind)
{
    return kind == HC_PROJ_VISUAL_FLAMETHROWER ? HC_SATURN_FLAME_MAX_FRAMES : 16u;
}

static size_t proj_payload_bytes(uint16_t width, uint16_t height, uint8_t format)
{
    if (format == HC_PROJ_TEX_CLUT4)
        return HCPF_CLUT_BYTES + ((size_t)width * height / 2u);
    return (size_t)width * height * 2u;
}

static size_t proj_vram_bytes(uint16_t width, uint16_t height, uint8_t format)
{
    const size_t raw = proj_payload_bytes(width, height, format);
    return (raw + 31u) & ~(size_t)31u;
}

static uint16_t proj_pmod(uint8_t format, uint8_t blend_mode)
{
    uint16_t pmod = (format == HC_PROJ_TEX_CLUT4 ? JO_VDP1_COLOR_MODE_16_LOOKUP : JO_VDP1_COLOR_MODE_RGB) |
                    JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN;
    if (blend_mode == HC_PROJ_BLEND_HALF)
        pmod |= JO_VDP1_COLOR_CALC_HALF_TRANSPARENT;
    else if (blend_mode == HC_PROJ_BLEND_MESH)
        pmod |= JO_VDP1_MESH;
    return pmod;
}

typedef struct {
    HcBuffer scratch;
    uint32_t sector;
    bool loaded;
} ProjDiscWindow;

static HC_TRACER_COLD HcStatus proj_disc_copy(HcSaturnDiscFile *file, ProjDiscWindow *win,
                                              uint32_t byte_offset, uint8_t *dst, uint32_t len)
{
    while (len) {
        const uint32_t sec = byte_offset / HC_DISC_SECTOR_BYTES;
        const uint32_t off = byte_offset % HC_DISC_SECTOR_BYTES;
        uint32_t chunk = HC_DISC_SECTOR_BYTES - off;
        if (chunk > len) chunk = len;
        if (!win->loaded || win->sector != sec) {
            HcBuffer view = {win->scratch.data, HC_DISC_SECTOR_BYTES, 0u};
            HcStatus status = hc_saturn_disc_read(file, sec * HC_DISC_SECTOR_BYTES, HC_DISC_SECTOR_BYTES, &view);
            if (status != HC_OK) return status;
            win->sector = sec;
            win->loaded = true;
        }
        memcpy(dst, (const uint8_t *)win->scratch.data + off, chunk);
        dst += chunk;
        byte_offset += chunk;
        len -= chunk;
    }
    return HC_OK;
}

static HC_TRACER_COLD HcStatus read_proj_disc_index(HcSaturnDiscFile *file, HcBuffer scratch, HcEdition edition,
                                                    DiscProjSlot slots[HC_PROJ_VISUAL_COUNT], bool present[HC_PROJ_VISUAL_COUNT],
                                                    DiscProjFrame frames[HC_SATURN_PROJ_TOTAL_FRAMES], unsigned *out_frames)
{
    if (!scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES) return HC_CAPACITY;
    ProjDiscWindow win = {.scratch = scratch, .sector = 0u, .loaded = false};
    uint8_t hdr[HCPF_HEADER_BYTES];
    HcStatus status = proj_disc_copy(file, &win, 0u, hdr, sizeof(hdr));
    if (status != HC_OK) return status;
    if (memcmp(hdr, "HCPF", 4) != 0 || proj_u32(hdr + 4) != 1u || proj_u32(hdr + 12) != file->bytes)
        return HC_INTEGRITY;
    const uint16_t slot_rows = proj_u16(hdr + 8);
    const uint16_t frame_rows = proj_u16(hdr + 10);
    if (!slot_rows || slot_rows > 2u * HC_PROJ_VISUAL_COUNT || !frame_rows ||
        frame_rows > 2u * HC_SATURN_PROJ_TOTAL_FRAMES)
        return HC_INTEGRITY;

    const size_t table_bytes = HCPF_HEADER_BYTES + (size_t)slot_rows * HCPF_SLOT_BYTES +
                               (size_t)frame_rows * HCPF_FRAME_BYTES;
    const uint32_t table_sectors = (uint32_t)((table_bytes + HC_DISC_SECTOR_BYTES - 1u) / HC_DISC_SECTOR_BYTES);
    const uint32_t index_bytes = table_sectors * HC_DISC_SECTOR_BYTES;
    if (index_bytes > file->bytes)
        return HC_CAPACITY;

    const uint32_t slot_tab_off = HCPF_HEADER_BYTES;
    const uint32_t frame_tab_off = slot_tab_off + (uint32_t)slot_rows * HCPF_SLOT_BYTES;

    memset(present, 0, sizeof(bool) * HC_PROJ_VISUAL_COUNT);
    uint32_t expected_offset = index_bytes;
    for (unsigned f = 0; f < frame_rows; ++f) {
        uint8_t r[HCPF_FRAME_BYTES];
        status = proj_disc_copy(file, &win, frame_tab_off + (uint32_t)f * HCPF_FRAME_BYTES, r, sizeof(r));
        if (status != HC_OK) return status;
        const uint16_t w = proj_u16(r + 0), h = proj_u16(r + 2);
        const uint8_t fmt = r[4], blend = r[5];
        const uint32_t off = proj_u32(r + 8), len = proj_u32(r + 12);
        if (!valid_proj_dims(w, h, fmt) || blend > HC_PROJ_BLEND_MESH ||
            len != proj_payload_bytes(w, h, fmt) || off != expected_offset ||
            off > file->bytes || len > file->bytes - off)
            return HC_INTEGRITY;
        const uint32_t sectors = (len + HC_DISC_SECTOR_BYTES - 1u) / HC_DISC_SECTOR_BYTES;
        if (sectors > (file->bytes - off) / HC_DISC_SECTOR_BYTES)
            return HC_INTEGRITY;
        expected_offset += sectors * HC_DISC_SECTOR_BYTES;
    }
    if (expected_offset != file->bytes) return HC_INTEGRITY;

    const uint8_t valid_flags = HC_PROJ_FLAG_AGE_INDEXED | HC_PROJ_FLAG_STREAK | HC_PROJ_FLAG_HEAD_ORB;
    unsigned packed = 0u;
    for (unsigned s = 0; s < slot_rows; ++s) {
        uint8_t r[HCPF_SLOT_BYTES];
        status = proj_disc_copy(file, &win, slot_tab_off + (uint32_t)s * HCPF_SLOT_BYTES, r, sizeof(r));
        if (status != HC_OK) return status;
        const uint8_t row_ed = r[0], kind = r[1], frame_ticks = r[2], blend = r[3], flags = r[4];
        const uint16_t first = proj_u16(r + 6);
        const uint16_t count = proj_u16(r + 8);
        const uint16_t scale_end = proj_u16(r + 10);
        const int32_t trail_len = (int32_t)proj_u32(r + 12);
        const HcBillboardExtent extent = {
            (int32_t)proj_u32(r + 16), (int32_t)proj_u32(r + 20),
            (int32_t)proj_u32(r + 24), (int32_t)proj_u32(r + 28)
        };
        if (row_ed > HC_PC || kind >= HC_PROJ_VISUAL_COUNT || !frame_ticks || frame_ticks > 30u ||
            blend > HC_PROJ_BLEND_MESH || (flags & (uint8_t)~valid_flags) ||
            !count || count > proj_max_frames_for(kind) ||
            ((flags & HC_PROJ_FLAG_HEAD_ORB) && count < 2u) ||
            (uint32_t)first + count > frame_rows || trail_len < 0 || !valid_proj_extent(extent))
            return HC_INTEGRITY;
        if (row_ed != (uint8_t)edition &&
            !(edition == HC_XBOX && row_ed == HC_PC && !present[kind] &&
              (kind == HC_PROJ_VISUAL_FUEL_ROD || kind == HC_PROJ_VISUAL_FLAMETHROWER)))
            continue;
        if (present[kind] || packed + count > HC_SATURN_PROJ_TOTAL_FRAMES) return HC_INTEGRITY;
        present[kind] = true;
        slots[kind] = (DiscProjSlot){
            .first_frame = (uint16_t)packed,
            .frame_count = count,
            .scale_end_q8 = scale_end ? scale_end : 256u,
            .kind = kind,
            .frame_ticks = frame_ticks,
            .blend_mode = blend,
            .flags = flags,
            .trail_length_q16 = trail_len,
            .extent = extent
        };
        for (unsigned j = 0; j < count; ++j) {
            uint8_t fr[HCPF_FRAME_BYTES];
            status = proj_disc_copy(file, &win, frame_tab_off + (uint32_t)(first + j) * HCPF_FRAME_BYTES,
                                    fr, sizeof(fr));
            if (status != HC_OK) return status;
            frames[packed++] = (DiscProjFrame){
                .width = proj_u16(fr + 0), .height = proj_u16(fr + 2),
                .format = fr[4], .blend = fr[5],
                .offset = proj_u32(fr + 8), .bytes = proj_u32(fr + 12), .crc = proj_u32(fr + 16)
            };
        }
    }
    if (!packed) return HC_MISSING_SOURCE;
    *out_frames = packed;
    return HC_OK;
}

HC_TRACER_COLD HcStatus hc_saturn_projectiles_budget_disc(HcEdition edition, HcBuffer scratch,
                                                          size_t *bytes, unsigned *sprites)
{
    if ((unsigned)edition > HC_PC || !bytes || !sprites) return HC_INVALID_ARGUMENT;
    HcSaturnDiscFile file = {0};
    DiscProjSlot slots[HC_PROJ_VISUAL_COUNT];
    bool present[HC_PROJ_VISUAL_COUNT];
    DiscProjFrame frames[HC_SATURN_PROJ_TOTAL_FRAMES];
    unsigned count = 0u;
    HcStatus status = hc_saturn_disc_open(&file, "PROJFX.HCP");
    if (status == HC_OK) status = read_proj_disc_index(&file, scratch, edition, slots, present, frames, &count);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    size_t total = 0u;
    for (unsigned i = 0; i < count; ++i)
        total += proj_vram_bytes(frames[i].width, frames[i].height, frames[i].format);
    *bytes = total;
    *sprites = count;
    return HC_OK;
}

HC_TRACER_COLD HcStatus hc_saturn_projectiles_budget_bank(const HcSaturnProjectileSourceBank *bank,
                                                          size_t *bytes, unsigned *sprites)
{
    if (!bank || !bytes || !sprites) return HC_INVALID_ARGUMENT;
    const uint8_t valid_flags = HC_PROJ_FLAG_AGE_INDEXED | HC_PROJ_FLAG_STREAK | HC_PROJ_FLAG_HEAD_ORB;
    size_t total_bytes = 0u;
    unsigned total_sprites = 0u;
    for (unsigned k = 0; k < HC_PROJ_VISUAL_COUNT; ++k) {
        const HcSaturnProjectileSourceSlot *s = bank->slots[k];
        if (!s) continue;
        if (!s->frames || !s->frame_count || s->frame_count > proj_max_frames_for(k) ||
            !s->frame_ticks || s->frame_ticks > 30u || s->blend_mode > HC_PROJ_BLEND_MESH ||
            (s->flags & (uint8_t)~valid_flags) || ((s->flags & HC_PROJ_FLAG_HEAD_ORB) && s->frame_count < 2u) ||
            s->trail_length_q16 < 0 || !valid_proj_extent(s->extent))
            return HC_INVALID_ARGUMENT;
        if (total_sprites + s->frame_count > HC_SATURN_PROJ_TOTAL_FRAMES)
            return HC_CAPACITY;
        for (unsigned f = 0; f < s->frame_count; ++f) {
            const HcSaturnProjectileSourceFrame *fr = &s->frames[f];
            if (!fr->pixels || !valid_proj_dims(fr->width, fr->height, fr->format))
                return HC_INVALID_ARGUMENT;
            if (fr->format == HC_PROJ_TEX_CLUT4 && !fr->palette)
                return HC_INVALID_ARGUMENT;
            total_bytes += proj_vram_bytes(fr->width, fr->height, fr->format);
        }
        total_sprites += s->frame_count;
    }
    if (!total_sprites) return HC_MISSING_SOURCE;
    *bytes = total_bytes;
    *sprites = total_sprites;
    return HC_OK;
}

static HC_TRACER_COLD HcStatus upload_proj_frame(const void *pixels_data, const jo_color *palette,
                                                 uint16_t width, uint16_t height, uint8_t format, uint8_t blend,
                                                 HcSaturnProjectileSprite *out)
{
    const size_t needed = proj_vram_bytes(width, height, format);
    if (jo_sprite_free_memory() < needed)
        return HC_CAPACITY;
    int id;
    if (format == HC_PROJ_TEX_CLUT4) {
        id = jo_sprite_add_4bits_lut((const unsigned char *)pixels_data, width, height, palette);
    } else {
        const jo_img image = {.width = width, .height = height, .data = (jo_color *)(uintptr_t)pixels_data};
        id = jo_sprite_add(&image);
    }
    if (id < 0) return HC_CAPACITY;
    out->address = __jo_sprite_def[id].adr;
    out->lut = (format == HC_PROJ_TEX_CLUT4) ? __jo_sprite_lut[id] : JO_VDP1_NO_PALETTE;
    out->size = (uint16_t)(((unsigned)width / 8u) << 8 | height);
    out->pmod = proj_pmod(format, blend);
    return HC_OK;
}

HC_TRACER_COLD HcStatus hc_saturn_projectiles_open_disc(HcSaturnProjectileLayer *out, HcEdition edition,
                                                        HcBuffer scratch)
{
    if (!out || out->ready || (unsigned)edition > HC_PC || !scratch.data)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    HcSaturnDiscFile file = {0};
    DiscProjSlot slots[HC_PROJ_VISUAL_COUNT];
    bool present[HC_PROJ_VISUAL_COUNT];
    DiscProjFrame frames[HC_SATURN_PROJ_TOTAL_FRAMES];
    unsigned count = 0u;
    const int first = jo_sprite_count();
    const unsigned free_before = jo_sprite_free_memory();
    HcSaturnProjectileLayer layer = {0};

    HcStatus status = hc_saturn_disc_open(&file, "PROJFX.HCP");
    if (status == HC_OK) status = read_proj_disc_index(&file, scratch, edition, slots, present, frames, &count);
    for (unsigned i = 0; status == HC_OK && i < count; ++i) {
        const DiscProjFrame *fr = &frames[i];
        if (scratch.capacity < fr->bytes) {
            status = HC_CAPACITY;
            break;
        }
        status = hc_saturn_disc_read(&file, fr->offset, fr->bytes, &scratch);
        if (status != HC_OK) break;
        if (hc_map_crc32(scratch.data, fr->bytes) != fr->crc) {
            status = HC_INTEGRITY;
            break;
        }
        if (fr->format == HC_PROJ_TEX_CLUT4) {
            jo_color palette[16];
            const uint8_t *raw = (const uint8_t *)scratch.data;
            for (unsigned c = 0; c < 16u; ++c)
                palette[c] = (jo_color)proj_u16(raw + c * 2u);
            status = upload_proj_frame(raw + HCPF_CLUT_BYTES, palette, fr->width, fr->height,
                                       fr->format, fr->blend, &layer.frames[i]);
        } else {
            status = upload_proj_frame(scratch.data, NULL, fr->width, fr->height,
                                       fr->format, fr->blend, &layer.frames[i]);
        }
    }
    hc_saturn_disc_close(&file);
    if (status != HC_OK) {
        if (jo_sprite_count() != first) jo_sprite_free_from(first);
        return status;
    }

    for (unsigned k = 0; k < HC_PROJ_VISUAL_COUNT; ++k) {
        if (!present[k]) continue;
        layer.slots[k] = (HcSaturnProjectileSlotState){
            .extent = slots[k].extent,
            .trail_length_q16 = slots[k].trail_length_q16,
            .first_frame = slots[k].first_frame,
            .frame_count = slots[k].frame_count,
            .scale_end_q8 = slots[k].scale_end_q8,
            .frame_ticks = slots[k].frame_ticks,
            .flags = slots[k].flags,
            .ready = 1u
        };
    }
    layer.first_sprite = first;
    layer.end_sprite = jo_sprite_count();
    layer.vram_bytes = free_before - jo_sprite_free_memory();
    layer.frame_total = (uint16_t)count;
    layer.max_per_view = HC_SATURN_PROJ_DEFAULT_PER_VIEW;
    layer.max_flames_per_view = HC_SATURN_PROJ_DEFAULT_FLAMES_PER_VIEW;
    layer.command_budget = HC_SATURN_SCENE_LIST_LIMIT;
    layer.ready = true;
    *out = layer;
    return HC_OK;
}

#ifndef HC_RENDER_PROBE_COMBINED
HC_TRACER_COLD HcStatus hc_saturn_projectiles_open_bank(HcSaturnProjectileLayer *out,
                                                        const HcSaturnProjectileSourceBank *bank)
{
    size_t vram_needed = 0u;
    unsigned sprite_needed = 0u;
    if (!out || out->ready) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_saturn_projectiles_budget_bank(bank, &vram_needed, &sprite_needed);
    if (status != HC_OK) return status;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    const int first = jo_sprite_count();
    const unsigned free_before = jo_sprite_free_memory();
    HcSaturnProjectileLayer layer = {0};
    unsigned packed = 0u;
    for (unsigned k = 0; status == HC_OK && k < HC_PROJ_VISUAL_COUNT; ++k) {
        const HcSaturnProjectileSourceSlot *s = bank->slots[k];
        if (!s) continue;
        const uint16_t slot_first = (uint16_t)packed;
        for (unsigned f = 0; status == HC_OK && f < s->frame_count; ++f) {
            const HcSaturnProjectileSourceFrame *fr = &s->frames[f];
            status = upload_proj_frame(fr->pixels, fr->palette, fr->width, fr->height,
                                       fr->format, s->blend_mode, &layer.frames[packed++]);
        }
        if (status == HC_OK) {
            layer.slots[k] = (HcSaturnProjectileSlotState){
                .extent = s->extent,
                .trail_length_q16 = s->trail_length_q16,
                .first_frame = slot_first,
                .frame_count = s->frame_count,
                .scale_end_q8 = s->scale_end_q8 ? s->scale_end_q8 : 256u,
                .frame_ticks = s->frame_ticks,
                .flags = s->flags,
                .ready = 1u
            };
        }
    }
    if (status != HC_OK) {
        if (jo_sprite_count() != first) jo_sprite_free_from(first);
        return status;
    }
    layer.first_sprite = first;
    layer.end_sprite = jo_sprite_count();
    layer.vram_bytes = free_before - jo_sprite_free_memory();
    layer.frame_total = (uint16_t)packed;
    layer.max_per_view = HC_SATURN_PROJ_DEFAULT_PER_VIEW;
    layer.max_flames_per_view = HC_SATURN_PROJ_DEFAULT_FLAMES_PER_VIEW;
    layer.command_budget = HC_SATURN_SCENE_LIST_LIMIT;
    layer.ready = true;
    *out = layer;
    return HC_OK;
}
#endif

HC_TRACER_COLD HcStatus hc_saturn_projectiles_close(HcSaturnProjectileLayer *layer)
{
    if (!layer || !layer->ready) return HC_OK;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite)
        return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    *layer = (HcSaturnProjectileLayer){0};
    return HC_OK;
}

HC_TRACER_COLD void hc_saturn_projectiles_set_limits(HcSaturnProjectileLayer *layer,
                                                     uint8_t max_per_view,
                                                     uint8_t max_flames_per_view,
                                                     uint32_t command_budget)
{
    if (!layer) return;
    if (max_per_view)
        layer->max_per_view = max_per_view > HC_SATURN_PROJ_MAX_PER_VIEW
                              ? HC_SATURN_PROJ_MAX_PER_VIEW : max_per_view;
    if (max_flames_per_view)
        layer->max_flames_per_view = max_flames_per_view > HC_SATURN_PROJ_MAX_PER_VIEW
                                     ? HC_SATURN_PROJ_MAX_PER_VIEW : max_flames_per_view;
    if (command_budget)
        layer->command_budget = command_budget;
}

static int map_projectile_visual(const HcMatchProjectile *p)
{
    switch (p->visual_kind) {
    case HC_PROJ_OVERRIDE_TANK_SHELL:
        return HC_PROJ_VISUAL_TANK_SHELL;
    case HC_PROJ_OVERRIDE_GUN_TURRET:
        return HC_PROJ_VISUAL_GUN_TURRET;
    case HC_PROJ_OVERRIDE_BANSHEE_ROD:
        return HC_PROJ_VISUAL_FUEL_ROD;
    default:
        break;
    }
    switch ((HcWeaponId)p->weapon) {
    case HC_PLASMA_PISTOL:
        return (p->bolt == HC_BOLT_PLASMA_CHARGED)
               ? HC_PROJ_VISUAL_PLASMA_PISTOL_CHARGED : HC_PROJ_VISUAL_PLASMA_PISTOL_TAP;
    case HC_PLASMA_RIFLE:
        return HC_PROJ_VISUAL_PLASMA_RIFLE;
    case HC_NEEDLER:
        return HC_PROJ_VISUAL_NEEDLER;
    case HC_FUEL_ROD:
        return HC_PROJ_VISUAL_FUEL_ROD;
    case HC_FLAMETHROWER:
        return HC_PROJ_VISUAL_FLAMETHROWER;
    case HC_ROCKET_LAUNCHER:
        return HC_PROJ_VISUAL_ROCKET;
    default:
        return -1;
    }
}

static void streak_hw_limits(int kind, int32_t *min_hw, int32_t *max_hw)
{
    switch (kind) {
    case HC_PROJ_VISUAL_ROCKET:
        *min_hw = 2; *max_hw = 8; return;
    case HC_PROJ_VISUAL_FUEL_ROD:
    case HC_PROJ_VISUAL_PLASMA_PISTOL_CHARGED:
        *min_hw = 2; *max_hw = 7; return;
    case HC_PROJ_VISUAL_TANK_SHELL:
        *min_hw = 2; *max_hw = 6; return;
    case HC_PROJ_VISUAL_PLASMA_RIFLE:
    case HC_PROJ_VISUAL_GUN_TURRET:
        *min_hw = 2; *max_hw = 5; return;
    case HC_PROJ_VISUAL_NEEDLER:
    case HC_PROJ_VISUAL_PLASMA_PISTOL_TAP:
    default:
        *min_hw = 1; *max_hw = 4; return;
    }
}

static HcCollisionPoint offset_view_axes_fwd(const jo_fixed matrix[12], HcCollisionPoint pos,
                                             int32_t right_q16, int32_t down_q16, int32_t fwd_q16)
{
    if (!right_q16 && !down_q16 && !fwd_q16) return pos;
    const int64_t r = right_q16, d = down_q16, f = fwd_q16;
    const int32_t sx = (int32_t)((r * matrix[0] + d * matrix[1] + f * matrix[2]) >> 16);
    const int32_t sy = (int32_t)((r * matrix[3] + d * matrix[4] + f * matrix[5]) >> 16);
    const int32_t sz = (int32_t)((r * matrix[6] + d * matrix[7] + f * matrix[8]) >> 16);
    return (HcCollisionPoint){ pos.x + sx, pos.y + sz, pos.z - sy };
}

static HcCollisionPoint offset_view_axes(const jo_fixed matrix[12], HcCollisionPoint pos,
                                         int32_t right_q16, int32_t down_q16)
{
    return offset_view_axes_fwd(matrix, pos, right_q16, down_q16, 0);
}

static void muzzle_convergence_offsets(int kind, int32_t travelled_q16,
                                       int32_t *out_right, int32_t *out_down)
{
    enum { CONV_DIST = 131072 }; /* 2.0 wu = 1 << 17 */
    if (travelled_q16 < 0 || travelled_q16 >= CONV_DIST) {
        *out_right = 0;
        *out_down = 0;
        return;
    }
    const int32_t blend_q8 = (CONV_DIST - travelled_q16) >> 9; /* 256..0 */
    int32_t base_r = 7864, base_d = 6554; /* +0.12 wu right, +0.10 wu down */
    if (kind == HC_PROJ_VISUAL_ROCKET) {
        base_r = 9175; /* +0.14 wu shoulder tube right */
        base_d = 5243; /* +0.08 wu down */
    } else if (kind == HC_PROJ_VISUAL_FLAMETHROWER) {
        base_r = 4915; /* +0.075 wu right -> anchors stream on 1P pilot nozzle */
        base_d = 2294; /* +0.035 wu down */
    }
    *out_right = (int32_t)(((int64_t)base_r * blend_q8) >> 8);
    *out_down = (int32_t)(((int64_t)base_d * blend_q8) >> 8);
}

static bool build_streak_quad(const jo_fixed matrix[12], const jo_vdp1_window *window,
                              int kind, uint32_t age, bool has_age, int32_t travelled_q16,
                              bool converge_1p, HcCollisionPoint sim_head_pos,
                              HcCollisionPoint draw_head_pos, HcCollisionPoint velocity,
                              int32_t trail_length_q16, int32_t half_width_q16,
                              StagedProjectile *out)
{
    const int64_t vx = velocity.x, vy = velocity.y, vz = velocity.z;
    int64_t vmax = absolute(vx);
    if (absolute(vy) > vmax) vmax = absolute(vy);
    if (absolute(vz) > vmax) vmax = absolute(vz);
    if (!vmax) return false;
    /* Never stretch a streak behind an unmoved spawn point. */
    if (travelled_q16 == 0) return false;

    /* Normalize velocity safely in Q16.16 without 32-bit overflow. */
    int64_t sx = vx, sy = vy, sz = vz;
    unsigned shift = 0u;
    while (vmax > 16383) {
        sx /= 2; sy /= 2; sz /= 2; vmax /= 2;
        ++shift;
    }
    const unsigned mag = jo_sqrt((unsigned)(sx * sx + sy * sy + sz * sz));
    if (!mag) return false;

    /* Clamp trail length to distance travelled so young shots never stretch behind the muzzle/camera. */
    const int32_t min_len = ONE / 16; /* 0.0625 wu */
    int32_t eff_len = trail_length_q16;
    if (travelled_q16 > 0) {
        const int32_t bounded = travelled_q16 > min_len ? travelled_q16 : min_len;
        if (bounded < eff_len) eff_len = bounded;
    } else if (has_age) {
        const int64_t speed_q16 = (int64_t)mag << shift;
        int64_t age_dist = speed_q16 * (int64_t)age;
        if (age_dist < min_len) age_dist = min_len;
        if (age_dist < eff_len) eff_len = (int32_t)age_dist;
    }

    const uint32_t tail_scale_q8 = div64_u32((uint64_t)(uint32_t)eff_len << 8, mag);
    HcCollisionPoint tail_pos = {
        (int32_t)(sim_head_pos.x - (int32_t)((sx * (int64_t)tail_scale_q8) >> 8)),
        (int32_t)(sim_head_pos.y - (int32_t)((sy * (int64_t)tail_scale_q8) >> 8)),
        (int32_t)(sim_head_pos.z - (int32_t)((sz * (int64_t)tail_scale_q8) >> 8))
    };
    if (converge_1p) {
        const int32_t head_tr = (travelled_q16 >= 0) ? travelled_q16
                              : (has_age ? (int32_t)(age * 16384u) : 131072);
        const int32_t tail_tr = (head_tr > eff_len) ? (head_tr - eff_len) : 0;
        int32_t tr_r = 0, tr_d = 0;
        muzzle_convergence_offsets(kind, tail_tr, &tr_r, &tr_d);
        tail_pos = offset_view_axes(matrix, tail_pos, tr_r, tr_d);
    }

    int32_t a[3], b[3];
    if (!view_point(matrix, tail_pos, a) || !view_point(matrix, draw_head_pos, b))
        return false;
    /* Keep streak endpoints strictly ahead of near_z + 0.30 wu (native scale16). */
    const int32_t clip_z = __jo_vdp1_near_z + 314573;
    if (b[2] < clip_z)
        return false;
    if (a[2] < clip_z) {
        const int32_t dz = b[2] - a[2];
        if (dz <= 0) return false;
        const int32_t factor = jo_fixed_div(clip_z - a[2], dz);
        a[0] = lerp(a[0], b[0], factor);
        a[1] = lerp(a[1], b[1], factor);
        a[2] = clip_z;
    }

    const int ox = window->center_x - window->origin_x;
    const int oy = window->center_y - window->origin_y;
    const int32_t focal = __jo_vdp1_projection_distance;
    const int32_t inv_b = jo_fixed_div(focal, b[2]);
    const int32_t inv_a = jo_fixed_div(focal, a[2]);
    const int32_t hx = ox + (int32_t)(((int64_t)b[0] * inv_b) >> 32);
    const int32_t hy = oy + (int32_t)(((int64_t)b[1] * inv_b) >> 32);
    int32_t tx = ox + (int32_t)(((int64_t)a[0] * inv_a) >> 32);
    int32_t ty = oy + (int32_t)(((int64_t)a[1] * inv_a) >> 32);
    if (hx < -1024 || hx > 1023 || hy < -1024 || hy > 1023)
        return false;

    int32_t dx = hx - tx, dy = hy - ty;
    const uint32_t adx = dx < 0 ? (uint32_t)(-(int64_t)dx) : (uint32_t)dx;
    const uint32_t ady = dy < 0 ? (uint32_t)(-(int64_t)dy) : (uint32_t)dy;
    const uint32_t dmax = adx > ady ? adx : ady;
    if (dmax > 4096u) {
        const int32_t scale = (int32_t)((dmax + 4095u) >> 12);
        dx /= scale;
        dy /= scale;
    }
    const int32_t len2 = dx * dx + dy * dy;
    if (len2 < 4) return false; /* Nearly head-on: let billboard/head-orb render cleanly. */

    unsigned plen = jo_sqrt((unsigned)len2);
    if (!plen) return false;
    if (dmax > 4096u || plen > 64u) {
        /* Cap projected screen streak length to 64 px by pulling tail toward head. */
        tx = hx - (dx * 64) / (int32_t)plen;
        ty = hy - (dy * 64) / (int32_t)plen;
        dx = hx - tx;
        dy = hy - ty;
        plen = 64u;
    }

    int32_t min_hw = 1, max_hw = 4;
    streak_hw_limits(kind, &min_hw, &max_hw);
    int32_t hw_px = (int32_t)(((int64_t)half_width_q16 * inv_b) >> 28);
    if (hw_px < min_hw) hw_px = min_hw;
    if (hw_px > max_hw) hw_px = max_hw;
    int32_t nx = (-dy * hw_px) / (int32_t)plen;
    int32_t ny = (dx * hw_px) / (int32_t)plen;
    if (!nx && !ny) {
        const uint32_t fdx = dx < 0 ? (uint32_t)(-dx) : (uint32_t)dx;
        const uint32_t fdy = dy < 0 ? (uint32_t)(-dy) : (uint32_t)dy;
        if (fdx >= fdy) ny = hw_px;
        else nx = hw_px;
    }

    /* Halo CE contrails run lengthwise along U (head->tail) and fade across width along V.
       Saturn VDP1 distorted sprites map A=(0,0), B=(U,0), C=(U,V), D=(0,V). */
    const int32_t xa = hx + nx, ya = hy + ny;
    const int32_t xb = tx + nx, yb = ty + ny;
    const int32_t xc = tx - nx, yc = ty - ny;
    const int32_t xd = hx - nx, yd = hy - ny;

    if (xa < -1024 || xa > 1023 || xb < -1024 || xb > 1023 ||
        xc < -1024 || xc > 1023 || xd < -1024 || xd > 1023 ||
        ya < -1024 || ya > 1023 || yb < -1024 || yb > 1023 ||
        yc < -1024 || yc > 1023 || yd < -1024 || yd > 1023)
        return false;

    const int wl = window->left - window->origin_x;
    const int wr = window->right - window->origin_x;
    const int wt = window->top - window->origin_y;
    const int wb = window->bottom - window->origin_y;
    const int minx = minimum(minimum((int)xa, (int)xb), minimum((int)xc, (int)xd));
    const int maxx = maximum(maximum((int)xa, (int)xb), maximum((int)xc, (int)xd));
    const int miny = minimum(minimum((int)ya, (int)yb), minimum((int)yc, (int)yd));
    const int maxy = maximum(maximum((int)ya, (int)yb), maximum((int)yc, (int)yd));
    if (maxx < wl || minx > wr || maxy < wt || miny > wb) return false;

    const int mid_z = (int)(((a[2] >> 1) + (b[2] >> 1)) >> 16);
    out->depth = mid_z < 0 ? 0u : mid_z > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)mid_z;
    out->is_streak = 1u;
    out->xa = (int16_t)xa; out->ya = (int16_t)ya;
    out->xb = (int16_t)xb; out->yb = (int16_t)yb;
    out->xc = (int16_t)xc; out->yc = (int16_t)yc;
    out->xd = (int16_t)xd; out->yd = (int16_t)yd;
    return true;
}

static HcStatus build_billboard_proj(const jo_fixed native[12], const int32_t matrix[12],
                                     const jo_vdp1_window *window, int kind,
                                     HcCollisionPoint draw_pos, HcBillboardExtent bb_extent,
                                     bool streak_fallback, uint16_t sprite_index,
                                     uint16_t depth_bias_closer, int max_px_override,
                                     StagedProjectile *out, bool *built)
{
    *built = false;
    /* Skip projectiles closer than 0.35 wu to viewer eye (0.22 wu Rocket, 0.32 wu Flame stream). */
    int32_t vp[3];
    const int32_t min_z = (kind == HC_PROJ_VISUAL_ROCKET) ? 229376 :
                          (kind == HC_PROJ_VISUAL_FLAMETHROWER) ? 335544 : 367000;
    if (!view_point(native, draw_pos, vp) || vp[2] < min_z) return HC_OK;
    if (streak_fallback) {
        /* Head-on streak fallback: shrink linear trail ribbons into a tight glowing dart tip. */
        const int32_t core_q8 = (kind == HC_PROJ_VISUAL_ROCKET) ? 140 :
                                (kind == HC_PROJ_VISUAL_NEEDLER || kind == HC_PROJ_VISUAL_PLASMA_PISTOL_TAP) ? 72 : 112;
        const int32_t slim = (bb_extent.width < bb_extent.height ? bb_extent.width : bb_extent.height);
        const int32_t tip = (int32_t)(((int64_t)slim * core_q8) >> 8);
        bb_extent.width = tip;
        bb_extent.height = tip;
        bb_extent.anchor_x = tip / 2;
        bb_extent.anchor_y = tip / 2;
        if (bb_extent.width <= 0 || bb_extent.height <= 0) return HC_OK;
    }
    HcEffectRect rect;
    uint16_t depth;
    HcStatus st = hc_grenade_billboard(matrix, __jo_vdp1_projection_distance, __jo_vdp1_near_z,
                                       window->center_x, window->center_y,
                                       draw_pos, bb_extent, &rect, &depth);
    if (st == HC_NOT_READY) return HC_OK;
    if (st != HC_OK) return st;
    int max_px = 32;
    if (max_px_override > 0)
        max_px = max_px_override;
    else if (kind == HC_PROJ_VISUAL_NEEDLER || kind == HC_PROJ_VISUAL_PLASMA_PISTOL_TAP ||
             kind == HC_PROJ_VISUAL_PLASMA_RIFLE || kind == HC_PROJ_VISUAL_GUN_TURRET)
        max_px = 24;
    else if (kind == HC_PROJ_VISUAL_PLASMA_PISTOL_CHARGED || kind == HC_PROJ_VISUAL_TANK_SHELL)
        max_px = 36;
    else if (kind == HC_PROJ_VISUAL_ROCKET)
        max_px = 40;
    else if (kind == HC_PROJ_VISUAL_FLAMETHROWER)
        max_px = 42;
    int w = (int)rect.width;
    int h = (int)rect.height;
    if (kind == HC_PROJ_VISUAL_ROCKET && (w < 5 || h < 5)) {
        const int cx = rect.x + w / 2, cy = rect.y + h / 2;
        if (w < 5) w = 5;
        if (h < 5) h = 5;
        rect.x = (int16_t)(cx - w / 2);
        rect.y = (int16_t)(cy - h / 2);
        rect.width = (uint16_t)w;
        rect.height = (uint16_t)h;
    }
    if (w > max_px || h > max_px) {
        const int cx = rect.x + w / 2;
        const int cy = rect.y + h / 2;
        if (w >= h) {
            h = (h * max_px + w / 2) / w;
            w = max_px;
        } else {
            w = (w * max_px + h / 2) / h;
            h = max_px;
        }
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        rect.x = (int16_t)(cx - w / 2);
        rect.y = (int16_t)(cy - h / 2);
        rect.width = (uint16_t)w;
        rect.height = (uint16_t)h;
    }
    const int wl = window->left - window->origin_x;
    const int wr = window->right - window->origin_x;
    const int wt = window->top - window->origin_y;
    const int wb = window->bottom - window->origin_y;
    const int x0 = rect.x - window->origin_x;
    const int y0 = rect.y - window->origin_y;
    const int x1 = rect.x + (int)rect.width - 1 - window->origin_x;
    const int y1 = rect.y + (int)rect.height - 1 - window->origin_y;
    if (x1 < wl || x0 > wr || y1 < wt || y0 > wb) return HC_OK;
    if (x0 < -1024 || x1 > 1023 || y0 < -1024 || y1 > 1023) return HC_OK;
    out->sprite_index = sprite_index;
    out->depth = depth > depth_bias_closer ? (uint16_t)(depth - depth_bias_closer) : 0u;
    out->is_streak = 0u;
    out->xa = (int16_t)x0; out->ya = (int16_t)y0;
    out->xc = (int16_t)x1; out->yc = (int16_t)y1;
    *built = true;
    return HC_OK;
}

static void insert_nearest_proj(StagedProjectile *list, unsigned *count, unsigned cap,
                                const StagedProjectile *cand)
{
    if (*count == cap && cand->depth >= list[*count - 1u].depth) return;
    unsigned pos = (*count < cap) ? (*count)++ : (cap - 1u);
    while (pos && cand->depth < list[pos - 1u].depth) {
        list[pos] = list[pos - 1u];
        --pos;
    }
    list[pos] = *cand;
}

/* Stage owned PROJFX.HCP rocket exhaust flare (frame 0) + 3 expanding owned smoke puff
   CLUT4 billboards (frames 2..N-1) along -velocity (zero untextured polygons). */
static HC_TRACER_COLD_NOINLINE HcStatus stage_rocket_exhaust_and_smoke(
    const jo_fixed native[12], const int32_t matrix[12], const jo_vdp1_window *window,
    const HcSaturnProjectileSlotState *slot, HcCollisionPoint pos, HcCollisionPoint vel,
    int32_t travelled_q16, uint32_t tick, unsigned idx,
    StagedProjectile *other_list, unsigned *other_count, unsigned cap)
{
    /* 1. Owned flares_generic exhaust flare billboard at rocket nozzle (pulsing slightly). */
    {
        const int32_t flare_dim = ((slot->extent.width * 11) / 8) + (((tick + idx) & 1u) ? 4096 : 0);
        const HcBillboardExtent flare_ext = {flare_dim, flare_dim, flare_dim / 2, flare_dim / 2};
        StagedProjectile flare = {0};
        bool flare_built = false;
        HcStatus st = build_billboard_proj(native, matrix, window, HC_PROJ_VISUAL_ROCKET, pos, flare_ext,
                                           false, slot->first_frame, 2u, 36, &flare, &flare_built);
        if (st != HC_OK) return st;
        if (flare_built) insert_nearest_proj(other_list, other_count, cap, &flare);
    }

    /* 2. Three expanding owned smoke puff billboards trailing along -velocity. */
    if (slot->frame_count < 3u) return HC_OK;
    const unsigned smoke_frames = slot->frame_count - 2u;

    int64_t vx = vel.x, vy = vel.y, vz = vel.z;
    int64_t vmax = absolute(vx);
    if (absolute(vy) > vmax) vmax = absolute(vy);
    if (absolute(vz) > vmax) vmax = absolute(vz);
    if (!vmax) return HC_OK;
    while (vmax > 16383) { vx /= 2; vy /= 2; vz /= 2; vmax /= 2; }
    const unsigned mag = jo_sqrt((unsigned)(vx * vx + vy * vy + vz * vz));
    if (!mag) return HC_OK;

    static const int32_t smoke_dist[3] = { 26214, 58982, 98304 }; /* 0.40, 0.90, 1.50 wu */
    static const int32_t smoke_size[3] = { 22282, 31457, 41943 }; /* 0.34, 0.48, 0.64 wu */
    static const int smoke_max_px[3] = { 22, 28, 34 };
    for (unsigned s = 0u; s < 3u; ++s) {
        if (travelled_q16 >= 0 && smoke_dist[s] > travelled_q16) break;
        const uint32_t sc_q8 = div64_u32((uint64_t)(uint32_t)smoke_dist[s] << 8, mag);
        const HcCollisionPoint sp = {
            (int32_t)(pos.x - (int32_t)((vx * (int64_t)sc_q8) >> 8)),
            (int32_t)(pos.y - (int32_t)((vy * (int64_t)sc_q8) >> 8)),
            (int32_t)(pos.z - (int32_t)((vz * (int64_t)sc_q8) >> 8))
        };
        const HcBillboardExtent smoke_ext = {smoke_size[s], smoke_size[s], smoke_size[s] / 2, smoke_size[s] / 2};
        const uint16_t smoke_sprite = (uint16_t)(slot->first_frame + 2u + (s % smoke_frames));
        StagedProjectile puff = {0};
        bool puff_built = false;
        HcStatus st = build_billboard_proj(native, matrix, window, HC_PROJ_VISUAL_ROCKET, sp, smoke_ext,
                                           false, smoke_sprite, 0u, smoke_max_px[s], &puff, &puff_built);
        if (st != HC_OK) return st;
        if (puff_built) insert_nearest_proj(other_list, other_count, cap, &puff);
    }
    return HC_OK;
}

/* Age-balanced insertion for Flamethrower streams so every distance slice from
   nozzle core to far billowing cloud stays represented under 1P (28) and 2P (16) caps. */
static void insert_flame_balanced(StagedProjectile *list, uint8_t *buckets,
                                  unsigned *count, unsigned cap,
                                  uint16_t *bucket_mask, uint8_t bucket,
                                  const StagedProjectile *cand)
{
    if (!cap) return;
    if (*count < cap) {
        list[*count] = *cand;
        buckets[*count] = bucket;
        ++(*count);
        *bucket_mask |= (uint16_t)(1u << bucket);
        return;
    }
    if (*bucket_mask & (uint16_t)(1u << bucket))
        return;
    uint8_t counts[16];
    memset(counts, 0, sizeof(counts));
    for (unsigned k = 0u; k < *count; ++k)
        ++counts[buckets[k] & 15u];
    unsigned victim = *count;
    unsigned best_cnt = 1u;
    for (unsigned k = 0u; k < *count; ++k) {
        const unsigned c = counts[buckets[k] & 15u];
        if (c > best_cnt) {
            best_cnt = c;
            victim = k;
        }
    }
    if (victim < *count) {
        list[victim] = *cand;
        buckets[victim] = bucket;
        *bucket_mask |= (uint16_t)(1u << bucket);
    }
}

/* Stage 1..3 overlapping owned cloud-fire billows along a Flamethrower projectile's
   relative aim segment so 10-15 FPS Saturn frames render a continuous roaring fire cone
   from the 1P nozzle onto enemies while standing, moving, strafing, or turning. */
static HC_TRACER_COLD_NOINLINE HcStatus stage_flamethrower_stream(
    const jo_fixed native[12], const int32_t matrix[12], const jo_vdp1_window *window,
    const HcSaturnProjectileSlotState *slot, const HcMatchProjectile *p,
    const HcCollisionPoint *owner_vel, bool is_1p_handheld, uint32_t age, uint32_t life,
    uint32_t tick, unsigned proj_idx, unsigned active_flames,
    StagedProjectile *flame_list, uint8_t *flame_buckets,
    unsigned *flame_count, unsigned flame_cap, uint16_t *bucket_mask)
{
    if (!flame_cap) return HC_OK;

    /* Subtract live owner velocity on young puffs (age < 8) whose spawn velocity still matches
       live owner_vel so gap-fill billows step strictly back along the aim stream line without
       corrupting older puffs if the player stops or reverses strafe. */
    int32_t vx = p->velocity.x, vy = p->velocity.y, vz = p->velocity.z;
    if (owner_vel && age < 8u) {
        const int32_t rvx = vx - owner_vel->x;
        const int32_t rvy = vy - owner_vel->y;
        const int32_t rvz = vz - owner_vel->z;
        int32_t rmax = rvx < 0 ? -rvx : rvx;
        int32_t ay = rvy < 0 ? -rvy : rvy;
        int32_t az = rvz < 0 ? -rvz : rvz;
        if (ay > rmax) rmax = ay;
        if (az > rmax) rmax = az;
        if (rmax >= 1024) {
            vx = rvx;
            vy = rvy;
            vz = rvz;
        }
    }
    int32_t vmax = vx < 0 ? -vx : vx;
    {
        int32_t ay = vy < 0 ? -vy : vy;
        int32_t az = vz < 0 ? -vz : vz;
        if (ay > vmax) vmax = ay;
        if (az > vmax) vmax = az;
    }
    if (!vmax) return HC_OK;
    while (vmax > 16383) { vx >>= 1; vy >>= 1; vz >>= 1; vmax >>= 1; }
    const unsigned mag = jo_sqrt((unsigned)(vx * vx + vy * vy + vz * vz));
    if (!mag) return HC_OK;

    const uint32_t clamped_age = age > life ? life : age;
    unsigned billows = 1u;
    if (active_flames <= 10u)
        billows = 3u;
    else if (active_flames <= 20u)
        billows = 2u;
    else if (clamped_age < 14u && (proj_idx & 1u) == 0u)
        billows = 2u;

    /* Clamp gap-fill segment to <= 0.35 wu and <= age * 0.12 wu/tick (owned flame.proj speed)
       so billows never step behind the spawn nozzle when running forward or backpedaling. */
    int32_t eff_trail = slot->trail_length_q16;
    if (eff_trail > 22938) eff_trail = 22938;
    const int32_t rel_dist = (int32_t)(clamped_age * 7864u);
    if (rel_dist < eff_trail) eff_trail = rel_dist;
    if (eff_trail <= 0)
        billows = 1u;

    const int32_t scale_end = (slot->scale_end_q8 > 160u) ? (int32_t)slot->scale_end_q8 : 560;

    for (unsigned b = 0u; b < billows; ++b) {
        int32_t back_q16 = 0;
        if (b > 0u) {
            back_q16 = (billows == 2u) ? (eff_trail / 2) : (int32_t)(((uint32_t)eff_trail * b) / 2u);
        }
        HcCollisionPoint b_pos = p->position;
        if (back_q16 > 0) {
            const uint32_t sc_q8 = div64_u32((uint64_t)(uint32_t)back_q16 << 8, mag);
            b_pos.x -= (int32_t)((vx * (int64_t)sc_q8) >> 8);
            b_pos.y -= (int32_t)((vy * (int64_t)sc_q8) >> 8);
            b_pos.z -= (int32_t)((vz * (int64_t)sc_q8) >> 8);
        }

        const uint32_t back_ticks = (back_q16 > 0) ? (((uint32_t)(back_q16 + 3932) * 33u) >> 18) : 0u;
        const uint32_t b_age = (clamped_age > back_ticks) ? (clamped_age - back_ticks) : 0u;
        if (is_1p_handheld) {
            /* Speed-invariant 3D barrel-tip convergence (right +0.075, down +0.035, fwd +0.28 wu)
               from relative age (0.12 wu/tick) so young puffs erupt directly from the 1P nozzle tip
               with zero gap even during fast turns, converging onto true world trajectory by 2.0 wu. */
            const int32_t rel_tr = (int32_t)(b_age * 7864u);
            if (rel_tr < 131072) {
                const int32_t blend_q8 = (131072 - rel_tr) >> 9;
                const int32_t off_r = (int32_t)(((int64_t)4915 * blend_q8) >> 8);
                const int32_t off_d = (int32_t)(((int64_t)2294 * blend_q8) >> 8);
                const int32_t off_f = (int32_t)(((int64_t)18350 * blend_q8) >> 8);
                b_pos = offset_view_axes_fwd(native, b_pos, off_r, off_d, off_f);
            }
        }

        /* Young 1P nozzle puffs appear right at the barrel tip (0.34 wu); older billowing clouds
           clip at 0.52 wu so turning/walking into older fire never fills the camera lens. */
        const int32_t flame_min_z = is_1p_handheld
            ? ((b_age < 8u) ? 356516 : 545259)
            : 440402;
        int32_t vp[3];
        if (!view_point(native, b_pos, vp) || vp[2] < flame_min_z)
            continue;

        unsigned rel_frame = (unsigned)((b_age * (uint32_t)slot->frame_count) / life);
        if (rel_frame >= slot->frame_count) rel_frame = slot->frame_count - 1u;
        const uint16_t b_sprite = (uint16_t)(slot->first_frame + rel_frame);

        /* Smooth cone expansion: 0.50x (0.24 wu) crisp jet at nozzle -> scale_end_q8 (1.05 wu) downrange. */
        const int32_t scale_q8 = 128 + (int32_t)(((uint32_t)(scale_end - 128) * b_age) / life);
        HcBillboardExtent ext = {
            (int32_t)(((int64_t)slot->extent.width * scale_q8) >> 8),
            (int32_t)(((int64_t)slot->extent.height * scale_q8) >> 8),
            (int32_t)(((int64_t)slot->extent.anchor_x * scale_q8) >> 8),
            (int32_t)(((int64_t)slot->extent.anchor_y * scale_q8) >> 8)
        };
        if (ext.width <= 0 || ext.height <= 0)
            continue;
        const int b_max_px = 18 + (int)((28u * b_age) / life);

        StagedProjectile cand = {0};
        bool built = false;
        HcStatus st = build_billboard_proj(native, matrix, window, HC_PROJ_VISUAL_FLAMETHROWER,
                                           b_pos, ext, false, b_sprite, 0u, b_max_px, &cand, &built);
        if (st != HC_OK) return st;
        if (!built) continue;

        /* Deterministic VDP1 H/V hardware flip gives turbulent rolling fire without invented art. */
        const unsigned flip_seed = (proj_idx * 3u + b + (tick >> 1)) & 3u;
        cand.flip_bits = (uint8_t)(((flip_seed & 1u) ? JO_VDP1_H_FLIP : 0u) |
                                   ((flip_seed & 2u) ? 0x0020u : 0u));
        const uint8_t bucket = (uint8_t)((b_age * 16u) / (life + 1u));
        insert_flame_balanced(flame_list, flame_buckets, flame_count, flame_cap,
                              bucket_mask, bucket, &cand);
    }
    return HC_OK;
}

#ifndef HC_RENDER_PROBE_COMBINED
/* Skip young stacked flamethrower puffs projecting within 6 px & 0.25 wu of an existing puff
   so low-FPS frames keep discrete clean puffs instead of solid stacked blobs. */
static bool flame_clusters_existing(const StagedProjectile *list, unsigned count,
                                    const StagedProjectile *cand)
{
    const int cx2 = (int)cand->xa + (int)cand->xc;
    const int cy2 = (int)cand->ya + (int)cand->yc;
    const int d = (int)cand->depth;
    for (unsigned i = 0u; i < count; ++i) {
        const int dx2 = ((int)list[i].xa + (int)list[i].xc) - cx2;
        const int dy2 = ((int)list[i].ya + (int)list[i].yc) - cy2;
        const int dd = (int)list[i].depth - d;
        if (dx2 >= -12 && dx2 <= 12 && dy2 >= -12 && dy2 <= 12 && dd >= -4 && dd <= 4)
            return true;
    }
    return false;
}
#endif

HcStatus hc_saturn_projectiles_stage(const HcSaturnProjectileLayer *layer, const HcMatch *match,
                                     uint8_t view, unsigned *staged_count)
{
    if (staged_count) *staged_count = 0u;
    /* Fail-closed: never emit synthetic quads if no verified source projectile bank is open. */
    if (!layer || !layer->ready) return HC_OK;
    if (!match || view >= match->config.roster.humans || view >= HC_VIEWS ||
        __jo_vdp1_current_window != (int)view)
        return HC_INVALID_ARGUMENT;

    const uint32_t used_now = hc_saturn_scene_command_mark();
    const uint32_t available = (layer->command_budget > used_now + PROJ_HEADROOM_COMMANDS)
                               ? (layer->command_budget - used_now - PROJ_HEADROOM_COMMANDS) : 0u;
    unsigned cap = layer->max_per_view;
    if (cap > HC_SATURN_PROJ_MAX_PER_VIEW) cap = HC_SATURN_PROJ_MAX_PER_VIEW;
    if (available < cap) cap = (unsigned)available;
    if (!cap) return HC_OK;

    unsigned flame_cap = layer->max_flames_per_view;
    if (flame_cap > cap) flame_cap = cap;

    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    jo_fixed native[12];
    int32_t matrix[12];
    bool matrix_ready = false;

    StagedProjectile other_list[HC_SATURN_PROJ_MAX_PER_VIEW];
    StagedProjectile flame_list[HC_SATURN_PROJ_MAX_PER_VIEW];
    uint8_t flame_buckets[HC_SATURN_PROJ_MAX_PER_VIEW];
    uint16_t flame_bucket_mask = 0u;
    unsigned other_count = 0u, flame_count = 0u;
    unsigned active_flames = 0u;
    bool active_flames_counted = false;
    bool flame_stream_mode = false;
    unsigned stream_flame_cap = (layer->max_flames_per_view >= 12u) ? 28u : 16u;
    if (stream_flame_cap > HC_SATURN_PROJ_MAX_PER_VIEW) stream_flame_cap = HC_SATURN_PROJ_MAX_PER_VIEW;
    if (available < stream_flame_cap) stream_flame_cap = (unsigned)available;

    for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
        const HcMatchProjectile *p = &match->projectiles[i];
        if (!p->active) continue;
        const int kind = map_projectile_visual(p);
        if (kind < 0) continue;
        const HcSaturnProjectileSlotState *slot = &layer->slots[kind];
        if (!slot->ready || !slot->frame_count) continue;
        if (!matrix_ready) {
            jo_3d_get_matrix(native);
            for (unsigned m = 0; m < 12; ++m) matrix[m] = native[m];
            matrix_ready = true;
        }

        /* Compute source frame index and optional lifetime-driven scale (cloud-fire flipbook). */
        uint32_t total_life = 0u;
        if (match->config.rules && p->weapon < HC_WEAPONS && p->visual_kind == HC_PROJ_OVERRIDE_NONE)
            total_life = match->config.rules->weapons[p->weapon].projectile_lifetime_ticks;
        uint32_t age = (total_life > p->lifetime_left) ? (total_life - p->lifetime_left) : 0u;

        const bool has_head_orb = (slot->flags & HC_PROJ_FLAG_HEAD_ORB) && slot->frame_count >= 2u;
        const uint16_t head_sprite = slot->first_frame;
        uint16_t sprite_index;
        if (kind == HC_PROJ_VISUAL_ROCKET && has_head_orb) {
            /* Rocket slot layout: [0]=exhaust flare, [1]=contrail streak, [2..N-1]=smoke puffs. */
            sprite_index = (uint16_t)(slot->first_frame + 1u);
        } else if (has_head_orb) {
            const uint32_t step = match->tick / (slot->frame_ticks ? slot->frame_ticks : 1u);
            const unsigned trail_frames = slot->frame_count - 1u;
            sprite_index = (uint16_t)(slot->first_frame + 1u + ((step + i) % trail_frames));
        } else if ((slot->flags & HC_PROJ_FLAG_AGE_INDEXED) && total_life > 0u) {
            unsigned rel_frame = (unsigned)((age * slot->frame_count) / total_life);
            if (rel_frame >= slot->frame_count) rel_frame = slot->frame_count - 1u;
            sprite_index = (uint16_t)(slot->first_frame + rel_frame);
        } else {
            const uint32_t step = match->tick / (slot->frame_ticks ? slot->frame_ticks : 1u);
            sprite_index = (uint16_t)(slot->first_frame + ((step + i) % slot->frame_count));
        }

        HcBillboardExtent extent = slot->extent;
        HcCollisionPoint draw_pos = p->position;
        int max_px_override = 0;
        bool young_flame = false;

        int32_t travelled_q16 = -1;
        if (match->config.rules) {
            int32_t total_range = 0;
#ifdef HC_MATCH_WARTHOGS
            if (p->vehicle_weapon != HC_VEH_WEP_NONE) {
                const HcVehicleWeaponRules *vw = hc_match_vehicle_weapon_rules(match, p->vehicle_weapon);
                if (vw) total_range = vw->range;
            } else
#endif
            if (p->weapon == HC_PLASMA_PISTOL && p->bolt > HC_BOLT_NONE &&
                p->bolt < HC_BOLT_COUNT && match->config.rules->plasma_bolts) {
                total_range = match->config.rules->plasma_bolts[p->bolt].range;
            } else if (p->weapon < HC_WEAPONS) {
                total_range = match->config.rules->weapons[p->weapon].range;
            }
            if (total_range > 0)
                travelled_q16 = (total_range > p->range_left) ? (total_range - p->range_left) : 0;
        }

        /* Skip zero-velocity or unstepped 1P spawn-point projectiles so nothing hangs at the muzzle. */
        if (!p->velocity.x && !p->velocity.y && !p->velocity.z)
            continue;
        const bool is_1p_handheld = (p->owner == view
#ifdef HC_MATCH_WARTHOGS
                                     && p->vehicle_weapon == HC_VEH_WEP_NONE
#endif
                                    );
        if (is_1p_handheld && travelled_q16 == 0 && age == 0u)
            continue;

        if (kind == HC_PROJ_VISUAL_FLAMETHROWER && slot->trail_length_q16 > 0) {
            if (!active_flames_counted) {
                for (unsigned j = 0u; j < HC_MATCH_PROJECTILES; ++j) {
                    const HcMatchProjectile *q = &match->projectiles[j];
                    if (q->active && map_projectile_visual(q) == HC_PROJ_VISUAL_FLAMETHROWER)
                        ++active_flames;
                }
                active_flames_counted = true;
            }
            flame_stream_mode = true;
            const uint32_t life = total_life ? total_life : 39u;
            const HcCollisionPoint *owner_vel =
                (p->owner < HC_ACTORS && match->actors[p->owner].alive &&
                 match->actors[p->owner].generation == p->owner_generation)
                    ? &match->actors[p->owner].velocity
                    : NULL;
            HcStatus fst = stage_flamethrower_stream(
                native, matrix, window, slot, p, owner_vel, is_1p_handheld, age, life,
                match->tick, i, active_flames, flame_list, flame_buckets,
                &flame_count, stream_flame_cap, &flame_bucket_mask);
            if (fst != HC_OK) return fst;
            continue;
        }

        /* Visually launch 1P handheld projectiles from the lower-right weapon muzzle and
           converge smoothly onto the true crosshair trajectory over the first 2.0 wu.
           Never subtract forward motion (so young puffs/bolts never appear stuck at the muzzle). */
        if (is_1p_handheld) {
            const int32_t conv_tr = (travelled_q16 >= 0) ? travelled_q16 : (int32_t)(age * 16384u);
            int32_t off_r = 0, off_d = 0;
            muzzle_convergence_offsets(kind, conv_tr, &off_r, &off_d);
            draw_pos = offset_view_axes(native, draw_pos, off_r, off_d);
        }

#ifndef HC_RENDER_PROBE_COMBINED
        if (kind == HC_PROJ_VISUAL_FLAMETHROWER) {
            /* Match PC flamethrower cloud_fire expansion: age-progressive screen cap,
               0.55 wu 1P near-clip, and cluster guard so low-FPS maps stay discrete and crisp. */
            const uint32_t life = total_life ? total_life : 39u;
            const uint32_t clamped_age = age > life ? life : age;
            young_flame = clamped_age < 12u;
            max_px_override = 18 + (int)((24u * clamped_age) / life);
            const int32_t scale_q8 = 84 + (int32_t)((236u * clamped_age) / life);
            extent.width = (int32_t)(((int64_t)extent.width * scale_q8) >> 8);
            extent.height = (int32_t)(((int64_t)extent.height * scale_q8) >> 8);
            extent.anchor_x = (int32_t)(((int64_t)extent.anchor_x * scale_q8) >> 8);
            extent.anchor_y = (int32_t)(((int64_t)extent.anchor_y * scale_q8) >> 8);
            if (extent.width <= 0 || extent.height <= 0) continue;
            int32_t vp[3];
            const int32_t flame_min_z = (p->owner == view) ? 576717 : 440402; /* 0.55 wu 1P, 0.42 wu 3P */
            if (!view_point(native, draw_pos, vp) || vp[2] < flame_min_z) continue;
        } else
#else
        if (kind == HC_PROJ_VISUAL_FLAMETHROWER) {
            continue;
        } else
#endif
        if (slot->scale_end_q8 != 256u && total_life > 0u) {
            const uint32_t clamped_age = age > total_life ? total_life : age;
            const int32_t delta_q8 = (int32_t)slot->scale_end_q8 - 256;
            const int32_t scale_q8 = 256 + div64_s32((int64_t)delta_q8 * clamped_age, total_life);
            extent.width = (int32_t)(((int64_t)extent.width * scale_q8) >> 8);
            extent.height = (int32_t)(((int64_t)extent.height * scale_q8) >> 8);
            extent.anchor_x = (int32_t)(((int64_t)extent.anchor_x * scale_q8) >> 8);
            extent.anchor_y = (int32_t)(((int64_t)extent.anchor_y * scale_q8) >> 8);
            if (extent.width <= 0 || extent.height <= 0) continue;
        }

        StagedProjectile cand = {0};
        cand.sprite_index = sprite_index;

        if (kind == HC_PROJ_VISUAL_ROCKET) {
            HcStatus rst = stage_rocket_exhaust_and_smoke(
                native, matrix, window, slot, draw_pos, p->velocity, travelled_q16,
                match->tick, i, other_list, &other_count, cap);
            if (rst != HC_OK) return rst;
        }

        bool built = false;
        if ((slot->flags & HC_PROJ_FLAG_STREAK) && slot->trail_length_q16 > 0) {
            built = build_streak_quad(native, window, kind, age, total_life > 0u, travelled_q16,
                                      is_1p_handheld, p->position, draw_pos, p->velocity,
                                      slot->trail_length_q16, extent.height / 2, &cand);
            if (built) {
                insert_nearest_proj(other_list, &other_count, cap, &cand);
            }
        }

        if (has_head_orb && kind != HC_PROJ_VISUAL_ROCKET) {
            /* 2-part projectile: always draw centered head orb/flare on top of the trail head. */
            HcBillboardExtent orb_ext = extent;
            if (kind == HC_PROJ_VISUAL_PLASMA_PISTOL_CHARGED) {
                static const int32_t pulse_q8[4] = {240, 272, 288, 256};
                const int32_t pq8 = pulse_q8[(match->tick + i) & 3u];
                orb_ext.width = (int32_t)(((int64_t)orb_ext.width * pq8) >> 8);
                orb_ext.height = (int32_t)(((int64_t)orb_ext.height * pq8) >> 8);
                orb_ext.anchor_x = (int32_t)(((int64_t)orb_ext.anchor_x * pq8) >> 8);
                orb_ext.anchor_y = (int32_t)(((int64_t)orb_ext.anchor_y * pq8) >> 8);
            }
            StagedProjectile orb = {0};
            bool orb_built = false;
            HcStatus st = build_billboard_proj(native, matrix, window, kind, draw_pos, orb_ext,
                                               false, head_sprite, 1u, 0, &orb, &orb_built);
            if (st != HC_OK) return st;
            if (orb_built) insert_nearest_proj(other_list, &other_count, cap, &orb);
        } else if (!built && kind != HC_PROJ_VISUAL_ROCKET) {
            bool bb_built = false;
            HcStatus st = build_billboard_proj(native, matrix, window, kind, draw_pos, extent,
                                               (slot->flags & HC_PROJ_FLAG_STREAK) != 0,
                                               sprite_index, 0u, max_px_override, &cand, &bb_built);
            if (st != HC_OK) return st;
            if (bb_built) {
#ifndef HC_RENDER_PROBE_COMBINED
                if (kind == HC_PROJ_VISUAL_FLAMETHROWER) {
                    if (flame_cap && (!young_flame || !flame_clusters_existing(flame_list, flame_count, &cand)))
                        insert_nearest_proj(flame_list, &flame_count, flame_cap, &cand);
                } else {
                    insert_nearest_proj(other_list, &other_count, cap, &cand);
                }
#else
                (void)young_flame;
                (void)flame_cap;
                insert_nearest_proj(other_list, &other_count, cap, &cand);
#endif
            }
        }
    }

    unsigned emit_cap = cap;
    if (flame_count && flame_stream_mode) {
        const unsigned desired = other_count + flame_count;
        unsigned max_allowed = HC_SATURN_PROJ_MAX_PER_VIEW;
        if (available < max_allowed) max_allowed = (unsigned)available;
        if (desired > emit_cap) emit_cap = desired < max_allowed ? desired : max_allowed;
    }

#ifdef HC_RENDER_PROBE_SKYBOX
    /* Bound extra hardware synchronization. Keep trails, smoke, distant
       overflow and other formats on their normal VDP1 path. */
    static HcSkyGlow heads[HC_VIEWS][2];
    unsigned head_count = 0;
#endif
    unsigned emitted = 0u;
    const unsigned lists_n[2] = {other_count, flame_count};
    const StagedProjectile *lists[2] = {other_list, flame_list};
    for (unsigned l = 0; l < 2u; ++l) {
        for (unsigned i = 0; i < lists_n[l] && emitted < emit_cap; ++i) {
            const StagedProjectile *c = &lists[l][i];
            const HcSaturnProjectileSprite *spr = &layer->frames[c->sprite_index];
            jo_vdp1_command command = {0};
            if (c->is_streak) {
                command.ctrl = JO_VDP1_CMD_DISTORTED_SPRITE;
                command.xa = c->xa; command.ya = c->ya;
                command.xb = c->xb; command.yb = c->yb;
                command.xc = c->xc; command.yc = c->yc;
                command.xd = c->xd; command.yd = c->yd;
            } else {
                command.ctrl = (uint16_t)(JO_VDP1_CMD_SCALED_SPRITE | (c->flip_bits & 0x0030u));
                command.xa = c->xa; command.ya = c->ya;
                command.xc = c->xc; command.yc = c->yc;
            }
            command.pmod = spr->pmod;
            command.colr = spr->lut;
            command.srca = spr->address;
            command.size = spr->size;
            const int key = (int)c->depth + __jo_vdp1_depth_bias;
#ifdef HC_RENDER_PROBE_SKYBOX
            if (!c->is_streak && l == 0u && head_count < 2u && hc_saturn_skybox_active() &&
                spr->pmod == proj_pmod(HC_PROJ_TEX_CLUT4,HC_PROJ_BLEND_HALF)) {
                bool luminous = false;
                for (unsigned j = HC_PROJ_VISUAL_PLASMA_PISTOL_TAP; j <= HC_PROJ_VISUAL_FUEL_ROD; ++j) {
                    const HcSaturnProjectileSlotState *slot = &layer->slots[j];
                    if (slot->ready && slot->first_frame == c->sprite_index) luminous = true;
                }
                const int width = c->xc - c->xa + 1, height = c->yc - c->ya + 1;
                if (luminous && width > 0 && width <= 36 && height > 0 && height <= 36) {
                    HcSkyGlow *g = &heads[view][head_count++];
                    *g = (HcSkyGlow){(int16_t)(c->xa + window->origin_x), (int16_t)(c->ya + window->origin_y),
                        spr->address, spr->lut, (uint8_t)width, (uint8_t)height,
                        (uint8_t)((spr->size >> 8) * 8u), (uint8_t)spr->size, 0u, 0u};
                    HcStatus glow = hc_saturn_scene_paint(hc_sky_paint_glow,g,
                        key < 0 ? 0u : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
                    if (glow != HC_OK) return glow;
                    ++emitted;
                    continue;
                }
            }
#endif
            HcStatus status = hc_saturn_scene_append(&command,
                key < 0 ? 0u : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
            if (status != HC_OK) return status;
            ++emitted;
        }
    }
    if (staged_count) *staged_count = emitted;
    return HC_OK;
}

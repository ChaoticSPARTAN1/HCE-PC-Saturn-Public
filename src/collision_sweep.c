#include "hc/collision_sweep.h"
#include "collision_wire_impl.h"
#include <string.h>

#define LEAF_FLAG UINT32_C(0x80000000)
#define SOLID_NODE UINT32_MAX
#define DISTANCE_SCALE INT64_C(1048576)
#define DISTANCE_MASK UINT64_C(1048575)
#define NORMAL_SCALE INT64_C(1073741824)
#define SWEEP_BEVEL_DEPTH 96u
#define SWEEP_BEVEL_STACK 128u
#define SWEEP_BEVEL_NEAR 24u
#define SWEEP_FRONT_BIT UINT32_C(0x80000000)

static inline uint32_t abs32_u(int32_t value) {
    return value < 0 ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
}

static inline uint64_t magnitude(int32_t value) {
    return (uint64_t)abs32_u(value);
}

static inline uint64_t magnitude64(int64_t value) {
    return value < 0 ? (uint64_t)(-(value + 1)) + 1u : (uint64_t)value;
}

#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
static uint64_t ceil_sqrt(uint64_t value) {
    uint64_t remainder = value;
    uint64_t root = 0;
    uint64_t bit = UINT64_C(1) << 62;
    while (bit > remainder) bit >>= 2;
    while (bit != 0) {
        if (remainder >= root + bit) {
            remainder -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return root + (remainder != 0);
}

static inline unsigned msb_u32(uint32_t v) {
    unsigned b = 0;
    if (v >= 0x10000u) { v >>= 16; b += 16u; }
    if (v >= 0x100u)   { v >>= 8;  b += 8u;  }
    if (v >= 0x10u)    { v >>= 4;  b += 4u;  }
    if (v >= 0x4u)     { v >>= 2;  b += 2u;  }
    if (v >= 0x2u)     { b += 1u; }
    return b;
}

/* Exact floor/ceil of (num * HC_SWEEP_ONE) / den for 0 <= num <= den without
   64-bit software division (___divdi3/___udivdi3). */
#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
static uint32_t ratio_q16_slow(uint64_t num, uint64_t den, int round_up) {
    if (num >= den) return HC_SWEEP_ONE;
    if (!num) return 0u;
    /* Guard extreme synthetic inputs near 2^48 where (num << 16) could overflow. */
    if (den >= (UINT64_C(1) << 47)) {
        while (num > 65535u || den > UINT32_MAX) {
            if (round_up) {
                num = (num + 1u) >> 1;
                den >>= 1;
                if (!den) return HC_SWEEP_ONE;
            } else {
                num >>= 1;
                den = (den + 1u) >> 1;
            }
        }
        uint32_t n32 = (uint32_t)num << 16;
        uint32_t d32 = (uint32_t)den;
        uint32_t q = n32 / d32;
        if (round_up && q * d32 != n32) ++q;
        return q > HC_SWEEP_ONE ? HC_SWEEP_ONE : q;
    }
    uint32_t hi = (uint32_t)(den >> 32);
    unsigned s = hi ? 32u + msb_u32(hi) : msb_u32((uint32_t)den);
    unsigned shift = s > 15u ? s - 15u : 0u;
    uint32_t d16 = (uint32_t)(den >> shift);
    uint32_t n16 = (uint32_t)(num >> shift);
    uint32_t q = n16 >= d16 ? HC_SWEEP_ONE : ((n16 << 16) / d16);
    uint64_t target = num << 16;
    uint64_t prod = hi ? ((uint64_t)q * (uint32_t)den + (((uint64_t)(q * hi)) << 32))
                       : ((uint64_t)q * (uint32_t)den);
    while (prod > target) {
        --q;
        prod -= den;
    }
    while (target - prod >= den) {
        ++q;
        prod += den;
    }
    if (round_up && prod < target) ++q;
    return q > HC_SWEEP_ONE ? HC_SWEEP_ONE : q;
}

static inline uint32_t ratio_q16(uint64_t num, uint64_t den, int round_up) {
    if (num <= 65535u && den <= UINT32_MAX) {
        if (!num) return 0u;
        if (num >= den) return HC_SWEEP_ONE;
        uint32_t n32 = (uint32_t)num << 16;
        uint32_t d32 = (uint32_t)den;
        uint32_t q = n32 / d32;
        if (round_up && q * d32 != n32) ++q;
        return q;
    }
    return ratio_q16_slow(num, den, round_up);
}

/* Exact 64-bit unsigned division without ___udivdi3/___umoddi3 (used only in
   hc_collision_point_contact on projectile/grenade world impacts). */
#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
static uint64_t udiv64_exact(uint64_t num, uint64_t den, uint64_t *rem_out) {
    if (!den || num < den) {
        if (rem_out) *rem_out = num;
        return 0u;
    }
    if (num <= UINT32_MAX) {
        uint32_t n32 = (uint32_t)num;
        uint32_t d32 = (uint32_t)den;
        uint32_t q = n32 / d32;
        if (rem_out) *rem_out = n32 - q * d32;
        return q;
    }
    uint32_t nhi = (uint32_t)(num >> 32);
    uint32_t dhi = (uint32_t)(den >> 32);
    unsigned nb = nhi ? 32u + msb_u32(nhi) : msb_u32((uint32_t)num);
    unsigned db = dhi ? 32u + msb_u32(dhi) : msb_u32((uint32_t)den);
    unsigned shift = nb - db;
    uint64_t q = 0u;
    uint64_t rem = num;
    uint64_t sub = den << shift;
    for (;;) {
        q <<= 1;
        if (rem >= sub) {
            rem -= sub;
            q |= 1u;
        }
        if (!shift) break;
        --shift;
        sub >>= 1;
    }
    if (rem_out) *rem_out = rem;
    return q;
}

typedef struct {
    const uint8_t *planes;
    const uint8_t *errors;
    const uint8_t *nodes;
    const uint8_t *pairs;
    uint32_t node_count;
    uint8_t version;
    uint8_t plane_stride;
    uint8_t aligned16;
} HcWireFast;

static inline HcWireFast wire_fast_init(const HcCollisionWireView *view) {
    HcWireFast f;
    f.version = view->data[7];
    f.plane_stride = (uint8_t)hc_wire_plane_stride(f.version);
    size_t header = f.version == 3u ? HC_WIRE_PACKED_HEADER : HC_WIRE_HEADER;
    f.planes = view->data + header;
    f.errors = f.version == 3u ? (f.planes + (size_t)view->plane_count * HC_WIRE_PACKED_PLANE) : NULL;
    f.nodes = view->data + view->node_offset;
    f.pairs = f.version == 3u ? (f.nodes + (size_t)view->node_count * HC_WIRE_PACKED_NODE) : NULL;
    f.node_count = view->node_count;
#ifdef __sh__
    f.aligned16 = (uint8_t)(((uintptr_t)view->data & 1u) == 0u);
#else
    f.aligned16 = 0u;
#endif
    return f;
}

static inline uint32_t fast_u16_aligned(const uint8_t *p) {
#ifdef __sh__
    return *(const uint16_t *)p;
#else
    return ((uint32_t)p[0] << 8) | p[1];
#endif
}

static inline int32_t fast_s32_aligned(const uint8_t *p) {
#ifdef __sh__
    const uint16_t *w = (const uint16_t *)p;
    return (int32_t)(((uint32_t)w[0] << 16) | w[1]);
#else
    return hc_wire_s32(p);
#endif
}

static inline uint32_t fast_u32_aligned(const uint8_t *p) {
#ifdef __sh__
    const uint16_t *w = (const uint16_t *)p;
    return ((uint32_t)w[0] << 16) | w[1];
#else
    return hc_wire_u32(p);
#endif
}

#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
static HcCollisionPlane wire_fast_plane_slow(const HcWireFast *f, uint32_t index) {
    const uint8_t *p = f->planes + (size_t)index * f->plane_stride;
    HcCollisionPlane plane = {
        {hc_wire_s32(p), hc_wire_s32(p + 4), hc_wire_s32(p + 8)},
        hc_wire_s32(p + 12), 0u
    };
    if (f->version == 3u) {
        const uint32_t ei = ((uint32_t)p[16] << 8) | p[17];
        plane.error_q46 = hc_wire_u32(f->errors + (size_t)ei * 4u);
    } else {
        plane.error_q46 = hc_wire_u32(p + 16);
        if (f->version == 1u) plane.error_q46 = (plane.error_q46 << 32) | hc_wire_u32(p + 20);
    }
    return plane;
}

static inline HcCollisionPlane wire_fast_plane(const HcWireFast *f, uint32_t index) {
#ifdef __sh__
    if (f->version != 3u || !f->aligned16) return wire_fast_plane_slow(f, index);
#else
    if (f->version != 3u) return wire_fast_plane_slow(f, index);
#endif
    const uint8_t *p = f->planes + (size_t)index * HC_WIRE_PACKED_PLANE;
    HcCollisionPlane plane = {
        {fast_s32_aligned(p), fast_s32_aligned(p + 4), fast_s32_aligned(p + 8)},
        fast_s32_aligned(p + 12),
        fast_u32_aligned(f->errors + (size_t)fast_u16_aligned(p + 16) * 4u)
    };
    return plane;
}

#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
static HcCollisionNode wire_fast_node_slow(const HcWireFast *f, uint32_t index) {
    if (f->version == 3u) {
        const uint8_t *p = f->nodes + (size_t)index * HC_WIRE_PACKED_NODE;
        const uint32_t kind = ((uint32_t)p[0] << 8) | p[1];
        const uint32_t value = ((uint32_t)p[2] << 8) | p[3];
        uint32_t back, front;
        switch (kind >> 14) {
        case 0u: back = index + 1u; front = hc_wire_child(value, f->node_count); break;
        case 1u: back = hc_wire_child(value, f->node_count); front = index + 1u; break;
        case 2u: back = UINT32_MAX; front = hc_wire_child(value, f->node_count); break;
        default:
            p = f->pairs + (size_t)value * HC_WIRE_CHILD_PAIR;
            back = hc_wire_child(((uint32_t)p[0] << 8) | p[1], f->node_count);
            front = hc_wire_child(((uint32_t)p[2] << 8) | p[3], f->node_count);
            break;
        }
        return (HcCollisionNode){kind & HC_WIRE_PLANE_MASK, back, front};
    }
    if (f->version == 2u) {
        const uint8_t *p = f->nodes + (size_t)index * 6u;
        return (HcCollisionNode){((uint32_t)p[0] << 8) | p[1],
            hc_wire_child(((uint32_t)p[2] << 8) | p[3], f->node_count),
            hc_wire_child(((uint32_t)p[4] << 8) | p[5], f->node_count)};
    }
    {
        const uint8_t *p = f->nodes + (size_t)index * 12u;
        return (HcCollisionNode){hc_wire_u32(p), hc_wire_u32(p + 4), hc_wire_u32(p + 8)};
    }
}

static inline HcCollisionNode wire_fast_node(const HcWireFast *f, uint32_t index) {
#ifdef __sh__
    if (f->version != 3u || !f->aligned16) return wire_fast_node_slow(f, index);
#else
    if (f->version != 3u) return wire_fast_node_slow(f, index);
#endif
    const uint8_t *p = f->nodes + (size_t)index * HC_WIRE_PACKED_NODE;
    uint32_t kind = fast_u16_aligned(p);
    uint32_t value = fast_u16_aligned(p + 2);
    uint32_t back, front;
    switch (kind >> 14) {
    case 0u:
        back = index + 1u;
        front = hc_wire_child(value, f->node_count);
        break;
    case 1u:
        back = hc_wire_child(value, f->node_count);
        front = index + 1u;
        break;
    case 2u:
        back = UINT32_MAX;
        front = hc_wire_child(value, f->node_count);
        break;
    default:
        p = f->pairs + (size_t)value * HC_WIRE_CHILD_PAIR;
        back = hc_wire_child(fast_u16_aligned(p), f->node_count);
        front = hc_wire_child(fast_u16_aligned(p + 2), f->node_count);
        break;
    }
    return (HcCollisionNode){kind & HC_WIRE_PLANE_MASK, back, front};
}

#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
HcStatus hc_collision_sweep_cache_lengths(HcSweepScratch *scratch, const HcCollisionWireView *view,
                                         HcSweepPlaneLength *entries, size_t count) {
    if (!scratch || !view || !view->data || !entries || !count || (count & (count - 1)) ||
        count > SIZE_MAX / sizeof(*entries)) return HC_INVALID_ARGUMENT;
    memset(entries, 0, count * sizeof(*entries));
    scratch->plane_lengths = entries;
    scratch->plane_length_count = count;
    scratch->plane_length_source = view->data;
    scratch->branches = NULL;
    scratch->branch_count = 0;
    scratch->prefixes = NULL;
    scratch->ray_nodes = NULL;
    scratch->sphere_scale_q10 = 0;
    /* The verified view stays immutable for this cache binding. Enclose
       every normal with a single upward-rounded scale, computed once. */
    if (view->data[7]==3u) {
        const HcWireFast wf=wire_fast_init(view);
        uint64_t largest=0;
        for (uint32_t i=0; i<view->plane_count; ++i) {
            HcCollisionPlane p=wire_fast_plane(&wf,i);
            const int64_t x=p.normal[0], y=p.normal[1], z=p.normal[2];
            const uint64_t squared=(uint64_t)(x*x+y*y+z*z);
            if (squared>largest) largest=squared;
        }
        scratch->sphere_scale_q10=(uint32_t)((ceil_sqrt(largest)+1048575u)>>20);
    }
    return HC_OK;
}

HcStatus hc_collision_sweep_cache_branches(HcSweepScratch *scratch, HcSweepBranch *entries, size_t count)
{
    if (!scratch || !scratch->plane_length_source || !entries || !count ||
        (count & (count-1u)) || count > SIZE_MAX / sizeof(*entries)) return HC_INVALID_ARGUMENT;
    memset(entries,0,count*sizeof(*entries));
    scratch->branches = entries;
    scratch->branch_count = count;
    return HC_OK;
}

/* hc_collision_plane_validate bounds the L1 norm by 2^31. After the
   Q20 shift a Q16 step on every axis costs at most 2048 Q26 units.
   Reserve a strict separation for both endpoints, body extent and the
   bevel near threshold. All other cases still use exact classification. */
static inline uint32_t absolute_delta(int32_t a, int32_t b)
{
    return a >= b ? (uint32_t)a-(uint32_t)b : (uint32_t)b-(uint32_t)a;
}

static inline uint32_t box_extent(HcCollisionPoint start, HcCollisionPoint end, uint32_t height)
{
    const uint32_t x=absolute_delta(start.x,end.x), y=absolute_delta(start.y,end.y);
    const uint32_t z=absolute_delta(start.z,end.z);
    uint32_t d=x>y ? x : y;
    if (z>d) d=z;
    return d>UINT32_MAX-height ? UINT32_MAX : d+height;
}

static inline int inside_branch(const HcSweepBranch *entry, uint32_t node,
                                HcCollisionPoint point, uint32_t extent)
{
    if (entry->node != node || entry->reach <= extent) return 0;
    uint32_t r=entry->reach-extent;
    return absolute_delta(point.x,entry->origin.x) <= r &&
           absolute_delta(point.y,entry->origin.y) <= r &&
           absolute_delta(point.z,entry->origin.z) <= r;
}

static inline void remember_branch(HcSweepBranch *entry, uint32_t node, uint32_t child, uint32_t edge,
                                   HcCollisionPoint point, int64_t clearance)
{
    uint64_t reach=(uint64_t)(clearance-1)>>11;
    if (reach>INT32_MAX || !reach) return;
    *entry=(HcSweepBranch){point,node,child,edge,(uint32_t)reach};
}

static inline uint32_t normal_length(const HcCollisionPlane *plane, uint32_t id,
                                     HcSweepPlaneLength *entries, size_t mask) {
    HcSweepPlaneLength *entry = entries ? &entries[id & mask] : NULL;
    if (entry && entry->ceiling && entry->plane == id) return entry->ceiling;
    /* Fast shortcut for axis-aligned BSP planes (skips 64-bit ceil_sqrt). */
    const int32_t nx = plane->normal[0], ny = plane->normal[1], nz = plane->normal[2];
    uint32_t length;
    if (!nx && !ny) length = abs32_u(nz);
    else if (!ny && !nz) length = abs32_u(nx);
    else if (!nx && !nz) length = abs32_u(ny);
    else {
        const uint64_t x = (uint64_t)abs32_u(nx);
        const uint64_t y = (uint64_t)abs32_u(ny);
        const uint64_t z = (uint64_t)abs32_u(nz);
        length = (uint32_t)ceil_sqrt(x * x + y * y + z * z);
    }
    if (entry) *entry = (HcSweepPlaneLength){id, length};
    return length;
}

static inline int64_t floor_div_q20(int64_t distance) {
#if defined(__GNUC__)
    /* Two's-complement arithmetic right shift rounds toward -infinity,
       matching floor(distance / 2^20) with zero branch or division. */
    return distance >> 20;
#else
    return distance / DISTANCE_SCALE - (distance % DISTANCE_SCALE < 0);
#endif
}

static inline __attribute__((always_inline)) int64_t distance_q26_nd(
    const int32_t n[3], int32_t d, HcCollisionPoint point) {
    const int64_t dot = (int64_t)n[0] * point.x +
        (int64_t)n[1] * point.y +
        (int64_t)n[2] * point.z;
    return floor_div_q20(dot) - ((int64_t)d * 1024);
}

static inline int64_t distance_q26(const HcCollisionPlane *plane, HcCollisionPoint point) {
    return distance_q26_nd(plane->normal, plane->distance, point);
}

static inline __attribute__((always_inline)) void distance_q26_pair_nd(
    const int32_t n[3], int32_t d,
    HcCollisionPoint start, HcCollisionPoint end,
    int64_t *from_out, int64_t *to_out) {
    const int64_t d10 = (int64_t)d * 1024;
    const int64_t df = (int64_t)n[0] * start.x +
        (int64_t)n[1] * start.y +
        (int64_t)n[2] * start.z;
    const int64_t dt = (int64_t)n[0] * end.x +
        (int64_t)n[1] * end.y +
        (int64_t)n[2] * end.z;
    *from_out = floor_div_q20(df) - d10;
    *to_out   = floor_div_q20(dt) - d10;
}

static inline void distance_q26_pair(const HcCollisionPlane *plane, HcCollisionPoint start,
                                     HcCollisionPoint end, int64_t *from_out, int64_t *to_out) {
    distance_q26_pair_nd(plane->normal, plane->distance, start, end, from_out, to_out);
}

static inline int64_t ceil_distance_q26(uint64_t value) {
    return (int64_t)((value >> 20) + ((value & DISTANCE_MASK) != 0u));
}

static inline int64_t plane_uncertainty_q26(const HcCollisionPlane *plane) {
    /* abs(nx)+abs(ny)+abs(nz) <= 3 * 2^30 < UINT32_MAX, fits in pure uint32_t. */
    const uint32_t norm_l1 = abs32_u(plane->normal[0]) + abs32_u(plane->normal[1]) +
                             abs32_u(plane->normal[2]);
    int64_t u = 1 + (int64_t)((norm_l1 >> 20) + ((norm_l1 & 1048575u) != 0u));
    if (plane->error_q46) u += ceil_distance_q26(plane->error_q46);
    return u;
}

HcStatus hc_collision_sweep_cache_prefixes(HcSweepScratch *scratch, HcSweepPrefix *prefixes)
{
    if (!scratch || !scratch->plane_length_source || !prefixes) return HC_INVALID_ARGUMENT;
    memset(prefixes, 0, HC_SWEEP_PREFIX_COUNT * sizeof(*prefixes));
    scratch->prefixes = prefixes;
    return HC_OK;
}

/* A two-unit cube around its center contains every starting point with
   this key. The query must fit another two units, including the larger
   bevel cutoff. Validated plane normals have L1 <= 2^31, so a unit on
   each axis costs <= 2^27 at Q26. The strict test excludes contact,
   clipping, a second child and any bevel contribution at both endpoints. */
static void find_prefix(HcSweepPrefix *slot, const HcWireFast *wf,
                        uint32_t x, uint32_t y, uint32_t z)
{
    const HcCollisionPoint center = {
        (int32_t)(x << 17) + HC_SWEEP_ONE,
        (int32_t)(y << 17) + HC_SWEEP_ONE,
        (int32_t)(z << 17) + HC_SWEEP_ONE
    };
    uint32_t child=0, steps=0;
    while (steps < SWEEP_BEVEL_DEPTH && !(child & LEAF_FLAG)) {
        const HcCollisionNode node = wire_fast_node(wf, child);
        const HcCollisionPlane plane = wire_fast_plane(wf, node.plane);
        const int64_t distance = distance_q26(&plane, center);
        const int64_t guard = plane_uncertainty_q26(&plane) + (INT64_C(3) << 27);
        if (distance > guard) child=node.front;
        else if (distance < -guard) child=node.back;
        else break;
        ++steps;
    }
    *slot=(HcSweepPrefix){x,y,z,child,steps+1u};
}

static int body_fits(HcCollisionPoint point, HcSweepBody body) {
    return point.x >= INT32_MIN + body.radius && point.x <= INT32_MAX - body.radius &&
           point.y >= INT32_MIN + body.radius && point.y <= INT32_MAX - body.radius &&
           point.z <= INT32_MAX - body.height;
}

/* Clip an interval to the conservative positive side of the affine signed
   distance. Both distances are from the original segment endpoints. Round
   interval boundaries outward so a sub-tick solid cannot be skipped. */
#ifdef __sh__
__attribute__((noinline))
#endif
static int clip_positive(HcSweepInterval *interval, int64_t from, int64_t to,
                                uint32_t plane, int8_t normal_sign) {
    if (from >= 0) {
        if (to >= 0) return 1;
        if (from == 0) {
            interval->upper = 0u;
            return interval->lower == 0u;
        }
        uint32_t upper = ratio_q16((uint64_t)from, (uint64_t)(from - to), 1);
        if (upper < interval->upper) interval->upper = upper;
        return interval->lower <= interval->upper;
    }
    if (to < 0) return 0;
    {
        uint32_t lower = to == 0 ? HC_SWEEP_ONE
                                 : ratio_q16((uint64_t)(-from), (uint64_t)(to - from), 0);
        if (lower > interval->upper) return 0;
        if (lower >= interval->lower) {
            interval->lower = lower;
            interval->entry_plane = plane;
            interval->entry_normal_sign = normal_sign;
        }
        return 1;
    }
}

static inline int interval_pruned(const HcSweepHit *result, const HcSweepInterval *iv) {
    return result->hit && (iv->lower > result->fraction ||
        (iv->lower == result->fraction && (!result->normal_valid || iv->entry_normal_sign != 0)));
}

typedef struct {
    int32_t normal[3];
    int64_t from, to, err;
    uint32_t plane;
} HcSweepNearPlane;

#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
static void normalize_bevel_q30(int64_t ax, int64_t ay, int64_t az, uint64_t len, int32_t out[3]) {
    if (!len) {
        out[0] = out[1] = out[2] = 0;
        return;
    }
    while (len > 32767u) {
        ax >>= 1;
        ay >>= 1;
        az >>= 1;
        len >>= 1;
    }
    if (!len) len = 1u;
    const int32_t d = (int32_t)len;
    const int32_t c[3] = {(int32_t)ax, (int32_t)ay, (int32_t)az};
    for (unsigned k = 0; k < 3u; ++k) {
        int32_t q = (c[k] * 32768) / d;
        if (q > 32768) q = 32768;
        else if (q < -32768) q = -32768;
        out[k] = q * 32768;
    }
}

/* Clip a candidate SOLID_NODE hit against exact pairwise bevel planes
   (a_i + a_j) for acute-wedge ancestor half-spaces (dot(a_i, a_j) < 0).
   Every point q in the unexpanded solid leaf satisfies a_i.q <= b_i and
   a_j.q <= b_j, hence (a_i + a_j).q <= b_i + b_j. This eliminates phantom
   walls projected by shallow BSP wedges without ever missing a real hit,
   and provides the true bevel entry fraction and normal when entering an
   acute edge cleanly from outside. */
#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
static int solid_leaf_clip_bevels(const HcWireFast *wf, HcCollisionPoint start,
                                  HcCollisionPoint end, int stationary, HcSweepBody body,
                                  HcSweepInterval *interval, const uint32_t *path_edges,
                                  unsigned depth, int32_t bevel_normal[3], int *use_bevel_normal) {
    HcSweepNearPlane near[SWEEP_BEVEL_NEAR];
    unsigned n = 0;
    const int64_t near_threshold = -(((int64_t)body.height + (int64_t)body.radius) << 11);
    *use_bevel_normal = 0;
    for (unsigned k = 0; k < depth; ++k) {
        const uint32_t edge = path_edges[k];
        if (edge == UINT32_MAX) continue;
        const uint32_t plane_idx = edge & ~SWEEP_FRONT_BIT;
        const int is_front = (edge & SWEEP_FRONT_BIT) != 0;
        const HcCollisionPlane pl = wire_fast_plane(wf, plane_idx);
        int64_t raw_from, raw_to;
        if (stationary) {
            raw_from = raw_to = distance_q26(&pl, start);
        } else {
            distance_q26_pair(&pl, start, end, &raw_from, &raw_to);
        }
        const int64_t from = is_front ? -raw_from : raw_from;
        const int64_t to = is_front ? -raw_to : raw_to;
        unsigned slot;
        if (from < near_threshold && to < near_threshold) continue;
        if (n == SWEEP_BEVEL_NEAR) {
            unsigned worst = 0;
            int64_t worst_max = near[0].from > near[0].to ? near[0].from : near[0].to;
            int64_t cur_max = from > to ? from : to;
            for (unsigned m = 1; m < SWEEP_BEVEL_NEAR; ++m) {
                int64_t mm = near[m].from > near[m].to ? near[m].from : near[m].to;
                if (mm < worst_max) { worst_max = mm; worst = m; }
            }
            if (cur_max <= worst_max) continue;
            slot = worst;
        } else {
            slot = n++;
        }
        near[slot].normal[0] = is_front ? -pl.normal[0] : pl.normal[0];
        near[slot].normal[1] = is_front ? -pl.normal[1] : pl.normal[1];
        near[slot].normal[2] = is_front ? -pl.normal[2] : pl.normal[2];
        near[slot].from = from;
        near[slot].to = to;
        near[slot].plane = plane_idx;
        near[slot].err = plane_uncertainty_q26(&pl);
    }
    for (unsigned i = 0; i < n; ++i) {
        for (unsigned j = i + 1; j < n; ++j) {
            if (near[i].from + near[j].from <= 0 && near[i].to + near[j].to <= 0) continue;
            const int64_t dot =
                (int64_t)near[i].normal[0] * near[j].normal[0] +
                (int64_t)near[i].normal[1] * near[j].normal[1] +
                (int64_t)near[i].normal[2] * near[j].normal[2];
            if (dot >= 0) continue;
            const int64_t ax = (int64_t)near[i].normal[0] + near[j].normal[0];
            const int64_t ay = (int64_t)near[i].normal[1] + near[j].normal[1];
            const int64_t az = (int64_t)near[i].normal[2] + near[j].normal[2];
            const uint64_t ux = magnitude64(ax), uy = magnitude64(ay), uz = magnitude64(az);
            const int32_t zc = az < 0 ? body.height - body.radius : body.radius;
            /* Exact lower bound (max_axis and Cauchy-Schwarz) skips ceil_sqrt when pair cannot clip. */
            uint64_t min_len = ux >= uy ? (ux >= uz ? ux : uz) : (uy >= uz ? uy : uz);
            const uint64_t cs_len = ((ux + uy + uz) * UINT64_C(37837)) >> 16;
            if (cs_len > min_len) min_len = cs_len;
            int64_t min_sup = (int64_t)(min_len * (uint32_t)body.radius) - az * (int64_t)zc;
            if (min_sup < 0) min_sup = 0;
            const int64_t min_margin = near[i].err + near[j].err + 2 + ceil_distance_q26((uint64_t)min_sup);
            if (near[i].from + near[j].from <= min_margin && near[i].to + near[j].to <= min_margin)
                continue;
            const uint64_t len_sum = ceil_sqrt(ux * ux + uy * uy + uz * uz);
            int64_t support = (int64_t)(len_sum * (uint32_t)body.radius) - az * (int64_t)zc;
            if (support < 0) support = 0;
            const int64_t margin_sum = near[i].err + near[j].err + 2 +
                ceil_distance_q26((uint64_t)support);
            const int64_t s_from = margin_sum - (near[i].from + near[j].from);
            const int64_t s_to = margin_sum - (near[i].to + near[j].to);
            if (s_from < 0 && s_to < 0) return 0;
            if (s_from < 0) {
                const uint32_t lower = ratio_q16((uint64_t)(-s_from),
                                                 (uint64_t)(s_to - s_from), 0);
                if (lower > interval->upper) return 0;
                if (lower > interval->lower || (lower == interval->lower && interval->entry_normal_sign == 0)) {
                    interval->lower = lower;
                    if (len_sum) {
                        interval->entry_plane = near[i].from >= near[j].from ? near[i].plane : near[j].plane;
                        interval->entry_normal_sign = 1;
                        normalize_bevel_q30(ax, ay, az, len_sum, bevel_normal);
                        *use_bevel_normal = 1;
                    } else {
                        interval->entry_normal_sign = 0;
                        *use_bevel_normal = 0;
                    }
                }
            } else if (s_to < 0) {
                const uint32_t upper = ratio_q16((uint64_t)s_from,
                                                 (uint64_t)(s_from - s_to), 1);
                if (upper < interval->upper) interval->upper = upper;
                if (interval->lower > interval->upper) return 0;
            }
        }
    }
    return interval->lower <= interval->upper;
}

HcStatus hc_collision_sweep_cache_rays(HcSweepScratch *scratch, HcSweepRayNode *nodes)
{
    if (!scratch || !scratch->plane_length_source || !nodes) return HC_INVALID_ARGUMENT;
    memset(nodes, 0, HC_SWEEP_RAY_COUNT * sizeof(*nodes));
    scratch->ray_nodes=nodes;
    return HC_OK;
}

/* Keep the hit path free of packed reads. The complete node key prevents
   a hash collision from reusing a different plane or pair of children. */
static __attribute__((noinline)) void fill_ray_node(const HcWireFast *wf,
                                                   uint32_t index, HcSweepRayNode *dst)
{
    const HcCollisionNode n=wire_fast_node(wf,index);
    const HcCollisionPlane p=wire_fast_plane(wf,n.plane);
    *dst=(HcSweepRayNode){index+1u,{p.normal[0],p.normal[1],p.normal[2]},
                          p.distance,n.back,n.front,(uint16_t)n.plane,
                          (uint16_t)plane_uncertainty_q26(&p)};
}

int hc_collision_box_empty(const HcCollisionWireView *view, HcSweepScratch *scratch,
                           HcCollisionPoint low, HcCollisionPoint high)
{
    if (!view || !scratch || !view->data || !view->node_count || !scratch->intervals ||
        !scratch->interval_capacity || low.x>high.x || low.y>high.y || low.z>high.z) return 0;
    const HcWireFast wf=wire_fast_init(view);
    HcSweepRayNode *nodes=wf.version==3u && scratch->plane_length_source==view->data
                          ? scratch->ray_nodes : NULL;
    uint32_t stack[12], top=0, index=0;
    uint32_t remaining=scratch->visit_limit<48 ? scratch->visit_limit : 48;
    for (;;) {
        if (index==SOLID_NODE) return 0;
        if (index & LEAF_FLAG) {
            if (!top) return 1;
            index=stack[--top];
            continue;
        }
        if (!remaining--) return 0;
        HcSweepRayNode temp, *n;
        if (nodes) {
            n=&nodes[index & (HC_SWEEP_RAY_COUNT-1u)];
            if (n->key!=index+1u) fill_ray_node(&wf,index,n);
        } else {
            if (wf.version!=3u) return 0;
            fill_ray_node(&wf,index,&temp);
            n=&temp;
        }
        HcCollisionPoint a=low, b=high;
        if (n->normal[0]<0) { a.x=high.x; b.x=low.x; }
        if (n->normal[1]<0) { a.y=high.y; b.y=low.y; }
        if (n->normal[2]<0) { a.z=high.z; b.z=low.z; }
        int64_t minimum,maximum;
        distance_q26_pair_nd(n->normal,n->distance,a,b,&minimum,&maximum);
        /* A box encloses every sphere and segment. Keep both sides in the
           uncertainty band, including two Q26 units for rounded support. */
        const int32_t guard=(int32_t)n->margin+2;
        if (minimum>guard) index=n->front;
        else if (maximum < -guard) index=n->back;
        else {
            if (n->back==SOLID_NODE || n->front==SOLID_NODE) return 0;
            if (n->front & LEAF_FLAG) index=n->back;
            else if (n->back & LEAF_FLAG) index=n->front;
            else {
                if (top>=12 || top>=scratch->interval_capacity) return 0;
                stack[top++]=n->front;
                index=n->back;
            }
        }
    }
}

/* A chassis only needs to know whether any solid is reachable. The
   center moves linearly. Enclose both endpoints and take both branches
   whenever the interval could touch a splitter. Leave precise contacts,
   bevels and exceptional conditions to hc_collision_sweep. */
int hc_collision_sphere_empty(const HcCollisionWireView *view, HcSweepScratch *scratch,
                              HcCollisionPoint a, HcCollisionPoint b, int32_t radius)
{
    if (!view || !view->data || view->data[7]!=3u || !view->node_count || !scratch ||
        !scratch->intervals || !scratch->interval_capacity || scratch->visit_limit<128u ||
        !scratch->ray_nodes || scratch->plane_length_source!=view->data ||
        radius<=0 || radius>HC_SWEEP_ONE) return 0;
    const HcSweepBody sphere={radius,2*radius};
    if (!body_fits(a,sphere) || !body_fits(b,sphere)) return 0;
    a.z+=radius;
    b.z+=radius;
    const HcWireFast wire=wire_fast_init(view);
    HcSweepRayNode *nodes=scratch->ray_nodes;
    uint32_t stack[8], top=0, index=0, remaining=48;
    /* The product bounds the radius in Q26. Allow two more units for
       the floor and ceiling operations in the detailed sweep. */
    const uint32_t scale=scratch->sphere_scale_q10;
    if (!scale || scale>2048u) return 0;
    const int32_t outer=radius*(int32_t)scale+2;
    for (;;) {
        if (index==SOLID_NODE || !remaining--) return 0;
        if (index & LEAF_FLAG) {
            if (!top) return 1;
            index=stack[--top];
            continue;
        }
        HcSweepRayNode *n=&nodes[index & (HC_SWEEP_RAY_COUNT-1u)];
        if (n->key!=index+1u) fill_ray_node(&wire,index,n);
        int64_t start, end;
        distance_q26_pair_nd(n->normal,n->distance,a,b,&start,&end);
        int32_t bound=outer+n->margin;
        if (start>bound && end>bound) index=n->front;
        else if (start < -bound && end < -bound) index=n->back;
        else {
            if (n->back==SOLID_NODE || n->front==SOLID_NODE) return 0;
            if (n->front & LEAF_FLAG) index=n->back;
            else if (n->back & LEAF_FLAG) index=n->front;
            else {
                if (top>=8u || top>=scratch->interval_capacity) return 0;
                stack[top++]=n->front;
                index=n->back;
            }
        }
    }
}

/* Ultra-fast zero-radius point-ray / stationary-point BSP sweep.
   Eliminates 1 KB bevel stack, normal_length, capsule margins, empty-leaf
   pushes, and stack traffic on single-child descent. */
#ifdef __sh__
__attribute__((noinline))
#endif
static HcStatus sweep_point_ray(const HcWireFast *wf, HcSweepRayNode *nodes, HcCollisionPoint start,
                                HcCollisionPoint end,
                                HcSweepScratch *scratch, HcSweepHit *out) {
    HcSweepHit result = {HC_SWEEP_ONE, 0, UINT32_MAX, {0, 0, 0}, 0, 0};
    HcSweepInterval interval = {0, 0, HC_SWEEP_ONE, UINT32_MAX, 0};
    HcSweepInterval *const stack = scratch->intervals;
    const size_t capacity = scratch->interval_capacity;
    const uint32_t visit_limit = scratch->visit_limit;
    size_t count = 0;

    for (;;) {
        /* Iterative single-child descent directly in registers. */
        for (;;) {
            if (result.visits == visit_limit) return HC_CAPACITY;
            ++result.visits;
            if (interval_pruned(&result, &interval)) break;
            if (interval.child == SOLID_NODE) {
                result.hit = 1;
                result.fraction = interval.lower;
                result.plane = interval.entry_plane;
                result.normal_valid = interval.entry_normal_sign != 0;
                if (result.normal_valid) {
                    const HcCollisionPlane pl = wire_fast_plane(wf, interval.entry_plane);
                    const int32_t s = interval.entry_normal_sign;
                    result.normal[0] = pl.normal[0] * s;
                    result.normal[1] = pl.normal[1] * s;
                    result.normal[2] = pl.normal[2] * s;
                } else {
                    result.normal[0] = result.normal[1] = result.normal[2] = 0;
                }
                if (result.fraction == 0 && !result.normal_valid) {
                    *out = result;
                    return HC_OK;
                }
                break;
            }
            if (interval.child & LEAF_FLAG) break;

            HcCollisionNode node;
            int64_t margin, from, to;
            if (nodes) {
                HcSweepRayNode *cached=&nodes[interval.child & (HC_SWEEP_RAY_COUNT-1u)];
                if (cached->key!=interval.child+1u) fill_ray_node(wf,interval.child,cached);
                node=(HcCollisionNode){cached->plane,cached->back,cached->front};
                margin=cached->margin;
                distance_q26_pair_nd(cached->normal,cached->distance,start,end,&from,&to);
            } else {
                node=wire_fast_node(wf,interval.child);
                const HcCollisionPlane plane=wire_fast_plane(wf,node.plane);
                margin=plane_uncertainty_q26(&plane);
                distance_q26_pair(&plane,start,end,&from,&to);
            }

            /* Fast one-sided classification (skips clip_positive on ~85-95% of nodes). */
            if (from > margin && to > margin) {
                if ((node.front & LEAF_FLAG) && node.front != SOLID_NODE) break;
                interval.child = node.front;
                continue;
            }
            if (from < -margin && to < -margin) {
                if ((node.back & LEAF_FLAG) && node.back != SOLID_NODE) break;
                interval.child = node.back;
                continue;
            }

            HcSweepInterval back = interval;
            HcSweepInterval front = interval;
            back.child = node.back;
            front.child = node.front;
            int keep_back = !((node.back & LEAF_FLAG) && node.back != SOLID_NODE) &&
                clip_positive(&back, margin - from, margin - to, node.plane, 1) &&
                !interval_pruned(&result, &back);
            int keep_front = !((node.front & LEAF_FLAG) && node.front != SOLID_NODE) &&
                clip_positive(&front, margin + from, margin + to, node.plane, -1) &&
                !interval_pruned(&result, &front);

            if (keep_back && keep_front) {
                if (count >= capacity) return HC_CAPACITY;
                if (front.lower < back.lower) {
                    stack[count++] = back;
                    interval = front;
                } else {
                    stack[count++] = front;
                    interval = back;
                }
                continue;
            }
            if (keep_back) {
                interval = back;
                continue;
            }
            if (keep_front) {
                interval = front;
                continue;
            }
            break;
        }
        if (!count) break;
        interval = stack[--count];
    }

    *out = result;
    return HC_OK;
}

HcStatus hc_collision_sweep(const HcCollisionWireView *view, HcCollisionPoint start,
    HcCollisionPoint end, HcSweepBody body, HcSweepScratch *scratch, HcSweepHit *out) {
    if (!view || !view->data || !view->plane_count || !view->node_count || !scratch ||
        !scratch->intervals || !scratch->interval_capacity || !scratch->visit_limit || !out ||
        body.radius < 0 || body.height < 0 || body.radius > body.height / 2 ||
        !body_fits(start, body) || !body_fits(end, body))
        return HC_INVALID_ARGUMENT;

    const HcWireFast wf = wire_fast_init(view);
    const int stationary = (start.x == end.x && start.y == end.y && start.z == end.z);

    if (body.radius == 0 && body.height == 0 && !stationary)
        return sweep_point_ray(&wf, wf.version==3u && scratch->plane_length_source==view->data
                               ? scratch->ray_nodes : NULL, start, end, scratch, out);

    HcSweepHit result = {HC_SWEEP_ONE, 0, UINT32_MAX, {0, 0, 0}, 0, 0};
    HcSweepInterval interval = {0, 0, HC_SWEEP_ONE, UINT32_MAX, 0};
    uint32_t path_edges[SWEEP_BEVEL_DEPTH];
    uint32_t stack_edges[SWEEP_BEVEL_STACK];
    uint8_t stack_depths[SWEEP_BEVEL_STACK];
    HcSweepInterval *const stack = scratch->intervals;
    const size_t capacity = scratch->interval_capacity;
    const uint32_t visit_limit = scratch->visit_limit;
    HcSweepPlaneLength *const entries =
        view->data == scratch->plane_length_source ? scratch->plane_lengths : NULL;
    const size_t mask = entries ? scratch->plane_length_count - 1u : 0u;
    HcSweepRayNode *decoded=entries && wf.version==3u ? scratch->ray_nodes : NULL;
    HcSweepBranch *branches=entries ? scratch->branches : NULL;
    const size_t branch_mask=branches ? scratch->branch_count-1u : 0;
    const uint32_t extent=branches ? box_extent(start,end,(uint32_t)body.height+(uint32_t)body.radius) : 0;
    size_t count = 0;
    uint8_t depth = 0;
    if (branches && scratch->prefixes && extent <= 2u*HC_SWEEP_ONE) {
        const uint32_t x=(uint32_t)start.x>>17, y=(uint32_t)start.y>>17, z=(uint32_t)start.z>>17;
        HcSweepPrefix *slot=&scratch->prefixes[(x ^ y*17u ^ z*41u) & (HC_SWEEP_PREFIX_COUNT-1)];
        if (!slot->steps || slot->x!=x || slot->y!=y || slot->z!=z)
            find_prefix(slot,&wf,x,y,z);
        const uint32_t steps=slot->steps-1u;
        if (steps>visit_limit) return HC_CAPACITY;
        result.visits=steps;
        interval.child=slot->child;
        if (interval.child!=SOLID_NODE && (interval.child & LEAF_FLAG)) {
            *out=result;
            return HC_OK;
        }
        depth=(uint8_t)steps;
    }
    const uint8_t skipped=depth;

    for (;;) {
        for (;;) {
            if (result.visits == visit_limit) return HC_CAPACITY;
            ++result.visits;
            if (interval_pruned(&result, &interval)) break;
            if (interval.child == SOLID_NODE) {
                int32_t bevel_normal[3] = {0, 0, 0};
                int use_bevel = 0;
                if (body.radius != 0 && depth > 1u && depth <= SWEEP_BEVEL_DEPTH) {
                    if (!solid_leaf_clip_bevels(&wf, start, end, stationary, body, &interval,
                                                path_edges+skipped, depth-skipped, bevel_normal, &use_bevel))
                        break;
                    if (interval_pruned(&result, &interval)) break;
                }
                result.hit = 1;
                result.fraction = interval.lower;
                result.plane = interval.entry_plane;
                result.normal_valid = interval.entry_normal_sign != 0;
                if (result.normal_valid) {
                    if (use_bevel) {
                        result.normal[0] = bevel_normal[0];
                        result.normal[1] = bevel_normal[1];
                        result.normal[2] = bevel_normal[2];
                    } else {
                        const HcCollisionPlane pl = wire_fast_plane(&wf, interval.entry_plane);
                        const int32_t s = interval.entry_normal_sign;
                        result.normal[0] = pl.normal[0] * s;
                        result.normal[1] = pl.normal[1] * s;
                        result.normal[2] = pl.normal[2] * s;
                    }
                } else {
                    result.normal[0] = result.normal[1] = result.normal[2] = 0;
                }
                if (result.fraction == 0 && !result.normal_valid) {
                    *out = result;
                    return HC_OK;
                }
                break;
            }
            if (interval.child & LEAF_FLAG) break;

            HcSweepBranch *entry=branches ? &branches[interval.child & branch_mask] : NULL;
            if (entry && inside_branch(entry,interval.child,start,extent)) {
                const uint32_t child=entry->child;
                if ((child & LEAF_FLAG) && child != SOLID_NODE) break;
                interval.child=child;
                /* The branch proof leaves more than (height + radius) * 2048
                   at both endpoints. The bevel cutoff is at most
                   (height + radius) * 2048, so no such plane can enter
                   the near list. Preserve depth and all stack indices. */
                if (depth < SWEEP_BEVEL_DEPTH) path_edges[depth++]=UINT32_MAX;
                else depth=255u;
                continue;
            }
            HcCollisionNode node;
            HcCollisionPlane plane;
            int64_t uncertainty;
            if (decoded) {
                HcSweepRayNode *cached=&decoded[interval.child & (HC_SWEEP_RAY_COUNT-1u)];
                if (cached->key!=interval.child+1u) fill_ray_node(&wf,interval.child,cached);
                node=(HcCollisionNode){cached->plane,cached->back,cached->front};
                /* The cached uncertainty already includes the plane error.
                   Only direction and distance enter the support calculation. */
                plane=(HcCollisionPlane){{cached->normal[0],cached->normal[1],cached->normal[2]},
                                          cached->distance,0};
                uncertainty=cached->margin;
            } else {
                node=wire_fast_node(&wf,interval.child);
                plane=wire_fast_plane(&wf,node.plane);
                uncertainty=plane_uncertainty_q26(&plane);
            }
            const uint32_t plane_index=node.plane;
            const uint32_t az=abs32_u(plane.normal[2]);
            const uint32_t norm_l1=abs32_u(plane.normal[0])+abs32_u(plane.normal[1])+az;
            const uint8_t next_depth = depth < SWEEP_BEVEL_DEPTH ? (uint8_t)(depth + 1u) : 255u;
            const uint32_t back_edge = plane_index;
            const uint32_t front_edge = plane_index | SWEEP_FRONT_BIT;
            const uint64_t fast_ext =
                (uint64_t)norm_l1 * (uint32_t)body.radius +
                (uint64_t)az * (uint32_t)(body.height - body.radius);
            const int64_t fast_margin = uncertainty + ceil_distance_q26(fast_ext);

            if (stationary) {
                const int64_t from = distance_q26(&plane, start);
                if (from > fast_margin) {
                    if (entry) remember_branch(entry,interval.child,node.front,front_edge,start,from-uncertainty);
                    if ((node.front & LEAF_FLAG) && node.front != SOLID_NODE) break;
                    interval.child = node.front;
                    if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = front_edge;
                    depth = next_depth;
                    continue;
                }
                if (from < -fast_margin) {
                    if (entry) remember_branch(entry,interval.child,node.back,back_edge,start,-from-uncertainty);
                    if ((node.back & LEAF_FLAG) && node.back != SOLID_NODE) break;
                    interval.child = node.back;
                    if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = back_edge;
                    depth = next_depth;
                    continue;
                }
                uint64_t radius_extent = 0;
                if (body.radius != 0)
                    radius_extent = (uint64_t)normal_length(&plane, plane_index, entries, mask) *
                                    (uint32_t)body.radius;
                const int32_t lower_center = plane.normal[2] < 0 ? body.height - body.radius : body.radius;
                const int32_t upper_center = plane.normal[2] < 0 ? body.radius : body.height - body.radius;
                const int64_t front_margin = uncertainty + ceil_distance_q26(
                    (uint64_t)((int64_t)radius_extent + (int64_t)plane.normal[2] * upper_center));
                const int64_t back_margin = uncertainty + ceil_distance_q26(
                    (uint64_t)((int64_t)radius_extent - (int64_t)plane.normal[2] * lower_center));
                const int keep_back = (from <= back_margin) &&
                    !((node.back & LEAF_FLAG) && node.back != SOLID_NODE);
                const int keep_front = (from >= -front_margin) &&
                    !((node.front & LEAF_FLAG) && node.front != SOLID_NODE);
                if (keep_back && keep_front) {
                    if (count >= capacity) return HC_CAPACITY;
                    HcSweepInterval pushed = interval;
                    pushed.child = node.front;
                    if (count < SWEEP_BEVEL_STACK) {
                        stack_depths[count] = next_depth;
                        stack_edges[count] = front_edge;
                    }
                    stack[count++] = pushed;
                    interval.child = node.back;
                    if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = back_edge;
                    depth = next_depth;
                    continue;
                }
                if (keep_back) {
                    interval.child = node.back;
                    if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = back_edge;
                    depth = next_depth;
                    continue;
                }
                if (keep_front) {
                    interval.child = node.front;
                    if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = front_edge;
                    depth = next_depth;
                    continue;
                }
                break;
            }

            int64_t from, to;
            distance_q26_pair(&plane, start, end, &from, &to);

            /* Fast one-sided classification via triangle-inequality upper bound:
               skips normal_length(), ceil_sqrt(), and clip_positive() on ~95% of nodes. */
            if (from > fast_margin && to > fast_margin) {
                if (entry) remember_branch(entry,interval.child,node.front,front_edge,start,from-uncertainty);
                if ((node.front & LEAF_FLAG) && node.front != SOLID_NODE) break;
                interval.child = node.front;
                if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = front_edge;
                depth = next_depth;
                continue;
            }
            if (from < -fast_margin && to < -fast_margin) {
                if (entry) remember_branch(entry,interval.child,node.back,back_edge,start,-from-uncertainty);
                if ((node.back & LEAF_FLAG) && node.back != SOLID_NODE) break;
                interval.child = node.back;
                if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = back_edge;
                depth = next_depth;
                continue;
            }

            uint64_t radius_extent = 0;
            if (body.radius != 0)
                radius_extent = (uint64_t)normal_length(&plane, plane_index, entries, mask) *
                                (uint32_t)body.radius;
            const int32_t lower_center = plane.normal[2] < 0 ? body.height - body.radius : body.radius;
            const int32_t upper_center = plane.normal[2] < 0 ? body.radius : body.height - body.radius;
            const int64_t front_margin = uncertainty + ceil_distance_q26(
                (uint64_t)((int64_t)radius_extent + (int64_t)plane.normal[2] * upper_center));
            const int64_t back_margin = uncertainty + ceil_distance_q26(
                (uint64_t)((int64_t)radius_extent - (int64_t)plane.normal[2] * lower_center));

            if (from > back_margin && to > back_margin) {
                if ((node.front & LEAF_FLAG) && node.front != SOLID_NODE) break;
                interval.child = node.front;
                if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = front_edge;
                depth = next_depth;
                continue;
            }
            if (from < -front_margin && to < -front_margin) {
                if ((node.back & LEAF_FLAG) && node.back != SOLID_NODE) break;
                interval.child = node.back;
                if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = back_edge;
                depth = next_depth;
                continue;
            }

            HcSweepInterval back = interval;
            HcSweepInterval front = interval;
            back.child = node.back;
            front.child = node.front;
            int keep_back = !((node.back & LEAF_FLAG) && node.back != SOLID_NODE) &&
                clip_positive(&back, back_margin - from, back_margin - to, plane_index, 1) &&
                !interval_pruned(&result, &back);
            int keep_front = !((node.front & LEAF_FLAG) && node.front != SOLID_NODE) &&
                clip_positive(&front, front_margin + from, front_margin + to, plane_index, -1) &&
                !interval_pruned(&result, &front);

            if (keep_back && keep_front) {
                if (count >= capacity) return HC_CAPACITY;
                if (front.lower < back.lower) {
                    if (count < SWEEP_BEVEL_STACK) {
                        stack_depths[count] = next_depth;
                        stack_edges[count] = back_edge;
                    }
                    stack[count++] = back;
                    interval = front;
                    if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = front_edge;
                    depth = next_depth;
                } else {
                    if (count < SWEEP_BEVEL_STACK) {
                        stack_depths[count] = next_depth;
                        stack_edges[count] = front_edge;
                    }
                    stack[count++] = front;
                    interval = back;
                    if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = back_edge;
                    depth = next_depth;
                }
                continue;
            }
            if (keep_back) {
                interval = back;
                if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = back_edge;
                depth = next_depth;
                continue;
            }
            if (keep_front) {
                interval = front;
                if (next_depth <= SWEEP_BEVEL_DEPTH) path_edges[next_depth - 1u] = front_edge;
                depth = next_depth;
                continue;
            }
            break;
        }
        if (!count) break;
        --count;
        interval = stack[count];
        depth = count < SWEEP_BEVEL_STACK ? stack_depths[count] : 255u;
        if (depth > 0u && depth <= SWEEP_BEVEL_DEPTH)
            path_edges[depth - 1u] = stack_edges[count];
    }

    *out = result;
    return HC_OK;
}

static uint64_t divide_ceil(uint64_t numerator, uint64_t denominator) {
    uint64_t rem = 0u;
    uint64_t q = udiv64_exact(numerator, denominator, &rem);
    return q + (rem != 0u);
}

#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
HcStatus hc_collision_point_contact(const HcCollisionWireView *view, HcCollisionPoint start,
    HcCollisionPoint end, const HcSweepHit *hit, HcPointContact *out) {
    enum { PARAM_ONE = 1 << 20 };
    HcPointContact result;
    HcCollisionPlane plane;
    int64_t from, to, delta[3];
    uint64_t span, parameter, largest = 0, error;
    uint32_t child = 0;
    int32_t origin[] = {start.x, start.y, start.z}, point[3];
    if (!view || !view->data || !hit || !out) return HC_INVALID_ARGUMENT;
    if (!hit->hit || !hit->normal_valid || !hit->fraction || hit->plane >= view->plane_count)
        return HC_NOT_READY;
    const HcWireFast wf = wire_fast_init(view);
    plane = wire_fast_plane(&wf, hit->plane);
    distance_q26_pair(&plane, start, end, &from, &to);
    if (!from || (to && (from > 0) == (to > 0))) return HC_NOT_READY;
    span = from > to ? (uint64_t)(from - to) : (uint64_t)(to - from);
    parameter = udiv64_exact((uint64_t)(from < 0 ? -from : from) * PARAM_ONE, span, NULL);
    if (parameter > PARAM_ONE) return HC_NOT_READY;
    delta[0] = (int64_t)end.x - start.x;
    delta[1] = (int64_t)end.y - start.y;
    delta[2] = (int64_t)end.z - start.z;
    for (unsigned axis = 0; axis < 3; ++axis) {
        uint64_t size = (uint64_t)(delta[axis] < 0 ? -delta[axis] : delta[axis]);
        if (size > largest) largest = size;
        point[axis] = (int32_t)(origin[axis] + delta[axis] * (int64_t)parameter / PARAM_ONE);
    }
    error = (uint64_t)ceil_distance_q26(plane.error_q46) + 2u;
    if (error > UINT32_MAX) return HC_NOT_READY;
    error = divide_ceil(largest * error, span) +
            ((largest >> 20) + ((largest & (PARAM_ONE - 1u)) != 0u)) + 1u;
    if (error > INT32_MAX) return HC_NOT_READY;
    result.position = (HcCollisionPoint){point[0], point[1], point[2]};
    result.plane = hit->plane;
    result.error_q16 = (uint32_t)error;
    /* On the hit plane follow the incoming side. Other partitions must
       classify the entire contact uncertainty box consistently. */
    while (child < wf.node_count) {
        HcCollisionNode node = wire_fast_node(&wf, child);
        if (node.plane == hit->plane) {
            child = from > 0 ? node.front : node.back;
        } else {
            HcCollisionPlane split = wire_fast_plane(&wf, node.plane);
            uint64_t norm = (uint64_t)(abs32_u(split.normal[0]) + abs32_u(split.normal[1]) +
                                       abs32_u(split.normal[2]));
            uint64_t margin = (uint64_t)ceil_distance_q26(split.error_q46) +
                              (uint64_t)ceil_distance_q26(norm * error) + 1u;
            int64_t side = distance_q26(&split, result.position);
            if (side >= -(int64_t)margin && side <= (int64_t)margin) return HC_NOT_READY;
            child = side > 0 ? node.front : node.back;
        }
    }
    if (child == SOLID_NODE || !(child & LEAF_FLAG)) return HC_NOT_READY;
    result.leaf = child & ~LEAF_FLAG;
    *out = result;
    return HC_OK;
}

static int offset_point(HcCollisionPoint origin, int64_t x, int64_t y, int64_t z, HcCollisionPoint *point) {
    x += origin.x;
    y += origin.y;
    z += origin.z;
    if (x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX || z < INT32_MIN || z > INT32_MAX)
        return 0;
    *point = (HcCollisionPoint){(int32_t)x, (int32_t)y, (int32_t)z};
    return 1;
}

#ifdef __sh__
__attribute__((optimize("Os"), noinline))
#endif
HcStatus hc_collision_recover(const HcCollisionWireView *view, HcCollisionPoint origin,
    HcSweepBody body, int32_t distance, HcSweepScratch *scratch, HcCollisionPoint *out) {
    static const int32_t unit[3] = {HC_SWEEP_ONE, 46340, 37837};
    /* Cardinals first (+Z, +-X, +-Y), then horizontal corners, lifted diagonals, and -Z overhang drop. */
    static const int8_t dirs[18][3] = {
        {0, 0, 1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0},
        {1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0},
        {1, 0, 1}, {-1, 0, 1}, {0, 1, 1}, {0, -1, 1},
        {1, 1, 1}, {-1, 1, 1}, {1, -1, 1}, {-1, -1, 1},
        {0, 0, -1}
    };
    const int fast_micro = distance <= 64;
    uint64_t best_distance = UINT64_MAX;
    HcCollisionPoint best;
    HcSweepHit hit;
    HcStatus status;
    if (!out || distance <= 0 || distance > 32 * HC_SWEEP_ONE) return HC_INVALID_ARGUMENT;
    status = hc_collision_sweep(view, origin, origin, body, scratch, &hit);
    if (status != HC_OK) return status;
    if (!hit.hit) {
        *out = origin;
        return HC_OK;
    }
    status = hc_collision_sweep(view, origin, origin, (HcSweepBody){0, 0}, scratch, &hit);
    if (status != HC_OK || hit.hit) return status == HC_OK ? HC_NOT_READY : status;

    for (unsigned d = 0; d < 18u; ++d) {
        const int x = dirs[d][0], y = dirs[d][1], z = dirs[d][2];
        const unsigned axes = (unsigned)((x != 0) + (y != 0) + (z != 0));
        HcCollisionPoint candidate, near;
        int64_t dx, dy, dz, step;
        uint64_t squared;
        step = (int64_t)distance * unit[axes - 1] / HC_SWEEP_ONE;
        if (!offset_point(origin, x * step, y * step, z * step, &candidate) || !body_fits(candidate, body))
            continue;
        status = hc_collision_sweep(view, candidate, candidate, body, scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        status = hc_collision_sweep(view, origin, candidate, (HcSweepBody){0, 0}, scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        status = hc_collision_sweep(view, candidate, origin, body, scratch, &hit);
        if (status != HC_OK) return status;
        if (hit.hit && hit.fraction) {
            uint32_t remaining = HC_SWEEP_ONE + 1u - hit.fraction;
            int64_t shortened = (step * remaining + HC_SWEEP_ONE - 1) / HC_SWEEP_ONE;
            if (offset_point(origin, x * shortened, y * shortened, z * shortened, &near)) {
                status = hc_collision_sweep(view, near, near, body, scratch, &hit);
                if (status != HC_OK) return status;
                if (!hit.hit) candidate = near;
            }
        }
        if (fast_micro) {
            *out = candidate;
            return HC_OK;
        }
        dx = (int64_t)candidate.x - origin.x;
        dy = (int64_t)candidate.y - origin.y;
        dz = (int64_t)candidate.z - origin.z;
        squared = (uint64_t)(dx * dx + dy * dy + dz * dz);
        if (squared < best_distance) {
            best_distance = squared;
            best = candidate;
            if (best_distance <= 1u) break;
        }
    }
    if (best_distance == UINT64_MAX) return HC_NOT_READY;
    *out = best;
    return HC_OK;
}

#include "hc/collision_sweep.h"
#include "collision_wire_impl.h"

#define LEAF_FLAG UINT32_C(0x80000000)
#define SOLID_NODE UINT32_MAX
#define DISTANCE_SCALE INT64_C(1048576)
#define NORMAL_SCALE INT64_C(1073741824)

static uint64_t magnitude(int32_t value) {
    return value < 0 ? (uint64_t)(-(int64_t)value) : (uint64_t)value;
}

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

static int64_t distance_q26(const HcCollisionPlane *plane, HcCollisionPoint point) {
    int64_t distance = (int64_t)plane->normal[0] * point.x + (int64_t)plane->normal[1] * point.y +
        (int64_t)plane->normal[2] * point.z - (int64_t)plane->distance * NORMAL_SCALE;
    /* Downward rounding is at most one Q26 unit at either endpoint. */
    return distance / DISTANCE_SCALE - (distance % DISTANCE_SCALE < 0);
}

static int64_t ceil_distance_q26(uint64_t value) {
    return (int64_t)(value / DISTANCE_SCALE + (value % DISTANCE_SCALE != 0));
}

static int body_fits(HcCollisionPoint point, HcSweepBody body) {
    return point.x >= INT32_MIN + body.radius && point.x <= INT32_MAX - body.radius &&
           point.y >= INT32_MIN + body.radius && point.y <= INT32_MAX - body.radius &&
           point.z <= INT32_MAX - body.height;
}

/* Clip an interval to the conservative positive side of the affine signed
   distance. Both distances are from the original segment endpoints. Round
   interval boundaries outward so a sub-tick solid cannot be skipped. */
static int clip_positive(HcSweepInterval *interval, int64_t from, int64_t to,
                         uint32_t plane, int8_t normal_sign) {
    if (from >= 0 && to >= 0) return 1;
    if (from < 0 && to < 0) return 0;
    /* Q26 distances fit 45 signed bits, including support and error terms.
       Multiplying by the Q16 parameter and subtracting endpoints fit int64. */
    if (from < 0) {
        uint32_t lower = (uint32_t)((-from * HC_SWEEP_ONE) / (to - from));
        if (lower >= interval->lower) {
            interval->lower = lower;
            interval->entry_plane = plane;
            interval->entry_normal_sign = normal_sign;
        }
    } else {
        int64_t numerator = from * HC_SWEEP_ONE;
        int64_t denominator = from - to;
        uint32_t upper = (uint32_t)(numerator / denominator + (numerator % denominator != 0));
        if (upper < interval->upper) interval->upper = upper;
    }
    return interval->lower <= interval->upper;
}

static void push(HcSweepScratch *scratch, size_t *count, HcSweepInterval interval) {
    scratch->intervals[*count] = interval;
    ++*count;
}

HcStatus hc_collision_sweep(const HcCollisionWireView *view, HcCollisionPoint start,
    HcCollisionPoint end, HcSweepBody body, HcSweepScratch *scratch, HcSweepHit *out) {
    HcSweepHit result = {HC_SWEEP_ONE, 0, UINT32_MAX, {0, 0, 0}, 0, 0};
    HcSweepInterval root = {0, 0, HC_SWEEP_ONE, UINT32_MAX, 0};
    size_t count = 0;
    if (!view || !view->data || !view->plane_count || !view->node_count || !scratch ||
        !scratch->intervals || !scratch->interval_capacity || !scratch->visit_limit || !out ||
        body.radius < 0 || body.height < 0 || body.radius > body.height / 2 ||
        !body_fits(start, body) || !body_fits(end, body))
        return HC_INVALID_ARGUMENT;
    push(scratch, &count, root);
    while (count) {
        HcSweepInterval interval = scratch->intervals[--count];
        HcSweepInterval back = interval;
        HcSweepInterval front = interval;
        HcCollisionNode node;
        uint32_t plane_index;
        HcCollisionPlane plane;
        int64_t from, to, uncertainty, front_margin, back_margin;
        int32_t lower_center, upper_center;
        uint64_t radius_extent = 0;
        int keep_back, keep_front;
        if (result.visits == scratch->visit_limit) return HC_CAPACITY;
        ++result.visits;
        if (result.hit && interval.lower >= result.fraction) continue;
        if (interval.child == SOLID_NODE) {
            result.hit = 1;
            result.fraction = interval.lower;
            result.plane = interval.entry_plane;
            result.normal_valid = interval.lower != 0 && interval.entry_normal_sign != 0;
            if (result.normal_valid) {
                plane = hc_wire_plane(view, interval.entry_plane);
                for (unsigned axis = 0; axis < 3; ++axis)
                    result.normal[axis] = plane.normal[axis] * interval.entry_normal_sign;
            } else {
                result.normal[0] = result.normal[1] = result.normal[2] = 0;
            }
            if (result.fraction == 0) break;
            continue;
        }
        if (interval.child & LEAF_FLAG) continue;
        node = hc_wire_node(view, interval.child);
        plane_index = node.plane;
        back.child = node.back;
        front.child = node.front;
        plane = hc_wire_plane(view, plane_index);
        from = distance_q26(&plane, start);
        to = distance_q26(&plane, end);
        uncertainty = 1 + ceil_distance_q26(plane.error_q46);
        /* Cover one source position LSB on each axis when a caller reconstructs
           the accepted position by fixed-point interpolation. */
        uncertainty += ceil_distance_q26(magnitude(plane.normal[0]) + magnitude(plane.normal[1]) +
                                          magnitude(plane.normal[2]));
        if (body.radius != 0) {
            uint64_t nx = magnitude(plane.normal[0]);
            uint64_t ny = magnitude(plane.normal[1]);
            uint64_t nz = magnitude(plane.normal[2]);
            radius_extent = ceil_sqrt(nx * nx + ny * ny + nz * nz) * (uint32_t)body.radius;
        }
        lower_center = plane.normal[2] < 0 ? body.height - body.radius : body.radius;
        upper_center = plane.normal[2] < 0 ? body.radius : body.height - body.radius;
        /* Both signed supports are nonnegative since the capsule includes
           the origin. Compute before rounding so axis-aligned floor support
           does not grow by the radius from independent rounding. */
        front_margin = uncertainty + ceil_distance_q26((uint64_t)((int64_t)radius_extent +
            (int64_t)plane.normal[2] * upper_center));
        back_margin = uncertainty + ceil_distance_q26((uint64_t)((int64_t)radius_extent -
            (int64_t)plane.normal[2] * lower_center));
        keep_back = clip_positive(&back, back_margin - from, back_margin - to, plane_index, 1);
        keep_front = clip_positive(&front, front_margin + from, front_margin + to, plane_index, -1);
        if ((size_t)(keep_back + keep_front) > scratch->interval_capacity - count) return HC_CAPACITY;
        if (keep_back && keep_front) {
            if (front.lower < back.lower) {
                push(scratch, &count, back);
                push(scratch, &count, front);
            } else {
                push(scratch, &count, front);
                push(scratch, &count, back);
            }
        } else if (keep_back) {
            push(scratch, &count, back);
        } else if (keep_front) {
            push(scratch, &count, front);
        }
    }
    *out = result;
    return HC_OK;
}

static uint64_t divide_ceil(uint64_t numerator, uint64_t denominator) {
    return numerator/denominator + (numerator%denominator != 0);
}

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
    plane = hc_wire_plane(view, hit->plane);
    from = distance_q26(&plane, start);
    to = distance_q26(&plane, end);
    if (!from || (to && (from > 0) == (to > 0))) return HC_NOT_READY;
    span = from > to ? (uint64_t)(from-to) : (uint64_t)(to-from);
    parameter = (uint64_t)(from < 0 ? -from : from) * PARAM_ONE / span;
    if (parameter > PARAM_ONE) return HC_NOT_READY;
    delta[0] = (int64_t)end.x - start.x;
    delta[1] = (int64_t)end.y - start.y;
    delta[2] = (int64_t)end.z - start.z;
    for (unsigned axis = 0; axis < 3; ++axis) {
        uint64_t size = (uint64_t)(delta[axis] < 0 ? -delta[axis] : delta[axis]);
        if (size > largest) largest = size;
        point[axis] = (int32_t)(origin[axis] + delta[axis]*(int64_t)parameter/PARAM_ONE);
    }
    error = (uint64_t)ceil_distance_q26(plane.error_q46) + 2;
    if (error > UINT32_MAX) return HC_NOT_READY;
    error = divide_ceil(largest*error, span) + divide_ceil(largest, PARAM_ONE) + 1;
    if (error > INT32_MAX) return HC_NOT_READY;
    result.position = (HcCollisionPoint){point[0], point[1], point[2]};
    result.plane = hit->plane;
    result.error_q16 = (uint32_t)error;
    /* On the hit plane follow the incoming side. Other partitions must
       classify the entire contact uncertainty box consistently. */
    while (child < view->node_count) {
        HcCollisionNode node = hc_wire_node(view, child);
        if (node.plane == hit->plane) {
            child = from > 0 ? node.front : node.back;
        } else {
            HcCollisionPlane split = hc_wire_plane(view, node.plane);
            uint64_t norm = magnitude(split.normal[0]) + magnitude(split.normal[1]) + magnitude(split.normal[2]);
            uint64_t margin = (uint64_t)ceil_distance_q26(split.error_q46) +
                              (uint64_t)ceil_distance_q26(norm*error) + 1;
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

HcStatus hc_collision_recover(const HcCollisionWireView *view, HcCollisionPoint origin,
    HcSweepBody body, int32_t distance, HcSweepScratch *scratch, HcCollisionPoint *out) {
    static const int32_t unit[3] = {HC_SWEEP_ONE, 46340, 37837};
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

    for (int z = 0; z <= 1; ++z) {
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                unsigned axes = (x != 0) + (y != 0) + (z != 0);
                HcCollisionPoint candidate, near;
                int64_t dx, dy, dz, step;
                uint64_t squared;
                if (!axes) continue;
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
                dx = (int64_t)candidate.x - origin.x;
                dy = (int64_t)candidate.y - origin.y;
                dz = (int64_t)candidate.z - origin.z;
                squared = (uint64_t)(dx * dx + dy * dy + dz * dz);
                if (squared < best_distance) {
                    best_distance = squared;
                    best = candidate;
                }
            }
        }
    }
    if (best_distance == UINT64_MAX) return HC_NOT_READY;
    *out = best;
    return HC_OK;
}

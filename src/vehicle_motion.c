#include "hc/vehicle_motion.h"

enum { ONE = 65536, NORMAL_ONE = 1 << 30, RAD_TO_BAM16 = 10430 };

static int32_t approach(int32_t current, int32_t target, int32_t step)
{
    const int64_t delta = (int64_t)target-current;
    if (delta > step) return current+step;
    if (delta < -step) return current-step;
    return target;
}

static int32_t clamp_i32(int32_t value, int32_t low, int32_t high)
{
    if (value < low) return low;
    if (value > high) return high;
    return value;
}

/* Compute (a * b) / d using 32-bit division only (avoids 64-bit __divdi3 on SH-2). */
static int32_t mul_div_i32(int32_t a, int32_t b, int32_t d)
{
    if (!d) return 0;
    const int neg = (a < 0) ^ (b < 0) ^ (d < 0);
    const uint32_t ua = a < 0 ? (uint32_t)(-(int64_t)a) : (uint32_t)a;
    const uint32_t ub = b < 0 ? (uint32_t)(-(int64_t)b) : (uint32_t)b;
    uint32_t ud = d < 0 ? (uint32_t)(-(int64_t)d) : (uint32_t)d;
    uint64_t prod = (uint64_t)ua * (uint64_t)ub;
    while (prod > UINT32_MAX && ud > 1u) {
        prod >>= 1;
        ud >>= 1;
    }
    const uint32_t q = prod <= UINT32_MAX ? ((uint32_t)prod / ud) : UINT32_MAX;
    if (neg) return q >= (uint32_t)INT32_MAX ? INT32_MIN : -(int32_t)q;
    return q > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)q;
}

/* Q16.16 interpolation of a quarter-cycle table. */
static int32_t sine(uint16_t angle)
{
    static const int32_t quarter[] = {0,6393,12785,19024,25080,30893,36410,41576,
        46341,50660,54491,57798,60547,62714,64277,65220,65536};
    unsigned phase = angle & 0x3fffu;
    if (angle & 0x4000u) phase = 0x4000u-phase;
    unsigned index = phase >> 10;
    int32_t result = quarter[index];
    if (index < 16) result += (quarter[index+1]-result)*(int32_t)(phase & 1023u)/1024;
    return angle & 0x8000u ? -result : result;
}

static int point(HcCollisionPoint origin, int64_t x, int64_t y, int64_t z, HcCollisionPoint *out)
{
    x += origin.x;
    y += origin.y;
    z += origin.z;
    if (x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX || z < INT32_MIN || z > INT32_MAX)
        return 0;
    *out = (HcCollisionPoint){(int32_t)x,(int32_t)y,(int32_t)z};
    return 1;
}

static unsigned active_points(const HcWarthogRules *rules)
{
    return rules->point_count ? rules->point_count : HC_WARTHOG_MASS_POINTS;
}

static int32_t hull_bottom_offset(const HcWarthogRules *rules)
{
    const unsigned count = active_points(rules);
    int32_t lowest = INT32_MAX;
    for (unsigned i = 0; i < count; ++i) {
        int32_t bottom = rules->points[i].center.z - rules->points[i].radius;
        if (bottom < lowest) lowest = bottom;
    }
    return lowest == INT32_MAX ? 0 : lowest;
}

HcStatus hc_warthog_offset(HcCollisionPoint origin, uint16_t yaw, HcCollisionPoint local,
                          HcCollisionPoint *out)
{
    const int32_t s = sine(yaw), c = sine((uint16_t)(yaw+16384u));
    if (!out) return HC_INVALID_ARGUMENT;
    return point(origin,((int64_t)c*local.x-(int64_t)s*local.y)/ONE,
                 ((int64_t)s*local.x+(int64_t)c*local.y)/ONE,local.z,out) ? HC_OK : HC_CAPACITY;
}

static int sphere_foot(const HcWarthogMotion *motion, const HcVehicleMassSphere *sphere,
                       int32_t s, int32_t c, HcCollisionPoint *out)
{
    const HcCollisionPoint p = sphere->center;
    return point(motion->position,((int64_t)c*p.x-(int64_t)s*p.y)/ONE,
                 ((int64_t)s*p.x+(int64_t)c*p.y)/ONE,(int64_t)p.z-sphere->radius,out);
}

static HcStatus chassis_blocked(const HcWarthogMotion *prior, const HcWarthogMotion *next,
                                  const HcWarthogRules *rules, const HcCollisionWireView *collision,
                                  HcSweepScratch *scratch, int *blocked)
{
    const int32_t s0 = sine(prior->yaw), c0 = sine((uint16_t)(prior->yaw+16384u));
    const int32_t s1 = sine(next->yaw), c1 = sine((uint16_t)(next->yaw+16384u));
    const unsigned count = active_points(rules);
    *blocked = 0;
    for (unsigned i = 0; i < count; ++i) {
        const HcVehicleMassSphere *sphere = &rules->points[i];
        HcCollisionPoint from, to;
        if (!sphere_foot(prior,sphere,s0,c0,&from) || !sphere_foot(next,sphere,s1,c1,&to))
            return HC_CAPACITY;
        HcSweepHit hit;
        HcStatus status = hc_collision_sweep(collision,from,to,
            (HcSweepBody){sphere->radius,2*sphere->radius},scratch,&hit);
        if (status != HC_OK) return status;
        if (hit.hit) {
            *blocked = 1;
            break;
        }
    }
    return HC_OK;
}

HcStatus hc_warthog_place(HcWarthogMotion *motion, const HcWarthogRules *rules,
                          const HcCollisionWireView *collision, HcSweepScratch *scratch)
{
    if (!motion || !rules || !collision || !scratch) return HC_INVALID_ARGUMENT;
    if (rules->vehicle_class >= HC_VCLASS_COUNT || rules->point_count > HC_WARTHOG_MASS_POINTS)
        return HC_INTEGRITY;
    if (rules->ground_depth <= 0 || rules->ground_depth > ONE) return HC_INTEGRITY;
    const unsigned count = active_points(rules);
    int32_t lift = rules->ground_depth;
    for (unsigned i = 0; i < count; ++i) {
        const int32_t radius = rules->points[i].radius;
        if (radius <= 0 || radius > ONE) return HC_INTEGRITY;
        if (radius > lift) lift = radius;
    }
    if (rules->vehicle_class == HC_VCLASS_BANSHEE && lift <= ONE) lift *= 2;
    int blocked;
    HcStatus status = chassis_blocked(motion,motion,rules,collision,scratch,&blocked);
    if (status != HC_OK) return status;
    if (!blocked) {
        if (rules->vehicle_class == HC_VCLASS_BANSHEE && rules->ground_depth > 0) {
            HcWarthogMotion cushion = *motion;
            if (point(motion->position,0,0,rules->ground_depth / 2,&cushion.position)) {
                status = chassis_blocked(motion,&cushion,rules,collision,scratch,&blocked);
                if (status != HC_OK) return status;
                if (!blocked) motion->position = cushion.position;
            }
        }
        return HC_OK;
    }

    HcWarthogMotion lifted = *motion;
    if (!point(motion->position,0,0,lift,&lifted.position)) return HC_CAPACITY;
    status = chassis_blocked(&lifted,&lifted,rules,collision,scratch,&blocked);
    if (status != HC_OK || blocked) return status == HC_OK ? HC_NOT_READY : status;
    /* Search downward from the known-clear pose. The sweep also prevents taking
       a lower pose across an intervening solid. */
    int32_t clear = lift, overlap = 0;
    for (unsigned i = 0; i < 6 && clear-overlap > 1; ++i) {
        const int32_t middle = (clear+overlap)/2;
        HcWarthogMotion probe = *motion;
        if (!point(motion->position,0,0,middle,&probe.position)) return HC_CAPACITY;
        status = chassis_blocked(&lifted,&probe,rules,collision,scratch,&blocked);
        if (status != HC_OK) return status;
        if (blocked) overlap = middle;
        else clear = middle;
    }
    if (!point(motion->position,0,0,clear,&motion->position)) return HC_CAPACITY;
    if (rules->vehicle_class == HC_VCLASS_BANSHEE && rules->ground_depth > 0) {
        HcWarthogMotion cushion = *motion;
        if (point(motion->position,0,0,rules->ground_depth / 2,&cushion.position)) {
            status = chassis_blocked(motion,&cushion,rules,collision,scratch,&blocked);
            if (status != HC_OK) return status;
            if (!blocked) motion->position = cushion.position;
        }
    }
    return HC_OK;
}

static int32_t hull_half_span(const HcWarthogRules *rules)
{
    const unsigned count = active_points(rules);
    int32_t span = 0;
    for (unsigned i = 0; i < count; ++i) {
        int32_t ax = rules->points[i].center.x < 0 ? -rules->points[i].center.x : rules->points[i].center.x;
        int32_t ay = rules->points[i].center.y < 0 ? -rules->points[i].center.y : rules->points[i].center.y;
        if (ax > span) span = ax;
        if (ay > span) span = ay;
    }
    return span;
}

static HcStatus settle_ground(HcWarthogMotion *next, const HcWarthogRules *rules,
                              int32_t target_clearance, int32_t extra_roll,
                              const HcCollisionWireView *collision, HcSweepScratch *scratch)
{
    const int32_t bottom = hull_bottom_offset(rules);
    const int32_t probe_up = rules->ground_depth;
    const int32_t probe_down = -bottom + target_clearance + 2 * rules->ground_depth;
    const int32_t span = probe_up + probe_down;
    const int32_t step = rules->suspension_step > 0 ? rules->suspension_step : (rules->ground_depth / 4 + 1);
    const int32_t max_tilt = rules->max_bank_roll > 0 ? rules->max_bank_roll : 3640;
    const int32_t tilt_step = rules->pitch_step > 0 ? rules->pitch_step : 364;
    HcCollisionPoint start, end;
    HcSweepHit hit;
    if (!point(next->position, 0, 0, probe_up, &start) ||
        !point(next->position, 0, 0, -probe_down, &end))
        return HC_CAPACITY;
    HcStatus status = hc_collision_sweep(collision, start, end, (HcSweepBody){0, 0}, scratch, &hit);
    if (status != HC_OK) return status;
    if (hit.hit && hit.normal_valid && hit.normal[2] >= (1 << 29)) {
        const int32_t ground_z = start.z - (int32_t)((int64_t)span * hit.fraction / ONE);
        const int32_t c = sine((uint16_t)(next->yaw + 16384u));
        const int32_t s = sine(next->yaw);
        const int64_t fwd_n = ((int64_t)hit.normal[0] * c + (int64_t)hit.normal[1] * s) / ONE;
        const int64_t side_n = ((int64_t)hit.normal[0] * s - (int64_t)hit.normal[1] * c) / ONE;
        /* Keep an unpitched sphere hull clear of uphill terrain slopes. */
        const int64_t abs_slope = (fwd_n < 0 ? -fwd_n : fwd_n) + (side_n < 0 ? -side_n : side_n);
        const int32_t slope_lift = (int32_t)(abs_slope * hull_half_span(rules) / NORMAL_ONE);
        const int32_t target_z = ground_z - bottom + target_clearance + slope_lift + 16;
        const int32_t settled_z = approach(next->position.z, target_z, step);
        next->grounded = 1;
        if (settled_z != next->position.z) {
            HcWarthogMotion probe = *next;
            int blocked = 0;
            probe.position.z = settled_z;
            status = chassis_blocked(next, &probe, rules, collision, scratch, &blocked);
            if (status != HC_OK) return status;
            if (!blocked) next->position.z = settled_z;
        }
        {
            const int32_t target_pitch = clamp_i32(-(int32_t)(fwd_n * RAD_TO_BAM16 / NORMAL_ONE), -max_tilt, max_tilt);
            const int32_t target_roll = clamp_i32((int32_t)(side_n * RAD_TO_BAM16 / NORMAL_ONE) + extra_roll, -max_tilt, max_tilt);
            next->pitch = (int16_t)approach(next->pitch, target_pitch, tilt_step);
            next->roll = (int16_t)approach(next->roll, target_roll, tilt_step);
        }
    } else {
        HcWarthogMotion probe = *next;
        int blocked = 0;
        next->grounded = 0;
        if (point(next->position, 0, 0, -step, &probe.position)) {
            status = chassis_blocked(next, &probe, rules, collision, scratch, &blocked);
            if (status != HC_OK) return status;
            if (!blocked) next->position.z = probe.position.z;
        }
        next->pitch = (int16_t)approach(next->pitch, 0, tilt_step);
        next->roll = (int16_t)approach(next->roll, extra_roll, tilt_step);
    }
    return HC_OK;
}

static void advance_wheels(HcWarthogMotion *next, const HcWarthogRules *rules)
{
    if (!next->speed) return;
    if (rules->wheel_circumference > 0)
        next->wheel_spin = (uint16_t)(next->wheel_spin + mul_div_i32(next->speed, ONE, rules->wheel_circumference));
    else
        next->wheel_spin = (uint16_t)(next->wheel_spin + next->speed / 2);
}

static HcStatus try_ground_move(const HcWarthogMotion *prior, HcWarthogMotion *next,
                                const HcWarthogRules *rules, int32_t dx, int32_t dy,
                                const HcCollisionWireView *collision, HcSweepScratch *scratch)
{
    int blocked = 0;
    HcWarthogMotion moved = *next;
    if (!point(moved.position, dx, dy, 0, &moved.position)) return HC_CAPACITY;
    HcStatus status = chassis_blocked(prior, &moved, rules, collision, scratch, &blocked);
    if (status != HC_OK) return status;
    if (!blocked) {
        *next = moved;
        return HC_OK;
    }
    /* Try stepping up onto a gentle ramp up to full ground_depth before sliding. */
    if (rules->ground_depth > 0) {
        HcWarthogMotion climbed = *next;
        const int32_t climb = rules->ground_depth;
        if (point(climbed.position, dx, dy, climb, &climbed.position)) {
            status = chassis_blocked(prior, &climbed, rules, collision, scratch, &blocked);
            if (status != HC_OK) return status;
            if (!blocked) {
                *next = climbed;
                return HC_OK;
            }
        }
    }
    /* Single dominant-axis wall slide for compact hulls (bounded SH-2 sweep cost). */
    if (dx && dy && active_points(rules) <= 8u) {
        const int32_t sx = (dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy) ? dx : 0;
        const int32_t sy = sx ? 0 : dy;
        HcWarthogMotion slid = *next;
        if (point(slid.position, sx, sy, 0, &slid.position)) {
            status = chassis_blocked(prior, &slid, rules, collision, scratch, &blocked);
            if (status != HC_OK) return status;
            if (!blocked) {
                slid.speed = (slid.speed * 3) / 4;
                slid.strafe_vel = mul_div_i32(slid.strafe_vel, 3, 4);
                *next = slid;
                return HC_OK;
            }
        }
    }
    next->position = prior->position;
    next->yaw = prior->yaw;
    next->speed = 0;
    next->strafe_vel = 0;
    return HC_OK;
}

HcStatus hc_vehicle_move(HcWarthogMotion *motion, const HcWarthogRules *rules,
                         const HcVehicleControls *controls, unsigned tick_hz,
                         const HcCollisionWireView *collision, HcSweepScratch *scratch)
{
    if (!motion || !rules || !controls || !collision || !scratch ||
        controls->axis_full <= 0 || !tick_hz || tick_hz > 1000 ||
        controls->throttle < -controls->axis_full || controls->throttle > controls->axis_full ||
        controls->steer < -controls->axis_full || controls->steer > controls->axis_full ||
        controls->strafe < -controls->axis_full || controls->strafe > controls->axis_full ||
        controls->pitch_input < -controls->axis_full || controls->pitch_input > controls->axis_full ||
        controls->aim_yaw < -controls->axis_full || controls->aim_yaw > controls->axis_full)
        return HC_INVALID_ARGUMENT;
    if (rules->vehicle_class >= HC_VCLASS_COUNT || rules->point_count > HC_WARTHOG_MASS_POINTS)
        return HC_INTEGRITY;
    const unsigned count = active_points(rules);
    for (unsigned i = 0; i < count; ++i)
        if (rules->points[i].radius <= 0 || rules->points[i].radius > ONE)
            return HC_INTEGRITY;

    const HcVehicleClass vclass = (HcVehicleClass)rules->vehicle_class;
    HcWarthogMotion next = *motion;

    if (vclass == HC_VCLASS_TURRET) {
        const int32_t yaw_step = rules->turret_turn_step ? rules->turret_turn_step : (rules->turn_step ? rules->turn_step : 1024);
        const int32_t p_step = rules->pitch_step ? rules->pitch_step : 512;
        const int32_t p_min = (rules->pitch_min || rules->pitch_max) ? rules->pitch_min : -5460;
        const int32_t p_max = (rules->pitch_min || rules->pitch_max) ? rules->pitch_max : 8192;
        const int16_t aim = controls->aim_yaw ? controls->aim_yaw : controls->steer;
        next.speed = 0;
        next.steering = 0;
        next.strafe_vel = 0;
        next.vertical_vel = 0;
        next.grounded = 1;
        next.turret_yaw = (uint16_t)(next.turret_yaw + (int32_t)aim * yaw_step / controls->axis_full);
        next.turret_pitch = (int16_t)clamp_i32(
            next.turret_pitch + (int32_t)controls->pitch_input * p_step / controls->axis_full, p_min, p_max);
        *motion = next;
        return HC_OK;
    }

    if (rules->forward_speed <= 0 || rules->forward_speed > ONE || rules->reverse_speed <= 0 ||
        rules->reverse_speed > ONE || rules->acceleration <= 0 || rules->deceleration <= 0 ||
        !rules->turn_step || rules->turn_step > 16384 || rules->right_turn >= 0 || rules->left_turn <= 0 ||
        motion->speed < -rules->reverse_speed || motion->speed > rules->forward_speed)
        return HC_INTEGRITY;

    /* Common longitudinal speed and steering state update. */
    {
        int32_t limit = controls->throttle < 0 ? rules->reverse_speed : rules->forward_speed;
        if (vclass == HC_VCLASS_GHOST && controls->handbrake)
            limit = (limit * 4) / 5;
        int32_t target = (vclass == HC_VCLASS_WARTHOG && controls->handbrake)
                         ? 0
                         : ((int32_t)controls->throttle * limit) / controls->axis_full;
        const int braking = !target || (target < 0) != (next.speed < 0);
        if (next.speed && braking) target = 0;
        next.speed = approach(next.speed, target, next.speed && braking ? rules->deceleration : rules->acceleration);
        const int32_t turn_limit = controls->steer < 0 ? -rules->right_turn : rules->left_turn;
        const int32_t steer_step = vclass == HC_VCLASS_WARTHOG ? (int32_t)rules->turn_step : (int32_t)rules->turn_step * 5;
        next.steering = (int16_t)approach(next.steering, controls->steer * turn_limit / controls->axis_full, steer_step);
    }

    if (vclass == HC_VCLASS_WARTHOG) {
        HcStatus status;
        if (next.speed) {
            const int32_t speed_limit = next.speed < 0 ? rules->reverse_speed : rules->forward_speed;
            /* 4-wheel steering geometry yields ~90 deg/s full lock (120 deg/s on handbrake drift). */
            const int32_t steer_gain = controls->handbrake ? 4 : 3;
            const int32_t turn = mul_div_i32((int32_t)next.steering * steer_gain, next.speed, speed_limit) / (int32_t)tick_hz;
            next.yaw = (uint16_t)(next.yaw + turn);
            const int32_t dx = (int32_t)((int64_t)sine((uint16_t)(next.yaw + 16384u)) * next.speed / ONE);
            const int32_t dy = (int32_t)((int64_t)sine(next.yaw) * next.speed / ONE);
            status = try_ground_move(motion, &next, rules, dx, dy, collision, scratch);
            if (status != HC_OK) return status;
            advance_wheels(&next, rules);
        }
        if (rules->ground_depth > 0) {
            int32_t corner_roll = 0;
            if (next.speed && rules->forward_speed)
                corner_roll = mul_div_i32(next.steering, next.speed, rules->forward_speed) / 8;
            status = settle_ground(&next, rules, 0, corner_roll, collision, scratch);
            if (status != HC_OK) return status;
        }
        *motion = next;
        return HC_OK;
    }

    if (vclass == HC_VCLASS_GHOST) {
        int32_t strafe_max = rules->strafe_speed > 0 ? rules->strafe_speed : rules->reverse_speed;
        if (controls->handbrake) strafe_max = mul_div_i32(strafe_max, 4, 5);
        const int32_t strafe_target = mul_div_i32(controls->strafe, strafe_max, controls->axis_full);
        const int strafe_brake = !strafe_target || (strafe_target < 0) != (next.strafe_vel < 0);
        next.strafe_vel = approach(next.strafe_vel, strafe_target,
                                   next.strafe_vel && strafe_brake ? rules->deceleration : rules->acceleration);
        next.yaw = (uint16_t)(next.yaw + next.steering / (int32_t)tick_hz);
        next.turret_yaw = next.yaw;
        if (next.speed || next.strafe_vel) {
            const int32_t c = sine((uint16_t)(next.yaw + 16384u));
            const int32_t s = sine(next.yaw);
            const int32_t dx = (int32_t)(((int64_t)c * next.speed + (int64_t)s * next.strafe_vel) / ONE);
            const int32_t dy = (int32_t)(((int64_t)s * next.speed - (int64_t)c * next.strafe_vel) / ONE);
            HcStatus status = try_ground_move(motion, &next, rules, dx, dy, collision, scratch);
            if (status != HC_OK) return status;
        }
        if (rules->ground_depth > 0 || rules->hover_height > 0) {
            int32_t hover = rules->hover_height > 0 ? rules->hover_height : rules->ground_depth;
            if (controls->handbrake) hover += hover / 2;
            const int32_t bank_cap = rules->max_bank_roll > 0 ? rules->max_bank_roll : 2730;
            const int32_t bank = strafe_max ? mul_div_i32(next.strafe_vel, bank_cap, strafe_max) : 0;
            HcStatus status = settle_ground(&next, rules, hover, bank, collision, scratch);
            if (status != HC_OK) return status;
            if (controls->handbrake && next.speed > 0) {
                const int32_t lift_pitch = (2730 * next.speed) / rules->forward_speed;
                next.pitch = (int16_t)approach(next.pitch, lift_pitch, 364);
            }
        }
        *motion = next;
        return HC_OK;
    }

    if (vclass == HC_VCLASS_SCORPION) {
        const int32_t t_step = rules->turret_turn_step ? rules->turret_turn_step : rules->turn_step;
        const int32_t p_step = rules->pitch_step ? rules->pitch_step : 364;
        const int32_t p_min = (rules->pitch_min || rules->pitch_max) ? rules->pitch_min : -2730;
        const int32_t p_max = (rules->pitch_min || rules->pitch_max) ? rules->pitch_max : 5460;
        next.yaw = (uint16_t)(next.yaw + next.steering / (int32_t)tick_hz);
        next.turret_yaw = (uint16_t)(next.turret_yaw + (int32_t)controls->aim_yaw * t_step / controls->axis_full);
        next.turret_pitch = (int16_t)clamp_i32(
            next.turret_pitch + (int32_t)controls->pitch_input * p_step / controls->axis_full, p_min, p_max);
        if (next.speed) {
            const int32_t dx = (int32_t)((int64_t)sine((uint16_t)(next.yaw + 16384u)) * next.speed / ONE);
            const int32_t dy = (int32_t)((int64_t)sine(next.yaw) * next.speed / ONE);
            HcStatus status = try_ground_move(motion, &next, rules, dx, dy, collision, scratch);
            if (status != HC_OK) return status;
            advance_wheels(&next, rules);
        }
        if (rules->ground_depth > 0) {
            HcStatus status = settle_ground(&next, rules, 0, 0, collision, scratch);
            if (status != HC_OK) return status;
        }
        *motion = next;
        return HC_OK;
    }

    /* HC_VCLASS_BANSHEE: 3D flight along pitch/yaw with banking roll & terrain/ceiling clearance. */
    {
        const int32_t p_step = rules->pitch_step ? rules->pitch_step : 512;
        const int32_t p_min = (rules->pitch_min || rules->pitch_max) ? rules->pitch_min : -10000;
        const int32_t p_max = (rules->pitch_min || rules->pitch_max) ? rules->pitch_max : 10000;
        const int32_t bank_cap = rules->max_bank_roll > 0 ? rules->max_bank_roll : 5460;
        const int32_t climb_step = rules->ground_depth > 0 ? rules->ground_depth : ONE / 8;
        const int32_t ceiling = rules->altitude_ceiling > 0 ? rules->altitude_ceiling : (64 * ONE);
        const int32_t max_climb = rules->max_climb_speed > 0 ? rules->max_climb_speed : rules->forward_speed;
        const int was_grounded = motion->grounded != 0;
        next.yaw = (uint16_t)(next.yaw + next.steering / (int32_t)tick_hz);
        next.pitch = (int16_t)clamp_i32(
            next.pitch + (int32_t)controls->pitch_input * p_step / controls->axis_full, p_min, p_max);
        next.roll = (int16_t)approach(
            next.roll, -(int32_t)controls->steer * bank_cap / controls->axis_full, p_step);
        next.turret_yaw = next.yaw;
        next.turret_pitch = next.pitch;
        next.grounded = 0;

        if (controls->throttle > 0 && next.speed > 0) {
            /* Crisp takeoff thrust so forward stick lifts smoothly off sloped terrain. */
            const int32_t min_takeoff = rules->forward_speed / 4;
            if (next.speed < min_takeoff && controls->throttle >= controls->axis_full / 2)
                next.speed = approach(next.speed, min_takeoff, rules->acceleration * 3);
        }

        if (next.speed) {
            const int32_t cp = sine((uint16_t)((uint16_t)next.pitch + 16384u));
            const int32_t sp = sine((uint16_t)next.pitch);
            const int32_t horiz = next.speed > 0 ? (int32_t)((int64_t)cp * next.speed / ONE) : next.speed;
            const int32_t dx = (int32_t)((int64_t)sine((uint16_t)(next.yaw + 16384u)) * horiz / ONE);
            const int32_t dy = (int32_t)((int64_t)sine(next.yaw) * horiz / ONE);
            int32_t dz = next.speed > 0 ? (int32_t)((int64_t)sp * next.speed / ONE) : 0;
            if (controls->handbrake && next.speed > 0)
                dz += climb_step / 2;
            else if (was_grounded && controls->throttle > 0 && dz < climb_step / 2)
                dz = climb_step / 2;
            dz = clamp_i32(dz, -max_climb, max_climb);
            if (dz > 0 && (int64_t)next.position.z + dz > ceiling)
                dz = ceiling > next.position.z ? ceiling - next.position.z : 0;

            HcWarthogMotion cand = next;
            int blocked = 0;
            if (!point(cand.position, dx, dy, dz, &cand.position)) return HC_CAPACITY;
            HcStatus status = chassis_blocked(motion, &cand, rules, collision, scratch, &blocked);
            if (status != HC_OK) return status;
            if (!blocked) {
                next.position = cand.position;
                next.vertical_vel = dz;
            } else {
                int moved = 0;
                /* 1. Try stepping/climbing clear over uneven terrain ridges and launch slopes. */
                if (dx || dy) {
                    int32_t lift_dz = (dz > 0 ? dz : 0) + climb_step;
                    if (lift_dz > max_climb) lift_dz = max_climb;
                    if (lift_dz > 0 && (int64_t)next.position.z + lift_dz > ceiling)
                        lift_dz = ceiling > next.position.z ? ceiling - next.position.z : 0;
                    if (lift_dz > 0) {
                        cand = next;
                        if (point(cand.position, dx, dy, lift_dz, &cand.position)) {
                            status = chassis_blocked(motion, &cand, rules, collision, scratch, &blocked);
                            if (status != HC_OK) return status;
                            if (!blocked) {
                                next.position = cand.position;
                                next.vertical_vel = lift_dz;
                                moved = 1;
                            }
                        }
                    }
                }
                /* 2. Slide horizontally along floor/ceiling if diagonal flight hit surface. */
                if (!moved && (dx || dy)) {
                    cand = next;
                    if (point(cand.position, dx, dy, 0, &cand.position)) {
                        status = chassis_blocked(motion, &cand, rules, collision, scratch, &blocked);
                        if (status != HC_OK) return status;
                        if (!blocked) {
                            next.position = cand.position;
                            next.vertical_vel = 0;
                            if (dz < 0) next.grounded = 1;
                            moved = 1;
                        }
                    }
                }
                /* 3. Pure vertical liftoff if wedged against a lip during throttle/boost. */
                if (!moved && (controls->throttle > 0 || (controls->handbrake && next.speed > 0))) {
                    int32_t lift_dz = climb_step;
                    if (lift_dz > max_climb) lift_dz = max_climb;
                    if (lift_dz > 0 && (int64_t)next.position.z + lift_dz > ceiling)
                        lift_dz = ceiling > next.position.z ? ceiling - next.position.z : 0;
                    if (lift_dz > 0) {
                        cand = next;
                        if (point(cand.position, 0, 0, lift_dz, &cand.position)) {
                            status = chassis_blocked(motion, &cand, rules, collision, scratch, &blocked);
                            if (status != HC_OK) return status;
                            if (!blocked) {
                                next.position = cand.position;
                                next.vertical_vel = lift_dz;
                                moved = 1;
                            }
                        }
                    }
                }
                /* 4. Dominant-axis horizontal wall slide so canyon walls never dead-stop flight. */
                if (!moved && dx && dy) {
                    const int32_t sx = (dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy) ? dx : 0;
                    const int32_t sy = sx ? 0 : dy;
                    cand = next;
                    if (point(cand.position, sx, sy, 0, &cand.position)) {
                        status = chassis_blocked(motion, &cand, rules, collision, scratch, &blocked);
                        if (status != HC_OK) return status;
                        if (!blocked) {
                            next.position = cand.position;
                            next.speed = (next.speed * 3) / 4;
                            next.vertical_vel = 0;
                            moved = 1;
                        }
                    }
                }
                /* 5. Deadlock recovery: keep pilot yaw turn if in-place rotation is clear. */
                if (!moved) {
                    cand = next;
                    cand.position = motion->position;
                    status = chassis_blocked(motion, &cand, rules, collision, scratch, &blocked);
                    if (status != HC_OK) return status;
                    next.position = motion->position;
                    if (blocked) next.yaw = motion->yaw;
                    next.speed = 0;
                    next.vertical_vel = 0;
                    if (dz <= 0) next.grounded = 1;
                }
            }
        } else {
            /* Gentle gravity glide when unpowered in mid-air instead of freezing. */
            const int32_t drop = rules->acceleration > 0 ? rules->acceleration * 3 : ONE / 40;
            HcWarthogMotion cand = next;
            int blocked = 0;
            if (point(cand.position, 0, 0, -drop, &cand.position)) {
                HcStatus status = chassis_blocked(motion, &cand, rules, collision, scratch, &blocked);
                if (status != HC_OK) return status;
                if (!blocked) {
                    next.position = cand.position;
                    next.vertical_vel = -drop;
                } else {
                    /* Allow in-place yaw turn while parked/hovering if clear. */
                    cand = next;
                    cand.position = motion->position;
                    status = chassis_blocked(motion, &cand, rules, collision, scratch, &blocked);
                    if (status != HC_OK) return status;
                    if (blocked) next.yaw = motion->yaw;
                    next.vertical_vel = 0;
                    next.grounded = 1;
                }
            } else {
                next.vertical_vel = 0;
            }
        }
        *motion = next;
        return HC_OK;
    }
}

HcStatus hc_warthog_move(HcWarthogMotion *motion, const HcWarthogRules *rules,
                          int16_t throttle, int16_t steer, int16_t axis_full,
                          unsigned tick_hz,
                          const HcCollisionWireView *collision, HcSweepScratch *scratch)
{
    const HcVehicleControls controls = {
        .throttle = throttle, .steer = steer, .axis_full = axis_full
    };
    return hc_vehicle_move(motion, rules, &controls, tick_hz, collision, scratch);
}

#include "hc/vehicle_motion.h"

enum { ONE = 65536 };

static int32_t approach(int32_t current, int32_t target, int32_t step)
{
    const int64_t delta = (int64_t)target-current;
    if (delta > step) return current+step;
    if (delta < -step) return current-step;
    return target;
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
    *blocked = 0;
    for (unsigned i = 0; i < HC_WARTHOG_MASS_POINTS; ++i) {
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

HcStatus hc_warthog_move(HcWarthogMotion *motion, const HcWarthogRules *rules,
                          int16_t throttle, int16_t steer, int16_t axis_full,
                          unsigned tick_hz,
                          const HcCollisionWireView *collision, HcSweepScratch *scratch)
{
    if (!motion || !rules || !collision || !scratch || axis_full <= 0 || !tick_hz || tick_hz > 1000 ||
        throttle < -axis_full || throttle > axis_full || steer < -axis_full || steer > axis_full)
        return HC_INVALID_ARGUMENT;
    if (rules->forward_speed <= 0 || rules->forward_speed > ONE || rules->reverse_speed <= 0 ||
        rules->reverse_speed > ONE || rules->acceleration <= 0 || rules->deceleration <= 0 ||
        !rules->turn_step || rules->turn_step > 16384 || rules->right_turn >= 0 || rules->left_turn <= 0 ||
        motion->speed < -rules->reverse_speed || motion->speed > rules->forward_speed)
        return HC_INTEGRITY;
    for (unsigned i = 0; i < HC_WARTHOG_MASS_POINTS; ++i)
        if (rules->points[i].radius <= 0 || rules->points[i].radius > ONE)
            return HC_INTEGRITY;

    HcWarthogMotion next = *motion;
    const int32_t limit = throttle < 0 ? rules->reverse_speed : rules->forward_speed;
    int32_t target = (int32_t)((int64_t)throttle*limit/axis_full);
    const int braking = !target || (target < 0) != (next.speed < 0);
    if (next.speed && braking) target = 0;
    next.speed = approach(next.speed,target,next.speed && braking ? rules->deceleration : rules->acceleration);
    const int32_t turn_limit = steer < 0 ? -rules->right_turn : rules->left_turn;
    next.steering = (int16_t)approach(next.steering,steer*turn_limit/axis_full,rules->turn_step);
    if (!next.speed) {
        *motion = next;
        return HC_OK;
    }
    const int32_t speed_limit = next.speed < 0 ? rules->reverse_speed : rules->forward_speed;
    const int32_t turn = (int32_t)((int64_t)next.steering*next.speed/speed_limit/tick_hz);
    next.yaw = (uint16_t)(next.yaw + turn);
    const int32_t x = (int32_t)((int64_t)sine((uint16_t)(next.yaw+16384u))*next.speed/ONE);
    const int32_t y = (int32_t)((int64_t)sine(next.yaw)*next.speed/ONE);
    if (!point(next.position,x,y,0,&next.position)) return HC_CAPACITY;
    int blocked;
    HcStatus status = chassis_blocked(motion,&next,rules,collision,scratch,&blocked);
    if (status != HC_OK) return status;
    if (blocked) {
        /* Keep the last exact clear chassis pose if the rotated transition is obstructed. */
        next.position = motion->position;
        next.yaw = motion->yaw;
        next.speed = 0;
    }
    *motion = next;
    return HC_OK;
}

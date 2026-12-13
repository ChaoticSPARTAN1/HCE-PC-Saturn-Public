#include "hc/sim.h"

#ifdef HC_MATCH_WARTHOGS
static int32_t v_sine(uint16_t angle)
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

static uint32_t v_random(HcMatch *match)
{
    match->random = match->random * UINT32_C(1664525) + UINT32_C(1013904223);
    return match->random;
}

static int16_t v_clamp_pitch(int32_t value, int16_t low, int16_t high)
{
    if (value < low) return low;
    if (value > high) return high;
    return (int16_t)value;
}

static HcStatus trace(const HcMatch *match, HcCollisionPoint from, HcCollisionPoint to,
                      HcSweepBody body, HcSweepHit *hit)
{
    return hc_collision_sweep(match->config.collision,from,to,body,match->config.collision_scratch,hit);
}

static int vehicle_floor_at(const HcMatch *match, HcCollisionPoint pos, int32_t *out_z)
{
    const int64_t top_raw = (int64_t)pos.z + HC_SWEEP_ONE / 2;
    const int64_t bot_raw = (int64_t)pos.z - (int64_t)8 * HC_SWEEP_ONE;
    if (top_raw > INT32_MAX || bot_raw < INT32_MIN) return 0;
    const int32_t top_z = (int32_t)top_raw;
    const int32_t bot_z = (int32_t)bot_raw;
    HcSweepHit hit;
    if (trace(match, (HcCollisionPoint){pos.x, pos.y, top_z},
              (HcCollisionPoint){pos.x, pos.y, bot_z}, (HcSweepBody){0, 0}, &hit) != HC_OK || !hit.hit)
        return 0;
    if (out_z) {
        const uint64_t span = (uint64_t)((int64_t)top_z - (int64_t)bot_z);
        *out_z = top_z - (int32_t)((span * hit.fraction) >> 16);
    }
    return 1;
}

static HcCollisionPoint before_contact(HcCollisionPoint from, HcCollisionPoint to, uint32_t fraction)
{
    if (fraction) --fraction;
    return (HcCollisionPoint){
        (int32_t)(from.x+((int64_t)to.x-from.x)*fraction/HC_SWEEP_ONE),
        (int32_t)(from.y+((int64_t)to.y-from.y)*fraction/HC_SWEEP_ONE),
        (int32_t)(from.z+((int64_t)to.z-from.z)*fraction/HC_SWEEP_ONE)
    };
}

static HcCollisionPoint aim_vector(uint16_t yaw, int16_t pitch)
{
    const int32_t cp = v_sine((uint16_t)((uint16_t)pitch + 16384u));
    const int32_t sp = v_sine((uint16_t)pitch);
    return (HcCollisionPoint){
        (int32_t)((int64_t)cp * v_sine((uint16_t)(yaw + 16384u)) / HC_SWEEP_ONE),
        (int32_t)((int64_t)cp * v_sine(yaw) / HC_SWEEP_ONE),
        sp
    };
}

static int same_point(HcCollisionPoint a, HcCollisionPoint b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

static HcCollisionPoint seat_local_mount(const HcMatchWarthogSource *source, HcVehicleSeat seat)
{
    if (seat == HC_VSEAT_GUNNER) return source->gunner_mount;
    if (seat == HC_VSEAT_PASSENGER) return source->passenger_mount;
    return source->mount;
}

static HcCollisionPoint seat_local_camera(const HcMatchWarthogSource *source, HcVehicleSeat seat)
{
    if (seat == HC_VSEAT_GUNNER) {
        if ((source->gunner_camera.x || source->gunner_camera.y || source->gunner_camera.z) &&
            !same_point(source->gunner_camera, source->camera))
            return source->gunner_camera;
        return source->camera;
    }
    if (seat == HC_VSEAT_PASSENGER) {
        if ((source->passenger_camera.x || source->passenger_camera.y || source->passenger_camera.z) &&
            !same_point(source->passenger_camera, source->camera) &&
            source->passenger_camera.x > -HC_SWEEP_ONE)
            return source->passenger_camera;
        /* First-person side-seat eye matching owned 'camera rider' / passenger camera markers. */
        return (HcCollisionPoint){
            source->passenger_mount.x + 12320,
            source->passenger_mount.y,
            source->passenger_mount.z + 14942
        };
    }
    return source->camera;
}

static const HcVehicleSeatCamera *seat_camera_config(const HcMatchWarthogSource *source, HcVehicleSeat seat)
{
    if (seat == HC_VSEAT_GUNNER) return &source->gunner_cam;
    if (seat == HC_VSEAT_PASSENGER) return &source->passenger_cam;
    return &source->driver_cam;
}

static HcCollisionPoint interpolate_camera_track(const HcVehicleCameraTrack *track, int16_t cam_pitch)
{
    int32_t p = (int32_t)cam_pitch + 16384;
    if (p <= 0) return track->points[0];
    if (p >= 32768) return track->points[HC_VEHICLE_CAM_TRACK_POINTS - 1];
    const unsigned idx = (unsigned)(p >> 12);
    const int32_t frac = p & 4095;
    const HcCollisionPoint a = track->points[idx];
    const HcCollisionPoint b = track->points[idx + 1u];
    return (HcCollisionPoint){
        a.x + (int32_t)(((int64_t)(b.x - a.x) * frac) >> 12),
        a.y + (int32_t)(((int64_t)(b.y - a.y) * frac) >> 12),
        a.z + (int32_t)(((int64_t)(b.z - a.z) * frac) >> 12)
    };
}

static HcStatus mount_point_for_seat(const HcMatchWarthog *car, HcVehicleSeat seat, HcCollisionPoint *out)
{
    return hc_warthog_offset(car->motion.position, car->motion.yaw,
                             seat_local_mount(car->source, seat), out);
}

static void tick_vehicle_cooldowns(HcMatch *match, HcMatchWarthog *car)
{
    if (car->cooldown_tick == match->tick) return;
    car->cooldown_tick = match->tick;
    if (car->primary_wait_q16 > HC_SWEEP_ONE) car->primary_wait_q16 -= HC_SWEEP_ONE;
    else car->primary_wait_q16 = 0;
    if (car->secondary_wait_q16 > HC_SWEEP_ONE) car->secondary_wait_q16 -= HC_SWEEP_ONE;
    else car->secondary_wait_q16 = 0;
}

const HcMatchWarthog *hc_match_warthog_site(const HcMatch *match, uint16_t site)
{
    for (unsigned i = 0; i < match->warthog_count; ++i)
        if (match->warthogs[i].site == site) return &match->warthogs[i];
    return NULL;
}

const HcMatchWarthog *hc_match_warthog_driver(const HcMatch *match, unsigned actor)
{
    if (!match || actor >= HC_ACTORS) return NULL;
    for (unsigned i = 0; i < match->warthog_count; ++i)
        if (match->warthogs[i].driver == actor) return &match->warthogs[i];
    return NULL;
}

const HcMatchWarthog *hc_match_vehicle_occupant(const HcMatch *match, unsigned actor,
                                                HcVehicleSeat *seat_out)
{
    if (seat_out) *seat_out = HC_VSEAT_NONE;
    if (!match || actor >= HC_ACTORS) return NULL;
    for (unsigned i = 0; i < match->warthog_count; ++i) {
        const HcMatchWarthog *car = &match->warthogs[i];
        if (car->driver == actor) {
            if (seat_out) *seat_out = HC_VSEAT_DRIVER;
            return car;
        }
        if (car->gunner == actor) {
            if (seat_out) *seat_out = HC_VSEAT_GUNNER;
            return car;
        }
        if (car->passenger == actor) {
            if (seat_out) *seat_out = HC_VSEAT_PASSENGER;
            return car;
        }
    }
    return NULL;
}

HcStatus hc_match_vehicle_pose(const HcMatch *match, uint8_t index, HcMatchVehiclePose *out)
{
    if (!match || !out) return HC_INVALID_ARGUMENT;
    if (match->phase == HC_MATCH_IDLE || index >= match->warthog_count) return HC_NOT_READY;
    const HcMatchWarthog *car = &match->warthogs[index];
    *out = (HcMatchVehiclePose){
        .position = car->motion.position,
        .yaw = car->motion.yaw,
        .turret_yaw = car->motion.turret_yaw,
        .wheel_spin = car->motion.wheel_spin,
        .pitch = car->motion.pitch,
        .roll = car->motion.roll,
        .turret_pitch = car->motion.turret_pitch,
        .vehicle_class = car->source->chassis.vehicle_class,
        .driver_slot = car->driver,
        .gunner_slot = car->gunner,
        .passenger_slot = car->passenger,
        .site = car->site
    };
    return HC_OK;
}

#ifdef __sh__
#define HC_MW_COLD __attribute__((optimize("Os"), noinline))
#else
#define HC_MW_COLD
#endif

HcStatus hc_match_warthog_add(HcMatch *match, uint16_t site, HcCollisionPoint position,
                              uint16_t yaw, const HcMatchWarthogSource *source)
{
    if (!match || !source || source->radius <= 0 || source->radius > 16*HC_SWEEP_ONE ||
        source->chassis.vehicle_class >= HC_VCLASS_COUNT)
        return HC_INVALID_ARGUMENT;
    if (match->phase != HC_MATCH_RUNNING || match->tick)
        return HC_NOT_READY;
    if (match->warthog_count == HC_MATCH_WARTHOG_LIMIT) return HC_CAPACITY;
    if (hc_match_warthog_site(match,site)) return HC_INTEGRITY;
    match->warthogs[match->warthog_count++] = (HcMatchWarthog){
        .motion = {.position = position, .yaw = yaw, .turret_yaw = yaw},
        .source = source,
        .site = site,
        .driver = HC_MATCH_NO_SLOT,
        .gunner = HC_MATCH_NO_SLOT,
        .passenger = HC_MATCH_NO_SLOT
    };
    return HC_OK;
}

static HcVehicleSeat open_seat_for(const HcMatchWarthog *car, HcCollisionPoint actor_pos)
{
    const HcVehicleSeat order[3] = {HC_VSEAT_DRIVER, HC_VSEAT_GUNNER, HC_VSEAT_PASSENGER};
    HcVehicleSeat best = HC_VSEAT_NONE;
    int64_t best_sq = INT64_MAX;
    for (unsigned i = 0; i < 3; ++i) {
        const HcVehicleSeat seat = order[i];
        if (seat == HC_VSEAT_DRIVER && car->driver != HC_MATCH_NO_SLOT) continue;
        if (seat == HC_VSEAT_GUNNER && (!car->source->has_gunner || car->gunner != HC_MATCH_NO_SLOT)) continue;
        if (seat == HC_VSEAT_PASSENGER && (!car->source->has_passenger || car->passenger != HC_MATCH_NO_SLOT)) continue;
        HcCollisionPoint mount;
        if (mount_point_for_seat(car, seat, &mount) != HC_OK) continue;
        const int64_t dx = (int64_t)actor_pos.x - mount.x;
        const int64_t dy = (int64_t)actor_pos.y - mount.y;
        const int64_t sq = dx * dx + dy * dy;
        if (sq < best_sq) {
            best_sq = sq;
            best = seat;
        }
    }
    return best;
}

static int vehicle_has_open_seat(const HcMatchWarthog *car)
{
    return car->driver == HC_MATCH_NO_SLOT ||
           (car->source->has_gunner && car->gunner == HC_MATCH_NO_SLOT) ||
           (car->source->has_passenger && car->passenger == HC_MATCH_NO_SLOT);
}

static HC_MW_COLD const HcMatchWarthog *boardable(const HcMatch *match, unsigned actor, HcVehicleSeat *seat_out)
{
    const HcMatchActor *player = &match->actors[actor];
    const HcMatchWarthog *pick = NULL;
    HcVehicleSeat best_seat = HC_VSEAT_NONE;
    int64_t nearest = INT64_MAX;
    HcCollisionPoint eye = {0};
    int have_eye = 0;
    const int32_t biped_radius = match->config.rules->biped.radius;
    if (seat_out) *seat_out = HC_VSEAT_NONE;
    for (unsigned i = 0; i < match->warthog_count; ++i) {
        const HcMatchWarthog *car = &match->warthogs[i];
        if (!vehicle_has_open_seat(car)) continue;
        const int32_t reach = car->source->radius + biped_radius;
        const int64_t x = (int64_t)player->position.x - car->motion.position.x;
        const int64_t y = (int64_t)player->position.y - car->motion.position.y;
        const int64_t z = (int64_t)player->position.z - car->motion.position.z;
        if (x < -reach || x > reach || y < -reach || y > reach || z < -reach || z > reach) continue;
        const int64_t square = x*x + y*y + z*z;
        if (square > (int64_t)reach*reach || square >= nearest) continue;
        if (!have_eye) {
            if (hc_match_camera(match, (uint8_t)actor, &eye) != HC_OK) return NULL;
            have_eye = 1;
        }
        HcVehicleSeat seat = open_seat_for(car, player->position);
        for (unsigned team = 0; team < HC_CTF_TEAMS; ++team)
            if (match->flags[team].state == HC_FLAG_CARRIED && match->flags[team].carrier == actor)
                seat = car->source->has_passenger && car->passenger == HC_MATCH_NO_SLOT ?
                    HC_VSEAT_PASSENGER : HC_VSEAT_NONE;
        if (seat == HC_VSEAT_NONE) continue;
        HcCollisionPoint mount;
        HcSweepHit hit;
        if (mount_point_for_seat(car, seat, &mount) != HC_OK ||
            trace(match, eye, mount, (HcSweepBody){0,0}, &hit) != HC_OK || hit.hit)
            continue;
        pick = car;
        best_seat = seat;
        nearest = square;
    }
    if (seat_out) *seat_out = best_seat;
    return pick;
}

bool hc_match_warthog_use(const HcMatch *match, unsigned actor)
{
    return match->warthog_count && match->phase == HC_MATCH_RUNNING &&
        actor < match->config.roster.humans && match->actors[actor].alive &&
        (hc_match_vehicle_occupant(match, actor, NULL) || boardable(match, actor, NULL));
}

static HC_MW_COLD HcStatus dismount_seat(HcMatch *match, HcMatchWarthog *car, HcVehicleSeat seat, HcMatchActor *actor)
{
    const HcMatchBipedRules *biped = &match->config.rules->biped;
    const HcSweepBody body = {biped->radius,biped->height[0]};
    const HcCollisionPoint local = seat_local_mount(car->source, seat);
    const int32_t extent = car->source->radius+biped->radius;
    const int32_t side = local.y < 0 ? -extent : extent;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        HcCollisionPoint from, down;
        const int32_t y = attempt ? -side : side;
        HcStatus status = hc_warthog_offset(car->motion.position,car->motion.yaw,
            (HcCollisionPoint){local.x,y,local.z},&from);
        if (status != HC_OK) return status;
        status = hc_warthog_offset(car->motion.position,car->motion.yaw,
            (HcCollisionPoint){local.x,y,-biped->height[0]*2},&down);
        if (status != HC_OK) return status;
        HcSweepHit hit;
        status = trace(match,actor->position,from,(HcSweepBody){0,0},&hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        status = trace(match,from,down,body,&hit);
        if (status != HC_OK) return status;
        if (!hit.hit || !hit.fraction || !hit.normal_valid || hit.normal[2] < biped->slope_normal) continue;
        HcCollisionPoint landing = before_contact(from,down,hit.fraction);
        if (match->config.has_min_walkable_z && landing.z < match->config.min_walkable_z)
            continue;
        status = trace(match,landing,landing,body,&hit);
        if (status != HC_OK) return status;
        if (hit.hit) continue;
        actor->position = landing;
        actor->grounded = 1;
        if (seat == HC_VSEAT_DRIVER) {
            car->driver = HC_MATCH_NO_SLOT;
            car->motion.speed = 0;
            car->motion.steering = 0;
            car->motion.strafe_vel = 0;
            car->motion.vertical_vel = 0;
        } else if (seat == HC_VSEAT_GUNNER) {
            car->gunner = HC_MATCH_NO_SLOT;
        } else if (seat == HC_VSEAT_PASSENGER) {
            car->passenger = HC_MATCH_NO_SLOT;
        }
        return HC_OK;
    }
    return HC_NOT_READY;
}

static int vehicles_overlap(const HcMatch *match, unsigned index)
{
    const HcMatchWarthog *car = &match->warthogs[index];
    for (unsigned i = 0; i < match->warthog_count; ++i) {
        if (i == index) continue;
        const HcMatchWarthog *other = &match->warthogs[i];
        const int64_t min_d = (int64_t)car->source->radius + other->source->radius;
        const int64_t dx = (int64_t)car->motion.position.x - other->motion.position.x;
        const int64_t dy = (int64_t)car->motion.position.y - other->motion.position.y;
        const int64_t dz = (int64_t)car->motion.position.z - other->motion.position.z;
        if (dz < -min_d || dz > min_d) continue;
        if (dx * dx + dy * dy < min_d * min_d) return 1;
    }
    return 0;
}

static uint8_t check_splatter(HcMatch *match, const HcMatchWarthog *car, unsigned driver_slot)
{
    const int32_t threshold = car->source->splatter_speed;
    int32_t spd = car->motion.speed < 0 ? -car->motion.speed : car->motion.speed;
    int32_t str = car->motion.strafe_vel < 0 ? -car->motion.strafe_vel : car->motion.strafe_vel;
    uint8_t mask = 0;
    if (threshold <= 0 || (spd < threshold && str < threshold)) return 0;
    const HcMatchBipedRules *biped = &match->config.rules->biped;
    const int64_t reach = (int64_t)car->source->radius + biped->radius;
    const int64_t reach_sq = reach * reach;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        HcMatchActor *victim = &match->actors[i];
        if (!victim->alive || i == driver_slot || i == car->driver ||
            i == car->gunner || i == car->passenger) continue;
        const int64_t dx = (int64_t)victim->position.x - car->motion.position.x;
        const int64_t dy = (int64_t)victim->position.y - car->motion.position.y;
        const int64_t dz = (int64_t)victim->position.z - car->motion.position.z;
        if (dz < -biped->height[0] || dz > car->source->radius * 2) continue;
        if (dx * dx + dy * dy > reach_sq) continue;
        mask |= (uint8_t)(1u << i);
    }
    return mask;
}

static HcStatus sync_passengers(HcMatch *match, const HcMatchWarthog *car)
{
    if (car->gunner < HC_ACTORS && match->actors[car->gunner].alive) {
        HcStatus status = mount_point_for_seat(car, HC_VSEAT_GUNNER, &match->actors[car->gunner].position);
        if (status != HC_OK) return status;
    }
    if (car->passenger < HC_ACTORS && match->actors[car->passenger].alive) {
        HcStatus status = mount_point_for_seat(car, HC_VSEAT_PASSENGER, &match->actors[car->passenger].position);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

static int vehicle_seat_can_fire(const HcMatchWarthog *car, HcVehicleSeat seat)
{
    if (seat == HC_VSEAT_GUNNER) return 1;
    if (seat == HC_VSEAT_DRIVER &&
        car->source->chassis.vehicle_class != HC_VCLASS_WARTHOG &&
        !car->source->has_gunner)
        return 1;
    return 0;
}

HcVehicleWeaponId hc_match_vehicle_weapon_id(const HcMatchWarthog *car, bool secondary)
{
    if (!car || !car->source) return HC_VEH_WEP_NONE;
    const HcVehicleWeaponRules *w = secondary ? car->source->secondary_weapon : car->source->primary_weapon;
    if (!w || !w->ready) return HC_VEH_WEP_NONE;
    const HcVehicleClass vclass = (HcVehicleClass)car->source->chassis.vehicle_class;
    if (vclass == HC_VCLASS_WARTHOG)
        return w->explosive ? HC_VEH_WEP_ROCKET_WARTHOG : HC_VEH_WEP_WARTHOG_CHAINGUN;
    if (vclass == HC_VCLASS_SCORPION)
        return (!secondary || w->explosive) ? HC_VEH_WEP_SCORPION_CANNON : HC_VEH_WEP_SCORPION_COAX;
    if (vclass == HC_VCLASS_GHOST)
        return HC_VEH_WEP_GHOST_PLASMA;
    if (vclass == HC_VCLASS_BANSHEE)
        return (secondary || w->explosive || w->weapon_id == HC_FUEL_ROD)
            ? HC_VEH_WEP_BANSHEE_FUEL_ROD : HC_VEH_WEP_BANSHEE_PLASMA;
    if (vclass == HC_VCLASS_TURRET)
        return HC_VEH_WEP_SHADE_TURRET;
    return HC_VEH_WEP_NONE;
}

const HcVehicleWeaponRules *hc_match_vehicle_weapon_rules(const HcMatch *match, uint8_t vehicle_weapon)
{
    if (!match || vehicle_weapon == HC_VEH_WEP_NONE || vehicle_weapon > HC_VEH_WEP_COUNT) return NULL;
    for (unsigned i = 0; i < match->warthog_count; ++i) {
        const HcMatchWarthog *car = &match->warthogs[i];
        if (!car->source) continue;
        if (car->source->primary_weapon && car->source->primary_weapon->ready &&
            (uint8_t)hc_match_vehicle_weapon_id(car, false) == vehicle_weapon)
            return car->source->primary_weapon;
        if (car->source->secondary_weapon && car->source->secondary_weapon->ready &&
            (uint8_t)hc_match_vehicle_weapon_id(car, true) == vehicle_weapon)
            return car->source->secondary_weapon;
    }
    return NULL;
}

static int vehicle_proj_is_explosive(const HcMatch *match, const HcMatchProjectile *proj) {
    if (proj->visual_kind == HC_PROJ_OVERRIDE_TANK_SHELL ||
        proj->visual_kind == HC_PROJ_OVERRIDE_BANSHEE_ROD)
        return 1;
    if (proj->vehicle_weapon == HC_VEH_WEP_ROCKET_WARTHOG ||
        proj->vehicle_weapon == HC_VEH_WEP_SCORPION_CANNON ||
        proj->vehicle_weapon == HC_VEH_WEP_BANSHEE_FUEL_ROD)
        return 1;
    if (proj->weapon < HC_WEAPONS) {
        const HcMatchWeaponRules *wr = &match->config.rules->weapons[proj->weapon];
        if (wr->terminal_ready || wr->fuel_rod_ready) return 1;
    }
    return 0;
}

static int alloc_vehicle_projectile(HcMatch *match, const uint32_t fresh[3]) {
    int recycle = -1;
    int32_t oldest_range = INT32_MAX;
    for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
        const HcMatchProjectile *proj = &match->projectiles[i];
        if (!proj->active) return (int)i;
        if (fresh[i >> 5] & (UINT32_C(1) << (i & 31u))) continue;
        if (!vehicle_proj_is_explosive(match, proj) && proj->range_left < oldest_range) {
            oldest_range = proj->range_left;
            recycle = (int)i;
        }
    }
    return recycle;
}

/* Rotate one plane of a bind-space point about its own node. */
static HC_MW_COLD bool rotate_mount(int32_t *x, int32_t *y, int32_t px, int32_t py, uint16_t angle)
{
    if (!angle) return true;
    const int32_t c = v_sine((uint16_t)(angle + 16384u)), s = v_sine(angle);
    const int64_t dx = (int64_t)*x - px, dy = (int64_t)*y - py;
    const int64_t rx = px + (c * dx - s * dy) / HC_SWEEP_ONE;
    const int64_t ry = py + (s * dx + c * dy) / HC_SWEEP_ONE;
    if (rx < INT32_MIN || rx > INT32_MAX || ry < INT32_MIN || ry > INT32_MAX) return false;
    *x = (int32_t)rx;
    *y = (int32_t)ry;
    return true;
}

static HC_MW_COLD HcStatus vehicle_muzzle(const HcWarthogMotion *pose, const HcVehicleWeaponRules *w,
                                         unsigned index, bool articulated, HcCollisionPoint *out)
{
    if (!w->muzzle_count) return HC_MISSING_SOURCE;
    if (w->muzzle_count > 1u + sizeof w->muzzle_extra / sizeof w->muzzle_extra[0] ||
        index >= w->muzzle_count) return HC_INTEGRITY;
    HcCollisionPoint p = index ? w->muzzle_extra[index - 1u] : w->muzzle;
    /* Match the pre-recoil hull transform. Rigid wing guns inherit chassis pitch only once. */
    if (articulated &&
        (!rotate_mount(&p.x, &p.z, w->pitch_pivot.x, w->pitch_pivot.z, (uint16_t)pose->turret_pitch) ||
         !rotate_mount(&p.x, &p.y, w->yaw_pivot.x, w->yaw_pivot.y, (uint16_t)(pose->turret_yaw - pose->yaw))))
        return HC_CAPACITY;
    if (!rotate_mount(&p.y, &p.z, 0, 0, (uint16_t)pose->roll) ||
        !rotate_mount(&p.x, &p.z, 0, 0, (uint16_t)pose->pitch)) return HC_CAPACITY;
    return hc_warthog_offset(pose->position, pose->yaw, p, out);
}

HC_MW_COLD HcStatus hc_match_vehicle_fire(HcMatch *match, unsigned actor_slot, bool secondary,
                                          HcVehicleStepResult *result_opt)
{
    if (!match || actor_slot >= HC_ACTORS) return HC_INVALID_ARGUMENT;
    if (match->phase != HC_MATCH_RUNNING || !match->actors[actor_slot].alive) return HC_NOT_READY;
    HcVehicleSeat seat = HC_VSEAT_NONE;
    const HcMatchWarthog *found = hc_match_vehicle_occupant(match, actor_slot, &seat);
    if (!found || !vehicle_seat_can_fire(found, seat)) return HC_NOT_READY;
    HcMatchWarthog *car = &match->warthogs[found - match->warthogs];
    tick_vehicle_cooldowns(match, car);
    const HcVehicleWeaponRules *w = secondary ? car->source->secondary_weapon : car->source->primary_weapon;
    uint32_t *wait_q16 = secondary ? &car->secondary_wait_q16 : &car->primary_wait_q16;
    if (!w || !w->ready) return HC_MISSING_SOURCE;
    if (w->weapon_id >= HC_WEAPONS || w->interval_q16 < HC_SWEEP_ONE ||
        w->velocity <= 0 || w->range <= 0 || !w->pellets || w->pellets > 8)
        return HC_INTEGRITY;
    if (w->explosive && (w->blast_inner < 0 || w->blast_outer <= w->blast_inner))
        return HC_INTEGRITY;
    if (*wait_q16) return HC_OK;

    const HcVehicleClass vclass = (HcVehicleClass)car->source->chassis.vehicle_class;
    const bool articulated = seat == HC_VSEAT_GUNNER || vclass == HC_VCLASS_SCORPION || vclass == HC_VCLASS_TURRET;
    const uint16_t aim_yaw = articulated ? car->motion.turret_yaw : car->motion.yaw;
    const int16_t aim_pitch = articulated ? car->motion.turret_pitch : (vclass == HC_VCLASS_BANSHEE ? car->motion.pitch : 0);
    uint8_t *muzzle = secondary ? &car->secondary_muzzle : &car->primary_muzzle;
    HcCollisionPoint origin;
    HcStatus status = vehicle_muzzle(&car->motion, w, *muzzle, articulated, &origin);
    if (status != HC_OK) return status;

    const uint8_t veh_wep = (uint8_t)hc_match_vehicle_weapon_id(car, secondary);
    uint8_t visual_kind = HC_PROJ_OVERRIDE_NONE;
    if (vclass == HC_VCLASS_SCORPION && (!secondary || w->explosive))
        visual_kind = HC_PROJ_OVERRIDE_TANK_SHELL;
    else if (vclass == HC_VCLASS_TURRET)
        visual_kind = HC_PROJ_OVERRIDE_GUN_TURRET;
    else if (vclass == HC_VCLASS_BANSHEE && (secondary || w->explosive || w->weapon_id == HC_FUEL_ROD))
        visual_kind = HC_PROJ_OVERRIDE_BANSHEE_ROD;

    uint32_t fresh[3] = {0, 0, 0};
    for (unsigned pellet = 0; pellet < w->pellets; ++pellet) {
        int slot_idx = alloc_vehicle_projectile(match, fresh);
        if (slot_idx < 0) break;
        HcMatchProjectile *proj = &match->projectiles[slot_idx];
        uint16_t syaw = aim_yaw;
        int16_t spitch = aim_pitch;
        if (w->spread) {
            int32_t ry = (int32_t)(v_random(match) >> 16) - 32768;
            int32_t rp = (int32_t)(v_random(match) >> 16) - 32768;
            syaw = (uint16_t)(syaw + ry * (int32_t)w->spread / 32768);
            spitch = v_clamp_pitch((int32_t)spitch + rp * (int32_t)w->spread / 32768, -16384, 16384);
        }
        const HcCollisionPoint dir = aim_vector(syaw, spitch);
        *proj = (HcMatchProjectile){
            .position = origin,
            .velocity = {
                (int32_t)((int64_t)dir.x * w->velocity / HC_SWEEP_ONE),
                (int32_t)((int64_t)dir.y * w->velocity / HC_SWEEP_ONE),
                (int32_t)((int64_t)dir.z * w->velocity / HC_SWEEP_ONE)
            },
            .range_left = w->range,
            .owner_generation = match->actors[actor_slot].generation,
            .vehicle_weapon = veh_wep,
            .active = 1,
            .owner = (uint8_t)actor_slot,
            .weapon = w->weapon_id,
            .tracer = (uint8_t)(!w->explosive && w->pellets == 1),
            .bolt = HC_BOLT_NONE,
            .visual_kind = visual_kind
        };
        fresh[(unsigned)slot_idx >> 5] |= UINT32_C(1) << ((unsigned)slot_idx & 31u);
    }
    if (!(fresh[0] | fresh[1] | fresh[2])) return HC_OK;
    if (++*muzzle == w->muzzle_count) *muzzle = 0;
    *wait_q16 = w->interval_q16;
    if (result_opt) {
        if (secondary) {
            result_opt->fired_secondary = 1;
            result_opt->secondary_origin = origin;
        } else {
            result_opt->fired_primary = 1;
            result_opt->primary_origin = origin;
        }
        result_opt->weapon_id = w->weapon_id;
    }
    return HC_OK;
}

HcStatus hc_match_vehicle_motion_step(HcMatch *match, unsigned slot, const HcActions *actions,
                               HcVehicleStepResult *result_opt, bool *consumed)
{
    if (!match || !actions || !consumed) return HC_INVALID_ARGUMENT;
    *consumed = false;
    if (result_opt) *result_opt = (HcVehicleStepResult){0};
    if (!match->warthog_count || slot >= HC_ACTORS || !match->actors[slot].alive) return HC_OK;

    HcVehicleSeat seat = HC_VSEAT_NONE;
    const HcMatchWarthog *selected = hc_match_vehicle_occupant(match, slot, &seat);
    HcMatchActor *actor = &match->actors[slot];
    const bool use = (actions->pressed & HC_ACTION_BIT(HC_USE)) != 0;

    if (!selected) {
        if (!use || !(selected = boardable(match, slot, &seat))) return HC_OK;
        HcMatchWarthog *car = &match->warthogs[selected - match->warthogs];
        if (seat == HC_VSEAT_DRIVER && car->source->chassis.vehicle_class != HC_VCLASS_TURRET) {
            HcStatus status = hc_warthog_place(&car->motion, &car->source->chassis,
                match->config.collision, match->config.collision_scratch);
            if (status == HC_NOT_READY) return HC_OK;
            if (status != HC_OK) return status;
        }
        if (seat == HC_VSEAT_DRIVER) car->driver = (uint8_t)slot;
        else if (seat == HC_VSEAT_GUNNER) {
            car->gunner = (uint8_t)slot;
            car->motion.turret_yaw = car->motion.yaw;
            car->motion.turret_pitch = 0;
        } else if (seat == HC_VSEAT_PASSENGER) {
            car->passenger = (uint8_t)slot;
        }
        actor->velocity = (HcCollisionPoint){0,0,0};
        actor->pitch = (seat == HC_VSEAT_DRIVER &&
                        car->source->chassis.vehicle_class == HC_VCLASS_WARTHOG &&
                        car->source->driver_cam.valid) ? car->source->driver_cam.pitch_auto_level : 0;
        actor->stance = 0;
        actor->grounded = 0;
        actor->ladder = UINT16_MAX;
        actor->melee_wait = 0;
        actor->throw_frame = 0;
        actor->zoom_level = 0;
        for (unsigned i = 0; i < 2; ++i) {
            actor->weapons[i].reload_wait = 0;
            actor->weapons[i].reload_phase = HC_RELOAD_NONE;
            actor->weapons[i].reload_started_empty = 0;
            actor->weapons[i].charge_ticks = 0;
        }
        actor->yaw = seat == HC_VSEAT_GUNNER ? car->motion.turret_yaw : car->motion.yaw;
        *consumed = true;
        return mount_point_for_seat(car, seat, &actor->position);
    }

    HcMatchWarthog *car = &match->warthogs[selected - match->warthogs];
    const unsigned car_index = (unsigned)(car - match->warthogs);
    tick_vehicle_cooldowns(match, car);
    if (use) {
        HcStatus status = dismount_seat(match, car, seat, actor);
        if (status != HC_NOT_READY) {
            *consumed = true;
            return status;
        }
    }

    if (seat == HC_VSEAT_DRIVER) {
        const HcVehicleClass vclass = (HcVehicleClass)car->source->chassis.vehicle_class;
        const HcWarthogMotion prior = car->motion;
        HcVehicleControls ctrl = {.axis_full = HC_AXIS_ONE};
        const int16_t look_x = actions->look_x == INT16_MIN ? -HC_AXIS_ONE : actions->look_x;
        const int16_t move_x = actions->move_x == INT16_MIN ? -HC_AXIS_ONE : actions->move_x;
        ctrl.handbrake = (uint8_t)(((actions->held | actions->pressed) & HC_ACTION_BIT(HC_JUMP)) != 0);
        if (vclass == HC_VCLASS_WARTHOG) {
            const int16_t h = look_x ? look_x : move_x;
            ctrl.throttle = actions->move_y;
            ctrl.steer = (int16_t)-h;
        } else if (vclass == HC_VCLASS_GHOST) {
            ctrl.throttle = actions->move_y;
            ctrl.strafe = move_x;
            ctrl.steer = (int16_t)-look_x;
        } else if (vclass == HC_VCLASS_SCORPION) {
            ctrl.throttle = actions->move_y;
            ctrl.steer = (int16_t)-move_x;
            ctrl.aim_yaw = (int16_t)-look_x;
            ctrl.pitch_input = actions->look_y;
        } else if (vclass == HC_VCLASS_BANSHEE) {
            const int16_t h = look_x ? look_x : move_x;
            ctrl.throttle = actions->move_y;
            ctrl.steer = (int16_t)-h;
            ctrl.pitch_input = actions->look_y;
        } else {
            ctrl.aim_yaw = (int16_t)-look_x;
            ctrl.pitch_input = actions->look_y;
        }
        HcStatus status = HC_OK;
        const bool parked_ground =
            (vclass == HC_VCLASS_WARTHOG || vclass == HC_VCLASS_GHOST || vclass == HC_VCLASS_SCORPION) &&
            car->motion.grounded && !car->motion.speed && !car->motion.strafe_vel && !car->motion.steering &&
            !ctrl.throttle && !ctrl.steer && !ctrl.strafe && !ctrl.handbrake &&
            ((match->tick + car_index) & 3u) != 0u;
        if (parked_ground) {
            if (vclass == HC_VCLASS_SCORPION) {
                const HcWarthogRules *cr = &car->source->chassis;
                const int32_t t_step = cr->turret_turn_step ? cr->turret_turn_step : cr->turn_step;
                const int32_t p_step = cr->pitch_step ? cr->pitch_step : 364;
                const int16_t p_min = (cr->pitch_min || cr->pitch_max) ? cr->pitch_min : -2730;
                const int16_t p_max = (cr->pitch_min || cr->pitch_max) ? cr->pitch_max : 5460;
                if (ctrl.aim_yaw)
                    car->motion.turret_yaw = (uint16_t)(car->motion.turret_yaw + (int32_t)ctrl.aim_yaw * t_step / HC_AXIS_ONE);
                if (ctrl.pitch_input)
                    car->motion.turret_pitch = v_clamp_pitch(
                        car->motion.turret_pitch + (int32_t)ctrl.pitch_input * p_step / HC_AXIS_ONE, p_min, p_max);
            }
        } else {
            status = hc_vehicle_move(&car->motion, &car->source->chassis, &ctrl,
                match->config.rules->tick_hz, match->config.collision, match->config.collision_scratch);
            if (status != HC_OK) return status;
            if (vclass != HC_VCLASS_BANSHEE && vclass != HC_VCLASS_TURRET &&
                match->config.has_min_walkable_z &&
                car->motion.position.z < match->config.min_walkable_z + 2 * HC_SWEEP_ONE &&
                (car->motion.position.x != prior.position.x || car->motion.position.y != prior.position.y)) {
                const int32_t min_z = match->config.min_walkable_z;
                int32_t new_gz = 0, prior_gz = 0;
                const int has_new = vehicle_floor_at(match, car->motion.position, &new_gz);
                if (!has_new || new_gz < min_z) {
                    const int has_prior = vehicle_floor_at(match, prior.position, &prior_gz);
                    const int moving_deeper = (!has_new && has_prior) ||
                        (has_new && (has_prior ? (new_gz < prior_gz)
                                               : (car->motion.position.z < prior.position.z)));
                    if (moving_deeper) {
                        /* Preserve driver steering yaw so vehicles can turn back toward shore cleanly. */
                        const uint16_t steered_yaw = car->motion.yaw;
                        car->motion = prior;
                        car->motion.yaw = steered_yaw;
                        car->motion.speed = 0;
                        car->motion.strafe_vel = 0;
                    }
                }
            }
            if ((car->motion.position.x != prior.position.x || car->motion.position.y != prior.position.y ||
                 car->motion.position.z != prior.position.z || car->motion.yaw != prior.yaw) &&
                vehicles_overlap(match, car_index)) {
                car->motion.position = prior.position;
                car->motion.yaw = prior.yaw;
                car->motion.speed = 0;
                car->motion.strafe_vel = 0;
            }
        }
        const uint8_t splat = check_splatter(match, car, slot);
        if (result_opt) result_opt->splattered_mask = splat;
        status = sync_passengers(match, car);
        if (status != HC_OK) return status;

        if (vclass != HC_VCLASS_WARTHOG && !car->source->has_gunner) {
            const uint32_t trigger = actions->pressed | actions->held;
            if ((trigger & HC_ACTION_BIT(HC_FIRE)) && car->source->primary_weapon && car->source->primary_weapon->ready) {
                status = hc_match_vehicle_fire(match, slot, false, result_opt);
                if (status != HC_OK) return status;
            }
            if ((trigger & HC_ACTION_BIT(HC_THROW_GRENADE)) && car->source->secondary_weapon && car->source->secondary_weapon->ready) {
                status = hc_match_vehicle_fire(match, slot, true, result_opt);
                if (status != HC_OK) return status;
            }
        }
        actor->yaw = (vclass == HC_VCLASS_SCORPION || vclass == HC_VCLASS_TURRET) ?
            car->motion.turret_yaw : car->motion.yaw;
        if (vclass == HC_VCLASS_WARTHOG && car->source->driver_cam.valid) {
            const HcVehicleSeatCamera *cam = &car->source->driver_cam;
            const int32_t step = car->source->chassis.pitch_step;
            int32_t pitch = actor->pitch;
            if (actions->look_y)
                pitch += (int32_t)actions->look_y * step / HC_AXIS_ONE;
            else if (ctrl.throttle && step) {
                int32_t delta = cam->pitch_auto_level - pitch;
                pitch += delta > step ? step : delta < -step ? -step : delta;
            }
            actor->pitch = v_clamp_pitch(pitch, cam->pitch_min, cam->pitch_max);
        } else {
            actor->pitch = (vclass == HC_VCLASS_SCORPION || vclass == HC_VCLASS_TURRET) ?
                car->motion.turret_pitch : (vclass == HC_VCLASS_BANSHEE ? car->motion.pitch : 0);
        }
    } else if (seat == HC_VSEAT_GUNNER) {
        const HcWarthogRules *cr = &car->source->chassis;
        const HcVehicleSeatCamera *gcam = &car->source->gunner_cam;
        const int32_t y_step = cr->turret_turn_step ? cr->turret_turn_step : match->config.rules->biped.turn_yaw;
        const int32_t p_step = cr->pitch_step ? cr->pitch_step : match->config.rules->biped.turn_pitch;
        const int16_t p_min = (gcam->valid && (gcam->pitch_min || gcam->pitch_max)) ? gcam->pitch_min :
            ((cr->pitch_min || cr->pitch_max) ? cr->pitch_min : -5460);
        const int16_t p_max = (gcam->valid && (gcam->pitch_min || gcam->pitch_max)) ? gcam->pitch_max :
            ((cr->pitch_min || cr->pitch_max) ? cr->pitch_max : 8192);
        if (actions->look_x)
            car->motion.turret_yaw = (uint16_t)(car->motion.turret_yaw - (int32_t)actions->look_x * y_step / HC_AXIS_ONE);
        if (actions->look_y)
            car->motion.turret_pitch = v_clamp_pitch(
                car->motion.turret_pitch + (int32_t)actions->look_y * p_step / HC_AXIS_ONE, p_min, p_max);
        actor->yaw = car->motion.turret_yaw;
        actor->pitch = car->motion.turret_pitch;
        const uint32_t trigger = actions->pressed | actions->held;
        if ((trigger & HC_ACTION_BIT(HC_FIRE)) && car->source->primary_weapon && car->source->primary_weapon->ready) {
            HcStatus status = hc_match_vehicle_fire(match, slot, false, result_opt);
            if (status != HC_OK) return status;
        }
        if ((trigger & HC_ACTION_BIT(HC_THROW_GRENADE)) && car->source->secondary_weapon && car->source->secondary_weapon->ready) {
            HcStatus status = hc_match_vehicle_fire(match, slot, true, result_opt);
            if (status != HC_OK) return status;
        }
    } else {
        const HcMatchBipedRules *biped = &match->config.rules->biped;
        if (actions->look_x)
            actor->yaw = (uint16_t)(actor->yaw - (int32_t)actions->look_x * biped->turn_yaw / HC_AXIS_ONE);
        if (actions->look_y) {
            const HcVehicleSeatCamera *cam = &car->source->passenger_cam;
            const bool limited = cam->valid && cam->pitch_min < cam->pitch_max;
            actor->pitch = v_clamp_pitch(actor->pitch + (int32_t)actions->look_y * biped->turn_pitch / HC_AXIS_ONE,
                                        limited ? cam->pitch_min : -12000, limited ? cam->pitch_max : 12000);
        }
    }

    *consumed = true;
    return mount_point_for_seat(car, seat, &actor->position);
}

HcStatus hc_match_warthog_step(HcMatch *match, unsigned slot, int16_t throttle, int16_t steer,
                               bool use, bool *consumed)
{
    if (!match || !consumed) return HC_INVALID_ARGUMENT;
    *consumed = false;
    if (!match->warthog_count || slot >= match->config.roster.humans) return HC_OK;
    HcActions actions = {
        .pressed = use ? HC_ACTION_BIT(HC_USE) : 0,
        .move_y = throttle,
        .look_x = (int16_t)(steer == INT16_MIN ? HC_AXIS_ONE : -steer)
    };
    return hc_match_vehicle_step(match, slot, &actions, NULL, consumed);
}

void hc_match_warthog_detach_dead(HcMatch *match)
{
    for (unsigned i = 0; i < match->warthog_count; ++i) {
        HcMatchWarthog *car = &match->warthogs[i];
        if (car->driver != HC_MATCH_NO_SLOT && !match->actors[car->driver].alive) {
            car->driver = HC_MATCH_NO_SLOT;
            car->motion.speed = 0;
            car->motion.steering = 0;
            car->motion.strafe_vel = 0;
            car->motion.vertical_vel = 0;
        }
        if (car->gunner != HC_MATCH_NO_SLOT && !match->actors[car->gunner].alive)
            car->gunner = HC_MATCH_NO_SLOT;
        if (car->passenger != HC_MATCH_NO_SLOT && !match->actors[car->passenger].alive)
            car->passenger = HC_MATCH_NO_SLOT;
    }
}

HC_MW_COLD HcStatus hc_match_warthog_camera_ex(const HcMatch *match, unsigned actor, bool split_screen,
                                               HcCollisionPoint *eye, HcCollisionPoint *forward)
{
    if (!match || !eye || !forward) return HC_INVALID_ARGUMENT;
    HcVehicleSeat seat = HC_VSEAT_NONE;
    const HcMatchWarthog *car = hc_match_vehicle_occupant(match, actor, &seat);
    if (!car) return HC_NOT_READY;
    const HcVehicleClass vclass = (HcVehicleClass)car->source->chassis.vehicle_class;
    const uint16_t cam_yaw = (seat == HC_VSEAT_GUNNER || vclass == HC_VCLASS_SCORPION || vclass == HC_VCLASS_TURRET) ?
        car->motion.turret_yaw : (seat == HC_VSEAT_PASSENGER ? match->actors[actor].yaw : car->motion.yaw);
    const int16_t cam_pitch = (seat == HC_VSEAT_GUNNER || vclass == HC_VCLASS_SCORPION || vclass == HC_VCLASS_TURRET) ?
        car->motion.turret_pitch : (seat == HC_VSEAT_PASSENGER ||
        (vclass == HC_VCLASS_WARTHOG && car->source->driver_cam.valid) ? match->actors[actor].pitch :
        (vclass == HC_VCLASS_BANSHEE ? car->motion.pitch : 0));

    const HcVehicleSeatCamera *scam = seat_camera_config(car->source, seat);
    bool third_person;
    HcCollisionPoint pivot_local;
    if (scam->valid) {
        third_person = scam->third_person != 0u;
        pivot_local = scam->pivot;
    } else if (seat == HC_VSEAT_PASSENGER) {
        third_person = false;
        pivot_local = seat_local_camera(car->source, seat);
    } else if (seat == HC_VSEAT_GUNNER) {
        third_person = true;
        pivot_local = car->source->gunner_mount;
    } else {
        third_person = true;
        pivot_local = (HcCollisionPoint){0, 0, 0};
    }

    HcCollisionPoint pivot;
    HcStatus status = hc_warthog_offset(car->motion.position, car->motion.yaw, pivot_local, &pivot);
    if (status != HC_OK) return status;

    HcCollisionPoint from, to;
    if (!third_person) {
        /* Authentic first-person passenger seat camera anchored to owned camera marker. */
        from = car->motion.position;
        to = pivot;
    } else {
        HcCollisionPoint arm;
        if (scam->valid && scam->track != NULL) {
            /* Interpolate owned 9-point Halo CE camera track across pitch (-90..+90 deg). */
            arm = interpolate_camera_track(scam->track, cam_pitch);
        } else {
            /* Legacy single-point fallback: full 3D (cam_yaw, cam_pitch) orbit around pivot. */
            const HcCollisionPoint base_arm = seat_local_camera(car->source, seat);
            const int32_t cp = v_sine((uint16_t)((uint16_t)cam_pitch + 16384u));
            const int32_t sp = v_sine((uint16_t)cam_pitch);
            arm.x = (int32_t)(((int64_t)base_arm.x * cp - (int64_t)base_arm.z * sp) >> 16);
            arm.y = base_arm.y;
            arm.z = (int32_t)(((int64_t)base_arm.x * sp + (int64_t)base_arm.z * cp) >> 16);
        }
        /* Framing belongs to the projection. Keep the same seat track and
           collision sweep for the same pose in either viewport layout. */
        (void)split_screen;
        status = hc_warthog_offset(pivot, cam_yaw, arm, &to);
        if (status != HC_OK) return status;
        from = pivot;
    }

    HcSweepHit hit;
    status = trace(match, from, to, (HcSweepBody){0, 0}, &hit);
    if (status != HC_OK) return status;
    *eye = hit.hit ? before_contact(from, to, hit.fraction) : to;
    *forward = aim_vector(cam_yaw, cam_pitch);
    return HC_OK;
}

HcStatus hc_match_warthog_camera(const HcMatch *match, unsigned actor,
                                 HcCollisionPoint *eye, HcCollisionPoint *forward)
{
    const bool split_screen = match != NULL && match->config.roster.humans > 1u;
    return hc_match_warthog_camera_ex(match, actor, split_screen, eye, forward);
}
#endif

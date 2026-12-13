#ifndef HC_MATCH_WARTHOG_H
#define HC_MATCH_WARTHOG_H

#include <stdbool.h>
#include "hc/input.h"
#include "hc/vehicle_motion.h"

enum { HC_MATCH_WARTHOG_LIMIT = 18, HC_VEHICLE_CAM_TRACK_POINTS = 9 };

typedef struct {
    HcCollisionPoint points[HC_VEHICLE_CAM_TRACK_POINTS];
} HcVehicleCameraTrack;

/* Owned per-seat camera pivot (camera marker bind position), optional 9-point trak,
   and owned pitch clamp bounds (BAM16). */
typedef struct {
    HcCollisionPoint pivot;
    const HcVehicleCameraTrack *track;
    int16_t pitch_min;
    int16_t pitch_max;
    uint8_t third_person;
    uint8_t valid;
    int16_t pitch_auto_level;
} HcVehicleSeatCamera;

typedef enum {
    HC_VSEAT_NONE = 0,
    HC_VSEAT_DRIVER = 1,
    HC_VSEAT_GUNNER = 2,
    HC_VSEAT_PASSENGER = 3
} HcVehicleSeat;

/* Tag-derived mounted vehicle weapon parameters. Missing/unready rules fail closed. */
typedef struct {
    /* Absolute bind points in vehicle-local forward, left, up coordinates. */
    HcCollisionPoint muzzle, muzzle_extra[2];
    HcCollisionPoint yaw_pivot, pitch_pivot;
    uint32_t interval_q16;
    int32_t velocity, range, gravity, radius;
    int32_t damage_min, damage_max, damage_base;
    int32_t flesh_modifier, shield_modifier;
    int32_t blast_inner, blast_outer, blast_core, blast_impulse;
    uint16_t spread;
    uint8_t pellets;
    uint8_t explosive;
    uint8_t weapon_id;
    uint8_t ready, muzzle_count;
} HcVehicleWeaponRules;

typedef struct {
    HcWarthogRules chassis;
    HcCollisionPoint mount, camera;
    int32_t radius;
    /* Optional multi-seat offsets and mounted weapons (0 / NULL = single driver seat). */
    uint8_t has_gunner, has_passenger;
    HcCollisionPoint gunner_mount, gunner_camera;
    HcCollisionPoint passenger_mount, passenger_camera;
    const HcVehicleWeaponRules *primary_weapon;
    const HcVehicleWeaponRules *secondary_weapon;
    int32_t splatter_speed;
    /* Authentic Open CE seat camera pivots & 9-point tracks (zero-init falls back to legacy fields). */
    HcVehicleSeatCamera driver_cam;
    HcVehicleSeatCamera gunner_cam;
    HcVehicleSeatCamera passenger_cam;
} HcMatchWarthogSource;

typedef struct {
    HcWarthogMotion motion;
    const HcMatchWarthogSource *source;
    uint16_t site;
    uint8_t driver;
    uint8_t gunner;
    uint8_t passenger;
    uint8_t primary_muzzle, secondary_muzzle;
    uint32_t primary_wait_q16;
    uint32_t secondary_wait_q16;
    uint32_t cooldown_tick;
} HcMatchWarthog;

typedef struct {
    HcCollisionPoint position;
    uint16_t yaw, turret_yaw, wheel_spin;
    int16_t pitch, roll, turret_pitch;
    uint8_t vehicle_class;
    uint8_t driver_slot, gunner_slot, passenger_slot;
    uint16_t site;
} HcMatchVehiclePose;

typedef struct {
    uint8_t fired_primary;
    uint8_t fired_secondary;
    uint8_t weapon_id;
    uint8_t splattered_mask;
    HcCollisionPoint primary_origin, secondary_origin;
} HcVehicleStepResult;

struct HcMatch;
HcStatus hc_match_warthog_add(struct HcMatch *, uint16_t site, HcCollisionPoint, uint16_t yaw,
                              const HcMatchWarthogSource *);
const HcMatchWarthog *hc_match_warthog_site(const struct HcMatch *, uint16_t site);
const HcMatchWarthog *hc_match_warthog_driver(const struct HcMatch *, unsigned actor);
const HcMatchWarthog *hc_match_vehicle_occupant(const struct HcMatch *, unsigned actor,
                                                HcVehicleSeat *seat_out);
HcStatus hc_match_vehicle_pose(const struct HcMatch *, uint8_t index, HcMatchVehiclePose *out);
bool hc_match_warthog_use(const struct HcMatch *, unsigned actor);
HcStatus hc_match_warthog_step(struct HcMatch *, unsigned actor, int16_t throttle, int16_t steer,
                               bool use, bool *consumed);
HcStatus hc_match_vehicle_step(struct HcMatch *, unsigned actor, const HcActions *,
                               HcVehicleStepResult *result_opt, bool *consumed);
HcStatus hc_match_vehicle_fire(struct HcMatch *, unsigned actor, bool secondary,
                               HcVehicleStepResult *result_opt);
void hc_match_warthog_detach_dead(struct HcMatch *);
HcStatus hc_match_warthog_camera(const struct HcMatch *, unsigned actor,
                                 HcCollisionPoint *eye, HcCollisionPoint *forward);
HcStatus hc_match_warthog_camera_ex(const struct HcMatch *, unsigned actor, bool split_screen,
                                    HcCollisionPoint *eye, HcCollisionPoint *forward);

#endif

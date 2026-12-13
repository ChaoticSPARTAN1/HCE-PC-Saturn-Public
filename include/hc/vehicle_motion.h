#ifndef HC_VEHICLE_MOTION_H
#define HC_VEHICLE_MOTION_H

#include "hc/collision_sweep.h"

enum { HC_WARTHOG_MASS_POINTS = 15 };
typedef enum {
    HC_VCLASS_WARTHOG = 0,
    HC_VCLASS_GHOST = 1,
    HC_VCLASS_SCORPION = 2,
    HC_VCLASS_BANSHEE = 3,
    HC_VCLASS_TURRET = 4,
    HC_VCLASS_COUNT = 5
} HcVehicleClass;

typedef struct { HcCollisionPoint center; int32_t radius; } HcVehicleMassSphere;
typedef struct {
    HcVehicleMassSphere points[HC_WARTHOG_MASS_POINTS];
    int32_t forward_speed, reverse_speed, acceleration, deceleration;
    int16_t left_turn, right_turn;
    uint16_t turn_step;
    int32_t ground_depth;
    /* Optional multi-class vehicle fields (0 defaults to Warthog chassis). */
    uint8_t vehicle_class;
    uint8_t point_count; /* 0 = HC_WARTHOG_MASS_POINTS (15). */
    int32_t strafe_speed;
    int32_t hover_height;
    int32_t max_climb_speed;
    int32_t altitude_ceiling;
    int16_t pitch_min, pitch_max;
    uint16_t turret_turn_step;
    uint16_t pitch_step;
    int16_t max_bank_roll;
    int32_t wheel_circumference;
    int32_t suspension_step;
    /* Rigid chassis support vertices from the verified local hybrid bank. */
    uint8_t probe_count;
    HcCollisionPoint probe[12];
    /* Installed bounds in Q16. Zero radius disables the fast rejection. */
    struct { int32_t radius, low, high; } body_extent;
    struct { int32_t x, y, low; } support_extent;
} HcWarthogRules;

typedef struct {
    HcCollisionPoint position;
    int32_t speed;
    uint16_t yaw;
    int16_t steering;
    /* Extended live pose & multi-class velocity fields (0-initialized). */
    int32_t strafe_vel;
    int32_t vertical_vel;
    int16_t pitch, roll;
    uint16_t turret_yaw;
    int16_t turret_pitch;
    uint16_t wheel_spin;
    uint8_t grounded;
} HcWarthogMotion;

typedef struct {
    int16_t throttle;
    int16_t steer;
    int16_t strafe;
    int16_t pitch_input;
    int16_t aim_yaw;
    int16_t axis_full;
    uint8_t handbrake;
} HcVehicleControls;

/* Port ground chassis fixture. Source fields are fixed-step Q16.16 and BAM16.
   Every source mass sphere participates in conservative static BSP clearance. */
HcStatus hc_warthog_move(HcWarthogMotion *, const HcWarthogRules *,
                          int16_t throttle, int16_t steer, int16_t axis_full,
                          unsigned tick_hz,
                          const HcCollisionWireView *, HcSweepScratch *);
/* Multi-class fixed-step vehicle motion supporting Warthog, Ghost, Scorpion,
   Banshee, and Gun Turret physics with bounded BSP clearance. */
HcStatus hc_vehicle_move(HcWarthogMotion *, const HcWarthogRules *,
                         const HcVehicleControls *, unsigned tick_hz,
                         const HcCollisionWireView *, HcSweepScratch *);
/* Resolve an authored placement that intersects the conservative sphere hull.
   The lift is bounded by the original ground depth and the hull radii. */
HcStatus hc_warthog_place(HcWarthogMotion *, const HcWarthogRules *,
                         const HcCollisionWireView *, HcSweepScratch *);
HcStatus hc_warthog_offset(HcCollisionPoint origin, uint16_t yaw, HcCollisionPoint local,
                          HcCollisionPoint *out);

#endif

#ifndef HC_VEHICLE_MOTION_H
#define HC_VEHICLE_MOTION_H

#include "hc/collision_sweep.h"

enum { HC_WARTHOG_MASS_POINTS = 15 };
typedef struct { HcCollisionPoint center; int32_t radius; } HcVehicleMassSphere;
typedef struct {
    HcVehicleMassSphere points[HC_WARTHOG_MASS_POINTS];
    int32_t forward_speed, reverse_speed, acceleration, deceleration;
    int16_t left_turn, right_turn;
    uint16_t turn_step;
} HcWarthogRules;

typedef struct {
    HcCollisionPoint position;
    int32_t speed;
    uint16_t yaw;
    int16_t steering;
} HcWarthogMotion;

/* Port ground chassis fixture. Source fields are fixed-step Q16.16 and BAM16.
   Every source mass sphere participates in conservative static BSP clearance.
   Source rigid-body suspension, pitch/roll and wheel traction are separate. */
HcStatus hc_warthog_move(HcWarthogMotion *, const HcWarthogRules *,
                          int16_t throttle, int16_t steer, int16_t axis_full,
                          unsigned tick_hz,
                          const HcCollisionWireView *, HcSweepScratch *);

#endif

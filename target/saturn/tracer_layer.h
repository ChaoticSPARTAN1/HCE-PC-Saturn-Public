#ifndef HC_SATURN_TRACER_LAYER_H
#define HC_SATURN_TRACER_LAYER_H

#include "hc/sim.h"

typedef struct { HcCollisionPoint from, to, velocity; } HcSaturnTracerPath;

HcStatus hc_saturn_tracers_stage(const HcSaturnTracerPath paths[HC_ACTORS], unsigned active,
                                HcEdition edition, unsigned view, unsigned *staged);
unsigned hc_saturn_tracers_pixels(unsigned view);

#endif

#ifndef HC_WORLD_H
#define HC_WORLD_H
#include "hc/core.h"
typedef struct { const HcMap *map; const HcResource *resource; HcSourcePoint from, to; HcHandle actor; HcBuffer results; } HcWorldRequest;
/* Unimplemented operations leave all caller outputs and runtime state unchanged. */
HcStatus hc_world_load(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_validate_completeness(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_trace(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_collide(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_spawn(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_pickup_respawn(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_teleport(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_lift(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_hazard(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_material_response(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_stream_union(HcRuntime *, const HcWorldRequest *);
HcStatus hc_world_unload(HcRuntime *, const HcWorldRequest *);
#endif

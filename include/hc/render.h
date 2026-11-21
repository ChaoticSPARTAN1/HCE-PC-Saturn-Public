#ifndef HC_RENDER_H
#define HC_RENDER_H
#include "hc/core.h"
typedef struct { int16_t x,y; uint16_t width,height; } HcViewport;
typedef struct { uint8_t actor; HcViewport viewport; HcSourceTransform camera;
    double source_fov; } HcView;
typedef struct { uint64_t tick; HcHandle actors[HC_ACTORS]; HcBytes immutable_world;
    HcBytes immutable_effects; } HcSceneSnapshot;
typedef struct { const HcSceneSnapshot *scene; const HcView *views; size_t view_count; HcBuffer commands; HcHandle fence; } HcRenderRequest;
/* Unimplemented operations leave all caller outputs and runtime state unchanged. */
HcStatus hc_render_begin_frame(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_prepare_visibility(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_transform_clip(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_sort_commands(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_draw_world(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_draw_actors(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_draw_vehicles(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_draw_effects(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_draw_viewmodel(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_draw_hud(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_submit(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_wait_complete(HcRuntime *, const HcRenderRequest *);
HcStatus hc_render_present(HcRuntime *, const HcRenderRequest *);
#endif

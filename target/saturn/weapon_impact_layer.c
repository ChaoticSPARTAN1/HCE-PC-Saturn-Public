#include <jo/jo.h>
#include <string.h>

#include "hc/grenade_vfx.h"
#include "scene_transaction.h"
#include "weapon_impact_layer.h"

enum { IMPACT_LAYERS = 3, IMPACT_FRAMES = 30 };
typedef struct {
    HcEffectFrame image;
    HcBillboardExtent extent;
    uint32_t fade[2];
} ImpactFrame;
typedef struct {
    uint8_t count;
    uint32_t radius[2];
    uint8_t frames[IMPACT_FRAMES];
} ImpactProgram;
#include "weapon_impact_source.h"

typedef struct {
    HcCollisionPoint position;
    uint32_t tick, radius;
    uint8_t program;
} Impact;
typedef struct {
    const HcEffectFrame *image;
    HcEffectRect rect;
    uint8_t view, opacity;
} ImpactPaint;

static Impact impacts[IMPACT_LAYERS];
static ImpactPaint paints[HC_VIEWS][IMPACT_LAYERS];
static uint32_t serial;
volatile uint32_t hc_live_weapon_impacts[1+4*HC_VIEWS];

void hc_saturn_weapon_impacts_reset(void)
{
    memset(impacts,0,sizeof(impacts));
    memset((void *)hc_live_weapon_impacts,0,sizeof(hc_live_weapon_impacts));
    serial = 0;
}

void hc_saturn_weapon_impacts_record(unsigned map, uint32_t tick, const HcMatchEvents *events)
{
    if (map >= HC_MAPS) return;
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->kind != HC_MATCH_WORLD_IMPACT || event->weapon >= HC_WEAPONS ||
                event->material >= HC_MATCH_MATERIAL_TYPES || event->effect_variant)
            continue;
        const unsigned route = impact_routes[map][event->weapon][event->material];
        if (!route) continue;
        const ImpactProgram *program = &impact_programs[route-1];
        const uint32_t random = (serial + 1) * UINT32_C(2654435761);
        const uint32_t span = program->radius[1] - program->radius[0];
        const uint32_t radius = program->radius[0] + ((random >> 16)*span >> 16);
        impacts[serial++ % IMPACT_LAYERS] = (Impact){event->position,tick,radius,route};
    }
    hc_live_weapon_impacts[0] = serial;
}

static HcStatus paint_impact(void *context, const jo_vdp1_window *window)
{
    const ImpactPaint *paint = context;
    const HcEffectRect clip = {window->left,window->top,window->right-window->left+1,
                              window->bottom-window->top+1};
    HcEffectBlendStats stats;
    HcStatus status = hc_effect_blit_add_faded((void *)JO_VDP1_FB,512,256,clip,paint->rect,paint->image,
                                             paint->opacity,&stats);
    if (status == HC_OK) hc_live_weapon_impacts[1+paint->view] += stats.changed;
    return status;
}

static HcBillboardExtent scale_extent(HcBillboardExtent shape, uint32_t radius)
{
    shape.width = (int32_t)((int64_t)shape.width*radius >> 16);
    shape.height = (int32_t)((int64_t)shape.height*radius >> 16);
    shape.anchor_x = (int32_t)((int64_t)shape.anchor_x*radius >> 16);
    shape.anchor_y = (int32_t)((int64_t)shape.anchor_y*radius >> 16);
    return shape;
}

HcStatus hc_saturn_weapon_impacts_stage(unsigned view, uint32_t tick)
{
    if (view >= HC_VIEWS || __jo_vdp1_current_window != (int)view) return HC_INVALID_ARGUMENT;
    if (!serial) return HC_OK;
    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];
    for (unsigned i = 0; i < IMPACT_LAYERS; ++i) {
        const Impact *impact = &impacts[i];
        if (!impact->program) continue;
        const ImpactProgram *program = &impact_programs[impact->program-1];
        const uint32_t age = tick - impact->tick;
        if (age >= program->count) continue;
        const ImpactFrame *frame = &impact_frames[program->frames[age]];
        ImpactPaint *paint = &paints[view][i];
        uint16_t depth;
        const HcBillboardExtent extent = scale_extent(frame->extent,impact->radius);
        HcStatus status = hc_grenade_billboard(matrix,__jo_vdp1_projection_distance,__jo_vdp1_near_z,
            window->center_x,window->center_y,impact->position,extent,&paint->rect,&depth);
        if (status == HC_NOT_READY) {
            ++hc_live_weapon_impacts[1+HC_VIEWS+view];
            continue;
        }
        if (status != HC_OK) return status;
        const uint32_t extent_pixels = paint->rect.width > paint->rect.height ? paint->rect.width : paint->rect.height;
        if (extent_pixels > hc_live_weapon_impacts[1+2*HC_VIEWS+view])
            hc_live_weapon_impacts[1+2*HC_VIEWS+view] = extent_pixels;
        const uint32_t size = extent_pixels << 16;
        if (size <= frame->fade[0]) continue;
        if (paint->rect.x > window->right || paint->rect.x+paint->rect.width <= window->left ||
            paint->rect.y > window->bottom || paint->rect.y+paint->rect.height <= window->top) continue;
        paint->image = &frame->image;
        paint->view = view;
        paint->opacity = size >= frame->fade[1] ? 255 :
            (uint8_t)(255u*(size-frame->fade[0])/(frame->fade[1]-frame->fade[0]));
        /* Make the effect coplanar with the original impact and sort it just ahead of the wall. */
        int key = (int)depth + __jo_vdp1_depth_bias - 1;
        status = hc_saturn_scene_paint(paint_impact,paint,key < 0 ? 0 : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
        if (status != HC_OK) return status;
        ++hc_live_weapon_impacts[1+3*HC_VIEWS+view];
    }
    return HC_OK;
}

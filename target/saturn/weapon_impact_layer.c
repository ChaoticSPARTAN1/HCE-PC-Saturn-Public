#include <jo/jo.h>
#include <string.h>

#include "hc/grenade_vfx.h"
#include "scene_transaction.h"
#include "weapon_impact_layer.h"

enum {
    IMPACT_LAYERS = 6,
    IMPACT_FRAMES = 30,
    DECAL_LAYERS = 6,
    MAX_VISIBLE_DECALS = 3,
    MAX_VISIBLE_DECALS_SPLIT = 2,
    MAX_VISIBLE_IMPACTS = 6,
    DECAL_MIN_PX = 2,
    DECAL_MAX_PX = 40,
    IMPACT_MAX_PX = 44,
    EXPLOSIVE_MAX_PX = 56,
    DECAL_LIFE_TICKS = 120,
    DECAL_GLOW_TICKS = 45,
    IMPACT_FLAG_EXPLOSIVE = 1u,
    DECAL_KIND_DEFAULT = 0u,
    DECAL_KIND_SCORPION = 1u,
    DECAL_KIND_ROCKET = 2u,
    DECAL_KIND_FUEL_ROD = 3u
};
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
typedef struct {
    uint8_t base_frame;
    uint8_t glow_frame; /* 0 = none, 1+ = index into decal_frames */
    uint32_t radius_q16;
    uint32_t glow_radius_q16;
} ImpactDecalSpec;
#include "weapon_impact_source.h"

typedef struct {
    HcCollisionPoint position;
    uint32_t tick, radius;
    uint8_t program;
    uint8_t frame_hold;
    uint8_t flags;
} Impact;
typedef struct {
    HcCollisionPoint position;
    uint32_t tick;
    uint8_t spec, scale_q4, kind;
} SurfaceDecal;
typedef struct {
    const HcEffectFrame *image;
    HcEffectRect rect;
    uint8_t view, opacity, additive;
} ImpactPaint;
typedef struct {
    const HcEffectFrame *image;
    const HcEffectFrame *glow_image;
    HcEffectRect rect;
    HcEffectRect glow_rect;
    uint8_t view, opacity, additive, glow_opacity;
} DecalPaint;

typedef struct {
    DecalPaint decals[MAX_VISIBLE_DECALS];
    ImpactPaint impacts[MAX_VISIBLE_IMPACTS];
    uint8_t view;
    uint8_t decal_count;
    uint8_t impact_count;
} ViewImpactBatch;

static Impact impacts[IMPACT_LAYERS];
/* A position survives retirement of the live projectile. Coalesce the two
   pellets of a shot without taking any gameplay event or projectile slots. */
static struct {
    Impact sprite;
    uint32_t began;
    uint8_t material, pending;
} flame_hits[HC_ACTORS];

void hc_saturn_weapon_flame_contact(unsigned owner, uint32_t tick, HcCollisionPoint point, uint8_t material)
{
    if (owner >= HC_ACTORS || material >= HC_MATCH_MATERIAL_TYPES) return;
    Impact *sprite = &flame_hits[owner].sprite;
    if (!sprite->program || tick - sprite->tick >= 30u)
        flame_hits[owner].began = tick;
    sprite->tick = tick;
    sprite->position = point;
    flame_hits[owner].material = material;
    flame_hits[owner].pending = 1;
}

/* Isolate the two most recent super detonations from rapid contact sparks. */
static Impact combines[4];
static unsigned combine_next;
static SurfaceDecal decals[DECAL_LAYERS];
static ViewImpactBatch view_batches[HC_VIEWS];
static uint32_t serial, decal_serial, flame_serial, last_record_tick;
volatile uint32_t hc_live_weapon_impacts[1+4*HC_VIEWS];

void hc_saturn_weapon_impacts_reset(void)
{
    memset(impacts,0,sizeof(impacts));
    memset(flame_hits,0,sizeof(flame_hits));
    memset(combines,0,sizeof(combines));
    combine_next = 0;
    memset(decals,0,sizeof(decals));
    memset(view_batches,0,sizeof(view_batches));
    memset((void *)hc_live_weapon_impacts,0,sizeof(hc_live_weapon_impacts));
    serial = 0;
    decal_serial = 0;
    flame_serial = 0;
    last_record_tick = 0;
}

static bool is_explosive_event(const HcMatchEvent *event)
{
    if (event->vehicle_weapon == HC_VEH_WEP_SCORPION_CANNON ||
        event->vehicle_weapon == HC_VEH_WEP_ROCKET_WARTHOG ||
        event->vehicle_weapon == HC_VEH_WEP_BANSHEE_FUEL_ROD)
        return true;
    return event->vehicle_weapon == HC_VEH_WEP_NONE &&
           (event->weapon == HC_ROCKET_LAUNCHER || event->weapon == HC_FUEL_ROD);
}

static unsigned resolve_impact_weapon(unsigned weapon)
{
    switch ((HcWeaponId)weapon) {
    case HC_SNIPER_RIFLE:
        return HC_PISTOL;
    case HC_ROCKET_LAUNCHER:
    case HC_FUEL_ROD:
        return HC_PLASMA_PISTOL;
    case HC_NEEDLER:
        return HC_PLASMA_RIFLE;
    default:
        return weapon;
    }
}

static void spawn_impact_burst_ex(HcCollisionPoint pos, uint32_t tick, unsigned route,
                                  uint32_t radius_override, uint32_t radius_scale_q4,
                                  uint8_t frame_hold, uint8_t flags)
{
    if (!route) return;
    const ImpactProgram *program = &impact_programs[route - 1];
    uint32_t radius = radius_override;
    if (!radius) {
        const uint32_t random = (serial + 1) * UINT32_C(2654435761);
        const uint32_t span = program->radius[1] - program->radius[0];
        radius = program->radius[0] + ((random >> 16) * span >> 16);
        if (radius_scale_q4 && radius_scale_q4 != 16u)
            radius = (uint32_t)(((uint64_t)radius * radius_scale_q4) >> 4);
    }
    impacts[serial++ % IMPACT_LAYERS] = (Impact){
        pos, tick, radius, (uint8_t)route, frame_hold ? frame_hold : 1u, flags
    };
}

static void spawn_impact_burst(HcCollisionPoint pos, uint32_t tick, unsigned route, uint32_t radius_scale_q4)
{
    spawn_impact_burst_ex(pos, tick, route, 0u, radius_scale_q4, 1u, 0u);
}

static uint8_t explosive_decal_kind(const HcMatchEvent *event)
{
    if (event->vehicle_weapon == HC_VEH_WEP_SCORPION_CANNON) return DECAL_KIND_SCORPION;
    if (event->vehicle_weapon == HC_VEH_WEP_BANSHEE_FUEL_ROD ||
        (event->vehicle_weapon == HC_VEH_WEP_NONE && event->weapon == HC_FUEL_ROD))
        return DECAL_KIND_FUEL_ROD;
    return DECAL_KIND_ROCKET;
}

static void spawn_explosive_decal(unsigned map, uint32_t tick, HcCollisionPoint pos,
                                  const int16_t normal[3], uint8_t kind)
{
    const unsigned ed = decal_map_edition[map] & 1u;
    unsigned dspec = 0u;
    if (kind == DECAL_KIND_FUEL_ROD) {
        dspec = decal_routes[ed][HC_PLASMA_PISTOL][0];
    } else {
        /* Dark charcoal scorch crater (never green plasma pistol glow). */
        dspec = decal_routes[ed][HC_PLASMA_RIFLE][0];
        if (!dspec) dspec = decal_routes[ed][HC_PISTOL][0];
    }
    if (!dspec) return;
    if (normal) {
        pos.x += normal[0] >> 4;
        pos.y += normal[1] >> 4;
        pos.z += normal[2] >> 4;
    } else {
        pos.z += 2048;
    }
    const uint8_t dscale = (kind == DECAL_KIND_SCORPION) ? 112u
                         : (kind == DECAL_KIND_ROCKET) ? 80u : 56u;
    decals[decal_serial++ % DECAL_LAYERS] = (SurfaceDecal){pos, tick, (uint8_t)dspec, dscale, kind};
}

void hc_saturn_weapon_impacts_record(unsigned map, uint32_t tick, const HcMatchEvents *events)
{
    if (map >= HC_MAPS || !events) return;
    if (tick < last_record_tick)
        hc_saturn_weapon_impacts_reset();
    last_record_tick = tick;
    for (unsigned i = 0; i < HC_ACTORS; ++i) {
        if (!flame_hits[i].pending) continue;
        flame_hits[i].pending = 0;
        const unsigned route = impact_routes[map][HC_FLAMETHROWER][flame_hits[i].material];
        Impact *sprite = &flame_hits[i].sprite;
        sprite->program = (uint8_t)route;
        if (route) {
            const uint32_t *bounds = impact_programs[route-1].radius;
            sprite->radius = (bounds[0] + bounds[1]) >> 1;
            sprite->frame_hold = 2u;
            ++flame_serial;
        }
    }
    enum { MAX_TICK_CRATERS = 8 };
    HcCollisionPoint world_craters[MAX_TICK_CRATERS];
    uint8_t world_crater_used[MAX_TICK_CRATERS] = {0};
    unsigned world_crater_count = 0u;
    for (size_t i = 0; i < events->count && world_crater_count < MAX_TICK_CRATERS; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->kind == HC_MATCH_WORLD_IMPACT && event->weapon < HC_WEAPONS &&
                event->material < HC_MATCH_MATERIAL_TYPES && is_explosive_event(event)) {
            world_craters[world_crater_count++] = event->position;
        }
    }
    for (size_t i = 0; i < events->count; ++i) {
        const HcMatchEvent *event = &events->items[i];
        if (event->kind == HC_MATCH_SUPERCOMBINE) {
            for (unsigned j = 0; j < 2; ++j) {
                combines[combine_next++ & 3u] = (Impact){event->position,tick,65536u,
                    combine_routes[map][j],3u,IMPACT_FLAG_EXPLOSIVE};
            }
            continue;
        }
        /* World-space vehicle cannon / turret / chaingun muzzle flashes. */
        if (event->kind == HC_MATCH_FIRED && event->vehicle_weapon != HC_VEH_WEP_NONE) {
            uint32_t muzzle_scale = 24u; /* 1.5x */
            unsigned muzzle_route = 1u;
            if (event->vehicle_weapon == HC_VEH_WEP_SCORPION_CANNON) {
                spawn_impact_burst_ex(event->position, tick, 1u, 36000u, 16u, 2u, IMPACT_FLAG_EXPLOSIVE);
                continue;
            } else if (event->vehicle_weapon == HC_VEH_WEP_WARTHOG_CHAINGUN ||
                       event->vehicle_weapon == HC_VEH_WEP_SCORPION_COAX ||
                       event->vehicle_weapon == HC_VEH_WEP_ROCKET_WARTHOG) {
                muzzle_scale = 32u; /* 2.0x */
            } else if (event->vehicle_weapon == HC_VEH_WEP_GHOST_PLASMA ||
                       event->vehicle_weapon == HC_VEH_WEP_BANSHEE_PLASMA ||
                       event->vehicle_weapon == HC_VEH_WEP_BANSHEE_FUEL_ROD ||
                       event->vehicle_weapon == HC_VEH_WEP_SHADE_TURRET) {
                muzzle_route = impact_routes[map][HC_PLASMA_PISTOL][0];
                if (!muzzle_route) muzzle_route = 1u;
            }
            spawn_impact_burst(event->position, tick, muzzle_route, muzzle_scale);
            continue;
        }
        /* Explosive detonations: bold multi-stage fireball + smoke flash visible from tank distance. */
        if (event->kind == HC_MATCH_DETONATED && is_explosive_event(event)) {
            const uint8_t kind = explosive_decal_kind(event);
            const HcCollisionPoint p = event->position;
            if (kind == DECAL_KIND_SCORPION) {
                /* 90mm Scorpion cannon shell: 4-part blooming fireball & shockwave burst (~16 ticks). */
                spawn_impact_burst_ex((HcCollisionPoint){p.x, p.y, p.z + 16384},
                                      tick, 1u, 98304u, 16u, 4u, IMPACT_FLAG_EXPLOSIVE);
                spawn_impact_burst_ex((HcCollisionPoint){p.x, p.y, p.z + 45875},
                                      tick + 2u, 1u, 81920u, 16u, 4u, IMPACT_FLAG_EXPLOSIVE);
                spawn_impact_burst_ex((HcCollisionPoint){p.x + 26214, p.y + 19661, p.z + 13107},
                                      tick + 1u, 1u, 65536u, 16u, 3u, IMPACT_FLAG_EXPLOSIVE);
                spawn_impact_burst_ex((HcCollisionPoint){p.x - 26214, p.y - 19661, p.z + 13107},
                                      tick + 1u, 1u, 65536u, 16u, 3u, IMPACT_FLAG_EXPLOSIVE);
            } else {
                spawn_impact_burst_ex((HcCollisionPoint){p.x, p.y, p.z + 13107},
                                      tick, 1u, 65536u, 16u, 3u, IMPACT_FLAG_EXPLOSIVE);
                spawn_impact_burst_ex((HcCollisionPoint){p.x, p.y, p.z + 32768},
                                      tick + 1u, 1u, 49152u, 16u, 3u, IMPACT_FLAG_EXPLOSIVE);
            }
            bool matched_world_decal = false;
            for (unsigned c = 0u; c < world_crater_count; ++c) {
                if (world_crater_used[c]) continue;
                const int32_t dx = p.x - world_craters[c].x;
                const int32_t dy = p.y - world_craters[c].y;
                const int32_t dz = p.z - world_craters[c].z;
                if (dx >= -4096 && dx <= 4096 &&
                    dy >= -4096 && dy <= 4096 &&
                    dz >= -4096 && dz <= 4096) {
                    world_crater_used[c] = 1u;
                    matched_world_decal = true;
                    break;
                }
            }
            if (!matched_world_decal) {
                /* Ensure crater/scorch decal always appears even when contact-material lookup is absent. */
                spawn_explosive_decal(map, tick, p, NULL, kind);
            }
            continue;
        }
        if (event->kind != HC_MATCH_WORLD_IMPACT || event->weapon >= HC_WEAPONS ||
                event->material >= HC_MATCH_MATERIAL_TYPES)
            continue;
        const bool explosive = is_explosive_event(event);
        if (explosive) {
            const uint8_t kind = explosive_decal_kind(event);
            spawn_explosive_decal(map, tick, event->position, event->impact_normal, kind);
            continue;
        }
        const unsigned wid = resolve_impact_weapon(event->weapon);
        unsigned route = impact_routes[map][wid][event->material];
        if (!route && wid != HC_PISTOL)
            route = impact_routes[map][HC_PISTOL][event->material];
        if (route)
            spawn_impact_burst(event->position, tick, route, 16u);
        const unsigned ed = decal_map_edition[map] & 1u;
        unsigned dspec = decal_routes[ed][wid][event->material];
        if (!dspec && wid != HC_PISTOL)
            dspec = decal_routes[ed][HC_PISTOL][event->material];
        if (dspec) {
            /* Slightly offset decal off the wall along surface normal to prevent depth fighting. */
            HcCollisionPoint pos = event->position;
            pos.x += event->impact_normal[0] >> 4;
            pos.y += event->impact_normal[1] >> 4;
            pos.z += event->impact_normal[2] >> 4;
            decals[decal_serial++ % DECAL_LAYERS] = (SurfaceDecal){pos, tick, (uint8_t)dspec, 16u, DECAL_KIND_DEFAULT};
        }
    }
    hc_live_weapon_impacts[0] = serial + decal_serial + flame_serial + combine_next;
}

static __attribute__((optimize("Os"), noinline)) HcStatus paint_decal_batch(void *context, const jo_vdp1_window *window)
{
    const ViewImpactBatch *batch = context;
    const HcEffectRect clip = {window->left,window->top,window->right-window->left+1,
                              window->bottom-window->top+1};
    /* Draw collected decals far-to-near so closer scorch marks layer cleanly. */
    for (unsigned i = batch->decal_count; i > 0u; --i) {
        const DecalPaint *paint = &batch->decals[i - 1u];
        HcEffectBlendStats stats;
        HcStatus status = paint->additive
            ? hc_effect_blit_add_faded((void *)JO_VDP1_FB,512,256,clip,paint->rect,paint->image,
                                       paint->opacity,&stats)
            : hc_effect_blit((void *)JO_VDP1_FB,512,256,clip,paint->rect,paint->image,&stats);
        if (status != HC_OK) return status;
        hc_live_weapon_impacts[1+batch->view] += stats.changed;
        if (paint->glow_image) {
            HcEffectBlendStats glow_stats;
            status = paint->glow_image->blend == HC_EFFECT_ADD
                ? hc_effect_blit_add_faded((void *)JO_VDP1_FB,512,256,clip,paint->glow_rect,
                                           paint->glow_image,paint->glow_opacity,&glow_stats)
                : hc_effect_blit((void *)JO_VDP1_FB,512,256,clip,paint->glow_rect,
                                 paint->glow_image,&glow_stats);
            if (status != HC_OK) return status;
            hc_live_weapon_impacts[1+batch->view] += glow_stats.changed;
        }
    }
    return HC_OK;
}

static __attribute__((optimize("Os"), noinline)) HcStatus paint_impact_batch(void *context, const jo_vdp1_window *window)
{
    const ViewImpactBatch *batch = context;
    const HcEffectRect clip = {window->left,window->top,window->right-window->left+1,
                              window->bottom-window->top+1};
    for (unsigned i = 0u; i < batch->impact_count; ++i) {
        const ImpactPaint *paint = &batch->impacts[i];
        HcEffectBlendStats stats;
        HcStatus status = paint->additive
            ? hc_effect_blit_add_faded((void *)JO_VDP1_FB,512,256,clip,paint->rect,paint->image,
                                       paint->opacity,&stats)
            : hc_effect_blit((void *)JO_VDP1_FB,512,256,clip,paint->rect,paint->image,&stats);
        if (status != HC_OK) return status;
        hc_live_weapon_impacts[1+batch->view] += stats.changed;
    }
    return HC_OK;
}

static HcBillboardExtent scale_extent(HcBillboardExtent shape, uint32_t radius)
{
    shape.width = (int32_t)((int64_t)shape.width*radius >> 16);
    shape.height = (int32_t)((int64_t)shape.height*radius >> 16);
    shape.anchor_x = (int32_t)((int64_t)shape.anchor_x*radius >> 16);
    shape.anchor_y = (int32_t)((int64_t)shape.anchor_y*radius >> 16);
    return shape;
}

static void clamp_effect_rect(HcEffectRect *rect, uint16_t min_px, uint16_t max_px)
{
    if (rect->width <= max_px && rect->height <= max_px) return;
    const int32_t cx = (int32_t)rect->x + (int32_t)rect->width / 2;
    const int32_t cy = (int32_t)rect->y + (int32_t)rect->height / 2;
    const uint16_t max_side = rect->width > rect->height ? rect->width : rect->height;
    const uint16_t nw = (uint16_t)((uint32_t)rect->width * max_px / max_side);
    const uint16_t nh = (uint16_t)((uint32_t)rect->height * max_px / max_side);
    rect->width = nw < min_px ? min_px : nw;
    rect->height = nh < min_px ? min_px : nh;
    int32_t nx = cx - (int32_t)(rect->width >> 1);
    int32_t ny = cy - (int32_t)(rect->height >> 1);
    if (nx < INT16_MIN) nx = INT16_MIN; else if (nx > INT16_MAX) nx = INT16_MAX;
    if (ny < INT16_MIN) ny = INT16_MIN; else if (ny > INT16_MAX) ny = INT16_MAX;
    rect->x = (int16_t)nx;
    rect->y = (int16_t)ny;
}

static bool project_decal_rect(const int32_t matrix[12], const jo_vdp1_window *window,
                               HcCollisionPoint position, uint32_t radius_q16,
                               HcEffectRect *rect, uint16_t *depth, HcStatus *err)
{
    const int32_t dia = (int32_t)(radius_q16 * 2u);
    const HcBillboardExtent extent = {dia, dia, (int32_t)radius_q16, (int32_t)radius_q16};
    HcStatus status = hc_grenade_billboard(matrix,__jo_vdp1_projection_distance,__jo_vdp1_near_z,
        window->center_x,window->center_y,position,extent,rect,depth);
    if (status == HC_NOT_READY) return false;
    if (status != HC_OK) {
        *err = status;
        return false;
    }
    if (rect->width < DECAL_MIN_PX || rect->height < DECAL_MIN_PX)
        return false;
    clamp_effect_rect(rect, DECAL_MIN_PX, DECAL_MAX_PX);
    if (rect->x > window->right || rect->x+rect->width <= window->left ||
        rect->y > window->bottom || rect->y+rect->height <= window->top)
        return false;
    return true;
}

HcStatus hc_saturn_weapon_impacts_stage(unsigned view, uint32_t tick)
{
    if (view >= HC_VIEWS || __jo_vdp1_current_window != (int)view) return HC_INVALID_ARGUMENT;
    if (!serial && !decal_serial && !flame_serial && !combine_next) return HC_OK;
    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];

    /* 1. Select up to max_decals (3 solo / 2 split) nearest/newest visible decals. */
    const unsigned max_decals = (window->bottom - window->top + 1 <= 160)
        ? MAX_VISIBLE_DECALS_SPLIT : MAX_VISIBLE_DECALS;
    typedef struct {
        DecalPaint paint;
        uint32_t age;
        uint16_t depth;
    } DecalCandidate;
    DecalCandidate visible[MAX_VISIBLE_DECALS];
    unsigned visible_count = 0u;

    for (unsigned i = 0; i < DECAL_LAYERS; ++i) {
        const SurfaceDecal *d = &decals[i];
        if (!d->spec || tick < d->tick) continue;
        const uint32_t age = tick - d->tick;
        if (age >= DECAL_LIFE_TICKS) continue;
        const ImpactDecalSpec *spec = &decal_specs[d->spec - 1];
        const HcEffectFrame *base_img = &decal_frames[spec->base_frame];
        HcEffectRect base_rect;
        uint16_t depth = 0u;
        HcStatus err = HC_OK;
        const uint32_t dscale = d->scale_q4 ? d->scale_q4 : 16u;
        const uint32_t base_rad = (uint32_t)(((uint64_t)spec->radius_q16 * dscale) >> 4);
        if (!project_decal_rect(matrix, window, d->position, base_rad, &base_rect, &depth, &err)) {
            if (err != HC_OK) return err;
            continue;
        }
        uint8_t base_op = 255;
        if (age > DECAL_LIFE_TICKS - 60u)
            base_op = (uint8_t)(255u * (DECAL_LIFE_TICKS - age) / 60u);
        DecalCandidate cand = {
            .paint = {
                .image = base_img,
                .glow_image = NULL,
                .rect = base_rect,
                .glow_rect = {0},
                .view = (uint8_t)view,
                .opacity = base_op,
                .additive = (uint8_t)(base_img->blend == HC_EFFECT_ADD),
                .glow_opacity = 0u
            },
            .age = age,
            .depth = depth
        };
        if (d->kind == DECAL_KIND_SCORPION || d->kind == DECAL_KIND_ROCKET) {
            /* Kinetic explosive craters get a fiery amber ember glow instead of plasma blue/green. */
            if (age < DECAL_GLOW_TICKS) {
                HcEffectRect glow_rect;
                uint16_t glow_depth = 0u;
                const uint32_t glow_rad = (base_rad * 5u) / 4u;
                if (project_decal_rect(matrix, window, d->position, glow_rad, &glow_rect, &glow_depth, &err)) {
                    cand.paint.glow_image = &impact_frames[0].image;
                    cand.paint.glow_rect = glow_rect;
                    cand.paint.glow_opacity = (uint8_t)(255u * (DECAL_GLOW_TICKS - age) / DECAL_GLOW_TICKS);
                } else if (err != HC_OK) {
                    return err;
                }
            }
        } else if (spec->glow_frame && age < DECAL_GLOW_TICKS) {
            HcEffectRect glow_rect;
            uint16_t glow_depth = 0u;
            const uint32_t raw_glow = spec->glow_radius_q16 ? spec->glow_radius_q16 : spec->radius_q16;
            const uint32_t glow_rad = (uint32_t)(((uint64_t)raw_glow * dscale) >> 4);
            if (project_decal_rect(matrix, window, d->position, glow_rad, &glow_rect, &glow_depth, &err)) {
                cand.paint.glow_image = &decal_frames[spec->glow_frame - 1];
                cand.paint.glow_rect = glow_rect;
                cand.paint.glow_opacity = (uint8_t)(255u * (DECAL_GLOW_TICKS - age) / DECAL_GLOW_TICKS);
            } else if (err != HC_OK) {
                return err;
            }
        }
        if (visible_count == max_decals) {
            const DecalCandidate *worst = &visible[visible_count - 1u];
            if (cand.depth > worst->depth || (cand.depth == worst->depth && cand.age >= worst->age))
                continue;
        }
        unsigned pos = (visible_count < max_decals) ? visible_count++ : (max_decals - 1u);
        while (pos && (cand.depth < visible[pos - 1u].depth ||
                       (cand.depth == visible[pos - 1u].depth && cand.age < visible[pos - 1u].age))) {
            visible[pos] = visible[pos - 1u];
            --pos;
        }
        visible[pos] = cand;
    }

    ViewImpactBatch *batch = &view_batches[view];
    batch->view = (uint8_t)view;
    batch->decal_count = 0u;
    batch->impact_count = 0u;
    uint16_t decal_key = 1u;
    uint16_t impact_key = 1u;

    int16_t queued_cx[MAX_VISIBLE_DECALS], queued_cy[MAX_VISIBLE_DECALS];
    for (unsigned i = 0; i < visible_count; ++i) {
        const HcEffectRect *r = &visible[i].paint.rect;
        const int16_t cx = (int16_t)(r->x + (r->width >> 1));
        const int16_t cy = (int16_t)(r->y + (r->height >> 1));
        bool dup = false;
        for (unsigned j = 0u; j < batch->decal_count; ++j) {
            int dx = cx - queued_cx[j];
            int dy = cy - queued_cy[j];
            if (dx >= -8 && dx <= 8 && dy >= -8 && dy <= 8) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        queued_cx[batch->decal_count] = cx;
        queued_cy[batch->decal_count] = cy;
        batch->decals[batch->decal_count++] = visible[i].paint;
        const int bias = visible[i].paint.glow_image ? 2 : 1;
        const int raw_key = (int)visible[i].depth + __jo_vdp1_depth_bias - bias;
        const uint16_t key = raw_key < 1 ? 1u : raw_key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)raw_key;
        if (key > decal_key) decal_key = key;
        ++hc_live_weapon_impacts[1+3*HC_VIEWS+view];
    }

    /* 2. Collect transient additive impact spark flashes & explosive fireballs into the same batch. */
    for (unsigned i = 0; i < IMPACT_LAYERS + 4 + HC_ACTORS && batch->impact_count < MAX_VISIBLE_IMPACTS; ++i) {
        const bool flame = i >= 4 && i < 4 + HC_ACTORS;
        const Impact *impact = i < 4 ? &combines[i] : flame ? &flame_hits[i-4].sprite : &impacts[i-4-HC_ACTORS];
        if (!impact->program || tick < impact->tick) continue;
        const ImpactProgram *program = &impact_programs[impact->program-1];
        const uint32_t hold = impact->frame_hold ? impact->frame_hold : 1u;
        const uint32_t age = tick - impact->tick;
        const uint32_t total_ticks = (uint32_t)program->count * hold;
        if (age >= total_ticks) continue;
        /* Keep the source 15 Hz sequence advancing during continuous contact.
           The most recent confirmed touch controls the one-second fade. */
        const uint32_t frame_idx = flame ? ((tick-flame_hits[i-4].began)/2u) % 9u : age / hold;
        const ImpactFrame *frame = &impact_frames[program->frames[frame_idx]];
        ImpactPaint paint = {0};
        uint16_t depth;
        uint32_t radius = impact->radius;
        HcStatus status;
        /* Bound the projected rectangle before the billboard safety check
           rejects very close contacts. Never shift the center or near plane. */
        for (unsigned attempt = 0; ; ++attempt) {
            const HcBillboardExtent extent = scale_extent(frame->extent,radius);
            status = hc_grenade_billboard(matrix,__jo_vdp1_projection_distance,__jo_vdp1_near_z,
                window->center_x,window->center_y,impact->position,extent,&paint.rect,&depth);
            if (!flame || status != HC_NOT_READY || attempt == 3) break;
            radius >>= 1;
        }
        if (status == HC_NOT_READY) {
            ++hc_live_weapon_impacts[1+HC_VIEWS+view];
            continue;
        }
        if (status != HC_OK) return status;
        const bool is_exp = (impact->flags & IMPACT_FLAG_EXPLOSIVE) != 0u;
        clamp_effect_rect(&paint.rect, DECAL_MIN_PX, flame ? 32 : is_exp ? EXPLOSIVE_MAX_PX : IMPACT_MAX_PX);
        const uint32_t extent_pixels = paint.rect.width > paint.rect.height ? paint.rect.width : paint.rect.height;
        if (extent_pixels > hc_live_weapon_impacts[1+2*HC_VIEWS+view])
            hc_live_weapon_impacts[1+2*HC_VIEWS+view] = extent_pixels;
        const uint32_t size = extent_pixels << 16;
        if (!is_exp && size <= frame->fade[0]) continue;
        if (is_exp && extent_pixels < 2u) continue;
        if (paint.rect.x > window->right || paint.rect.x+paint.rect.width <= window->left ||
            paint.rect.y > window->bottom || paint.rect.y+paint.rect.height <= window->top) continue;
        paint.image = &frame->image;
        paint.view = (uint8_t)view;
        paint.additive = 1u;
        if (is_exp) {
            /* Bright full-strength fireball early, tapering smoothly over the second half of bloom. */
            const uint32_t half = total_ticks / 2u;
            paint.opacity = (age <= half || total_ticks <= half) ? 255u :
                (uint8_t)(255u * (total_ticks - age) / (total_ticks - half));
        } else {
            paint.opacity = size >= frame->fade[1] ? 255 :
                (uint8_t)(255u*(size-frame->fade[0])/(frame->fade[1]-frame->fade[0]));
        }
        if (flame)
            paint.opacity = (uint8_t)(paint.opacity * (total_ticks - age) / total_ticks);
        batch->impacts[batch->impact_count++] = paint;
        const int raw_key = (int)depth + __jo_vdp1_depth_bias - 2;
        const uint16_t key = raw_key < 1 ? 1u : raw_key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)raw_key;
        if (key > impact_key) impact_key = key;
        ++hc_live_weapon_impacts[1+3*HC_VIEWS+view];
    }

    /* Register separate decal & impact paint callbacks (<= 2 per view) to prevent close sparks
       from pulling distant wall decals in front of intervening geometry. */
    if (batch->decal_count) {
        HcStatus status = hc_saturn_scene_paint(paint_decal_batch, batch, decal_key);
        if (status != HC_OK && status != HC_CAPACITY) return status;
    }
    if (batch->impact_count) {
        HcStatus status = hc_saturn_scene_paint(paint_impact_batch, batch, impact_key);
        if (status == HC_CAPACITY) return HC_OK;
        return status;
    }
    return HC_OK;
}

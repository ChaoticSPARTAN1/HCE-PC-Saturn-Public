#ifndef HC_SATURN_MAP_RENDER_H
#define HC_SATURN_MAP_RENDER_H

#include <jo/jo.h>
#include "hc/map_bank.h"
#include "hc/collision_loader.h"
#include "hc/visibility.h"

typedef HcStatus (*HcSaturnMapRead)(void *, uint32_t offset, uint32_t bytes, HcBuffer *);
typedef HcStatus (*HcSaturnSurfaceResolve)(void *, const HcMapMaterial *, uint32_t source_surface,
                                         jo_3d_polygon_attribute *);

typedef struct HcSaturnPreparedMapPage HcSaturnPreparedMapPage;

typedef struct {
    const HcMapBank *bank;
    HcSaturnPreparedMapPage *pages;
    uint32_t bsp, count, streamed_pages, spill_bounds_used;
    int32_t bounds[6];
    void *spill_cache;
    HcMapPortals portals;
} HcSaturnPreparedMap;

typedef HcSaturnPreparedMap HcSaturnMapRender;

/* Keep storage private to this cache and reset visibility when a map unloads. */
typedef struct {
    HcBuffer storage;
    const HcVisibilityView *visibility;
    const void *vis_data;
    uint32_t cluster;
    uint8_t portal_valid;
    uint8_t portal_cbytes;
    uint8_t portal_reachable[32];
    uint8_t portal_seed_count;
    uint32_t portal_seeds[8];
    const void *portal_data;
    uint8_t portal_projection[68];
} HcSaturnMapMaskCache;

typedef struct {
    const HcMapBank *bank;
    const HcMapTable *materials;
    const HcCollisionWireView *collision;
    const HcVisibilityView *visibility;
    const HcMapPortals *portals;
    uint32_t bsp;
    int32_t eye[3];
    HcSaturnMapRead read;
    void *read_context;
    HcSaturnSurfaceResolve resolve;
    void *resolve_context;
    HcBuffer work;
    HcBuffer spill_bounds; /* Optional disjoint persistent arena for spill span boxes. */
    const HcSaturnPreparedMap *prepared;
    HcSaturnMapMaskCache *mask_cache;
    uint32_t hidden_surface_first, hidden_surface_count;
    uint8_t prepare_span_bounds;
    uint8_t compact_topology;
    uint8_t allow_geometry_spill;
} HcSaturnMapRenderRequest;

typedef struct {
    uint32_t pages_read, pages_staged, pages_rejected, surfaces, cluster;
    uint8_t pvs_applied, pvs_reused;
} HcSaturnMapRenderStats;

/* Work RAM is 4-byte-aligned and disjoint from all input views. With dual-CPU
   support enabled, master and slave SH-2 may write disjoint vertex slices during
   staging and synchronize before return so the buffer can be reused per view. */
HcStatus hc_saturn_map_render_workspace(const HcMapBank *, const HcVisibilityView *, size_t *);

/* Validate every page during map load and store meshes in a disjoint arena.
   With geometry spill enabled, excess pages are decoded from the same
   source reader when visible. Keep the reader, arena, bank and textures live.
   Arena used and output update only on success. */
HcStatus hc_saturn_map_prepare(const HcSaturnMapRenderRequest *, HcBuffer *arena, HcSaturnPreparedMap *);

/* Expand validated compact pages before rendering. Keep the supplied arena
   disjoint from prepared data and live until the map is closed. */
size_t hc_saturn_map_expand(HcSaturnPreparedMap *, HcBuffer *arena);

/* Attach optional caller-owned storage for an LRU cache of prepared spill pages
   (standard 2 MB RAM mode). Pass storage == NULL or bytes == 0 to disable.
   Keep storage live until the map is closed. */
void hc_saturn_map_set_spill_cache(HcSaturnMapRender *render, void *storage, size_t bytes);

/* The caller owns the Jo viewport and actual look-at matrix. Request eye
   coordinates use native Q16.16 XYZ. Use matched verified BSP resources for
   visibility, or pass both NULL for conservative full submission. The style
   resolver supplies explicit source rendering semantics and a resident texture
   or a logical texture resolved by the scene batch callback. A page, data or
   resolve failure aborts the unsubmitted scene. Output is unchanged on failure. */
HcStatus hc_saturn_map_stage_view(const HcSaturnMapRenderRequest *, HcSaturnMapRenderStats *);

#endif

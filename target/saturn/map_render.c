#include "map_render.h"

#include "scene_transaction.h"
#include "render_profile.h"
#include "source_camera_guard.h"
#include "render_patch_cache.h"
#ifdef HC_RENDER_WORLD_CLIP
#include "world_clip.h"
#endif
#include <string.h>

extern bool __jo_sprite_end_codes[];
extern unsigned short __jo_sprite_mean_color[];
extern unsigned char __jo_3d_texture_flags[];

typedef struct {
    size_t page_bytes, mask_bytes, vertex_capacity, polygon_capacity, bytes;
} WorkspaceLayout;

enum {
    COMPACT_DELTA_MASK = 0x07FFu,
    COMPACT_STYLE_SHIFT = 11u,
    COMPACT_STYLE_MASK = 0x0Fu,
    COMPACT_QUAD_BIT = 0x8000u,
    COMPACT_DELTA_LIMIT = 2048u,
    HCGP_V4_RECORD_BYTES = 12u
};

typedef struct {
    /* Native Saturn quad (d != c) or triangle (d == c) with cooked lighting.
       meta: bits 0..10 = surface_delta, bits 11..14 = style, bit 15 = is_quad. */
    uint16_t a, b, c, d, color, meta;
} CompactQuad;

typedef struct {
    int16_t axes[6];
} SpillSpanBounds;

struct HcSaturnPreparedMapPage {
    HcMapEntry entry;
    jo_3d_mesh mesh;
    int32_t (*span_bounds)[6];
    uint16_t (*span_vrange)[2];
    SpillSpanBounds *spill_bounds;
    CompactQuad *quads;
    jo_3d_polygon_attribute *styles;
    uint16_t *surface_deltas;
    uint8_t style_count;
    uint8_t has_surface_deltas;
};

enum {
    SPAN_SURFACES = 16,
    SPILL_SPAN_SURFACES = 32,
    MAX_COMPACT_STYLES = 16,
    DUAL_CPU_MIN_VERTICES = 48,
    DUAL_CPU_MIN_EMIT_FACES = 64,
    SLAVE_MAX_CLIPS = 128,
    MAX_SORTED_PAGES = 256,
    SUBDIV_CLOSE_ZMIN = 28 * 65536,
    SUBDIV_CLOSE_ZSPAN = 14 * 65536,
    SUBDIV_CLOSE_AREA2 = 1024,
    CLIP_SUBDIV_MIN_ZSPAN = 18 * 65536,
    MIN_CAMERA_PVS_RADIUS_Q16 = 7864u,
    PORTAL_QUANT_MARGIN = 65536,
    PORTAL_MAX_CLUSTERS = 256u,
    PORTAL_MAX_PORTALS = 512u,
    PORTAL_MAX_STEPS = 96u
};

#define MASK_CACHE_PORTAL_BIT UINT32_C(0x80000000)

typedef struct {
    int16_t x0, y0, x1, y1;
} PortalRect;

enum {
    PROJ_CODE_LEFT = 1u << 0,
    PROJ_CODE_RIGHT = 1u << 1,
    PROJ_CODE_TOP = 1u << 2,
    PROJ_CODE_BOTTOM = 1u << 3,
    PROJ_CODE_SCREEN = PROJ_CODE_LEFT | PROJ_CODE_RIGHT | PROJ_CODE_TOP | PROJ_CODE_BOTTOM,
    PROJ_CODE_GUARD = 1u << 4,
    PROJ_CODE_NEAR = 1u << 5,
    PROJ_CODE_MASK = 0x7fu,
    PROJ_CODE_SUBDIV = 1u << 30
};

typedef uint32_t __attribute__((may_alias)) MapWord32;

typedef struct {
    int32_t xy;
    int32_t zc;
} ProjectedVertex;

typedef struct {
    jo_fixed cols[3][3];
    int32_t tx, ty, tz;
    int32_t pd, near_z;
    int16_t cx, cy;
    int16_t win_left, win_right, win_top, win_bottom;
    int16_t neg_guard, right_guard, bottom_guard;
    int16_t pad;
} ProjTransform;

typedef struct {
    ProjTransform proj;
    int32_t zlimit;
    int32_t depth_bias;
    uint16_t clip_mode;
    uint16_t pad;
} ViewTransform;

typedef struct {
    uint32_t ctrl_link;
    uint32_t pmod_hi;
    uint32_t srca_size;
    uint16_t ctrl;
    uint16_t pmod;
    uint16_t srca;
    uint16_t size;
    uint8_t plane;
    uint8_t sort_mode;
    uint8_t fast_ok;
    uint8_t sort_previous;
} FastStyle;

typedef struct {
    jo_fixed n[3];
    int32_t d;
    uint8_t ix, iy, iz, active;
} FrustumPlane;

typedef struct {
    FrustumPlane planes[5];
    uint8_t count;
} ViewFrustum;

typedef struct {
    HcSaturnPreparedMapPage page;
    uint32_t page_index;
    uint32_t lru_stamp;
    uint8_t *payload;
} SpillCacheSlot;

typedef struct {
    uint32_t slot_count;
    uint32_t slot_bytes;
    uint32_t clock;
    SpillCacheSlot slots[];
} SpillPageCache;

typedef char hc_check_compact_quad_size[(sizeof(CompactQuad) == 12u) ? 1 : -1];
typedef char hc_check_xyz_vec[(sizeof(jo_pos3D_fixed) == 3u * sizeof(jo_fixed)) ? 1 : -1];
typedef char hc_check_proj_size[(sizeof(ProjectedVertex) == 8u) ? 1 : -1];
typedef char hc_check_proj_fit[(sizeof(ProjectedVertex) <= sizeof(jo_pos3D_fixed)) ? 1 : -1];
typedef char hc_check_vdp1_cmd_size[(sizeof(jo_vdp1_command) == 32u) ? 1 : -1];
typedef char hc_check_vdp1_cmd_layout[(
    __builtin_offsetof(jo_vdp1_command, ctrl) == 0u &&
    __builtin_offsetof(jo_vdp1_command, link) == 2u &&
    __builtin_offsetof(jo_vdp1_command, pmod) == 4u &&
    __builtin_offsetof(jo_vdp1_command, colr) == 6u &&
    __builtin_offsetof(jo_vdp1_command, srca) == 8u &&
    __builtin_offsetof(jo_vdp1_command, size) == 10u &&
    __builtin_offsetof(jo_vdp1_command, xa) == 12u &&
    __builtin_offsetof(jo_vdp1_command, xb) == 16u &&
    __builtin_offsetof(jo_vdp1_command, xc) == 20u &&
    __builtin_offsetof(jo_vdp1_command, xd) == 24u &&
    __builtin_offsetof(jo_vdp1_command, grda) == 28u) ? 1 : -1];

enum {
    MAP_FAULT_LAYOUT = 1, MAP_FAULT_VISIBILITY, MAP_FAULT_PAGE_DOMAIN,
    MAP_FAULT_PAGE_DECODE, MAP_FAULT_MESH_DRAW
};
volatile uint32_t hc_render_map_fault[5];

static HcStatus map_fault(HcStatus status, uint32_t operation, uint32_t page, uint32_t first, uint32_t count)
{
    hc_render_map_fault[0] = operation;
    hc_render_map_fault[1] = status;
    hc_render_map_fault[2] = page;
    hc_render_map_fault[3] = first;
    hc_render_map_fault[4] = count;
    return status;
}

#define HC_COLD_OS __attribute__((cold, optimize("Os")))
#ifdef __sh__
#define HC_SETUP_OS __attribute__((optimize("Os"), noinline))
#else
#define HC_SETUP_OS __attribute__((optimize("Os")))
#endif
#define HC_HOT_O2 __attribute__((optimize("O2")))

typedef struct {
    const uint8_t *index;
    uint32_t file_bytes, entries, map_index, bsps, vertices, triangles, geometry_page_bytes;
    uint8_t source_head[8];
} BankCacheKey;

static HC_COLD_OS bool bank_cache_matches(const BankCacheKey *k, const HcMapBank *bank)
{
    return k->index == bank->index &&
           k->file_bytes == bank->file_bytes &&
           k->entries == bank->entries &&
           k->map_index == bank->map_index &&
           k->bsps == bank->bsps &&
           k->vertices == bank->vertices &&
           k->triangles == bank->triangles &&
           k->geometry_page_bytes == bank->geometry_page_bytes &&
           memcmp(k->source_head, bank->source.sha256, sizeof(k->source_head)) == 0;
}

static HC_COLD_OS void bank_cache_store(BankCacheKey *k, const HcMapBank *bank)
{
    k->index = bank->index;
    k->file_bytes = bank->file_bytes;
    k->entries = bank->entries;
    k->map_index = bank->map_index;
    k->bsps = bank->bsps;
    k->vertices = bank->vertices;
    k->triangles = bank->triangles;
    k->geometry_page_bytes = bank->geometry_page_bytes;
    memcpy(k->source_head, bank->source.sha256, sizeof(k->source_head));
}

typedef struct {
    BankCacheKey bank;
    uint32_t vis_surfaces;
    WorkspaceLayout layout;
    bool valid;
} LayoutCache;

static LayoutCache layout_cache;

typedef struct {
    BankCacheKey bank;
    uint32_t bsp, vis_count;
    bool valid;
} VisEntryCache;

static VisEntryCache vis_entry_cache;

static HC_COLD_OS HcStatus layout_for(const HcMapBank *bank, const HcVisibilityView *visibility, WorkspaceLayout *out)
{
    WorkspaceLayout layout;
    size_t payload;
    const uint32_t vis_surfaces = visibility ? visibility->surfaces : 0u;
    if (!bank || !bank->index || !out)
        return HC_INVALID_ARGUMENT;
    if (layout_cache.valid && layout_cache.vis_surfaces == vis_surfaces &&
        bank_cache_matches(&layout_cache.bank, bank)) {
        *out = layout_cache.layout;
        return HC_OK;
    }
    layout.page_bytes = bank->geometry_page_bytes;
    if (layout.page_bytes < HC_MAP_GEOMETRY_HEADER_BYTES + 64u || layout.page_bytes > 32768u ||
        (layout.page_bytes & 3u))
        return HC_CAPACITY;
    payload = layout.page_bytes - HC_MAP_GEOMETRY_HEADER_BYTES;
    layout.vertex_capacity = payload / 40u;
    layout.polygon_capacity = payload / HC_MAP_TRIANGLE_BYTES;
    HcMapEntry projection;
    if (bank->bsps == 1 && hc_map_find(bank, HC_MAP_PROJECTION, 0, 0, &projection) == HC_OK) {
        layout.page_bytes = layout.vertex_capacity = layout.polygon_capacity = 0;
        for (uint32_t i = 0; i < bank->entries; ++i) {
            HcMapEntry entry;
            HcStatus status = hc_map_entry_at(bank, i, &entry);
            if (status != HC_OK) return status;
            if (entry.kind != HC_MAP_PROJECTION) continue;
            if (entry.bytes < HC_MAP_GEOMETRY_HEADER_BYTES || entry.count > payload / 6u)
                return HC_INTEGRITY;
            const size_t entry_payload = entry.bytes - HC_MAP_GEOMETRY_HEADER_BYTES;
            /* v3 uses 8 B/tri; v4 uses 12 B/quad (>= 6 B per original surface). */
            const size_t min_tri_bytes = (size_t)entry.count * 6u;
            const size_t vertices = (entry_payload > min_tri_bytes ? entry_payload - min_tri_bytes : entry_payload) / 12u;
            if (vertices > layout.vertex_capacity) layout.vertex_capacity = vertices;
            if (entry.count > layout.polygon_capacity) layout.polygon_capacity = entry.count;
            if (entry.bytes > layout.page_bytes) layout.page_bytes = entry.bytes;
        }
        layout.page_bytes = (layout.page_bytes + 3u) & ~3u;
    }
    layout.mask_bytes = visibility ? visibility->surfaces / 8u + (visibility->surfaces % 8u != 0) : 0u;
    if (layout.mask_bytes > (16u << 10))
        return HC_CAPACITY;
    layout.bytes = layout.page_bytes + layout.vertex_capacity * sizeof(jo_pos3D_fixed) +
                   layout.polygon_capacity * (sizeof(jo_3d_polygon) + sizeof(jo_3d_polygon_attribute)) +
                   layout.mask_bytes;
    bank_cache_store(&layout_cache.bank, bank);
    layout_cache.vis_surfaces = vis_surfaces;
    layout_cache.layout = layout;
    layout_cache.valid = true;
    *out = layout;
    return HC_OK;
}

HcStatus hc_saturn_map_render_workspace(const HcMapBank *bank, const HcVisibilityView *visibility, size_t *bytes)
{
    WorkspaceLayout layout;
    HcStatus status;
    if (!bytes)
        return HC_INVALID_ARGUMENT;
    status = layout_for(bank, visibility, &layout);
    if (status == HC_OK)
        *bytes = layout.bytes;
    return status;
}

static int32_t source_component(int64_t native)
{
    return native < 0 ? -(int32_t)((-native + 8) / 16) : (int32_t)((native + 8) / 16);
}

static uint64_t map_i64_abs(int64_t value)
{
    return value < 0 ? (uint64_t)(-(value + 1)) + 1u : (uint64_t)value;
}

static HC_COLD_OS bool portal_frustum_cull(const HcVisibilityView *vis, const HcMapPortals *portals,
                                           const ProjTransform *pt, const uint32_t *seeds, unsigned seed_count,
                                           uint8_t *scratch, size_t scratch_cap,
                                           uint8_t reachable[PORTAL_MAX_CLUSTERS / 8u]);

/* Conservatively gather every PVS cluster whose BSP leaf overlaps the camera
   error box when source_camera_locate_box stops on a splitting plane. */
static HC_SETUP_OS bool locate_boundary_clusters(const HcCollisionWireView *view,
                                                 const HcVisibilityView *visibility,
                                                 HcCollisionPoint point, uint32_t radius,
                                                 uint32_t clusters[8], unsigned *count_out)
{
    uint32_t stack[48];
    unsigned top = 0u, count = 0u, leaves = 0u, visits = 0u;
    if (!view || !view->data || !view->node_count || !view->plane_count || radius > INT32_MAX)
        return false;
    stack[top++] = 0u;
    while (top) {
        const uint32_t next = stack[--top];
        if (next == UINT32_MAX)
            continue;
        if (next & UINT32_C(0x80000000)) {
            const uint32_t leaf = next & UINT32_C(0x7fffffff);
            uint32_t c;
            if (leaf >= view->leaf_count || ++leaves > 32u)
                return false;
            if (hc_visibility_leaf_cluster(visibility, leaf, &c) != HC_OK)
                return false;
            if (c == 65535u)
                continue;
            unsigned k = 0u;
            while (k < count && clusters[k] != c) ++k;
            if (k == count) {
                if (count >= 8u) return false;
                clusters[count++] = c;
            }
            continue;
        }
        if (next >= view->node_count || ++visits > 256u)
            return false;
        HcCollisionNode node;
        HcCollisionPlane plane;
        if (hc_collision_wire_node_at(view, next, &node) != HC_OK ||
            hc_collision_wire_plane_at(view, node.plane, &plane) != HC_OK)
            return false;
        const uint64_t sum = map_i64_abs(plane.normal[0]) + map_i64_abs(plane.normal[1]) +
                             map_i64_abs(plane.normal[2]);
        if (!sum || sum > UINT64_C(2147483648))
            return false;
        const uint64_t extra = sum * radius;
        if (plane.error_q46 > INT64_MAX || extra > (uint64_t)INT64_MAX - plane.error_q46)
            return false;
        const uint64_t error = plane.error_q46 + extra;
        const int64_t value = (int64_t)plane.normal[0] * point.x +
                              (int64_t)plane.normal[1] * point.y +
                              (int64_t)plane.normal[2] * point.z -
                              (int64_t)plane.distance * INT64_C(1073741824);
        if (map_i64_abs(value) <= error) {
            if (top + 2u > 48u) return false;
            stack[top++] = node.front;
            stack[top++] = node.back;
        } else {
            if (top >= 48u) return false;
            stack[top++] = value > 0 ? node.front : node.back;
        }
    }
    if (!count)
        return false;
    *count_out = count;
    return true;
}

static HC_SETUP_OS HcStatus fallback_cached_mask(const HcSaturnMapRenderRequest *r,
                                                 uint8_t **mask, size_t bytes,
                                                 HcSaturnMapRenderStats *stats)
{
    HcSaturnMapMaskCache *cache = r->mask_cache;
    if (!cache || cache->visibility != r->visibility || cache->vis_data != r->visibility->data ||
        cache->cluster == UINT32_MAX)
        return HC_OK;
    const uint32_t saved = cache->cluster & ~MASK_CACHE_PORTAL_BIT;
    if (saved >= r->visibility->clusters)
        return HC_OK;
    if (!cache->storage.data || cache->storage.capacity < bytes)
        return HC_CAPACITY;
    *mask = cache->storage.data;
    if (cache->cluster == saved && !cache->portal_valid) {
        stats->pvs_reused = 1;
    } else {
        HcStatus status = hc_visibility_cluster_mask(r->visibility, saved, *mask, bytes);
        if (status != HC_OK)
            return status;
        cache->cluster = saved;
        cache->portal_valid = 0u;
    }
    stats->cluster = saved;
    stats->pvs_applied = 1;
    return HC_OK;
}

static HC_SETUP_OS HcStatus make_mask(const HcSaturnMapRenderRequest *r, const int32_t matrix[12],
                          const ProjTransform *pt, uint8_t **mask, size_t bytes,
                          uint8_t *or_scratch, size_t or_cap, HcSaturnMapRenderStats *stats)
{
    HcCollisionPoint point;
    HcCollisionLocation location;
    uint32_t clusters[8];
    unsigned cluster_count = 0u;
    uint32_t radius;
    uint64_t residual;
    HcStatus status;
    stats->cluster = UINT32_MAX;
    if (!r->visibility)
        return HC_OK;
    status = source_camera_radius(matrix, r->eye, &radius, &residual);
    if (status == HC_NOT_READY || status == HC_CAPACITY)
        return fallback_cached_mask(r, mask, bytes, stats);
    if (status != HC_OK)
        return status;
    if (radius < MIN_CAMERA_PVS_RADIUS_Q16)
        radius = MIN_CAMERA_PVS_RADIUS_Q16;
    point.x = source_component(r->eye[0]);
    point.y = source_component(r->eye[2]);
    point.z = source_component(-(int64_t)r->eye[1]);
    status = source_camera_locate_box(r->collision, point, radius, &location);
    if (status == HC_CAPACITY)
        return fallback_cached_mask(r, mask, bytes, stats);
    if (status != HC_OK)
        return status;
    if (location.kind == HC_COLLISION_BOUNDARY) {
        if (!locate_boundary_clusters(r->collision, r->visibility, point, radius,
                                      clusters, &cluster_count))
            return fallback_cached_mask(r, mask, bytes, stats);
    } else if (location.kind == HC_COLLISION_LEAF) {
        uint32_t cluster;
        status = hc_visibility_leaf_cluster(r->visibility, location.index, &cluster);
        if (status != HC_OK)
            return status;
        if (cluster == 65535u)
            return fallback_cached_mask(r, mask, bytes, stats);
        clusters[0] = cluster;
        cluster_count = 1u;
    } else {
        return fallback_cached_mask(r, mask, bytes, stats);
    }

    HcSaturnMapMaskCache *cache = r->mask_cache;
    if (cache) {
        if (!cache->storage.data || cache->storage.capacity < bytes)
            return HC_CAPACITY;
        *mask = cache->storage.data;
    }

    const HcMapPortals *portals = (r->portals && r->portals->data) ? r->portals :
        (r->prepared && r->prepared->portals.data ? &r->prepared->portals : NULL);
    if (portals && portals->bsp == r->bsp &&
        portals->cluster_count == r->visibility->clusters &&
        portals->cluster_count > 2u && portals->portal_count > 0u && pt) {
        uint8_t reachable[PORTAL_MAX_CLUSTERS / 8u];
        /* The clipped set is a pure function of the immutable map, ordered
           source clusters and viewport transform. Keep one key per player. */
        const size_t seed_bytes = cluster_count * sizeof(*clusters);
        const size_t projection_bytes = offsetof(ProjTransform, neg_guard);
        _Static_assert(offsetof(ProjTransform, neg_guard) == sizeof(cache->portal_projection),
                       "Check the portal projection key after changing the transform");
        if (cache && cache->portal_valid && cache->visibility == r->visibility &&
            cache->vis_data == r->visibility->data && cache->portal_data == portals->data &&
            cache->portal_seed_count == cluster_count &&
            memcmp(cache->portal_projection, pt, projection_bytes) == 0 &&
            memcmp(cache->portal_seeds, clusters, seed_bytes) == 0) {
            stats->pvs_reused = 1;
            stats->cluster = clusters[0];
            stats->pvs_applied = 1;
            return HC_OK;
        }
        if (portal_frustum_cull(r->visibility, portals, pt, clusters, cluster_count,
                                or_scratch, or_cap, reachable)) {
            const size_t cbytes = ((size_t)r->visibility->clusters + 7u) >> 3;
            if (cache) {
                cache->portal_seed_count = (uint8_t)cluster_count;
                cache->portal_data = portals->data;
                memcpy(cache->portal_seeds, clusters, seed_bytes);
                memcpy(cache->portal_projection, pt, projection_bytes);
            }
            if (cache && cache->portal_valid && cache->visibility == r->visibility &&
                cache->vis_data == r->visibility->data &&
                cbytes <= sizeof(cache->portal_reachable) && cache->portal_cbytes == cbytes &&
                memcmp(cache->portal_reachable, reachable, cbytes) == 0) {
                cache->cluster = clusters[0] | MASK_CACHE_PORTAL_BIT;
                stats->pvs_reused = 1;
                stats->cluster = clusters[0];
                stats->pvs_applied = 1;
                return HC_OK;
            }
            if (cache) cache->portal_valid = 0u;
            status = hc_visibility_clusters_mask(r->visibility, reachable, cbytes, *mask, bytes);
            if (status != HC_OK)
                return status;
            if (cache) {
                cache->visibility = r->visibility;
                cache->vis_data = r->visibility->data;
                cache->cluster = clusters[0] | MASK_CACHE_PORTAL_BIT;
                if (cbytes <= sizeof(cache->portal_reachable)) {
                    memcpy(cache->portal_reachable, reachable, cbytes);
                    cache->portal_cbytes = (uint8_t)cbytes;
                    cache->portal_valid = 1u;
                } else {
                    cache->portal_valid = 0u;
                }
            }
            stats->cluster = clusters[0];
            stats->pvs_applied = 1;
            return HC_OK;
        }
    }

    if (cluster_count == 1u) {
        const uint32_t cluster = clusters[0];
        if (cache && !cache->portal_valid && cache->visibility == r->visibility &&
            cache->vis_data == r->visibility->data && cache->cluster == cluster)
            stats->pvs_reused = 1;
        if (!stats->pvs_reused) {
            status = hc_visibility_cluster_mask(r->visibility, cluster, *mask, bytes);
            if (status != HC_OK)
                return status;
            if (cache) {
                cache->visibility = r->visibility;
                cache->vis_data = r->visibility->data;
                cache->cluster = cluster;
                cache->portal_valid = 0u;
            }
        }
        stats->cluster = cluster;
        stats->pvs_applied = 1;
        return HC_OK;
    }

    if (!or_scratch || or_cap < bytes)
        return fallback_cached_mask(r, mask, bytes, stats);
    /* A boundary union overwrites the same storage. Invalidate both
       the old portal key and the old single-cluster key before writing. */
    if (cache) {
        cache->portal_valid = 0u;
        cache->cluster = UINT32_MAX;
    }
    status = hc_visibility_cluster_mask(r->visibility, clusters[0], *mask, bytes);
    if (status != HC_OK)
        return status;
    for (unsigned k = 1u; k < cluster_count; ++k) {
        status = hc_visibility_cluster_mask(r->visibility, clusters[k], or_scratch, bytes);
        if (status != HC_OK)
            return status;
        for (size_t b = 0u; b < bytes; ++b)
            (*mask)[b] |= or_scratch[b];
    }
    if (cache) {
        cache->visibility = r->visibility;
        cache->vis_data = r->visibility->data;
        cache->cluster = clusters[0] | MASK_CACHE_PORTAL_BIT;
    }
    stats->cluster = clusters[0];
    stats->pvs_applied = 1;
    return HC_OK;
}

static int admitted(const uint8_t *mask, uint32_t surface)
{
    return !mask || (mask[surface / 8u] & (1u << (surface % 8u)));
}

/* Advance over matching PVS bits. Skip whole words and bytes in uniform runs
   and examine only the requested bits at either end of a surface interval. */
static HC_HOT_O2 uint32_t skip_pvs_run(const uint8_t *mask, uint32_t first, uint32_t end, int visible)
{
    if (!mask) return visible ? end : first;
    if (first >= end) return end;
    const uint8_t full_byte = visible ? 0xffu : 0u;
    if (first & 7u) {
        const uint32_t bit = first & 7u;
        uint8_t byte = (uint8_t)(mask[first >> 3] >> bit);
        uint32_t limit = end - first;
        if (limit > 8u - bit) limit = 8u - bit;
        if (visible) {
            while (limit && (byte & 1u)) {
                ++first;
                byte >>= 1;
                --limit;
            }
        } else if (!byte) {
            first += limit;
        } else {
            while (limit && !(byte & 1u)) {
                ++first;
                byte >>= 1;
                --limit;
            }
        }
        if (first == end || (first & 7u)) return first;
    }
    const uint32_t full_word = visible ? UINT32_C(0xffffffff) : 0u;
    while (end - first >= 8u && ((uintptr_t)(mask + (first >> 3)) & 3u)) {
        if (mask[first >> 3] != full_byte) goto tail;
        first += 8u;
    }
    while (end - first >= 32u) {
        uint32_t word;
        memcpy(&word, mask + (first >> 3), sizeof(word));
        if (word != full_word) break;
        first += 32u;
    }
    while (end - first >= 8u && mask[first >> 3] == full_byte)
        first += 8u;
tail:
    if (first < end) {
        uint8_t byte = mask[first >> 3];
        if (visible) {
            while (first < end && (byte & 1u)) {
                ++first;
                byte >>= 1;
            }
        } else {
            while (first < end && !(byte & 1u)) {
                ++first;
                byte >>= 1;
            }
        }
    }
    return first;
}

static int page_has_surfaces(const uint8_t *mask, const HcMapEntry *entry)
{
    const uint32_t end = entry->first + entry->count;
    return skip_pvs_run(mask,entry->first,end,0) < end;
}

static HcStatus render_geometry_kind(const HcSaturnMapRenderRequest *r, HcMapSection *out)
{
    HcMapEntry first;
    HcStatus status = hc_map_find(r->bank, HC_MAP_PROJECTION, r->bsp, 0, &first);
    if (status != HC_OK && status != HC_MISSING_SOURCE) return status;
    *out = status == HC_OK ? HC_MAP_PROJECTION : HC_MAP_GEOMETRY;
    return HC_OK;
}

static inline uint16_t read_be_u16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static HC_SETUP_OS HcStatus decode_page(const HcSaturnMapRenderRequest *r, const HcMapEntry *entry,
                            const uint8_t *mask, HcBuffer *buffer, const WorkspaceLayout *layout,
                            jo_3d_mesh *mesh, uint8_t *has_deltas_out)
{
    HcMapGeometryPage page;
    HcMapMaterial material = {0};
    uint32_t last_material = UINT32_MAX, visible = 0;
    HcStatus status;
    void *data = buffer->data;
    size_t capacity = buffer->capacity;
    buffer->used = 0;
    status = r->read(r->read_context, entry->offset, entry->bytes, buffer);
    if (status != HC_OK)
        return status;
    if (buffer->data != data || buffer->capacity != capacity || buffer->used != entry->bytes)
        return HC_IO_ERROR;
    status = hc_map_geometry_open(entry, buffer->data, buffer->used, &page);
    if (status != HC_OK)
        return status;
    if (page.vertex_count > layout->vertex_capacity || page.triangle_count > layout->polygon_capacity)
        return HC_CAPACITY;
    const bool v4_quad = (page.triangle_stride == HCGP_V4_RECORD_BYTES);
    uint8_t skipped_any = 0u;
    for (uint32_t i = 0; i < page.triangle_count; ++i) {
        uint32_t a, b, c, d, mat_id, canonical_surface, surface_delta;
        jo_3d_polygon_attribute attribute = {0};
        if (v4_quad) {
            const uint8_t *rec = page.triangles + (size_t)i * HCGP_V4_RECORD_BYTES;
            a = read_be_u16(rec);
            b = read_be_u16(rec + 2u);
            c = read_be_u16(rec + 4u);
            d = read_be_u16(rec + 6u);
            mat_id = read_be_u16(rec + 8u);
            surface_delta = read_be_u16(rec + 10u);
            if (a >= page.vertex_count || b >= page.vertex_count ||
                c >= page.vertex_count || d >= page.vertex_count ||
                surface_delta >= entry->count)
                return HC_INTEGRITY;
            canonical_surface = page.first + surface_delta;
            if (!admitted(mask, canonical_surface))
                continue;
        } else {
            uint32_t triangle[6];
            if (!admitted(mask, page.first + i))
                continue;
            status = hc_map_triangle_at(&page, i, triangle);
            if (status != HC_OK)
                return status;
            a = triangle[0];
            b = triangle[1];
            c = triangle[2];
            d = triangle[2];
            mat_id = triangle[4];
            canonical_surface = triangle[5];
            surface_delta = i;
        }
        if (mat_id != last_material) {
            status = hc_map_material_at(r->materials, mat_id, &material);
            if (status != HC_OK)
                return status;
            if (material.bsp != r->bsp || material.material != mat_id)
                return HC_INTEGRITY;
            last_material = mat_id;
        }
        if (canonical_surface < material.first_surface ||
            canonical_surface - material.first_surface >= material.surfaces)
            return HC_INTEGRITY;
        status = r->resolve(r->resolve_context, &material, canonical_surface, &attribute);
        if (status == HC_SCOPE_UNRESOLVED) {
            skipped_any = 1u;
            continue;
        }
        if (status != HC_OK)
            return status;
        if (attribute.plane > JO_3D_DUAL_PLANE ||
            ((material.flags & HC_MAP_MATERIAL_SIDEDNESS_PRESENT) &&
             (attribute.plane == JO_3D_DUAL_PLANE) != ((material.flags & HC_MAP_MATERIAL_TWO_SIDED) != 0)) ||
            ((attribute.sort & JO_3D_USE_TEXTURE) && attribute.texture_id >= jo_sprite_count()))
            return HC_INTEGRITY;
        if (attribute.sort & JO_3D_USE_LIGHT)
            return HC_NOT_READY; /* This path uses cooked source lighting. */
        mesh->data.polygons[visible] = (jo_3d_polygon){
            {has_deltas_out ? (int32_t)surface_delta : 0, 0, 0},
            {(unsigned short)a, (unsigned short)b, (unsigned short)c, (unsigned short)d}
        };
        mesh->data.attributes[visible++] = attribute;
    }
    if (has_deltas_out)
        *has_deltas_out = (v4_quad || skipped_any) ? 1u : 0u;
    if ((mask || skipped_any) && visible < page.triangle_count) {
        /* The primitive records are consumed, so the wire tail can hold the
           page-local remap while vertex positions stay readable. */
        uint16_t *remap = (uint16_t *)page.triangles;
        const size_t remap_bytes = page.vertex_count * sizeof(*remap);
        const size_t triangle_offset = (size_t)(page.triangles - (const uint8_t *)buffer->data);
        if (remap_bytes <= buffer->capacity - triangle_offset) {
            memset(remap, 0xff, remap_bytes);
            uint32_t used = 0;
            for (uint32_t i = 0; i < visible; ++i) {
                jo_3d_polygon *poly = &mesh->data.polygons[i];
                for (unsigned k = 0; k < 4; ++k) {
                    const uint16_t source = poly->vertices[k];
                    if (remap[source] == UINT16_MAX) {
                        int32_t vertex[3];
                        status = hc_map_position_at(&page, source, vertex);
                        if (status != HC_OK) return status;
                        mesh->data.points[used] = (jo_pos3D_fixed){vertex[0], vertex[1], vertex[2]};
                        remap[source] = (uint16_t)used++;
                    }
                    poly->vertices[k] = remap[source];
                }
            }
            mesh->data.point_count = used;
            mesh->data.polygon_count = visible;
            return HC_OK;
        }
    }
    for (uint32_t i = 0; i < page.vertex_count; ++i) {
        int32_t vertex[3];
        status = hc_map_position_at(&page, i, vertex);
        if (status != HC_OK)
            return status;
        mesh->data.points[i] = (jo_pos3D_fixed){vertex[0], vertex[1], vertex[2]};
    }
    mesh->data.point_count = page.vertex_count;
    mesh->data.polygon_count = visible;
    return HC_OK;
}

static void make_workspace(const WorkspaceLayout *layout, void *work, HcBuffer *page,
                           jo_3d_mesh *mesh, uint8_t **mask)
{
    *page = (HcBuffer){work, layout->page_bytes, 0};
    mesh->data.points = (jo_pos3D_fixed *)((uint8_t *)work + layout->page_bytes);
    mesh->data.polygons = (jo_3d_polygon *)(mesh->data.points + layout->vertex_capacity);
    mesh->data.attributes = (jo_3d_polygon_attribute *)(mesh->data.polygons + layout->polygon_capacity);
    *mask = (uint8_t *)(mesh->data.attributes + layout->polygon_capacity);
}

static uint32_t position_hash(jo_pos3D_fixed point)
{
    uint32_t hash = (uint32_t)point.x * UINT32_C(0x9e3779b1) ^
                    (uint32_t)point.y * UINT32_C(0x85ebca77) ^
                    (uint32_t)point.z * UINT32_C(0xc2b2ae3d);
    hash ^= hash >> 16;
    hash *= UINT32_C(0x7feb352d);
    return hash ^ (hash >> 15);
}

/* Prepared polygons carry their own cooked texture and lighting. They share
   transforms for equal native XYZ, while the source page retains its UVs and
   original vertex and polygon identities. The decoded wire page is scratch. */
static HC_COLD_OS HcStatus compact_positions(jo_3d_mesh *mesh, HcBuffer scratch)
{
    jo_pos3D_fixed *points = mesh->data.points;
    const uint32_t count = mesh->data.point_count;
    uint32_t table_size = 1, used = 0;

    if (count > UINT16_MAX)
        return HC_CAPACITY;
    while (table_size < count*2u)
        table_size *= 2u;
    if ((table_size+count)*sizeof(uint16_t) > scratch.capacity)
        return HC_CAPACITY;

    uint16_t *slots = scratch.data;
    uint16_t *remap = slots+table_size;
    memset(slots,0xff,table_size*sizeof(*slots));
    for (uint32_t i = 0; i < count; ++i) {
        const jo_pos3D_fixed point = points[i];
        uint32_t slot = position_hash(point) & (table_size-1u);
        for (;;) {
            const uint16_t index = slots[slot];
            if (index == UINT16_MAX) {
                points[used] = point;
                slots[slot] = (uint16_t)used;
                remap[i] = (uint16_t)used++;
                break;
            }
            const jo_pos3D_fixed existing = points[index];
            if (point.x == existing.x && point.y == existing.y && point.z == existing.z) {
                remap[i] = index;
                break;
            }
            slot = (slot+1u) & (table_size-1u);
        }
    }

    for (uint32_t i = 0; i < mesh->data.polygon_count; ++i)
        for (unsigned corner = 0; corner < 4; ++corner) {
            unsigned short *index = &mesh->data.polygons[i].vertices[corner];
            *index = remap[*index];
        }
    mesh->data.point_count = used;
    return HC_OK;
}

static void *reserve(HcBuffer *arena, size_t bytes)
{
    size_t offset;
    if (arena->used > SIZE_MAX - 3u)
        return NULL;
    offset = (arena->used + 3u) & ~(size_t)3u;
    if (offset > arena->capacity || bytes > arena->capacity - offset)
        return NULL;
    arena->used = offset + bytes;
    return (uint8_t *)arena->data + offset;
}

static HC_SETUP_OS HcStatus prepare_span_bounds(HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh, HcBuffer *arena)
{
    const uint32_t count = mesh->data.polygon_count;
    const uint32_t spans = (count + SPAN_SURFACES - 1u) / SPAN_SURFACES;
    const CompactQuad *quads = page->quads;
    const jo_3d_polygon *polygons = page->mesh.data.polygons ? page->mesh.data.polygons : mesh->data.polygons;
    const jo_pos3D_fixed *points = page->mesh.data.points ? page->mesh.data.points : mesh->data.points;
    page->span_bounds = reserve(arena, spans * sizeof(*page->span_bounds));
    if (!page->span_bounds) return HC_CAPACITY;
    page->span_vrange = reserve(arena, spans * sizeof(*page->span_vrange));
    if (!page->span_vrange) return HC_CAPACITY;
    for (uint32_t span = 0; span < spans; ++span) {
        const uint32_t first = span * SPAN_SURFACES;
        const uint32_t end = first + SPAN_SURFACES < count ? first + SPAN_SURFACES : count;
        int32_t *bounds = page->span_bounds[span];
        const uint16_t v0 = quads ? quads[first].a : polygons[first].vertices[0];
        const jo_pos3D_fixed p = points[v0];
        uint16_t v_lo = v0, v_hi = v0;
        bounds[0] = bounds[1] = p.x;
        bounds[2] = bounds[3] = p.y;
        bounds[4] = bounds[5] = p.z;
        for (uint32_t i = first; i < end; ++i) {
            const uint16_t vi[4] = {
                quads ? quads[i].a : polygons[i].vertices[0],
                quads ? quads[i].b : polygons[i].vertices[1],
                quads ? quads[i].c : polygons[i].vertices[2],
                quads ? quads[i].d : polygons[i].vertices[3]
            };
            for (unsigned k = 0; k < 4; ++k) {
                const uint16_t idx = vi[k];
                if (idx < v_lo) v_lo = idx;
                if (idx > v_hi) v_hi = idx;
                const jo_pos3D_fixed vertex = points[idx];
                const int32_t position[] = {vertex.x,vertex.y,vertex.z};
                for (unsigned axis = 0; axis < 3; ++axis) {
                    if (position[axis] < bounds[axis*2]) bounds[axis*2] = position[axis];
                    if (position[axis] > bounds[axis*2+1]) bounds[axis*2+1] = position[axis];
                }
            }
        }
        page->span_vrange[span][0] = v_lo;
        page->span_vrange[span][1] = v_hi;
    }
    return HC_OK;
}

static HC_COLD_OS void prepare_spill_bounds(HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh,
                                            SpillSpanBounds *boxes, uint8_t has_deltas)
{
    if (!boxes) return;
    const uint32_t count = mesh->data.polygon_count;
    const uint32_t spans = (page->entry.count + SPILL_SPAN_SURFACES - 1u) / SPILL_SPAN_SURFACES;
    page->spill_bounds = boxes;
    for (uint32_t span = 0; span < spans; ++span) {
        for (unsigned axis = 0; axis < 3; ++axis) {
            boxes[span].axes[axis*2] = INT16_MAX;
            boxes[span].axes[axis*2+1] = INT16_MIN;
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t delta = has_deltas ? (uint32_t)mesh->data.polygons[i].normal.x : i;
        const uint32_t span = delta / SPILL_SPAN_SURFACES;
        if (span >= spans) continue;
        for (unsigned corner = 0; corner < 4; ++corner) {
            const jo_pos3D_fixed point = mesh->data.points[mesh->data.polygons[i].vertices[corner]];
            const int32_t xyz[] = {point.x, point.y, point.z};
            for (unsigned axis = 0; axis < 3; ++axis) {
                const int32_t value = xyz[axis];
                const int32_t floor = value < 0 ? -1 - ((-1-value) >> 16) : value >> 16;
                const int32_t ceil = floor + ((value & 65535) != 0);
                if (floor < boxes[span].axes[axis*2])
                    boxes[span].axes[axis*2] = (int16_t)(floor < INT16_MIN ? INT16_MIN : floor);
                if (ceil > boxes[span].axes[axis*2+1])
                    boxes[span].axes[axis*2+1] = (int16_t)(ceil > INT16_MAX ? INT16_MAX : ceil);
            }
        }
    }
}

static HC_HOT_O2 int frustum_box_outside(const ViewFrustum *fr, const int32_t bounds[6]);

static void reject_spill_spans(const HcSaturnPreparedMapPage *page, uint8_t *mask,
                               const ViewFrustum *fr)
{
    const uint32_t end = page->entry.first + page->entry.count;
    for (uint32_t span = 0, first = page->entry.first; first < end; ++span, first += SPILL_SPAN_SURFACES) {
        const uint32_t last = first + SPILL_SPAN_SURFACES < end ? first + SPILL_SPAN_SURFACES : end;
        if (skip_pvs_run(mask, first, last, 0) == last) continue;
        const SpillSpanBounds *box = &page->spill_bounds[span];
        if (box->axes[0] > box->axes[1]) continue;
        int32_t bounds[6];
        for (unsigned i = 0; i < 6; ++i) {
            const int32_t value = box->axes[i];
            bounds[i] = (i & 1u) && value == INT16_MAX ? INT32_MAX :
                        !(i & 1u) && value == INT16_MIN ? INT32_MIN : value * 65536;
        }
        if (frustum_box_outside(fr, bounds))
            for (uint32_t i = first; i < last; ++i) mask[i >> 3] &= (uint8_t)~(1u << (i & 7u));
    }
}

/* Order faces in a 16x8 horizontal boustrophedon grid along the page's longer
   XZ axis and reindex vertices by first use so span AABBs and [lo..hi] vertex
   transform slices stay razor-tight for frustum culling. */
static HC_SETUP_OS bool build_spatial_order(const jo_3d_mesh *mesh, HcBuffer scratch,
                                           uint16_t **order_out, uint16_t **vremap_out,
                                           jo_pos3D_fixed *dst_points)
{
    const uint32_t poly_count = mesh->data.polygon_count;
    const uint32_t point_count = mesh->data.point_count;
    if (poly_count <= SPAN_SURFACES || point_count == 0u || point_count > 4096u || poly_count > 4096u)
        return false;
    const size_t need = (size_t)poly_count * sizeof(uint16_t) +
                        (size_t)point_count * sizeof(uint16_t) +
                        (size_t)poly_count * sizeof(uint8_t);
    if (!scratch.data || scratch.capacity < need)
        return false;
    uint16_t *order = (uint16_t *)scratch.data;
    uint16_t *vremap = order + poly_count;
    uint8_t *bucket = (uint8_t *)(vremap + point_count);

    const jo_pos3D_fixed *pts = mesh->data.points;
    int32_t x0 = pts[0].x, x1 = x0, z0 = pts[0].z, z1 = z0;
    for (uint32_t i = 1u; i < point_count; ++i) {
        if (pts[i].x < x0) x0 = pts[i].x;
        if (pts[i].x > x1) x1 = pts[i].x;
        if (pts[i].z < z0) z0 = pts[i].z;
        if (pts[i].z > z1) z1 = pts[i].z;
    }
    const uint32_t dx = (uint32_t)(((int64_t)x1 - (int64_t)x0) >> 16) + 1u;
    const uint32_t dz = (uint32_t)(((int64_t)z1 - (int64_t)z0) >> 16) + 1u;
    const bool x_major = dx >= dz;
    const uint32_t da = x_major ? dx : dz;
    const uint32_t db = x_major ? dz : dx;
    uint16_t counts[128] = {0};
    for (uint32_t f = 0u; f < poly_count; ++f) {
        const unsigned short *v = mesh->data.polygons[f].vertices;
        const int32_t cx = (pts[v[0]].x >> 2) + (pts[v[1]].x >> 2) + (pts[v[2]].x >> 2) + (pts[v[3]].x >> 2);
        const int32_t cz = (pts[v[0]].z >> 2) + (pts[v[1]].z >> 2) + (pts[v[2]].z >> 2) + (pts[v[3]].z >> 2);
        const int32_t rx_i = (int32_t)(((int64_t)cx - (int64_t)x0) >> 16);
        const int32_t rz_i = (int32_t)(((int64_t)cz - (int64_t)z0) >> 16);
        const uint32_t rx = rx_i > 0 ? (uint32_t)rx_i : 0u;
        const uint32_t rz = rz_i > 0 ? (uint32_t)rz_i : 0u;
        uint32_t ba = ((x_major ? rx : rz) * 16u) / da;
        uint32_t bb = ((x_major ? rz : rx) * 8u) / db;
        if (ba > 15u) ba = 15u;
        if (bb > 7u) bb = 7u;
        const unsigned b = (unsigned)((ba << 3) | ((ba & 1u) ? (7u - bb) : bb));
        bucket[f] = (uint8_t)b;
        ++counts[b];
    }
    uint16_t offset = 0u;
    for (unsigned b = 0u; b < 128u; ++b) {
        const uint16_t c = counts[b];
        counts[b] = offset;
        offset = (uint16_t)(offset + c);
    }
    for (uint32_t f = 0u; f < poly_count; ++f)
        order[counts[bucket[f]]++] = (uint16_t)f;

    memset(vremap, 0xff, point_count * sizeof(*vremap));
    uint32_t used_pts = 0u;
    for (uint32_t i = 0u; i < poly_count; ++i) {
        const unsigned short *v = mesh->data.polygons[order[i]].vertices;
        for (unsigned k = 0u; k < 4u; ++k) {
            const uint16_t sv = v[k];
            if (vremap[sv] == UINT16_MAX) {
                dst_points[used_pts] = pts[sv];
                vremap[sv] = (uint16_t)used_pts++;
            }
        }
    }
    /* Copy any unreferenced points to preserve exact point_count invariant. */
    for (uint32_t i = 0u; i < point_count; ++i) {
        if (vremap[i] == UINT16_MAX) {
            dst_points[used_pts] = pts[i];
            vremap[i] = (uint16_t)used_pts++;
        }
    }
    *order_out = order;
    *vremap_out = vremap;
    return true;
}

static HC_COLD_OS HcStatus store_compact_quads(HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh,
                                               const uint16_t *order, const uint16_t *vremap, HcBuffer *arena)
{
    jo_3d_polygon_attribute styles[MAX_COMPACT_STYLES];
    unsigned style_count = 0;
    const uint32_t count = mesh->data.polygon_count;
    page->mesh.data.polygons = NULL;
    page->style_count = 0;
    page->quads = reserve(arena, count * sizeof(*page->quads));
    if (!page->quads) return HC_CAPACITY;
    for (uint32_t out_idx = 0; out_idx < count; ++out_idx) {
        const uint32_t face = order ? (uint32_t)order[out_idx] : out_idx;
        CompactQuad *dst = &page->quads[out_idx];
        const unsigned short *v = mesh->data.polygons[face].vertices;
        const uint16_t delta = (uint16_t)((uint32_t)mesh->data.polygons[face].normal.x & COMPACT_DELTA_MASK);
        const uint16_t a = vremap ? vremap[v[0]] : v[0];
        const uint16_t b = vremap ? vremap[v[1]] : v[1];
        const uint16_t c = vremap ? vremap[v[2]] : v[2];
        const uint16_t d = vremap ? vremap[v[3]] : v[3];
        const uint16_t quad_flag = (d != c) ? COMPACT_QUAD_BIT : 0u;
        dst->a = a;
        dst->b = b;
        dst->c = c;
        dst->d = d;
        if (style_count > MAX_COMPACT_STYLES) {
            dst->color = 0u;
            dst->meta = (uint16_t)(delta | quad_flag);
            continue;
        }
        jo_3d_polygon_attribute key = mesh->data.attributes[face];
        dst->color = key.color;
        key.color = 0;
        unsigned index = 0;
        while (index < style_count && memcmp(&styles[index], &key, sizeof(key))) ++index;
        if (index == style_count) {
            if (style_count < MAX_COMPACT_STYLES) styles[index] = key;
            ++style_count;
        }
        dst->meta = (uint16_t)(delta | ((index & COMPACT_STYLE_MASK) << COMPACT_STYLE_SHIFT) | quad_flag);
    }
    /* Uncommon material mixes retain their full per-face attributes. */
    if (style_count > MAX_COMPACT_STYLES) return HC_OK;
    page->styles = reserve(arena, style_count * sizeof(*styles));
    if (!page->styles) return HC_CAPACITY;
    memcpy(page->styles, styles, style_count * sizeof(*styles));
    page->style_count = (uint8_t)style_count;
    page->mesh.data.attributes = NULL;
    return HC_OK;
}

static HC_COLD_OS HcStatus store_prepared_page(HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh,
                                    const HcSaturnMapRenderRequest *r, HcBuffer scratch, HcBuffer *arena)
{
    const size_t points = mesh->data.point_count * sizeof(*mesh->data.points);
    const uint32_t poly_count = mesh->data.polygon_count;
    const size_t polygons = poly_count * sizeof(*mesh->data.polygons);
    const size_t attributes = poly_count * sizeof(*mesh->data.attributes);
    HcStatus status;
    page->mesh = *mesh;
    page->mesh.data.points = reserve(arena, points);
    if (!page->mesh.data.points) return HC_CAPACITY;
    uint16_t *order = NULL, *vremap = NULL;
    const bool compact_ok = r->compact_topology && page->entry.count <= COMPACT_DELTA_LIMIT;
    if (compact_ok && r->prepare_span_bounds &&
        build_spatial_order(mesh, scratch, &order, &vremap, page->mesh.data.points)) {
        page->has_surface_deltas = 1u;
    } else {
        memcpy(page->mesh.data.points, mesh->data.points, points);
    }
    if (r->compact_topology && (!page->has_surface_deltas || page->entry.count <= COMPACT_DELTA_LIMIT)) {
        status = store_compact_quads(page, mesh, order, vremap, arena);
        if (status != HC_OK) return status;
    } else {
        page->mesh.data.polygons = reserve(arena, polygons);
        if (!page->mesh.data.polygons) return HC_CAPACITY;
        if (page->has_surface_deltas) {
            page->surface_deltas = reserve(arena, poly_count * sizeof(*page->surface_deltas));
            if (!page->surface_deltas) return HC_CAPACITY;
            for (uint32_t i = 0; i < poly_count; ++i) {
                page->surface_deltas[i] = (uint16_t)mesh->data.polygons[i].normal.x;
                page->mesh.data.polygons[i] = mesh->data.polygons[i];
                page->mesh.data.polygons[i].normal.x = 0;
            }
        } else {
            memcpy(page->mesh.data.polygons, mesh->data.polygons, polygons);
            for (uint32_t i = 0; i < poly_count; ++i)
                page->mesh.data.polygons[i].normal.x = 0;
        }
    }
    if (!page->styles) {
        page->mesh.data.attributes = reserve(arena, attributes);
        if (!page->mesh.data.attributes) return HC_CAPACITY;
        if (order) {
            for (uint32_t i = 0; i < poly_count; ++i)
                page->mesh.data.attributes[i] = mesh->data.attributes[order[i]];
        } else {
            memcpy(page->mesh.data.attributes, mesh->data.attributes, attributes);
        }
    }
    return r->prepare_span_bounds ? prepare_span_bounds(page, mesh, arena) : HC_OK;
}

HC_COLD_OS HcStatus hc_saturn_map_prepare(const HcSaturnMapRenderRequest *r, HcBuffer *arena, HcSaturnPreparedMap *out)
{
    HcSaturnPreparedMapPage *pages;
    HcBuffer staged, buffer;
    WorkspaceLayout layout;
    jo_3d_mesh mesh = {0};
    uint8_t *mask;
    uint32_t count = 0, done = 0;
    HcMapSection geometry_kind;
    HcStatus status;
    if (!r || !r->bank || !r->materials || r->bsp >= r->bank->bsps || !r->work.data ||
        !r->read || !r->resolve || !arena || !arena->data || !out ||
        (((uintptr_t)r->work.data | (uintptr_t)arena->data) & 3u))
        return HC_INVALID_ARGUMENT;
    status = layout_for(r->bank, NULL, &layout);
    if (status != HC_OK)
        return status;
    if (r->work.capacity < layout.bytes)
        return HC_CAPACITY;
    status = render_geometry_kind(r, &geometry_kind);
    if (status != HC_OK) return status;
    staged = *arena;
    for (uint32_t i = 0; i < r->bank->entries; ++i) {
        HcMapEntry entry;
        status = hc_map_entry_at(r->bank, i, &entry);
        if (status != HC_OK)
            return status;
        if (entry.kind == geometry_kind && entry.bsp == r->bsp)
            ++count;
    }
    if (!count || count > SIZE_MAX / sizeof(*pages))
        return HC_CAPACITY;
    pages = reserve(&staged, count * sizeof(*pages));
    if (!pages)
        return HC_CAPACITY;
    HcBuffer spill_storage = {0};
    if (r->allow_geometry_spill && r->prepare_span_bounds && !r->spill_bounds.data) {
        /* Reserve outward-rounded span boxes before allocating the meshes.
           A page can require one partial span in addition to its full spans. */
        const size_t boxes = (r->bank->triangles / SPILL_SPAN_SURFACES + count) * sizeof(SpillSpanBounds);
        if (boxes <= (staged.capacity - staged.used) / 4u) {
            void *space = reserve(&staged, boxes);
            if (space) spill_storage = (HcBuffer){space, boxes, 0};
        }
    }
    HcBuffer high_spills = {0};
    if (r->spill_bounds.data && r->spill_bounds.used <= r->spill_bounds.capacity &&
        !((uintptr_t)r->spill_bounds.data & 3u))
        high_spills = r->spill_bounds;
    HcSaturnPreparedMap prepared = {.bank = r->bank, .pages = pages, .bsp = r->bsp, .count = count};
    if (r->portals && r->portals->data) {
        prepared.portals = *r->portals;
    } else {
        HcMapEntry portal_entry;
        if (hc_map_find(r->bank, HC_MAP_PORTALS, r->bsp, 0, &portal_entry) == HC_OK) {
            HcBuffer portal_stage = staged;
            void *portal_data = reserve(&portal_stage, portal_entry.bytes);
            if (portal_data) {
                HcBuffer pbuf = {portal_data, portal_entry.bytes, 0};
                HcStatus pstatus = r->read(r->read_context, portal_entry.offset, portal_entry.bytes, &pbuf);
                if (pstatus == HC_OK && pbuf.data == portal_data && pbuf.used == portal_entry.bytes &&
                    hc_map_portals_open(&portal_entry, portal_data, portal_entry.bytes, &prepared.portals) == HC_OK) {
                    staged = portal_stage;
                }
            }
        }
    }
    make_workspace(&layout, r->work.data, &buffer, &mesh, &mask);
    for (uint32_t i = 0; i < r->bank->entries; ++i) {
        HcMapEntry entry;
        HcSaturnPreparedMapPage *page;
        uint8_t has_deltas = 0u;
        status = hc_map_entry_at(r->bank, i, &entry);
        if (status != HC_OK)
            return status;
        if (entry.kind != geometry_kind || entry.bsp != r->bsp)
            continue;
        status = decode_page(r, &entry, NULL, &buffer, &layout, &mesh, &has_deltas);
        if (status == HC_OK && geometry_kind == HC_MAP_GEOMETRY)
            status = compact_positions(&mesh, buffer);
        if (status != HC_OK)
            return status;
        if (!done) {
            memcpy(prepared.bounds, entry.bounds, sizeof(prepared.bounds));
        } else {
            for (unsigned axis = 0; axis < 3; ++axis) {
                const unsigned low = axis*2, high = low+1;
                if (entry.bounds[low] < prepared.bounds[low])
                    prepared.bounds[low] = entry.bounds[low];
                if (entry.bounds[high] > prepared.bounds[high])
                    prepared.bounds[high] = entry.bounds[high];
            }
        }
        page = &pages[done++];
        *page = (HcSaturnPreparedMapPage){.entry = entry, .has_surface_deltas = has_deltas};
        HcBuffer candidate = staged;
        status = store_prepared_page(page, &mesh, r, buffer, &candidate);
        if (status == HC_CAPACITY && r->allow_geometry_spill) {
            *page = (HcSaturnPreparedMapPage){.entry = entry, .has_surface_deltas = has_deltas};
            if (r->prepare_span_bounds) {
                const uint32_t spans = (entry.count + SPILL_SPAN_SURFACES - 1u) / SPILL_SPAN_SURFACES;
                const size_t bytes = spans * sizeof(SpillSpanBounds);
                SpillSpanBounds *boxes = high_spills.data ? reserve(&high_spills, bytes) : NULL;
                if (!boxes && spill_storage.data) boxes = reserve(&spill_storage, bytes);
                prepare_spill_bounds(page, &mesh, boxes, has_deltas);
            }
            ++prepared.streamed_pages;
        } else {
            if (status != HC_OK) return status;
            staged = candidate;
        }
    }
    if (high_spills.data)
        prepared.spill_bounds_used = (uint32_t)(high_spills.used - r->spill_bounds.used);
    *out = prepared;
    *arena = staged;
    return HC_OK;
}

static inline void expand_faces(const HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh,
                                uint32_t first, uint32_t end)
{
    for (uint32_t face = first; face < end; ++face) {
        const CompactQuad *src = &page->quads[face];
        mesh->data.polygons[face] = (jo_3d_polygon){{0, 0, 0}, {src->a, src->b, src->c, src->d}};
        if (page->styles) {
            const unsigned style_idx = (src->meta >> COMPACT_STYLE_SHIFT) & COMPACT_STYLE_MASK;
            mesh->data.attributes[face] = page->styles[style_idx];
            mesh->data.attributes[face].color = src->color;
        }
    }
}

HC_COLD_OS size_t hc_saturn_map_expand(HcSaturnPreparedMap *prepared, HcBuffer *arena)
{
    if (!prepared || !prepared->pages || !arena || !arena->data ||
        ((uintptr_t)arena->data & 3u) || arena->used > arena->capacity)
        return 0;
    size_t expanded = 0;
    for (uint32_t i = 0; i < prepared->count; ++i) {
        HcSaturnPreparedMapPage *page = &prepared->pages[i];
        if (!page->quads) continue;
        jo_3d_mesh mesh = page->mesh;
        const uint32_t count = mesh.data.polygon_count;
        HcBuffer next = *arena;
        mesh.data.polygons = reserve(&next, count * sizeof(*mesh.data.polygons));
        if (!mesh.data.polygons) continue;
        if (page->styles) {
            mesh.data.attributes = reserve(&next, count * sizeof(*mesh.data.attributes));
            if (!mesh.data.attributes) continue;
        }
        uint16_t *deltas = page->surface_deltas;
        if (page->has_surface_deltas && !deltas) {
            deltas = reserve(&next, count * sizeof(*deltas));
            if (!deltas) continue;
            for (uint32_t f = 0; f < count; ++f)
                deltas[f] = (uint16_t)(page->quads[f].meta & COMPACT_DELTA_MASK);
        }
        expand_faces(page, &mesh, 0, count);
        page->mesh = mesh;
        page->surface_deltas = deltas;
        page->quads = NULL;
        page->styles = NULL;
        page->style_count = 0;
        *arena = next;
        ++expanded;
    }
    return expanded;
}

HC_COLD_OS void hc_saturn_map_set_spill_cache(HcSaturnMapRender *render, void *storage, size_t bytes)
{
    if (!render)
        return;
    render->spill_cache = NULL;
    if (!storage || !bytes || !render->pages || !render->count || !render->streamed_pages)
        return;
    const uintptr_t base = (uintptr_t)storage;
    const uintptr_t aligned = (base + 7u) & ~(uintptr_t)7u;
    if (aligned - base >= bytes)
        return;
    bytes -= (size_t)(aligned - base);
    if (bytes < sizeof(SpillPageCache) + sizeof(SpillCacheSlot) + 1024u)
        return;

    size_t max_slot = 0u;
    for (uint32_t i = 0u; i < render->count; ++i) {
        const HcSaturnPreparedMapPage *p = &render->pages[i];
        if (p->mesh.data.points)
            continue;
        const size_t base_bytes = (p->entry.kind == HC_MAP_PROJECTION
            ? (size_t)p->entry.bytes
            : (size_t)p->entry.bytes + ((size_t)p->entry.bytes >> 1)) +
            (size_t)p->entry.count * 4u;
        const size_t spans = ((size_t)p->entry.count + SPAN_SURFACES - 1u) / SPAN_SURFACES;
        const size_t need = (base_bytes + MAX_COMPACT_STYLES * sizeof(jo_3d_polygon_attribute) +
                             spans * (sizeof(int32_t[6]) + sizeof(uint16_t[2])) + 63u) & ~(size_t)7u;
        if (need > max_slot)
            max_slot = need;
    }
    if (!max_slot)
        return;

    const size_t avail = bytes - sizeof(SpillPageCache);
    size_t slot_bytes = max_slot;
    uint32_t slot_count = (uint32_t)(avail / (sizeof(SpillCacheSlot) + slot_bytes));
    if (!slot_count) {
        if (avail <= sizeof(SpillCacheSlot) + 1024u)
            return;
        slot_bytes = (avail - sizeof(SpillCacheSlot)) & ~(size_t)7u;
        slot_count = 1u;
    }
    if (slot_count > render->streamed_pages)
        slot_count = render->streamed_pages;

    SpillPageCache *cache = (SpillPageCache *)aligned;
    uint8_t *cursor = (uint8_t *)(((uintptr_t)&cache->slots[slot_count] + 7u) & ~(uintptr_t)7u);
    const uintptr_t end_addr = aligned + bytes;
    if ((uintptr_t)cursor >= end_addr || (size_t)(end_addr - (uintptr_t)cursor) < slot_bytes)
        return;
    const uint32_t fit = (uint32_t)((end_addr - (uintptr_t)cursor) / slot_bytes);
    if (slot_count > fit)
        slot_count = fit;
    if (!slot_count)
        return;

    cache->slot_count = slot_count;
    cache->slot_bytes = (uint32_t)slot_bytes;
    cache->clock = 0u;
    for (uint32_t i = 0u; i < slot_count; ++i) {
        memset(&cache->slots[i].page, 0, sizeof(cache->slots[i].page));
        cache->slots[i].page_index = UINT32_MAX;
        cache->slots[i].lru_stamp = 0u;
        cache->slots[i].payload = cursor + (size_t)i * slot_bytes;
    }
    render->spill_cache = cache;
}

static inline uint32_t spill_cache_tick(SpillPageCache *cache)
{
    if (__builtin_expect(++cache->clock == 0u, 0)) {
        for (uint32_t i = 0u; i < cache->slot_count; ++i)
            cache->slots[i].lru_stamp = 0u;
        cache->clock = 1u;
    }
    return cache->clock;
}

static SpillCacheSlot *spill_cache_find(SpillPageCache *cache, uint32_t page_index)
{
    if (!cache)
        return NULL;
    const uint32_t count = cache->slot_count;
    SpillCacheSlot *const slots = cache->slots;
    for (uint32_t i = 0u; i < count; ++i) {
        if (slots[i].page_index == page_index)
            return &slots[i];
    }
    return NULL;
}

static HC_SETUP_OS SpillCacheSlot *spill_cache_victim(SpillPageCache *cache)
{
    const uint32_t count = cache->slot_count;
    SpillCacheSlot *const slots = cache->slots;
    SpillCacheSlot *best = &slots[0];
    if (best->page_index == UINT32_MAX)
        return best;
    for (uint32_t i = 1u; i < count; ++i) {
        if (slots[i].page_index == UINT32_MAX)
            return &slots[i];
        if (slots[i].lru_stamp < best->lru_stamp)
            best = &slots[i];
    }
    return best;
}

#ifdef JO_COMPILE_WITH_DUAL_CPU_SUPPORT
typedef struct {
    const ProjTransform *pt;
    const jo_pos3D_fixed *in;
    ProjectedVertex *out;
    uint32_t first;
    uint32_t end;
} DualTransformJob;

typedef struct {
    const ProjectedVertex *verts;
    const CompactQuad *quads;
    const FastStyle *styles;
    const jo_3d_polygon_range *ranges;
    jo_vdp1_command *commands;
    unsigned short *keys;
    uint16_t *clip_faces;
    int32_t zlimit;
    int32_t depth_bias;
    uint32_t capacity;
    uint32_t used;
    uint16_t range_start;
    uint16_t range_count;
    uint16_t face_offset;
    uint16_t clip_count;
    uint16_t overflow_range;
    uint16_t overflow_face;
    uint8_t overflow;
} DualEmitJob;

typedef union {
    DualTransformJob transform;
    DualEmitJob emit;
} DualCpuJob;

static DualCpuJob dual_cpu_job __attribute__((aligned(16)));

static void copy_proj_transform_from_volatile(ProjTransform *dst, const volatile ProjTransform *src)
{
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 3; ++c)
            dst->cols[r][c] = src->cols[r][c];
    dst->tx = src->tx;
    dst->ty = src->ty;
    dst->tz = src->tz;
    dst->pd = src->pd;
    dst->near_z = src->near_z;
    dst->cx = src->cx;
    dst->cy = src->cy;
    dst->win_left = src->win_left;
    dst->win_right = src->win_right;
    dst->win_top = src->win_top;
    dst->win_bottom = src->win_bottom;
    dst->neg_guard = src->neg_guard;
    dst->right_guard = src->right_guard;
    dst->bottom_guard = src->bottom_guard;
}
#endif

static HC_SETUP_OS void init_view_transform(ViewTransform *vt, const int32_t matrix[12], const jo_vdp1_window *window)
{
    const int32_t right = window->screen ? window->right - window->left : __jo_vdp1_system_clip_right;
    const int32_t bottom = window->screen ? window->bottom - window->top : __jo_vdp1_system_clip_bottom;
    int32_t guard = __jo_3d_guard_band;
    if (guard > 192) guard = 192;
    else if (guard < 0) guard = 0;
    ProjTransform *pt = &vt->proj;
    for (unsigned axis = 0; axis < 3; ++axis) {
        pt->cols[axis][0] = matrix[axis];
        pt->cols[axis][1] = matrix[3u + axis];
        pt->cols[axis][2] = matrix[6u + axis];
    }
    pt->tx = matrix[9];
    pt->ty = matrix[10];
    pt->tz = matrix[11];
    pt->pd = __jo_vdp1_projection_distance;
    pt->near_z = __jo_vdp1_near_z;
    pt->cx = (int16_t)(window->center_x - window->origin_x);
    pt->cy = (int16_t)(window->center_y - window->origin_y);
    pt->neg_guard = (int16_t)(-guard);
    pt->right_guard = (int16_t)(right + guard);
    pt->bottom_guard = (int16_t)(bottom + guard);
    if (window->clip_mode == JO_VDP1_WINDOW_IN) {
        const int32_t wl = window->left - window->origin_x;
        const int32_t wr = window->right - window->origin_x;
        const int32_t wt = window->top - window->origin_y;
        const int32_t wb = window->bottom - window->origin_y;
        pt->win_left = (int16_t)(wl > 0 ? wl : 0);
        pt->win_right = (int16_t)(wr < right ? wr : right);
        pt->win_top = (int16_t)(wt > 0 ? wt : 0);
        pt->win_bottom = (int16_t)(wb < bottom ? wb : bottom);
    } else {
        pt->win_left = 0;
        pt->win_right = (int16_t)right;
        pt->win_top = 0;
        pt->win_bottom = (int16_t)bottom;
    }
    pt->pad = 0;
    vt->zlimit = window->zlimit > (32000 * 65536) ? window->zlimit : (32000 * 65536);
    vt->depth_bias = __jo_vdp1_depth_bias;
    vt->clip_mode = window->clip_mode;
    vt->pad = 0u;
}

static HC_SETUP_OS void add_frustum_plane(ViewFrustum *fr, int64_t nx, int64_t ny, int64_t nz,
                              int64_t d, unsigned shift, int32_t margin)
{
    const int64_t sx = nx >> shift;
    const int64_t sy = ny >> shift;
    const int64_t sz = nz >> shift;
    const int64_t sd = (d >> shift) + (int64_t)margin;
    if (sx < INT32_MIN || sx > INT32_MAX || sy < INT32_MIN || sy > INT32_MAX ||
        sz < INT32_MIN || sz > INT32_MAX || sd < INT32_MIN || sd > INT32_MAX)
        return;
    FrustumPlane *pl = &fr->planes[fr->count++];
    pl->n[0] = (jo_fixed)sx;
    pl->n[1] = (jo_fixed)sy;
    pl->n[2] = (jo_fixed)sz;
    pl->d = (int32_t)sd;
    pl->ix = pl->n[0] >= 0 ? 1u : 0u;
    pl->iy = pl->n[1] >= 0 ? 3u : 2u;
    pl->iz = pl->n[2] >= 0 ? 5u : 4u;
    pl->active = 1u;
}

static HC_SETUP_OS __attribute__((noinline)) void init_view_frustum(ViewFrustum *fr, const ProjTransform *pt,
                              const int32_t edges[4], bool clip_sides)
{
    fr->count = 0u;

    /* Plane 0: Near (Vz - near_z >= 0). Far-plane rejection is omitted so
       distant walls and structures inside the camera cone are never clipped. */
    add_frustum_plane(fr, pt->cols[2][0], pt->cols[2][1], pt->cols[2][2],
                      (int64_t)pt->tz - (int64_t)pt->near_z, 0u, 256);
    if (!clip_sides || pt->pd <= 0)
        return;
    /* Guard against overflow in shifted 32-bit MAC when camera is extremely far from origin. */
    const int32_t max_t = 16000 * 65536;
    if (pt->tx < -max_t || pt->tx > max_t || pt->ty < -max_t || pt->ty > max_t ||
        pt->tz < -max_t || pt->tz > max_t)
        return;

    /* Planes 1..4: Left/Right/Top/Bottom with +4 px angular margin and +1.0 Jo unit
       tolerance so truncation from >>1 can never falsely cull any visible box. */
    const int32_t side_signs[4] = {1, -1, 1, -1};
    const unsigned side_axes[4] = {0u, 0u, 1u, 1u};
    const int32_t trans[2] = {pt->tx, pt->ty};
    for (unsigned s = 0u; s < 4u; ++s) {
        if (edges[s] < 0 || edges[s] > 1020)
            continue;
        const int32_t k = jo_fixed_div((edges[s] + 4) << 16, pt->pd);
        if (k <= 0 || k > (3 << 15))
            continue;
        const unsigned axis = side_axes[s];
        const int64_t sgn = side_signs[s];
        const int64_t nx = sgn * (int64_t)pt->cols[axis][0] + (((int64_t)k * (int64_t)pt->cols[2][0]) >> 16);
        const int64_t ny = sgn * (int64_t)pt->cols[axis][1] + (((int64_t)k * (int64_t)pt->cols[2][1]) >> 16);
        const int64_t nz = sgn * (int64_t)pt->cols[axis][2] + (((int64_t)k * (int64_t)pt->cols[2][2]) >> 16);
        const int64_t d = sgn * (int64_t)trans[axis] + (((int64_t)k * (int64_t)pt->tz) >> 16);
        add_frustum_plane(fr, nx, ny, nz, d, 1u, 65536);
    }
}

static HC_HOT_O2 int frustum_box_outside(const ViewFrustum *fr, const int32_t bounds[6])
{
    const unsigned count = fr->count;
    for (unsigned i = 0u; i < count; ++i) {
        const FrustumPlane *pl = &fr->planes[i];
        const jo_fixed p[3] = {bounds[pl->ix], bounds[pl->iy], bounds[pl->iz]};
        if (jo_fixed_dot(p, pl->n) + pl->d < 0)
            return 1;
    }
    return 0;
}

static inline __attribute__((always_inline)) int32_t fixed_mulhi32(int32_t a, int32_t b)
{
#ifdef __sh__
    int32_t hi;
    __asm__("dmuls.l %1, %2\n\tsts mach, %0" : "=r"(hi) : "r"(a), "r"(b) : "mach", "macl");
    return hi;
#else
    const int64_t prod = (int64_t)a * (int64_t)b;
    return prod < 0 ? (int32_t)(-1 - (int64_t)((uint64_t)(-1 - prod) >> 32))
                    : (int32_t)((uint64_t)prod >> 32);
#endif
}

static inline __attribute__((always_inline)) uint32_t umulhi32(uint32_t a, uint32_t b)
{
#ifdef __sh__
    uint32_t hi;
    __asm__("dmulu.l %1, %2\n\tsts mach, %0" : "=r"(hi) : "r"(a), "r"(b) : "mach", "macl");
    return hi;
#else
    return (uint32_t)(((uint64_t)a * (uint64_t)b) >> 32);
#endif
}

static const uint8_t bit8_lut[8] = {
    0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x20u, 0x40u, 0x80u
};

static const uint32_t bit32_lut[32] = {
    UINT32_C(1) <<  0, UINT32_C(1) <<  1, UINT32_C(1) <<  2, UINT32_C(1) <<  3,
    UINT32_C(1) <<  4, UINT32_C(1) <<  5, UINT32_C(1) <<  6, UINT32_C(1) <<  7,
    UINT32_C(1) <<  8, UINT32_C(1) <<  9, UINT32_C(1) << 10, UINT32_C(1) << 11,
    UINT32_C(1) << 12, UINT32_C(1) << 13, UINT32_C(1) << 14, UINT32_C(1) << 15,
    UINT32_C(1) << 16, UINT32_C(1) << 17, UINT32_C(1) << 18, UINT32_C(1) << 19,
    UINT32_C(1) << 20, UINT32_C(1) << 21, UINT32_C(1) << 22, UINT32_C(1) << 23,
    UINT32_C(1) << 24, UINT32_C(1) << 25, UINT32_C(1) << 26, UINT32_C(1) << 27,
    UINT32_C(1) << 28, UINT32_C(1) << 29, UINT32_C(1) << 30, UINT32_C(1) << 31
};

static const uint8_t ctz_debruijn[32] = {
    0u, 1u, 28u, 2u, 29u, 14u, 24u, 3u, 30u, 22u, 20u, 15u, 25u, 17u, 4u, 8u,
    31u, 27u, 13u, 23u, 21u, 19u, 16u, 7u, 26u, 12u, 18u, 6u, 11u, 5u, 10u, 9u
};

static inline __attribute__((always_inline)) unsigned fast_ctz32(uint32_t x)
{
#ifdef __sh__
    return ctz_debruijn[((uint32_t)(x & (0u - x)) * UINT32_C(0x077CB531)) >> 27];
#else
    return (unsigned)__builtin_ctz(x);
#endif
}

#ifndef __sh__
/* 256-entry reciprocal seed table for host fallback: round(32768 / (1 + (i + 0.5) / 256)). */
static const uint16_t recip_lut[256] = {
    32704u, 32577u, 32451u, 32326u, 32202u, 32079u, 31957u, 31835u, 31715u, 31596u, 31477u, 31359u, 31242u, 31127u, 31011u, 30897u,
    30784u, 30671u, 30560u, 30449u, 30339u, 30229u, 30121u, 30013u, 29906u, 29800u, 29694u, 29589u, 29485u, 29382u, 29280u, 29178u,
    29077u, 28976u, 28876u, 28777u, 28679u, 28581u, 28484u, 28388u, 28292u, 28197u, 28103u, 28009u, 27916u, 27823u, 27731u, 27640u,
    27549u, 27459u, 27369u, 27280u, 27192u, 27104u, 27016u, 26930u, 26844u, 26758u, 26673u, 26588u, 26504u, 26421u, 26338u, 26255u,
    26174u, 26092u, 26011u, 25931u, 25851u, 25771u, 25693u, 25614u, 25536u, 25459u, 25382u, 25305u, 25229u, 25153u, 25078u, 25003u,
    24929u, 24855u, 24782u, 24709u, 24636u, 24564u, 24492u, 24421u, 24350u, 24280u, 24210u, 24140u, 24071u, 24002u, 23933u, 23865u,
    23797u, 23730u, 23663u, 23597u, 23530u, 23465u, 23399u, 23334u, 23269u, 23205u, 23141u, 23077u, 23014u, 22951u, 22888u, 22826u,
    22764u, 22703u, 22641u, 22580u, 22520u, 22459u, 22399u, 22340u, 22280u, 22221u, 22163u, 22104u, 22046u, 21988u, 21931u, 21874u,
    21817u, 21760u, 21704u, 21648u, 21592u, 21537u, 21482u, 21427u, 21372u, 21318u, 21264u, 21210u, 21157u, 21103u, 21050u, 20998u,
    20945u, 20893u, 20841u, 20790u, 20738u, 20687u, 20636u, 20586u, 20535u, 20485u, 20435u, 20385u, 20336u, 20287u, 20238u, 20189u,
    20141u, 20092u, 20044u, 19997u, 19949u, 19902u, 19855u, 19808u, 19761u, 19715u, 19668u, 19622u, 19577u, 19531u, 19486u, 19441u,
    19396u, 19351u, 19306u, 19262u, 19218u, 19174u, 19130u, 19087u, 19043u, 19000u, 18957u, 18915u, 18872u, 18830u, 18787u, 18745u,
    18704u, 18662u, 18621u, 18579u, 18538u, 18497u, 18457u, 18416u, 18376u, 18336u, 18296u, 18256u, 18216u, 18177u, 18138u, 18098u,
    18059u, 18021u, 17982u, 17944u, 17905u, 17867u, 17829u, 17791u, 17754u, 17716u, 17679u, 17642u, 17605u, 17568u, 17531u, 17494u,
    17458u, 17422u, 17386u, 17350u, 17314u, 17278u, 17243u, 17207u, 17172u, 17137u, 17102u, 17067u, 17033u, 16998u, 16964u, 16930u,
    16895u, 16862u, 16828u, 16794u, 16760u, 16727u, 16694u, 16661u, 16628u, 16595u, 16562u, 16529u, 16497u, 16464u, 16432u, 16400u
};
#endif

/* Compute exact fixed-point projection factor q = (pd << 16) / vz for vz > 0.
   On SH-2, uses the private on-chip hardware 64/32 DIVU (zero LUT cache pollution). */
static inline __attribute__((always_inline)) int32_t fast_recip_proj(int32_t pd, int32_t vz)
{
#ifdef __sh__
    if (__builtin_expect(vz <= (pd >> 15), 0))
        return INT32_MAX;
    JO_SH2_DVSR = vz;
    JO_SH2_DVDNTH = pd >> 16;
    JO_SH2_DVDNTL = pd << 16;
    return (int32_t)JO_SH2_DVDNTL;
#else
    uint32_t u = (uint32_t)vz;
    int shift = 0;
    if (u < 0x00010000u) { u <<= 16; shift += 16; }
    if (u < 0x01000000u) { u <<= 8;  shift += 8;  }
    if (u < 0x10000000u) { u <<= 4;  shift += 4;  }
    if (u < 0x40000000u) { u <<= 2;  shift += 2;  }
    if (u < 0x80000000u) { u <<= 1;  shift += 1;  }
    const uint32_t r0_q31 = (uint32_t)recip_lut[(u << 1) >> 24] << 16;
    const uint32_t t = umulhi32(u, r0_q31);
    const uint32_t err_q31 = (UINT32_C(0x80000000) - t) << 1;
    const uint32_t r1_q30 = umulhi32(err_q31, r0_q31) + 1u;
    const uint32_t p = umulhi32((uint32_t)pd, r1_q30);
    const int s = shift - 13;
    if (s >= 0)
        return (int32_t)(p << s);
    const unsigned rshift = (unsigned)(-s);
    return (int32_t)((p + (UINT32_C(1) << (rshift - 1u))) >> rshift);
#endif
}

static inline uint16_t portal_u16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline int16_t portal_i16(const uint8_t *p)
{
    return (int16_t)portal_u16(p);
}

static inline uint32_t portal_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static HC_COLD_OS int32_t portal_div_q30(int64_t num, int64_t denom)
{
    if (num <= 0 || denom <= 0) return 0;
    if (num >= denom) return INT32_C(1) << 30;
    while (denom > INT32_MAX) {
        num >>= 1;
        denom >>= 1;
    }
    if (denom <= 0) return INT32_C(1) << 30;
    const uint32_t u = (uint32_t)num;
    const int32_t d = (int32_t)denom;
#ifdef __sh__
    JO_SH2_DVSR = d;
    JO_SH2_DVDNTH = (int32_t)(u >> 2);
    JO_SH2_DVDNTL = (int32_t)(u << 30);
    return (int32_t)JO_SH2_DVDNTL;
#else
    return (int32_t)(((int64_t)u << 30) / d);
#endif
}

static HC_COLD_OS int32_t lerp_q30(int32_t start, int32_t end, int32_t q30)
{
    const int64_t delta = (int64_t)end - (int64_t)start;
    if (delta >= -INT32_MAX && delta <= INT32_MAX) {
        const int64_t prod = (int64_t)(int32_t)delta * (int64_t)q30;
        if (prod < 0)
            return start - (int32_t)((uint64_t)(-prod) >> 30);
        return start + (int32_t)((uint64_t)prod >> 30);
    }
    const int64_t prod = (int64_t)(int32_t)(delta >> 1) * (int64_t)q30;
    if (prod < 0)
        return start - (int32_t)((uint64_t)(-prod) >> 29);
    return start + (int32_t)((uint64_t)prod >> 29);
}

static inline int16_t clamp_portal_px(int32_t v)
{
    if (v < -2048) return -2048;
    if (v > 2048) return 2048;
    return (int16_t)v;
}

static HC_COLD_OS int32_t portal_recip(int32_t pd, int32_t vz)
{
    return fast_recip_proj(pd, vz);
}

static HC_COLD_OS void portal_expand_point(const ProjTransform *pt, int32_t vx, int32_t vy,
                                           int32_t vz_lo, int32_t vz_hi, PortalRect *r)
{
    const int32_t q_max = portal_recip(pt->pd, vz_lo);
    const int32_t q_min = (vz_hi == vz_lo) ? q_max : portal_recip(pt->pd, vz_hi);
    const int32_t xlo_v = vx - PORTAL_QUANT_MARGIN;
    const int32_t xhi_v = vx + PORTAL_QUANT_MARGIN;
    const int32_t ylo_v = vy - PORTAL_QUANT_MARGIN;
    const int32_t yhi_v = vy + PORTAL_QUANT_MARGIN;
    const int16_t sx0 = clamp_portal_px(fixed_mulhi32(xlo_v, xlo_v <= 0 ? q_max : q_min) + pt->cx - 2);
    const int16_t sx1 = clamp_portal_px(fixed_mulhi32(xhi_v, xhi_v >= 0 ? q_max : q_min) + pt->cx + 2);
    const int16_t sy0 = clamp_portal_px(fixed_mulhi32(ylo_v, ylo_v <= 0 ? q_max : q_min) + pt->cy - 2);
    const int16_t sy1 = clamp_portal_px(fixed_mulhi32(yhi_v, yhi_v >= 0 ? q_max : q_min) + pt->cy + 2);
    if (sx0 < r->x0) r->x0 = sx0;
    if (sx1 > r->x1) r->x1 = sx1;
    if (sy0 < r->y0) r->y0 = sy0;
    if (sy1 > r->y1) r->y1 = sy1;
}

static HC_COLD_OS void portal_clip_near_edge(const ProjTransform *pt, const int32_t a[3], const int32_t b[3],
                                             int32_t near_clamp, PortalRect *r)
{
    const int32_t *hi = a, *lo = b;
    if (hi[2] < lo[2]) {
        hi = b;
        lo = a;
    }
    if (hi[2] + PORTAL_QUANT_MARGIN <= near_clamp || lo[2] >= near_clamp - PORTAL_QUANT_MARGIN)
        return;
    const int64_t denom = (int64_t)hi[2] - (int64_t)lo[2];
    if (denom <= 0) return;
    const int32_t q_lo = portal_div_q30((int64_t)hi[2] - (int64_t)(near_clamp + PORTAL_QUANT_MARGIN), denom);
    const int32_t q_hi = portal_div_q30((int64_t)hi[2] - (int64_t)(near_clamp - PORTAL_QUANT_MARGIN), denom);
    const int32_t vz_hi = near_clamp + 2 * PORTAL_QUANT_MARGIN;
    portal_expand_point(pt, lerp_q30(hi[0], lo[0], q_lo), lerp_q30(hi[1], lo[1], q_lo), near_clamp, vz_hi, r);
    if (q_hi != q_lo)
        portal_expand_point(pt, lerp_q30(hi[0], lo[0], q_hi), lerp_q30(hi[1], lo[1], q_hi), near_clamp, vz_hi, r);
}

static HC_COLD_OS bool portal_project_rect(const ProjTransform *pt, const uint8_t *verts_base,
                                           uint32_t first_vert, uint32_t vert_count,
                                           PortalRect full, PortalRect *out)
{
    if (vert_count < 3u) {
        *out = full;
        return true;
    }
    const int32_t near_clamp = pt->near_z > PORTAL_QUANT_MARGIN ? pt->near_z : PORTAL_QUANT_MARGIN;
    PortalRect r = {INT16_MAX, INT16_MAX, INT16_MIN, INT16_MIN};
    int32_t first_v[3] = {0, 0, 0}, prev_v[3] = {0, 0, 0};
    bool any_in_front = false, any_near = false;
    const uint8_t *vp = verts_base + (size_t)first_vert * 6u;
    for (uint32_t k = 0u; k < vert_count; ++k, vp += 6u) {
        const jo_fixed wp[3] = {
            (int32_t)portal_i16(vp) << 16,
            (int32_t)portal_i16(vp + 2u) << 16,
            (int32_t)portal_i16(vp + 4u) << 16
        };
        const int32_t cur[3] = {
            jo_fixed_dot(wp, pt->cols[0]) + pt->tx,
            jo_fixed_dot(wp, pt->cols[1]) + pt->ty,
            jo_fixed_dot(wp, pt->cols[2]) + pt->tz
        };
        if (cur[2] - PORTAL_QUANT_MARGIN <= near_clamp)
            any_near = true;
        if (cur[2] + PORTAL_QUANT_MARGIN > 0) {
            any_in_front = true;
            const int32_t vz_lo = (cur[2] - PORTAL_QUANT_MARGIN > near_clamp)
                ? (cur[2] - PORTAL_QUANT_MARGIN) : near_clamp;
            const int32_t vz_hi = (cur[2] + PORTAL_QUANT_MARGIN > near_clamp)
                ? (cur[2] + PORTAL_QUANT_MARGIN) : near_clamp;
            portal_expand_point(pt, cur[0], cur[1], vz_lo, vz_hi, &r);
        }
        if (k == 0u) {
            first_v[0] = cur[0]; first_v[1] = cur[1]; first_v[2] = cur[2];
        } else if (any_near) {
            portal_clip_near_edge(pt, prev_v, cur, near_clamp, &r);
        }
        /* Subsequent vertices and near-edge intersections only widen r.
           Once it covers the viewport the clamped answer cannot change. */
        if (r.x0 <= full.x0 && r.x1 >= full.x1 && r.y0 <= full.y0 && r.y1 >= full.y1) {
            *out = full;
            return true;
        }
        prev_v[0] = cur[0]; prev_v[1] = cur[1]; prev_v[2] = cur[2];
    }
    if (!any_in_front)
        return false;
    if (any_near)
        portal_clip_near_edge(pt, prev_v, first_v, near_clamp, &r);
    if (r.x0 < full.x0) r.x0 = full.x0;
    if (r.y0 < full.y0) r.y0 = full.y0;
    if (r.x1 > full.x1) r.x1 = full.x1;
    if (r.y1 > full.y1) r.y1 = full.y1;
    if (r.x0 > r.x1 || r.y0 > r.y1)
        return false;
    *out = r;
    return true;
}

static HC_COLD_OS bool portal_frustum_cull(const HcVisibilityView *vis, const HcMapPortals *portals,
                                           const ProjTransform *pt, const uint32_t *seeds, unsigned seed_count,
                                           uint8_t *scratch, size_t scratch_cap,
                                           uint8_t reachable[PORTAL_MAX_CLUSTERS / 8u])
{
    const uint32_t C = portals->cluster_count;
    const uint32_t P = portals->portal_count;
    if (!C || C > PORTAL_MAX_CLUSTERS || !P || P > PORTAL_MAX_PORTALS || !seed_count ||
        pt->pd <= 0 || pt->win_left > pt->win_right || pt->win_top > pt->win_bottom || !scratch)
        return false;
    const size_t crect_bytes = (size_t)C * sizeof(PortalRect);
    const size_t prect_bytes = (size_t)P * sizeof(PortalRect);
    const size_t queue_bytes = (size_t)C * sizeof(uint16_t);
    if (crect_bytes + prect_bytes + queue_bytes > scratch_cap)
        return false;

    PortalRect *const cluster_rect = (PortalRect *)scratch;
    PortalRect *const portal_rect = (PortalRect *)(scratch + crect_bytes);
    uint16_t *const queue = (uint16_t *)(scratch + crect_bytes + prect_bytes);

    uint32_t allowed_pvs[PORTAL_MAX_CLUSTERS / 32u] = {0};
    uint8_t queued[PORTAL_MAX_CLUSTERS / 8u] = {0};
    uint8_t portal_done[PORTAL_MAX_PORTALS / 8u] = {0};
    const size_t cbytes = ((size_t)C + 7u) >> 3;
    memset(reachable, 0, cbytes);

    for (unsigned s = 0u; s < seed_count; ++s) {
        const uint32_t cid = seeds[s];
        if (cid >= C) return false;
        const uint8_t *row = vis->data + vis->pvs_offset + (size_t)cid * vis->words * 4u;
        for (uint32_t w = 0u; w < vis->words; ++w)
            allowed_pvs[w] |= portal_be32(row + (size_t)w * 4u);
    }

    const PortalRect full = {pt->win_left, pt->win_top, pt->win_right, pt->win_bottom};
    uint32_t head = 0u, tail = 0u, qcount = 0u;
    for (unsigned s = 0u; s < seed_count; ++s) {
        const uint32_t cid = seeds[s];
        if (reachable[cid >> 3] & bit8_lut[cid & 7u]) continue;
        reachable[cid >> 3] |= bit8_lut[cid & 7u];
        queued[cid >> 3] |= bit8_lut[cid & 7u];
        cluster_rect[cid] = full;
        queue[tail++] = (uint16_t)cid;
        if (tail == C) tail = 0u;
        ++qcount;
    }

    const uint8_t *const clusters_ptr = portals->data + HC_MAP_PORTALS_HEADER_BYTES;
    const uint8_t *const portals_ptr = clusters_ptr + (size_t)C * 4u;
    const uint8_t *const indices_ptr = portals_ptr + (size_t)P * 8u;
    const uint8_t *const verts_ptr = indices_ptr + (size_t)portals->portal_indices_count * 2u;

    uint32_t steps = 0u, evals = 0u;
    while (qcount) {
        const uint32_t cur = queue[head++];
        if (head == C) head = 0u;
        --qcount;
        queued[cur >> 3] &= (uint8_t)~bit8_lut[cur & 7u];

        const uint8_t *crec = clusters_ptr + (size_t)cur * 4u;
        const uint32_t first_idx = portal_u16(crec);
        const uint32_t pcount = portal_u16(crec + 2u);
        const PortalRect cur_rect = cluster_rect[cur];

        for (uint32_t j = 0u; j < pcount; ++j) {
            const uint32_t pid = portal_u16(indices_ptr + (size_t)(first_idx + j) * 2u);
            const uint8_t *prec = portals_ptr + (size_t)pid * 8u;
            const uint32_t front = portal_u16(prec);
            const uint32_t back = portal_u16(prec + 2u);
            const uint32_t dst = (front == cur) ? back : front;
            if (dst >= C)
                continue;
            if (!(allowed_pvs[dst >> 5] & bit32_lut[dst & 31u]))
                continue;
            const bool dst_seen = (reachable[dst >> 3] & bit8_lut[dst & 7u]) != 0u;
            if (dst_seen &&
                cluster_rect[dst].x0 == full.x0 && cluster_rect[dst].y0 == full.y0 &&
                cluster_rect[dst].x1 == full.x1 && cluster_rect[dst].y1 == full.y1)
                continue;
            if (++evals > 384u)
                return false;

            if (!(portal_done[pid >> 3] & bit8_lut[pid & 7u])) {
                portal_done[pid >> 3] |= bit8_lut[pid & 7u];
                const uint32_t fvert = portal_u16(prec + 4u);
                const uint32_t vcnt = portal_u16(prec + 6u);
                if (!portal_project_rect(pt, verts_ptr, fvert, vcnt, full, &portal_rect[pid]))
                    portal_rect[pid] = (PortalRect){1, 1, 0, 0};
            }
            const PortalRect prect = portal_rect[pid];
            if (prect.x0 > prect.x1 || prect.y0 > prect.y1)
                continue;

            PortalRect ap;
            ap.x0 = cur_rect.x0 > prect.x0 ? cur_rect.x0 : prect.x0;
            ap.y0 = cur_rect.y0 > prect.y0 ? cur_rect.y0 : prect.y0;
            ap.x1 = cur_rect.x1 < prect.x1 ? cur_rect.x1 : prect.x1;
            ap.y1 = cur_rect.y1 < prect.y1 ? cur_rect.y1 : prect.y1;
            if (ap.x0 > ap.x1 || ap.y0 > ap.y1)
                continue;

            if (dst_seen) {
                PortalRect old = cluster_rect[dst];
                if (ap.x0 < old.x0) old.x0 = ap.x0;
                if (ap.y0 < old.y0) old.y0 = ap.y0;
                if (ap.x1 > old.x1) old.x1 = ap.x1;
                if (ap.y1 > old.y1) old.y1 = ap.y1;
                if (old.x0 == cluster_rect[dst].x0 && old.y0 == cluster_rect[dst].y0 &&
                    old.x1 == cluster_rect[dst].x1 && old.y1 == cluster_rect[dst].y1)
                    continue;
                cluster_rect[dst] = old;
            } else {
                reachable[dst >> 3] |= bit8_lut[dst & 7u];
                cluster_rect[dst] = ap;
            }
            if (++steps > PORTAL_MAX_STEPS)
                return false;
            if (!(queued[dst >> 3] & bit8_lut[dst & 7u])) {
                if (qcount >= C) return false;
                queued[dst >> 3] |= bit8_lut[dst & 7u];
                queue[tail++] = (uint16_t)dst;
                if (tail == C) tail = 0u;
                ++qcount;
            }
        }
    }
    return true;
}

static inline __attribute__((always_inline)) void finish_projected_vertex(const ProjTransform *pt, int32_t vx, int32_t vy,
                                           int32_t vz, int32_t q, volatile ProjectedVertex *dst)
{
    const int32_t sx = fixed_mulhi32(vx, q) + pt->cx;
    const int32_t sy = fixed_mulhi32(vy, q) + pt->cy;
    uint32_t code = 0u;
    if (sx < pt->win_left) {
        code = PROJ_CODE_LEFT;
        if (sx < pt->neg_guard) code |= PROJ_CODE_GUARD;
    } else if (sx > pt->win_right) {
        code = PROJ_CODE_RIGHT;
        if (sx > pt->right_guard) code |= PROJ_CODE_GUARD;
    }
    if (sy < pt->win_top) {
        code |= PROJ_CODE_TOP;
        if (sy < pt->neg_guard) code |= PROJ_CODE_GUARD;
    } else if (sy > pt->win_bottom) {
        code |= PROJ_CODE_BOTTOM;
        if (sy > pt->bottom_guard) code |= PROJ_CODE_GUARD;
    }
    dst->xy = (int32_t)(((uint32_t)sx << 16) | ((uint32_t)sy & 0xffffu));
    dst->zc = (int32_t)(((uint32_t)vz & ~PROJ_CODE_MASK) | code);
}

/* Transform and project vertices in [first, end) using Q16.16 MAC and SH-2
   hardware 64/32 DIVU overlapped directly with vx/vy dot products (zero wait
   states, bit-identical outputs on Master and Slave SH-2). */
static HC_HOT_O2 void transform_vertices_range(const ProjTransform *pt, const jo_pos3D_fixed *in,
                                     uint32_t first, uint32_t end,
                                     volatile ProjectedVertex *out)
{
    const int32_t tx = pt->tx, ty = pt->ty, tz = pt->tz;
    const int32_t near_z = pt->near_z, pd = pt->pd;
#ifdef __sh__
    const int32_t pd_hi = pd >> 16;
    const int32_t pd_lo = pd << 16;
    const int32_t pd_min_z = pd >> 15;
#endif
    for (uint32_t i = first; i < end; ++i) {
        const jo_fixed *v = &in[i].x;
        const int32_t vz = jo_fixed_dot(v, pt->cols[2]) + tz;
        if (vz <= near_z) {
            out[i].xy = 0;
            out[i].zc = (int32_t)(((uint32_t)vz & ~PROJ_CODE_MASK) | PROJ_CODE_NEAR);
        } else {
#ifdef __sh__
            int32_t vx, vy, q;
            if (__builtin_expect(vz > pd_min_z, 1)) {
                JO_SH2_DVSR = vz;
                JO_SH2_DVDNTH = pd_hi;
                JO_SH2_DVDNTL = pd_lo;
                __asm__ volatile("" ::: "memory");
                vx = jo_fixed_dot(v, pt->cols[0]) + tx;
                vy = jo_fixed_dot(v, pt->cols[1]) + ty;
                __asm__ volatile("" : "+r"(vx), "+r"(vy));
                q = (int32_t)JO_SH2_DVDNTL;
            } else {
                vx = jo_fixed_dot(v, pt->cols[0]) + tx;
                vy = jo_fixed_dot(v, pt->cols[1]) + ty;
                q = INT32_MAX;
            }
            finish_projected_vertex(pt, vx, vy, vz, q, &out[i]);
#else
            const int32_t vx = jo_fixed_dot(v, pt->cols[0]) + tx;
            const int32_t vy = jo_fixed_dot(v, pt->cols[1]) + ty;
            const int32_t q = fast_recip_proj(pd, vz);
            finish_projected_vertex(pt, vx, vy, vz, q, &out[i]);
#endif
        }
    }
}

/* Transform only vertices marked in a sparse bitmask using De Bruijn CTZ +
   overlapped hardware DIVU (zero libgcc calls in hot loop). */
static HC_HOT_O2 __attribute__((noinline)) uint32_t transform_vertices_masked(const ProjTransform *pt, const jo_pos3D_fixed *in,
                                          const uint32_t *mask, uint32_t first_word, uint32_t end_word,
                                          ProjectedVertex *out)
{
    const int32_t tx = pt->tx, ty = pt->ty, tz = pt->tz;
    const int32_t near_z = pt->near_z, pd = pt->pd;
#ifdef __sh__
    const int32_t pd_hi = pd >> 16;
    const int32_t pd_lo = pd << 16;
    const int32_t pd_min_z = pd >> 15;
#endif
    uint32_t transformed = 0u;
    for (uint32_t w = first_word; w < end_word; ++w) {
        uint32_t bits = mask[w];
        const uint32_t base = w << 5;
        while (bits) {
            const unsigned bit = fast_ctz32(bits);
            bits &= bits - 1u;
            const uint32_t i = base + bit;
            const jo_fixed *v = &in[i].x;
            const int32_t vz = jo_fixed_dot(v, pt->cols[2]) + tz;
            ++transformed;
            if (vz <= near_z) {
                out[i].xy = 0;
                out[i].zc = (int32_t)(((uint32_t)vz & ~PROJ_CODE_MASK) | PROJ_CODE_NEAR);
            } else {
#ifdef __sh__
                int32_t vx, vy, q;
                if (__builtin_expect(vz > pd_min_z, 1)) {
                    JO_SH2_DVSR = vz;
                    JO_SH2_DVDNTH = pd_hi;
                    JO_SH2_DVDNTL = pd_lo;
                    __asm__ volatile("" ::: "memory");
                    vx = jo_fixed_dot(v, pt->cols[0]) + tx;
                    vy = jo_fixed_dot(v, pt->cols[1]) + ty;
                    __asm__ volatile("" : "+r"(vx), "+r"(vy));
                    q = (int32_t)JO_SH2_DVDNTL;
                } else {
                    vx = jo_fixed_dot(v, pt->cols[0]) + tx;
                    vy = jo_fixed_dot(v, pt->cols[1]) + ty;
                    q = INT32_MAX;
                }
                finish_projected_vertex(pt, vx, vy, vz, q, &out[i]);
#else
                const int32_t vx = jo_fixed_dot(v, pt->cols[0]) + tx;
                const int32_t vy = jo_fixed_dot(v, pt->cols[1]) + ty;
                const int32_t q = fast_recip_proj(pd, vz);
                finish_projected_vertex(pt, vx, vy, vz, q, &out[i]);
#endif
            }
        }
    }
    return transformed;
}

#ifdef JO_COMPILE_WITH_DUAL_CPU_SUPPORT
static HC_HOT_O2 void dual_transform_worker(void)
{
    const volatile DualTransformJob *shared =
        (const volatile DualTransformJob *)JO_CACHE_THROUGH(&dual_cpu_job.transform);
    ProjTransform local_pt;
    copy_proj_transform_from_volatile(&local_pt, (const volatile ProjTransform *)JO_CACHE_THROUGH(shared->pt));
    const jo_pos3D_fixed *in = shared->in;
    ProjectedVertex *out = shared->out;
    const uint32_t first = shared->first;
    const uint32_t end = shared->end;
    transform_vertices_range(&local_pt, in, first, end,
                             (volatile ProjectedVertex *)JO_CACHE_THROUGH(out));
}
#endif

static void transform_vertices(const ProjTransform *pt, const jo_pos3D_fixed *in,
                               uint32_t first, uint32_t end, ProjectedVertex *out)
{
    if (first >= end)
        return;
#ifdef JO_COMPILE_WITH_DUAL_CPU_SUPPORT
    const uint32_t count = end - first;
    if (count >= DUAL_CPU_MIN_VERTICES && __jo_core_is_slave_running()) {
        uint32_t half = (count >> 1) & ~1u;
        if (!half) half = count >> 1;
        const uint32_t mid = first + half;
        volatile DualTransformJob *shared =
            (volatile DualTransformJob *)JO_CACHE_THROUGH(&dual_cpu_job.transform);
        shared->pt = pt;
        shared->in = in;
        shared->out = out;
        shared->first = mid;
        shared->end = end;
        jo_core_exec_on_slave(dual_transform_worker);
        transform_vertices_range(pt, in, first, mid,
                                 (volatile ProjectedVertex *)JO_CACHE_THROUGH(out));
        /* jo_core_wait_for_slave() purges master cache after slave completion,
           so subsequent reads from cached 'out' are coherent and L1-cached. */
        jo_core_wait_for_slave();
        return;
    }
#endif
    transform_vertices_range(pt, in, first, end, out);
}

static HC_SETUP_OS void prepare_fast_style(const jo_3d_polygon_attribute *attr, uint16_t clip_mode, FastStyle *out)
{
    const uint8_t sort_mode = (uint8_t)(attr->sort & JO_3D_SORT_MASK);
    const bool textured = (attr->sort & JO_3D_USE_TEXTURE) != 0;
    const bool gouraud = (attr->draw_mode & JO_VDP1_COLOR_CALC_GOURAUD) != 0;
    const bool half_trans = (attr->draw_mode & 3u) == 3u;
    *out = (FastStyle){0};
    out->plane = attr->plane;
    out->sort_mode = sort_mode;
    out->sort_previous = (uint8_t)(sort_mode == JO_3D_SORT_PREVIOUS);
    if (!textured || (attr->sort & JO_3D_USE_LIGHT) || gouraud ||
        out->sort_previous || (attr->plane == JO_3D_DUAL_PLANE && half_trans))
        return;
    const uint16_t tex = attr->texture_id;
    if (tex >= JO_MAX_SPRITE || __jo_3d_texture_flags[tex] != 0 || __jo_sprite_mean_color[tex] != 0)
        return;
    const uint16_t end_code = ((attr->direction & JO_VDP1_H_FLIP) && __jo_sprite_end_codes[tex])
                              ? (uint16_t)JO_VDP1_END_CODE_DISABLE : 0u;
    out->ctrl = (uint16_t)((attr->direction & JO_VDP1_DIRECTION_FLIP_MASK) | JO_VDP1_CMD_DISTORTED_SPRITE);
    out->pmod = (uint16_t)(attr->draw_mode | clip_mode | end_code);
    out->srca = __jo_sprite_def[tex].adr;
    out->size = __jo_sprite_def[tex].size;
    out->ctrl_link = (uint32_t)out->ctrl << 16;
    out->pmod_hi = (uint32_t)out->pmod << 16;
    out->srca_size = ((uint32_t)out->srca << 16) | (uint32_t)out->size;
    out->fast_ok = 1u;
}

static inline int same_style_fields(const jo_3d_polygon_attribute *a, const jo_3d_polygon_attribute *b)
{
    return a->plane == b->plane && a->sort == b->sort && a->texture_id == b->texture_id &&
           a->draw_mode == b->draw_mode && a->gouraud_table == b->gouraud_table &&
           a->direction == b->direction;
}

static inline __attribute__((always_inline)) uint16_t compute_sort_key4(uint8_t sort_mode, int32_t zc0, int32_t zc1, int32_t zc2,
                                         int32_t zc3, int32_t zmin, int32_t zmax, bool is_quad,
                                         int32_t depth_bias)
{
    uint32_t z;
    if (__builtin_expect(sort_mode == JO_3D_SORT_CENTER, 1)) {
        if (is_quad) {
            z = ((uint32_t)zc0 >> 2) + ((uint32_t)zc1 >> 2) +
                ((uint32_t)zc2 >> 2) + ((uint32_t)zc3 >> 2);
        } else {
            /* Exact (zc0 + zc1 + zc2) / 3 using (sum / 4) * (4 / 3) without division. */
            const uint32_t s = ((uint32_t)zc0 >> 2) + ((uint32_t)zc1 >> 2) + ((uint32_t)zc2 >> 2);
            z = s + umulhi32(s, UINT32_C(0x55555556));
        }
    } else if (sort_mode == JO_3D_SORT_MIN) {
        z = (uint32_t)zmin;
    } else {
        z = (uint32_t)zmax;
    }
    const int32_t key = (int32_t)(z >> 16) + depth_bias;
    if (key < 0) return 0u;
    if (key > JO_VDP1_MAX_KEY) return (uint16_t)JO_VDP1_MAX_KEY;
    return (uint16_t)key;
}

/* Unified fast-path emitter for both 4-vertex quads (i3 != i2) and triangles (i3 == i2).
   Loads only zc words first so screen/near/guard rejects skip xy memory loads, and
   defers zmax computation until needed for near/mid subdivision or SORT_MAX. */
static inline __attribute__((always_inline)) bool emit_fast_quad_inline(
    const ProjectedVertex *verts, uint32_t i0, uint32_t i1, uint32_t i2, uint32_t i3,
    const FastStyle *st, uint16_t color, int32_t zlimit, int32_t depth_bias,
    volatile jo_vdp1_command *commands,
    volatile unsigned short *keys, unsigned int reserved, unsigned int *used,
    uint32_t *needs_slow_any)
{
    const int32_t zc0 = verts[i0].zc;
    const int32_t zc1 = verts[i1].zc;
    const int32_t zc2 = verts[i2].zc;
    const int32_t zc3 = verts[i3].zc;
    const uint32_t all = (uint32_t)(zc0 & zc1 & zc2 & zc3);
    if (all & (PROJ_CODE_SCREEN | PROJ_CODE_NEAR))
        return true;
    const uint32_t any = (uint32_t)(zc0 | zc1 | zc2 | zc3);
    if (__builtin_expect((any & (PROJ_CODE_NEAR | PROJ_CODE_GUARD)) || !st->fast_ok, 0)) {
        *needs_slow_any = (any & PROJ_CODE_MASK) | 0x80000000u;
        return true;
    }
    uint32_t xy0 = (uint32_t)verts[i0].xy;
    uint32_t xy1 = (uint32_t)verts[i1].xy;
    uint32_t xy2 = (uint32_t)verts[i2].xy;
    uint32_t xy3 = (uint32_t)verts[i3].xy;
    const int16_t x0 = (int16_t)(xy0 >> 16), y0 = (int16_t)xy0;
    const int16_t x1 = (int16_t)(xy1 >> 16), y1 = (int16_t)xy1;
    const int16_t x2 = (int16_t)(xy2 >> 16), y2 = (int16_t)xy2;
    const int16_t x3 = (int16_t)(xy3 >> 16), y3 = (int16_t)xy3;
    const int32_t dx20 = (int16_t)(x2 - x0), dy31 = (int16_t)(y3 - y1);
    const int32_t dx31 = (int16_t)(x3 - x1), dy20 = (int16_t)(y2 - y0);
    const int32_t cross = dx20 * dy31 - dx31 * dy20;
    int32_t abs_cross = cross;
    /* Reject backfacing single-plane polygons and sub-pixel slivers (< 0.5 px^2)
       before computing depth bounds so culled faces exit in minimal cycles. */
    if (cross <= 1) {
        if (st->plane == JO_3D_SINGLE_PLANE || cross >= -1)
            return true;
        uint32_t tmp = xy0; xy0 = xy1; xy1 = tmp;
        tmp = xy2; xy2 = xy3; xy3 = tmp;
        abs_cross = -cross;
    }
    int32_t zmin = zc0;
    if (zc1 < zmin) zmin = zc1;
    if (zc2 < zmin) zmin = zc2;
    if (zc3 < zmin) zmin = zc3;
    if (__builtin_expect(zmin > zlimit, 0))
        return true;
    int32_t zmax = zmin;
#ifdef HC_RENDER_WORLD_CLIP
    /* Near-range foreshortened walls and floors warp under affine VDP1 projection
       and can invert under painter's sort when depth span exceeds Zmin.  Only
       subdivide close foreground faces that receive exact UV resampling so
       mid-range/distant ground and ocean meshes never repeat or rotate patches. */
    const bool close_subdiv = (zmin < SUBDIV_CLOSE_ZMIN && abs_cross >= SUBDIV_CLOSE_AREA2);
    if (__builtin_expect(close_subdiv || st->sort_mode == JO_3D_SORT_MAX, 0)) {
        zmax = zc0;
        if (zc1 > zmax) zmax = zc1;
        if (zc2 > zmax) zmax = zc2;
        if (zc3 > zmax) zmax = zc3;
        if (close_subdiv) {
            const unsigned int rem = (reserved > *used) ? (reserved - *used) : 0u;
            const int32_t zspan = zmax - zmin;
            if (rem > 384u && zspan > SUBDIV_CLOSE_ZSPAN && zspan > zmin) {
                *needs_slow_any = PROJ_CODE_SUBDIV;
                return true;
            }
        }
    }
#else
    (void)abs_cross;
    if (__builtin_expect(st->sort_mode == JO_3D_SORT_MAX, 0)) {
        zmax = zc0;
        if (zc1 > zmax) zmax = zc1;
        if (zc2 > zmax) zmax = zc2;
        if (zc3 > zmax) zmax = zc3;
    }
#endif
    const unsigned int idx = *used;
    if (__builtin_expect(idx >= reserved, 0))
        return false;
    keys[idx] = compute_sort_key4(st->sort_mode, zc0, zc1, zc2, zc3, zmin, zmax, i3 != i2, depth_bias);
    volatile jo_vdp1_command *cmd = &commands[idx];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    volatile MapWord32 *w = (volatile MapWord32 *)cmd;
    w[0] = st->ctrl_link;
    w[1] = st->pmod_hi | (uint32_t)color;
    w[2] = st->srca_size;
    w[3] = xy0;
    w[4] = xy1;
    w[5] = xy2;
    w[6] = xy3;
    w[7] = 0u;
#else
    cmd->ctrl = st->ctrl;
    cmd->link = 0u;
    cmd->pmod = st->pmod;
    cmd->colr = color;
    cmd->srca = st->srca;
    cmd->size = st->size;
    cmd->xa = (int16_t)(xy0 >> 16);
    cmd->ya = (int16_t)xy0;
    cmd->xb = (int16_t)(xy1 >> 16);
    cmd->yb = (int16_t)xy1;
    cmd->xc = (int16_t)(xy2 >> 16);
    cmd->yc = (int16_t)xy2;
    cmd->xd = (int16_t)(xy3 >> 16);
    cmd->yd = (int16_t)xy3;
    cmd->grda = 0u;
    cmd->reserved = 0u;
#endif
    *used = idx + 1u;
    return true;
}

static HC_SETUP_OS __attribute__((noinline)) bool emit_fast_quad(
    const ProjectedVertex *verts, uint32_t i0, uint32_t i1, uint32_t i2, uint32_t i3,
    const FastStyle *st, uint16_t color, int32_t zlimit, int32_t depth_bias,
    volatile jo_vdp1_command *commands,
    volatile unsigned short *keys, unsigned int reserved, unsigned int *used,
    uint32_t *needs_slow_any)
{
    return emit_fast_quad_inline(verts, i0, i1, i2, i3, st, color, zlimit, depth_bias,
                                 commands, keys, reserved, used, needs_slow_any);
}

#if defined(JO_COMPILE_WITH_DUAL_CPU_SUPPORT) && defined(HC_RENDER_WORLD_CLIP)
static HC_HOT_O2 void dual_emit_worker(void)
{
    volatile DualEmitJob *shared =
        (volatile DualEmitJob *)JO_CACHE_THROUGH(&dual_cpu_job.emit);
    const ProjectedVertex *const verts = shared->verts;
    const CompactQuad *const quads = shared->quads;
    const FastStyle *const styles = shared->styles;
    const jo_3d_polygon_range *const ranges = shared->ranges;
    volatile jo_vdp1_command *const commands =
        (volatile jo_vdp1_command *)JO_CACHE_THROUGH(shared->commands);
    volatile unsigned short *const keys =
        (volatile unsigned short *)JO_CACHE_THROUGH(shared->keys);
    volatile uint16_t *const clip_faces =
        (volatile uint16_t *)JO_CACHE_THROUGH(shared->clip_faces);
    const int32_t zlimit = shared->zlimit;
    const int32_t depth_bias = shared->depth_bias;
    const uint32_t capacity = shared->capacity;
    const uint32_t range_start = shared->range_start;
    const uint32_t range_count = shared->range_count;
    unsigned int used = 0u;
    uint32_t clips = 0u;
    uint32_t face_off = shared->face_offset;

    for (uint32_t r = range_start; r < range_count; ++r) {
        const uint32_t first = (uint32_t)ranges[r].first + face_off;
        const uint32_t end = (uint32_t)ranges[r].first + (uint32_t)ranges[r].count;
        face_off = 0u;
        for (uint32_t face = first; face < end; ++face) {
            const CompactQuad *q = &quads[face];
            const unsigned style_idx = (q->meta >> COMPACT_STYLE_SHIFT) & COMPACT_STYLE_MASK;
            uint32_t needs_slow_any = 0u;
            if (!emit_fast_quad_inline(verts, q->a, q->b, q->c, q->d, &styles[style_idx], q->color,
                                       zlimit, depth_bias, commands, keys,
                                       capacity, &used, &needs_slow_any)) {
                shared->used = used;
                shared->clip_count = (uint16_t)clips;
                shared->overflow_range = (uint16_t)r;
                shared->overflow_face = (uint16_t)face;
                shared->overflow = 1u;
                return;
            }
            if (__builtin_expect(needs_slow_any != 0u, 0)) {
                if (__builtin_expect(clips >= SLAVE_MAX_CLIPS, 0)) {
                    shared->used = used;
                    shared->clip_count = (uint16_t)clips;
                    shared->overflow_range = (uint16_t)r;
                    shared->overflow_face = (uint16_t)face;
                    shared->overflow = 1u;
                    return;
                }
                clip_faces[clips++] = (uint16_t)face;
            }
        }
    }
    shared->used = used;
    shared->clip_count = (uint16_t)clips;
    shared->overflow = 0u;
}
#endif

#ifdef HC_RENDER_WORLD_CLIP
static HC_SETUP_OS HcSaturnClipVertex clip_guard_edge(HcSaturnClipVertex inside, HcSaturnClipVertex outside,
                                          int64_t da, int64_t db)
{
    int64_t denom = da - db;
    while (denom > (INT64_C(1) << 39)) {
        da >>= 8;
        denom >>= 8;
    }
    while (denom > INT32_MAX) {
        da >>= 1;
        denom >>= 1;
    }
    if (denom <= 0) return inside;
    /* Single hardware Q30 64/32 division matches world_clip.c precision with zero __divdi3. */
    const uint32_t num = (uint32_t)da;
    const int32_t den = (int32_t)denom;
#ifdef __sh__
    JO_SH2_DVSR = den;
    JO_SH2_DVDNTH = (int32_t)(num >> 2);
    JO_SH2_DVDNTL = (int32_t)(num << 30);
    const int32_t q30 = (int32_t)JO_SH2_DVDNTL;
    const int32_t rem = (int32_t)JO_SH2_DVDNTH;
#else
    const int64_t scaled = (int64_t)num << 30;
    const int32_t q30 = (int32_t)(scaled / den);
    const int32_t rem = (int32_t)(scaled % den);
#endif
    const int32_t q30_coord = q30 + (rem != 0);
    const uint32_t frac = (uint32_t)q30 >> 15;
    const uint32_t comp = (uint32_t)HC_SATURN_PATCH_COORDINATE_ONE - frac;
    return (HcSaturnClipVertex){
        {
            lerp_q30(inside.point.x, outside.point.x, q30_coord),
            lerp_q30(inside.point.y, outside.point.y, q30_coord),
            lerp_q30(inside.point.z, outside.point.z, q30_coord)
        },
        {
            (uint16_t)((comp * inside.texture.b + frac * outside.texture.b) >> 15),
            (uint16_t)((comp * inside.texture.c + frac * outside.texture.c) >> 15)
        }
    };
}

static HC_SETUP_OS __attribute__((noinline)) unsigned clip_guard_plane(const HcSaturnClipVertex *in, unsigned count,
                                 const ProjTransform *pt, unsigned plane, HcSaturnClipVertex *out,
                                 int *clipped_out)
{
    const int32_t pd=pt->pd;
#ifdef HC_NEAR32
    /* Spend the finite texture samples on the visible portion of a cut
       face. Bound each side separately in projected window coordinates.
       Keep a small margin for vertex rounding and VDP1 edge coverage. */
    const int extent=plane==0u ? pt->cx-pt->win_left :
                     plane==1u ? pt->win_right-pt->cx :
                     plane==2u ? pt->cy-pt->win_top : pt->win_bottom-pt->cy;
    const int32_t GUARD_LIM=(extent>0 && extent<218 ? extent+6 : 224)*65536;
#else
    enum { GUARD_LIM = 224 * 65536 };
#endif
    if (count < 3u || count > 12u) return 0u;
    int64_t d[12];
    unsigned inside_count = 0u;
    for (unsigned i = 0u; i < count; ++i) {
        int64_t val;
        if (plane == 0u)
            val = (int64_t)in[i].point.x * pd + (int64_t)GUARD_LIM * in[i].point.z;
        else if (plane == 1u)
            val = (int64_t)GUARD_LIM * in[i].point.z - (int64_t)in[i].point.x * pd;
        else if (plane == 2u)
            val = (int64_t)in[i].point.y * pd + (int64_t)GUARD_LIM * in[i].point.z;
        else
            val = (int64_t)GUARD_LIM * in[i].point.z - (int64_t)in[i].point.y * pd;
        d[i] = val;
        if (val >= 0) ++inside_count;
    }
    if (inside_count == 0u) return 0u;
    if (inside_count == count) {
        *clipped_out = 0;
        return count;
    }
    *clipped_out = 1;
    unsigned out_count = 0u;
    for (unsigned i = 0u; i < count; ++i) {
        const unsigned next = (i + 1u == count) ? 0u : (i + 1u);
        const int64_t da = d[i], db = d[next];
        if (da >= 0 && out_count < 12u)
            out[out_count++] = in[i];
        if (da > 0 && db < 0 && out_count < 12u)
            out[out_count++] = clip_guard_edge(in[i], in[next], da, db);
        else if (da < 0 && db > 0 && out_count < 12u)
            out[out_count++] = clip_guard_edge(in[next], in[i], db, da);
    }
    return out_count >= 3u ? out_count : 0u;
}

static inline int32_t avg_i32(int32_t a, int32_t b)
{
    return (a >> 1) + (b >> 1) + ((a & b) & 1);
}

static HC_SETUP_OS HcSaturnClipPoint mid_clip_point(HcSaturnClipPoint a, HcSaturnClipPoint b)
{
    return (HcSaturnClipPoint){avg_i32(a.x, b.x), avg_i32(a.y, b.y), avg_i32(a.z, b.z)};
}

static HC_SETUP_OS HcSaturnClipVertex mid_clip_vertex(HcSaturnClipVertex a, HcSaturnClipVertex b)
{
    return (HcSaturnClipVertex){
        mid_clip_point(a.point, b.point),
        {(uint16_t)(((uint32_t)a.texture.b + (uint32_t)b.texture.b) >> 1),
         (uint16_t)(((uint32_t)a.texture.c + (uint32_t)b.texture.c) >> 1)}
    };
}

static HC_SETUP_OS void write_slow_quad_cmd(jo_vdp1_command *cmd, const FastStyle *st, uint16_t color,
                                            const uint32_t xy[4])
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    MapWord32 *w = (MapWord32 *)cmd;
    w[0] = st->ctrl_link;
    w[1] = st->pmod_hi | (uint32_t)color;
    w[2] = st->srca_size;
    w[3] = xy[0];
    w[4] = xy[1];
    w[5] = xy[2];
    w[6] = xy[3];
    w[7] = 0u;
#else
    cmd->ctrl = st->ctrl;
    cmd->link = 0u;
    cmd->pmod = st->pmod;
    cmd->colr = color;
    cmd->srca = st->srca;
    cmd->size = st->size;
    cmd->xa = (int16_t)(xy[0] >> 16); cmd->ya = (int16_t)xy[0];
    cmd->xb = (int16_t)(xy[1] >> 16); cmd->yb = (int16_t)xy[1];
    cmd->xc = (int16_t)(xy[2] >> 16); cmd->yc = (int16_t)xy[2];
    cmd->xd = (int16_t)(xy[3] >> 16); cmd->yd = (int16_t)xy[3];
    cmd->grda = 0u;
    cmd->reserved = 0u;
#endif
}

static inline uint32_t abs_diff_u32(int32_t a, int32_t b)
{
    return a >= b ? (uint32_t)a - (uint32_t)b : (uint32_t)b - (uint32_t)a;
}

static HC_SETUP_OS void project_subdiv_point(const ProjTransform *pt,
                                        const HcSaturnClipPoint *p, ProjectedVertex *out)
{
    const int32_t zv = p->z > pt->near_z ? p->z : pt->near_z;
    const int32_t rq = fast_recip_proj(pt->pd, zv);
    int32_t sxv = fixed_mulhi32(p->x, rq) + pt->cx;
    int32_t syv = fixed_mulhi32(p->y, rq) + pt->cy;
    if (sxv < -1020) sxv = -1020; else if (sxv > 1020) sxv = 1020;
    if (syv < -1020) syv = -1020; else if (syv > 1020) syv = 1020;
    uint32_t code = 0u;
    if (sxv < pt->win_left) code |= PROJ_CODE_LEFT;
    else if (sxv > pt->win_right) code |= PROJ_CODE_RIGHT;
    if (syv < pt->win_top) code |= PROJ_CODE_TOP;
    else if (syv > pt->win_bottom) code |= PROJ_CODE_BOTTOM;
    out->xy = (int32_t)(((uint32_t)(uint16_t)(int16_t)sxv << 16) | (uint16_t)(int16_t)syv);
    out->zc = (int32_t)(((uint32_t)zv & ~PROJ_CODE_MASK) | code);
}

static HC_SETUP_OS void bisect_clip_piece(const HcSaturnClipVertex in_v[4], bool piece_is_quad,
                                          HcSaturnClipVertex out0[4], HcSaturnClipVertex out1[4])
{
    if (piece_is_quad) {
        const uint32_t dz_u = (abs_diff_u32(in_v[1].point.z, in_v[0].point.z) >> 1) +
                              (abs_diff_u32(in_v[2].point.z, in_v[3].point.z) >> 1);
        const uint32_t dz_v = (abs_diff_u32(in_v[2].point.z, in_v[1].point.z) >> 1) +
                              (abs_diff_u32(in_v[3].point.z, in_v[0].point.z) >> 1);
        if (dz_u >= dz_v) {
            const HcSaturnClipVertex m01 = mid_clip_vertex(in_v[0], in_v[1]);
            const HcSaturnClipVertex m32 = mid_clip_vertex(in_v[3], in_v[2]);
            out0[0] = in_v[0]; out0[1] = m01;     out0[2] = m32;     out0[3] = in_v[3];
            out1[0] = m01;     out1[1] = in_v[1]; out1[2] = in_v[2]; out1[3] = m32;
        } else {
            const HcSaturnClipVertex m12 = mid_clip_vertex(in_v[1], in_v[2]);
            const HcSaturnClipVertex m03 = mid_clip_vertex(in_v[0], in_v[3]);
            out0[0] = in_v[0]; out0[1] = in_v[1]; out0[2] = m12;     out0[3] = m03;
            out1[0] = m03;     out1[1] = m12;     out1[2] = in_v[2]; out1[3] = in_v[3];
        }
    } else {
        const uint32_t d01 = abs_diff_u32(in_v[0].point.z, in_v[1].point.z);
        const uint32_t d12 = abs_diff_u32(in_v[1].point.z, in_v[2].point.z);
        const uint32_t d20 = abs_diff_u32(in_v[2].point.z, in_v[0].point.z);
        unsigned i = 0u, j = 1u, k = 2u;
        if (d12 >= d01 && d12 >= d20) { i = 1u; j = 2u; k = 0u; }
        else if (d20 >= d01 && d20 >= d12) { i = 2u; j = 0u; k = 1u; }
        const HcSaturnClipVertex m = mid_clip_vertex(in_v[i], in_v[j]);
        out0[0] = in_v[i]; out0[1] = m;       out0[2] = in_v[k]; out0[3] = in_v[k];
        out1[0] = m;       out1[1] = in_v[j]; out1[2] = in_v[k]; out1[3] = in_v[k];
    }
}

static HC_SETUP_OS bool emit_projected_strip(
    const ProjectedVertex qv[4], bool piece_is_quad, bool is_quad_source,
    const HcSaturnPatchCoordinate *in_corners, bool mark_uv,
    const FastStyle *st, uint16_t color, int32_t depth_bias,
    jo_vdp1_command *commands, unsigned short *keys,
    unsigned int reserved, unsigned int *used)
{
    if (((uint32_t)(qv[0].zc & qv[1].zc & qv[2].zc & qv[3].zc)) & (PROJ_CODE_SCREEN | PROJ_CODE_NEAR))
        return true;
    const int16_t x0 = (int16_t)(qv[0].xy >> 16), y0 = (int16_t)qv[0].xy;
    const int16_t x1 = (int16_t)(qv[1].xy >> 16), y1 = (int16_t)qv[1].xy;
    const int16_t x2 = (int16_t)(qv[2].xy >> 16), y2 = (int16_t)qv[2].xy;
    const int16_t x3 = (int16_t)(qv[3].xy >> 16), y3 = (int16_t)qv[3].xy;
    const int32_t cross = (int32_t)(x2 - x0) * (int32_t)(y3 - y1) -
                          (int32_t)(x3 - x1) * (int32_t)(y2 - y0);
    uint32_t xy[4] = {(uint32_t)qv[0].xy, (uint32_t)qv[1].xy, (uint32_t)qv[2].xy, (uint32_t)qv[3].xy};
    HcSaturnPatchCoordinate corners[4];
    if (mark_uv) {
        corners[0] = in_corners[0]; corners[1] = in_corners[1];
        corners[2] = in_corners[2]; corners[3] = in_corners[3];
    }
    if (cross <= 1) {
        if (st->plane == JO_3D_SINGLE_PLANE || cross >= -1)
            return true;
        uint32_t tmp = xy[0]; xy[0] = xy[1]; xy[1] = tmp;
        tmp = xy[2]; xy[2] = xy[3]; xy[3] = tmp;
        if (mark_uv) {
            HcSaturnPatchCoordinate tc = corners[0]; corners[0] = corners[1]; corners[1] = tc;
            tc = corners[2]; corners[2] = corners[3]; corners[3] = tc;
        }
    }
    const unsigned int out_idx = *used;
    if (out_idx >= reserved) return false;
    int32_t zmin = qv[0].zc, zmax = qv[0].zc;
    for (unsigned k = 1u; k < 4u; ++k) {
        if (qv[k].zc < zmin) zmin = qv[k].zc;
        else if (qv[k].zc > zmax) zmax = qv[k].zc;
    }
#ifdef HC_NEAR32
    /* For large clipped faces use the depth at the mean projected
       vertex position. Reciprocal depth varies linearly on the screen. */
    if (st->sort_mode==JO_3D_SORT_CENTER && mark_uv &&
        (cross>8192 || cross< -8192) && zmin>65535 && zmin<SUBDIV_CLOSE_ZMIN) {
        unsigned count=piece_is_quad ? 4u : 3u;
        unsigned sum=0;
        for (unsigned j=0;j<count;++j)
            sum+=(unsigned)fast_recip_proj(1<<23,qv[j].zc & ~PROJ_CODE_MASK);
        unsigned mean=(unsigned)fast_recip_proj((int32_t)(count<<23),(int32_t)sum);
        if (mean<(unsigned)zmin) mean=(unsigned)zmin;
        if (mean>(unsigned)zmax) mean=(unsigned)zmax;
        keys[out_idx]=compute_sort_key4(st->sort_mode,mean,mean,mean,mean,
                                         zmin,zmax,true,depth_bias);
    } else
#endif
    keys[out_idx] = compute_sort_key4(st->sort_mode, qv[0].zc, qv[1].zc, qv[2].zc, qv[3].zc,
                                      zmin, zmax, piece_is_quad, depth_bias);
    jo_vdp1_command *cmd = &commands[out_idx];
    write_slow_quad_cmd(cmd, st, color, xy);
    if (mark_uv) {
        const bool marked = is_quad_source
            ? hc_saturn_patch_clip_mark_quad(cmd, corners)
            : hc_saturn_patch_clip_mark_bc(cmd, corners);
#ifdef HC_NEAR32
        /* Keep reciprocal depths in the same order as the submitted corners,
           including the two swaps for a back-facing double-sided primitive. */
        if (marked && is_quad_source && (cross>16384 || cross< -16384) &&
            zmin>4095 && zmax-zmin>(zmin>>3)) {
            const unsigned flip = cross<0;
            hc_saturn_patch_clip_depth(zmin,qv[flip].zc,qv[1^flip].zc,
                                        qv[2^flip].zc,qv[3^flip].zc);
        }
#endif
        if (!marked && !is_quad_source && piece_is_quad) {
            /* Split unresampled clipped quad into 2 triangles (0,1,2) + (0,2,3)
               rather than collapsing xd=xc and dropping half the polygon. */
            cmd->xd = (int16_t)(xy[2] >> 16);
            cmd->yd = (int16_t)xy[2];
            const int16_t ax = (int16_t)(xy[0] >> 16), ay = (int16_t)xy[0];
            const int16_t cx = (int16_t)(xy[2] >> 16), cy = (int16_t)xy[2];
            const int16_t dx = (int16_t)(xy[3] >> 16), dy = (int16_t)xy[3];
            const int32_t tri2_cross = (int32_t)(cx - ax) * (int32_t)(dy - ay) -
                                       (int32_t)(dx - ax) * (int32_t)(cy - ay);
            if (tri2_cross > 1) {
                if (out_idx + 1u >= reserved)
                    return false;
                const uint32_t tri2_xy[4] = {xy[0], xy[2], xy[3], xy[3]};
                keys[out_idx + 1u] = keys[out_idx];
                write_slow_quad_cmd(&commands[out_idx + 1u], st, color, tri2_xy);
                *used = out_idx + 2u;
                return true;
            }
        }
    }
    *used = out_idx + 1u;
    return true;
}

/* Emit a clipped 3- or 4-vertex piece bisected along its deepest Z axis, with an
   extra near-weighted split when the nearer half still spans >3x depth so close
   near-plane walls do not swim under VDP1 affine projection. */
static HC_SETUP_OS bool emit_clipped_piece(const ProjTransform *pt, bool is_quad_source,
                                           const HcSaturnClipVertex in_v[4], bool piece_is_quad,
                                           const FastStyle *st, uint16_t color, int32_t depth_bias,
                                           jo_vdp1_command *commands, unsigned short *keys,
                                           unsigned int reserved, unsigned int *used)
{
    HcSaturnClipVertex pieces[3][4];
    unsigned piece_count = 2u;
    bisect_clip_piece(in_v, piece_is_quad, pieces[0], pieces[1]);

    const unsigned nc = piece_is_quad ? 4u : 3u;
    int32_t hmin[2] = {INT32_MAX, INT32_MAX}, hmax[2] = {INT32_MIN, INT32_MIN};
    for (unsigned p = 0u; p < 2u; ++p) {
        for (unsigned k = 0u; k < nc; ++k) {
            const int32_t z = pieces[p][k].point.z;
            if (z < hmin[p]) hmin[p] = z;
            if (z > hmax[p]) hmax[p] = z;
        }
    }
    const unsigned near_p = (hmin[1] < hmin[0]) ? 1u : 0u;
    const int32_t nzmin = hmin[near_p] > pt->near_z ? hmin[near_p] : pt->near_z;
    if ((hmax[near_p] - nzmin) > CLIP_SUBDIV_MIN_ZSPAN &&
        nzmin <= (INT32_MAX / 4) && hmax[near_p] > (nzmin << 2) &&
        reserved > *used + 3u && hc_saturn_patch_clip_has_slots(16u)) {
        HcSaturnClipVertex copy[4];
        memcpy(copy, pieces[near_p], sizeof(copy));
        bisect_clip_piece(copy, piece_is_quad, pieces[near_p], pieces[2]);
        piece_count = 3u;
    }

    for (unsigned p = 0u; p < piece_count; ++p) {
        ProjectedVertex qv[4];
        for (unsigned k = 0u; k < nc; ++k)
            project_subdiv_point(pt, &pieces[p][k].point, &qv[k]);
        if (!piece_is_quad) qv[3] = qv[2];
        const HcSaturnPatchCoordinate corners[4] = {
            pieces[p][0].texture, pieces[p][1].texture, pieces[p][2].texture,
            piece_is_quad ? pieces[p][3].texture : pieces[p][2].texture
        };
        if (!emit_projected_strip(qv, piece_is_quad, is_quad_source, corners, true,
                                  st, color, depth_bias, commands, keys, reserved, used))
            return false;
    }
    return true;
}

static inline HcSaturnPatchCoordinate mid_patch_coord(HcSaturnPatchCoordinate a, HcSaturnPatchCoordinate b)
{
    return (HcSaturnPatchCoordinate){
        (uint16_t)(((uint32_t)a.b + (uint32_t)b.b) >> 1),
        (uint16_t)(((uint32_t)a.c + (uint32_t)b.c) >> 1)
    };
}

/* Bisect a close, foreshortened quad or triangle into 2 depth-aligned strips
   with exact sub-patch UV/barycentric resampling so foreground walls and floors
   neither sort-invert nor double/rotate textures. */
static HC_SETUP_OS bool emit_subdivided_world_quad(
    const ViewTransform *vt, const jo_pos3D_fixed *points, const ProjectedVertex *verts,
    uint32_t i0, uint32_t i1, uint32_t i2, uint32_t i3,
    const FastStyle *st, uint16_t color, int32_t depth_bias,
    jo_vdp1_command *commands, unsigned short *keys,
    unsigned int reserved, unsigned int *used)
{
    const ProjTransform *pt = &vt->proj;
    const bool is_quad = (i3 != i2);
    const unsigned int rem = (reserved > *used) ? (reserved - *used) : 0u;
    unsigned n = 1u;
    bool swap_uv = false;
    bool mark_uv = false;
    ProjectedVertex rail_a[3], rail_b[3];
    HcSaturnPatchCoordinate uv_a[3], uv_b[3];

    if (rem > 320u && *used + 2u < reserved && hc_saturn_patch_clip_has_slots(24u)) {
        const unsigned nc = is_quad ? 4u : 3u;
        const uint32_t idx4[4] = {i0, i1, i2, i3};
        HcSaturnClipPoint cam[4];
        int32_t zmin = INT32_MAX, zmax = INT32_MIN;
        for (unsigned k = 0u; k < nc; ++k) {
            const jo_fixed *v = &points[idx4[k]].x;
            cam[k].x = jo_fixed_dot(v, pt->cols[0]) + pt->tx;
            cam[k].y = jo_fixed_dot(v, pt->cols[1]) + pt->ty;
            cam[k].z = jo_fixed_dot(v, pt->cols[2]) + pt->tz;
            if (cam[k].z < zmin) zmin = cam[k].z;
            if (cam[k].z > zmax) zmax = cam[k].z;
        }
        const int32_t zspan = zmax - zmin;
        if (zmin < SUBDIV_CLOSE_ZMIN && zspan > zmin && zspan > SUBDIV_CLOSE_ZSPAN) {
            static const HcSaturnPatchCoordinate base_uv[4] = {
                {0, 0},
                {HC_SATURN_PATCH_COORDINATE_ONE, 0},
                {HC_SATURN_PATCH_COORDINATE_ONE, HC_SATURN_PATCH_COORDINATE_ONE},
                {0, HC_SATURN_PATCH_COORDINATE_ONE}
            };
            unsigned ca0, ca1, cb0, cb1;
            n = 2u;
            mark_uv = true;
            if (is_quad) {
                const uint32_t dz_u = (abs_diff_u32(cam[1].z, cam[0].z) >> 1) +
                                      (abs_diff_u32(cam[2].z, cam[3].z) >> 1);
                const uint32_t dz_v = (abs_diff_u32(cam[2].z, cam[1].z) >> 1) +
                                      (abs_diff_u32(cam[3].z, cam[0].z) >> 1);
                if (dz_u >= dz_v) {
                    ca0 = 0u; ca1 = 1u; cb0 = 3u; cb1 = 2u;
                } else {
                    ca0 = 1u; ca1 = 2u; cb0 = 0u; cb1 = 3u;
                    swap_uv = true;
                }
            } else {
                const uint32_t d01 = abs_diff_u32(cam[0].z, cam[1].z) >> 1;
                const uint32_t d12 = abs_diff_u32(cam[1].z, cam[2].z) >> 1;
                const uint32_t d20 = abs_diff_u32(cam[2].z, cam[0].z) >> 1;
                const uint32_t s0 = d01 + d20, s1 = d01 + d12, s2 = d12 + d20;
                unsigned apex = 0u;
                if (s1 > s0 && s1 >= s2) apex = 1u;
                else if (s2 > s0 && s2 > s1) apex = 2u;
                ca0 = apex;
                ca1 = (apex + 1u == 3u) ? 0u : apex + 1u;
                cb0 = apex;
                cb1 = (apex == 0u) ? 2u : apex - 1u;
            }
            rail_a[0] = verts[idx4[ca0]]; rail_a[2] = verts[idx4[ca1]];
            rail_b[0] = verts[idx4[cb0]]; rail_b[2] = verts[idx4[cb1]];
            const HcSaturnClipPoint ma = mid_clip_point(cam[ca0], cam[ca1]);
            const HcSaturnClipPoint mb = mid_clip_point(cam[cb0], cam[cb1]);
            project_subdiv_point(pt, &ma, &rail_a[1]);
            project_subdiv_point(pt, &mb, &rail_b[1]);
            const unsigned umap_a0 = (!is_quad && ca0 == 2u) ? 3u : ca0;
            const unsigned umap_a1 = (!is_quad && ca1 == 2u) ? 3u : ca1;
            const unsigned umap_b0 = (!is_quad && cb0 == 2u) ? 3u : cb0;
            const unsigned umap_b1 = (!is_quad && cb1 == 2u) ? 3u : cb1;
            uv_a[0] = base_uv[umap_a0]; uv_a[2] = base_uv[umap_a1];
            uv_a[1] = mid_patch_coord(uv_a[0], uv_a[2]);
            uv_b[0] = base_uv[umap_b0]; uv_b[2] = base_uv[umap_b1];
            uv_b[1] = mid_patch_coord(uv_b[0], uv_b[2]);
        }
    }

    for (unsigned k = 0u; k < n; ++k) {
        ProjectedVertex qv[4];
        HcSaturnPatchCoordinate corners[4] = {{0}};
        bool piece_quad;
        if (n == 1u) {
            qv[0] = verts[i0]; qv[1] = verts[i1]; qv[2] = verts[i2]; qv[3] = verts[i3];
            piece_quad = is_quad;
        } else if (!is_quad && k == 0u) {
            qv[0] = rail_a[0]; qv[1] = rail_a[1]; qv[2] = rail_b[1]; qv[3] = rail_b[1];
            corners[0] = uv_a[0]; corners[1] = uv_a[1]; corners[2] = uv_b[1]; corners[3] = uv_b[1];
            piece_quad = false;
        } else if (swap_uv) {
            qv[0] = rail_b[k]; qv[1] = rail_a[k]; qv[2] = rail_a[k + 1u]; qv[3] = rail_b[k + 1u];
            corners[0] = uv_b[k]; corners[1] = uv_a[k]; corners[2] = uv_a[k + 1u]; corners[3] = uv_b[k + 1u];
            piece_quad = true;
        } else {
            qv[0] = rail_a[k]; qv[1] = rail_a[k + 1u]; qv[2] = rail_b[k + 1u]; qv[3] = rail_b[k];
            corners[0] = uv_a[k]; corners[1] = uv_a[k + 1u]; corners[2] = uv_b[k + 1u]; corners[3] = uv_b[k];
            piece_quad = true;
        }
        if (!emit_projected_strip(qv, piece_quad, is_quad, corners, mark_uv,
                                  st, color, depth_bias, commands, keys, reserved, used))
            return false;
    }
    return true;
}

static HC_SETUP_OS __attribute__((noinline)) bool emit_clipped_world_quad(const ViewTransform *vt, const jo_pos3D_fixed *points,
                                        uint32_t i0, uint32_t i1, uint32_t i2, uint32_t i3, uint32_t any_code,
                                        const FastStyle *st, uint16_t color, int32_t zlimit, int32_t depth_bias,
                                        jo_vdp1_command *commands, unsigned short *keys,
                                        unsigned int reserved, unsigned int *used)
{
    const ProjTransform *pt = &vt->proj;
    const bool is_quad = (i3 != i2);
    const unsigned corner_count = is_quad ? 4u : 3u;
    const uint32_t idx4[4] = {i0, i1, i2, i3};
    HcSaturnClipPoint cam[4];
    for (unsigned k = 0u; k < corner_count; ++k) {
        const jo_fixed *v = &points[idx4[k]].x;
        cam[k].x = jo_fixed_dot(v, pt->cols[0]) + pt->tx;
        cam[k].y = jo_fixed_dot(v, pt->cols[1]) + pt->ty;
        cam[k].z = jo_fixed_dot(v, pt->cols[2]) + pt->tz;
    }
    HcSaturnClipVertex buf_a[12], buf_b[12];
    unsigned n;
    if (any_code & PROJ_CODE_NEAR) {
        n = is_quad
            ? hc_saturn_clip_quad(cam, pt->near_z, buf_a)
            : hc_saturn_clip_triangle(cam, pt->near_z, buf_a);
        if (n < 3u) return true;
    } else if (is_quad) {
        buf_a[0] = (HcSaturnClipVertex){cam[0], {0, 0}};
        buf_a[1] = (HcSaturnClipVertex){cam[1], {HC_SATURN_PATCH_COORDINATE_ONE, 0}};
        buf_a[2] = (HcSaturnClipVertex){cam[2], {HC_SATURN_PATCH_COORDINATE_ONE, HC_SATURN_PATCH_COORDINATE_ONE}};
        buf_a[3] = (HcSaturnClipVertex){cam[3], {0, HC_SATURN_PATCH_COORDINATE_ONE}};
        n = 4u;
    } else {
        buf_a[0] = (HcSaturnClipVertex){cam[0], {0, 0}};
        buf_a[1] = (HcSaturnClipVertex){cam[1], {HC_SATURN_PATCH_COORDINATE_ONE, 0}};
        buf_a[2] = (HcSaturnClipVertex){cam[2], {0, HC_SATURN_PATCH_COORDINATE_ONE}};
        n = 3u;
    }
    HcSaturnClipVertex *cur = buf_a;
    HcSaturnClipVertex *alt = buf_b;
    for (unsigned plane = 0u; plane < 4u; ++plane) {
        int did_clip = 0;
        n = clip_guard_plane(cur, n, pt, plane, alt, &did_clip);
        if (n < 3u) return true;
        if (did_clip) {
            HcSaturnClipVertex *tmp = cur;
            cur = alt;
            alt = tmp;
        }
    }

    ProjectedVertex pv[12];
    uint32_t all_out = PROJ_CODE_SCREEN;
    int32_t zmin = INT32_MAX;
    for (unsigned k = 0u; k < n; ++k) {
        project_subdiv_point(pt, &cur[k].point, &pv[k]);
        const int32_t zv = (int32_t)((uint32_t)pv[k].zc & ~PROJ_CODE_MASK);
        if (zv < zmin) zmin = zv;
        all_out &= (uint32_t)pv[k].zc;
    }
    if (all_out || zmin > zlimit) return true;

    int32_t area2 = 0;
    const int16_t x0 = (int16_t)(pv[0].xy >> 16), y0 = (int16_t)pv[0].xy;
    for (unsigned k = 1u; k + 1u < n; ++k) {
        const int16_t xk = (int16_t)(pv[k].xy >> 16), yk = (int16_t)pv[k].xy;
        const int16_t xn = (int16_t)(pv[k + 1u].xy >> 16), yn = (int16_t)pv[k + 1u].xy;
        area2 += (int32_t)(xk - x0) * (int32_t)(yn - y0) -
                 (int32_t)(xn - x0) * (int32_t)(yk - y0);
    }
    if (area2 >= -1 && area2 <= 1) return true;
    if (area2 < 0) {
        if (st->plane == JO_3D_SINGLE_PLANE) return true;
        for (unsigned lo = 0u, hi = n - 1u; lo < hi; ++lo, --hi) {
            const ProjectedVertex tp = pv[lo]; pv[lo] = pv[hi]; pv[hi] = tp;
            const HcSaturnClipVertex tv = cur[lo]; cur[lo] = cur[hi]; cur[hi] = tv;
        }
    }

    for (unsigned first = 1u; first + 1u < n; ) {
        const unsigned a = 0u, b = first, c = first + 1u;
        unsigned d = (first + 2u < n) ? (first + 2u) : c;
        unsigned step = (d != c) ? 2u : 1u;
        /* When clip patch slots are exhausted on triangles, emit clean triangles
           (d == c) instead of unresampled 4-vertex quads that stretch triangle UVs. */
        if (!is_quad && d != c && !hc_saturn_patch_clip_has_slot()) {
            d = c;
            step = 1u;
        }
        const ProjectedVertex qv[4] = {pv[a], pv[b], pv[c], pv[d]};
        int32_t qzmin = qv[0].zc, qzmax = qv[0].zc;
        for (unsigned k = 1u; k < 4u; ++k) {
            if (qv[k].zc < qzmin) qzmin = qv[k].zc;
            else if (qv[k].zc > qzmax) qzmax = qv[k].zc;
        }
        const int32_t qzspan = qzmax - qzmin;
        if (qzspan > CLIP_SUBDIV_MIN_ZSPAN && (uint32_t)qzspan > ((uint32_t)qzmin >> 1) &&
            reserved > *used && (reserved - *used) > 256u &&
            hc_saturn_patch_clip_has_slots(2u)) {
            const HcSaturnClipVertex piece_v[4] = {cur[a], cur[b], cur[c], cur[d]};
            if (!emit_clipped_piece(pt, is_quad, piece_v, d != c, st, color, depth_bias,
                                    commands, keys, reserved, used))
                return false;
            first += step;
            continue;
        }
        const HcSaturnPatchCoordinate corners[4] = {
            cur[a].texture, cur[b].texture, cur[c].texture, cur[d].texture
        };
        if (!emit_projected_strip(qv, d != c, is_quad, corners, true,
                                  st, color, depth_bias, commands, keys, reserved, used))
            return false;
        first += step;
    }
    return true;
}
#endif

static HC_COLD_OS bool emit_slow_quad(const jo_pos3D_fixed *points, uint32_t i0, uint32_t i1, uint32_t i2, uint32_t i3,
                               const jo_3d_polygon_attribute *attr)
{
    const bool is_quad = (i3 != i2);
    jo_pos3D_fixed verts[4];
    jo_3d_polygon poly = {{0, 0, 0}, {0, 1, 2, is_quad ? 3 : 2}};
    jo_3d_polygon_attribute copy = *attr;
    jo_3d_mesh single;
    verts[0] = points[i0];
    verts[1] = points[i1];
    verts[2] = points[i2];
    if (is_quad) verts[3] = points[i3];
    single.data.points = verts;
    single.data.point_count = is_quad ? 4u : 3u;
    single.data.polygons = &poly;
    single.data.polygon_count = 1u;
    single.data.attributes = &copy;
    return jo_3d_mesh_draw_ranges(&single, single.data.point_count, NULL, 0);
}

static HC_COLD_OS bool draw_map_mesh_fallback(const HcSaturnPreparedMapPage *compact_page, const jo_3d_mesh *source_mesh,
                                   const jo_3d_mesh *scratch, const jo_3d_polygon_range *ranges, uint32_t range_count)
{
    jo_3d_mesh mesh = *source_mesh;
    if (compact_page && compact_page->quads) {
        mesh.data.polygons = scratch->data.polygons;
        if (compact_page->styles) mesh.data.attributes = scratch->data.attributes;
        for (uint32_t r = 0; r < range_count; ++r)
            expand_faces(compact_page, &mesh, ranges[r].first, ranges[r].first + ranges[r].count);
    }
    return jo_3d_mesh_draw_ranges(&mesh, mesh.data.point_count, ranges, (int)range_count);
}

static HC_SETUP_OS __attribute__((noinline)) bool emit_unpacked_ranges(
    const ViewTransform *vt, const jo_pos3D_fixed *points, uint32_t point_count,
    const ProjectedVertex *read_proj, const CompactQuad *quads, const jo_3d_polygon *polygons,
    const jo_3d_polygon_attribute *attributes, const jo_3d_polygon_range *ranges, uint32_t range_count,
    jo_vdp1_command **commands_io, unsigned short **keys_io,
    unsigned int *reserved_io, unsigned int *used_io, uint32_t *emitted_fast_io)
{
    const int32_t zlimit = vt->zlimit, depth_bias = vt->depth_bias;
    jo_vdp1_command *commands = *commands_io;
    unsigned short *keys = *keys_io;
    unsigned int reserved = *reserved_io, used = *used_io;
    uint32_t emitted_fast = *emitted_fast_io;
    FastStyle cached_style = {0};
    jo_3d_polygon_attribute cached_attr = {0};
    int have_cached = 0;

    for (uint32_t r = 0; r < range_count; ++r) {
        const uint32_t first = ranges[r].first;
        const uint32_t end = first + ranges[r].count;
        for (uint32_t face = first; face < end; ++face) {
            uint32_t i0, i1, i2, i3;
            if (quads) {
                const CompactQuad *q = &quads[face];
                i0 = q->a; i1 = q->b; i2 = q->c; i3 = q->d;
            } else {
                const unsigned short *v = polygons[face].vertices;
                i0 = v[0]; i1 = v[1]; i2 = v[2]; i3 = v[3];
            }
            if (i0 >= point_count || i1 >= point_count || i2 >= point_count || i3 >= point_count) {
                *used_io = used;
                return false;
            }
            const jo_3d_polygon_attribute *attr = &attributes[face];
            if (!have_cached || !same_style_fields(&cached_attr, attr)) {
                cached_attr = *attr;
                prepare_fast_style(attr, vt->clip_mode, &cached_style);
                have_cached = 1;
            }
            const FastStyle *st = &cached_style;
            const uint16_t color = attr->color;
            uint32_t needs_slow_any = 0u;
            if (!emit_fast_quad(read_proj, i0, i1, i2, i3, st, color, zlimit, depth_bias,
                                commands, keys, reserved, &used, &needs_slow_any)) {
                *used_io = used;
                return false;
            }
            if (needs_slow_any != 0u) {
#ifdef HC_RENDER_WORLD_CLIP
                if (st->fast_ok) {
                    const bool ok = (needs_slow_any & PROJ_CODE_SUBDIV)
                        ? emit_subdivided_world_quad(vt, points, read_proj, i0, i1, i2, i3,
                                                     st, color, depth_bias,
                                                     commands, keys, reserved, &used)
                        : emit_clipped_world_quad(vt, points, i0, i1, i2, i3, needs_slow_any,
                                                  st, color, zlimit, depth_bias,
                                                  commands, keys, reserved, &used);
                    if (!ok) {
                        *used_io = used;
                        return false;
                    }
                    continue;
                }
#endif
                jo_3d_polygon_attribute slow_attr = attributes[face];
                emitted_fast += used;
                hc_saturn_scene_commit(used);
                if (!emit_slow_quad(points, i0, i1, i2, i3, &slow_attr)) {
                    *used_io = 0u;
                    return false;
                }
                commands = hc_saturn_scene_reserve(0xffffu, &keys, &reserved);
                used = 0u;
            }
        }
    }
    *commands_io = commands;
    *keys_io = keys;
    *reserved_io = reserved;
    *used_io = used;
    *emitted_fast_io = emitted_fast;
    return true;
}

/* Unified Master compact-quad emitter: keeps emit_fast_quad_inline() fully inlined
   in ONE O2 hot loop (zero 14-arg call overhead per face, zero duplicate loop bloat). */
static HC_HOT_O2 __attribute__((noinline)) bool emit_compact_quads_master(
    const ViewTransform *vt, const jo_pos3D_fixed *points, const ProjectedVertex *read_proj,
    const CompactQuad *quads, const FastStyle *fast_styles, const jo_3d_polygon_attribute *styles,
    const jo_3d_polygon_range *ranges, uint32_t start_r, uint32_t start_off,
    uint32_t end_r, uint32_t end_off,
    jo_vdp1_command **commands_io, unsigned short **keys_io,
    unsigned int *reserved_io, unsigned int *used_io, uint32_t *emitted_fast_io)
{
    jo_vdp1_command *commands = *commands_io;
    unsigned short *keys = *keys_io;
    unsigned int reserved = *reserved_io;
    unsigned int used = *used_io;
    uint32_t emitted_fast = *emitted_fast_io;
    const int32_t zlimit = vt->zlimit, depth_bias = vt->depth_bias;
    const uint32_t last_r = end_off ? (end_r + 1u) : end_r;
    uint32_t face_off = start_off;

    for (uint32_t r = start_r; r < last_r; ++r) {
        const uint32_t base_f = ranges[r].first;
        const uint32_t first = base_f + face_off;
        const uint32_t end = base_f + ((end_off && r == end_r) ? end_off : (uint32_t)ranges[r].count);
        face_off = 0u;
        const CompactQuad *q = &quads[first];
        for (uint32_t face = first; face < end; ++face, ++q) {
            const unsigned style_idx = (q->meta >> COMPACT_STYLE_SHIFT) & COMPACT_STYLE_MASK;
            const FastStyle *st = &fast_styles[style_idx];
            const uint16_t color = q->color;
            uint32_t needs_slow_any = 0u;
            if (!emit_fast_quad_inline(read_proj, q->a, q->b, q->c, q->d, st, color, zlimit, depth_bias,
                                       commands, keys, reserved, &used, &needs_slow_any)) {
                *commands_io = commands;
                *keys_io = keys;
                *reserved_io = reserved;
                *used_io = used;
                *emitted_fast_io = emitted_fast;
                return false;
            }
            if (__builtin_expect(needs_slow_any != 0u, 0)) {
#ifdef HC_RENDER_WORLD_CLIP
                if (st->fast_ok) {
                    const bool ok = (needs_slow_any & PROJ_CODE_SUBDIV)
                        ? emit_subdivided_world_quad(vt, points, read_proj, q->a, q->b, q->c, q->d,
                                                     st, color, depth_bias,
                                                     commands, keys, reserved, &used)
                        : emit_clipped_world_quad(vt, points, q->a, q->b, q->c, q->d, needs_slow_any,
                                                  st, color, zlimit, depth_bias,
                                                  commands, keys, reserved, &used);
                    if (!ok) {
                        *commands_io = commands;
                        *keys_io = keys;
                        *reserved_io = reserved;
                        *used_io = used;
                        *emitted_fast_io = emitted_fast;
                        return false;
                    }
                    continue;
                }
#endif
                if (!styles) {
                    *commands_io = commands;
                    *keys_io = keys;
                    *reserved_io = reserved;
                    *used_io = used;
                    *emitted_fast_io = emitted_fast;
                    return false;
                }
                jo_3d_polygon_attribute slow_attr = styles[style_idx];
                slow_attr.color = color;
                emitted_fast += used;
                hc_saturn_scene_commit(used);
                if (!emit_slow_quad(points, q->a, q->b, q->c, q->d, &slow_attr)) {
                    *used_io = 0u;
                    *emitted_fast_io = emitted_fast;
                    return false;
                }
                commands = hc_saturn_scene_reserve(0xffffu, &keys, &reserved);
                used = 0u;
            }
        }
    }
    *commands_io = commands;
    *keys_io = keys;
    *reserved_io = reserved;
    *used_io = used;
    *emitted_fast_io = emitted_fast;
    return true;
}

static HC_SETUP_OS bool draw_map_mesh(const ViewTransform *vt, const jo_pos3D_fixed *points, uint32_t point_count,
                          const CompactQuad *quads, const jo_3d_polygon_attribute *styles,
                          uint8_t style_count, const jo_3d_polygon *polygons,
                          const jo_3d_polygon_attribute *attributes, uint32_t total_polygons,
                          const jo_3d_polygon_range *ranges, uint32_t range_count, uint32_t admitted_count,
                          uint32_t hint_lo, uint32_t hint_hi,
                          ProjectedVertex *projected, size_t projected_capacity,
                          const HcSaturnPreparedMapPage *compact_page, const jo_3d_mesh *source_mesh,
                          const jo_3d_mesh *scratch)
{
    if (!admitted_count || !range_count)
        return true;
    if (!point_count || point_count > projected_capacity)
        return draw_map_mesh_fallback(compact_page, source_mesh, scratch, ranges, range_count);

    FastStyle fast_styles[MAX_COMPACT_STYLES];
    const bool compact_styled = (quads != NULL && styles != NULL);
    bool all_fast_styles = compact_styled;
    if (compact_styled) {
        if (!style_count || style_count > MAX_COMPACT_STYLES)
            return draw_map_mesh_fallback(compact_page, source_mesh, scratch, ranges, range_count);
        for (unsigned s = 0; s < style_count; ++s) {
            prepare_fast_style(&styles[s], vt->clip_mode, &fast_styles[s]);
            if (fast_styles[s].sort_previous)
                return draw_map_mesh_fallback(compact_page, source_mesh, scratch, ranges, range_count);
            if (!fast_styles[s].fast_ok)
                all_fast_styles = false;
        }
    }

    uint32_t lo = 0u, hi = point_count - 1u;
    uint32_t transformed_verts = point_count;
    bool use_mask = false;
    uint32_t used_bits[64];
    if (8u * admitted_count <= total_polygons * 7u) {
        const uint8_t *const vbase = quads ? (const uint8_t *)&quads[0].a : (const uint8_t *)&polygons[0].vertices[0];
        const size_t vstride = quads ? sizeof(*quads) : sizeof(*polygons);
        if (hint_lo <= hint_hi && hint_hi < point_count) {
            lo = hint_lo;
            hi = hint_hi;
        } else {
            lo = point_count;
            hi = 0u;
            for (uint32_t r = 0; r < range_count; ++r) {
                const uint32_t first = ranges[r].first;
                const uint32_t end = first + ranges[r].count;
                for (uint32_t face = first; face < end; ++face) {
                    const uint16_t *v = (const uint16_t *)(vbase + (size_t)face * vstride);
                    for (unsigned k = 0u; k < 4u; ++k) {
                        const uint32_t idx = v[k];
                        if (idx < lo) lo = idx;
                        if (idx > hi) hi = idx;
                    }
                }
            }
            if (hi >= point_count)
                return false;
            if (lo > hi)
                return true;
        }
        const uint32_t span_verts = hi - lo + 1u;
        const bool mask_wins = point_count <= 2048u && admitted_count <= 128u &&
            ((span_verts < DUAL_CPU_MIN_VERTICES && span_verts > admitted_count + 24u) ||
             (span_verts >= DUAL_CPU_MIN_VERTICES && span_verts > admitted_count * 3u));
        if (mask_wins) {
            const uint32_t first_word = lo >> 5;
            const uint32_t end_word = (hi >> 5) + 1u;
            for (uint32_t w = first_word; w < end_word; ++w)
                used_bits[w] = 0u;
            for (uint32_t r = 0; r < range_count; ++r) {
                const uint32_t first = ranges[r].first;
                const uint32_t end = first + ranges[r].count;
                for (uint32_t face = first; face < end; ++face) {
                    const uint16_t *v = (const uint16_t *)(vbase + (size_t)face * vstride);
                    for (unsigned k = 0u; k < 4u; ++k) {
                        const uint32_t idx = v[k];
                        used_bits[idx >> 5] |= bit32_lut[idx & 31u];
                    }
                }
            }
            transformed_verts = transform_vertices_masked(&vt->proj, points, used_bits,
                                                          first_word, end_word, projected);
            use_mask = true;
        }
    }

    if (!use_mask) {
        transform_vertices(&vt->proj, points, lo, hi + 1u, projected);
        transformed_verts = hi + 1u - lo;
    }

    /* Master cache was already purged by jo_core_wait_for_slave() when dual CPU
       ran, so reading projected through cached Low WRAM hits L1 on shared verts. */
    const ProjectedVertex *const read_proj = projected;

    unsigned short *keys = NULL;
    unsigned int reserved = 0u, used = 0u;
    uint32_t emitted_fast = 0u;
    jo_vdp1_command *commands = hc_saturn_scene_reserve(0xffffu, &keys, &reserved);

    if (compact_styled) {
        uint32_t loop_r = 0u;
        uint32_t loop_face_off = 0u;
#if defined(JO_COMPILE_WITH_DUAL_CPU_SUPPORT) && defined(HC_RENDER_WORLD_CLIP)
        const int32_t zlimit = vt->zlimit, depth_bias = vt->depth_bias;
        const unsigned int slave_base = (reserved >> 1) & ~7u;
        /* Balance 37.5% Master (+ clips/subdiv) vs 62.5% Slave (fast quads only). */
        const uint32_t half_faces = (admitted_count * 3u) >> 3;
        if (all_fast_styles && admitted_count >= DUAL_CPU_MIN_EMIT_FACES &&
            __jo_core_is_slave_running() && reserved >= admitted_count &&
            slave_base >= (half_faces << 2) + 48u &&
            reserved - slave_base >= admitted_count - half_faces) {
            uint16_t slave_clips[SLAVE_MAX_CLIPS];
            uint32_t mid_offset = half_faces;
            uint32_t mid_r = 0u;
            while (mid_r < range_count && mid_offset >= ranges[mid_r].count) {
                mid_offset -= ranges[mid_r].count;
                ++mid_r;
            }
            volatile DualEmitJob *shared =
                (volatile DualEmitJob *)JO_CACHE_THROUGH(&dual_cpu_job.emit);
            shared->verts = read_proj;
            shared->quads = quads;
            shared->styles = fast_styles;
            shared->ranges = ranges;
            shared->commands = commands + slave_base;
            shared->keys = keys + slave_base;
            shared->clip_faces = slave_clips;
            shared->zlimit = zlimit;
            shared->depth_bias = depth_bias;
            shared->capacity = reserved - slave_base;
            shared->used = 0u;
            shared->range_start = (uint16_t)mid_r;
            shared->range_count = (uint16_t)range_count;
            shared->face_offset = (uint16_t)mid_offset;
            shared->clip_count = 0u;
            shared->overflow_range = 0u;
            shared->overflow_face = 0u;
            shared->overflow = 0u;
            jo_core_exec_on_slave(dual_emit_worker);

            unsigned int master_cap = slave_base;
            const bool master_ok = emit_compact_quads_master(
                vt, points, read_proj, quads, fast_styles, NULL,
                ranges, 0u, 0u, mid_r, mid_offset,
                &commands, &keys, &master_cap, &used, &emitted_fast);
            /* Synchronize slave and purge master cache so slave outputs are coherent. */
            jo_core_wait_for_slave();
            if (!master_ok) {
                hc_saturn_scene_commit(used);
                return false;
            }
            const uint32_t s_used = shared->used;
            const uint32_t s_clips = shared->clip_count;
            const uint8_t s_overflow = shared->overflow;
            const uint32_t s_ov_range = shared->overflow_range;
            const uint32_t s_ov_face = shared->overflow_face;
            if (s_used > 0u) {
                if (used != slave_base) {
                    /* used < slave_base always holds: forward 32-bit copy is overlap-safe and avoids -fno-builtin memmove. */
                    MapWord32 *dst_w = (MapWord32 *)(commands + used);
                    const MapWord32 *src_w = (const MapWord32 *)(commands + slave_base);
                    for (uint32_t k = 0u; k < s_used; ++k, dst_w += 8, src_w += 8) {
                        dst_w[0] = src_w[0]; dst_w[1] = src_w[1];
                        dst_w[2] = src_w[2]; dst_w[3] = src_w[3];
                        dst_w[4] = src_w[4]; dst_w[5] = src_w[5];
                        dst_w[6] = src_w[6]; dst_w[7] = src_w[7];
                    }
                    unsigned short *dst_k = keys + used;
                    const unsigned short *src_k = keys + slave_base;
                    for (uint32_t k = 0u; k < s_used; ++k)
                        dst_k[k] = src_k[k];
                }
                used += s_used;
            }
            for (uint32_t k = 0u; k < s_clips; ++k) {
                const CompactQuad *q = &quads[slave_clips[k]];
                const unsigned style_idx = (q->meta >> COMPACT_STYLE_SHIFT) & COMPACT_STYLE_MASK;
                const FastStyle *st = &fast_styles[style_idx];
                const uint16_t color = q->color;
                const uint32_t any_code = (uint32_t)(read_proj[q->a].zc | read_proj[q->b].zc |
                                                     read_proj[q->c].zc | read_proj[q->d].zc);
                const bool ok = (any_code & (PROJ_CODE_NEAR | PROJ_CODE_GUARD))
                    ? emit_clipped_world_quad(vt, points, q->a, q->b, q->c, q->d, any_code,
                                              st, color, zlimit, depth_bias,
                                              commands, keys, reserved, &used)
                    : emit_subdivided_world_quad(vt, points, read_proj, q->a, q->b, q->c, q->d,
                                                 st, color, depth_bias,
                                                 commands, keys, reserved, &used);
                if (!ok) {
                    hc_saturn_scene_commit(used);
                    return false;
                }
            }
            if (!s_overflow)
                goto done_emit;
            loop_r = s_ov_range;
            loop_face_off = s_ov_face - ranges[s_ov_range].first;
        }
#else
        (void)all_fast_styles;
#endif
        if (!emit_compact_quads_master(
                vt, points, read_proj, quads, fast_styles, styles,
                ranges, loop_r, loop_face_off, range_count, 0u,
                &commands, &keys, &reserved, &used, &emitted_fast)) {
            hc_saturn_scene_commit(used);
            return false;
        }
    } else {
        if (!emit_unpacked_ranges(vt, points, point_count, read_proj, quads, polygons, attributes,
                                  ranges, range_count, &commands, &keys, &reserved,
                                  &used, &emitted_fast)) {
            hc_saturn_scene_commit(used);
            return false;
        }
    }

#if defined(JO_COMPILE_WITH_DUAL_CPU_SUPPORT) && defined(HC_RENDER_WORLD_CLIP)
done_emit:
#endif
    emitted_fast += used;
    hc_saturn_scene_commit(used);
    __jo_3d_vertice_count += (unsigned short)transformed_verts;
    __jo_3d_polygon_count += (unsigned short)admitted_count;
    __jo_3d_displayed_polygon_count += (unsigned short)emitted_fast;
    return true;
}

static HC_SETUP_OS void sort_page_indices_by_offset(const HcSaturnPreparedMapPage *pages,
                                                    uint16_t *items, uint32_t count)
{
    for (uint32_t i = 1u; i < count; ++i) {
        const uint16_t key = items[i];
        const uint32_t key_off = pages[key].entry.offset;
        uint32_t j = i;
        while (j > 0u && pages[items[j - 1u]].entry.offset > key_off) {
            items[j] = items[j - 1u];
            --j;
        }
        items[j] = key;
    }
}

static inline __attribute__((always_inline)) void append_range(jo_3d_polygon_range *ranges, uint32_t *count,
                                uint32_t *admitted_count, uint32_t first, uint32_t len)
{
    const uint32_t n = *count;
    if (n && ranges[n - 1u].first + ranges[n - 1u].count == first)
        ranges[n - 1u].count += (unsigned short)len;
    else
        ranges[(*count)++] = (jo_3d_polygon_range){(unsigned short)first, (unsigned short)len};
    *admitted_count += len;
}

static HC_HOT_O2 __attribute__((noinline)) HcStatus stage_resident_page(const ViewTransform *vt, const ViewFrustum *fr,
                                    const HcSaturnPreparedMapPage *page, uint32_t page_index,
                                    const uint8_t *mask, bool clip, jo_3d_polygon_range *ranges,
                                    const jo_3d_mesh *scratch, size_t resident_proj_cap,
                                    HcSaturnMapRenderStats *stats)
{
    uint32_t count = 0u, admitted_count = 0u;
    const int cull = page->span_bounds && clip;
    const uint16_t (*const vrange)[2] = cull ? page->span_vrange : NULL;
    uint32_t v_lo = UINT32_MAX, v_hi = 0u;
    const uint32_t poly_count = page->mesh.data.polygon_count;
    const uint32_t base = page->entry.first;
    const uint32_t step = cull ? SPAN_SURFACES : poly_count;
    if (!page->has_surface_deltas) {
        for (uint32_t span = 0u, start = 0u; start < poly_count; ++span) {
            const uint32_t end = start + step < poly_count ? start + step : poly_count;
            uint32_t first = skip_pvs_run(mask, base + start, base + end, 0) - base;
            start = end;
            if (first == end || (cull && frustum_box_outside(fr, page->span_bounds[span])))
                continue;
            if (vrange) {
                if (vrange[span][0] < v_lo) v_lo = vrange[span][0];
                if (vrange[span][1] > v_hi) v_hi = vrange[span][1];
            }
            do {
                const uint32_t next = skip_pvs_run(mask, base + first, base + end, 1) - base;
                append_range(ranges, &count, &admitted_count, first, next - first);
                first = skip_pvs_run(mask, base + next, base + end, 0) - base;
            } while (first < end);
        }
    } else {
        if (mask && skip_pvs_run(mask, base, base + page->entry.count, 1) == base + page->entry.count)
            mask = NULL;
        const CompactQuad *const quads = page->quads;
        const uint16_t *const deltas = page->surface_deltas;
        for (uint32_t span = 0u, start = 0u; start < poly_count; ++span) {
            const uint32_t end = start + step < poly_count ? start + step : poly_count;
            if (cull && frustum_box_outside(fr, page->span_bounds[span])) {
                start = end;
                continue;
            }
            const uint32_t prev_admitted = admitted_count;
            if (!mask) {
                append_range(ranges, &count, &admitted_count, start, end - start);
            } else if (quads) {
                uint32_t run_start = UINT32_MAX;
                const CompactQuad *q = &quads[start];
                for (uint32_t face = start; face < end; ++face, ++q) {
                    const uint32_t surface = base + (uint32_t)(q->meta & COMPACT_DELTA_MASK);
                    if (mask[surface >> 3] & bit8_lut[surface & 7u]) {
                        if (run_start == UINT32_MAX) run_start = face;
                    } else if (run_start != UINT32_MAX) {
                        append_range(ranges, &count, &admitted_count, run_start, face - run_start);
                        run_start = UINT32_MAX;
                    }
                }
                if (run_start != UINT32_MAX)
                    append_range(ranges, &count, &admitted_count, run_start, end - run_start);
            } else {
                uint32_t run_start = UINT32_MAX;
                for (uint32_t face = start; face < end; ++face) {
                    const uint32_t surface = base + (uint32_t)deltas[face];
                    if (mask[surface >> 3] & bit8_lut[surface & 7u]) {
                        if (run_start == UINT32_MAX) run_start = face;
                    } else if (run_start != UINT32_MAX) {
                        append_range(ranges, &count, &admitted_count, run_start, face - run_start);
                        run_start = UINT32_MAX;
                    }
                }
                if (run_start != UINT32_MAX)
                    append_range(ranges, &count, &admitted_count, run_start, end - run_start);
            }
            if (vrange && admitted_count > prev_admitted) {
                if (vrange[span][0] < v_lo) v_lo = vrange[span][0];
                if (vrange[span][1] > v_hi) v_hi = vrange[span][1];
            }
            start = end;
        }
    }
    if (!count) {
        ++stats->pages_rejected;
        return HC_OK;
    }
    const uint32_t mesh_start = hc_render_profile_time();
    if (!draw_map_mesh(vt, page->mesh.data.points, page->mesh.data.point_count,
                       page->quads, page->styles, page->style_count,
                       page->mesh.data.polygons, page->mesh.data.attributes,
                       page->mesh.data.polygon_count, ranges, count, admitted_count,
                       v_lo, v_hi,
                       (ProjectedVertex *)scratch->data.points, resident_proj_cap,
                       page, &page->mesh, scratch))
        return map_fault(HC_CAPACITY, MAP_FAULT_MESH_DRAW, page_index, page->entry.first, page->mesh.data.point_count);
    hc_render_profile_add(HC_PROFILE_MESH0 + __jo_vdp1_current_window, mesh_start);
    ++stats->pages_staged;
    stats->surfaces += admitted_count;
    return HC_OK;
}

static HC_SETUP_OS __attribute__((noinline)) HcStatus stage_spilled_page(const HcSaturnMapRenderRequest *r, const ViewTransform *vt,
                                   const ViewFrustum *fr, const HcSaturnPreparedMapPage *page,
                                   uint32_t page_index, const uint8_t *mask, uint8_t *scratch_mask,
                                   bool clip, HcBuffer buffer, const WorkspaceLayout *layout,
                                   const jo_3d_mesh *scratch, size_t resident_proj_cap,
                                   size_t spill_proj_cap, SpillPageCache *spill_cache,
                                   HcSaturnMapRenderStats *stats)
{
    const uint8_t *spill_mask = mask;
    if (clip && page->spill_bounds && layout->mask_bytes && mask != scratch_mask) {
        if (!mask) memset(scratch_mask, 0xff, layout->mask_bytes);
        else memcpy(scratch_mask, mask, layout->mask_bytes);
        reject_spill_spans(page, scratch_mask, fr);
        spill_mask = scratch_mask;
        if (!page_has_surfaces(spill_mask, &page->entry)) {
            ++stats->pages_rejected;
            return HC_OK;
        }
    }
    jo_3d_mesh mesh = *scratch;
    if (spill_cache) {
        uint8_t has_deltas = 0u;
        HcStatus status = decode_page(r, &page->entry, NULL, &buffer, layout, &mesh, &has_deltas);
        if (status == HC_OK && page->entry.kind == HC_MAP_GEOMETRY)
            status = compact_positions(&mesh, buffer);
        if (status != HC_OK)
            return map_fault(status, MAP_FAULT_PAGE_DECODE, page_index, page->entry.first, page->entry.count);
        ++stats->pages_read;
        if (!mesh.data.polygon_count)
            return HC_OK;

        SpillCacheSlot *slot = spill_cache_victim(spill_cache);
        HcSaturnMapRenderRequest cache_req = *r;
        cache_req.compact_topology = 1u;
        HcBuffer slot_arena = {slot->payload, spill_cache->slot_bytes, 0u};
        slot->page = (HcSaturnPreparedMapPage){.entry = page->entry, .has_surface_deltas = has_deltas};
        status = store_prepared_page(&slot->page, &mesh, &cache_req, buffer, &slot_arena);
        if (status == HC_CAPACITY && cache_req.prepare_span_bounds) {
            cache_req.prepare_span_bounds = 0u;
            slot_arena.used = 0u;
            slot->page = (HcSaturnPreparedMapPage){.entry = page->entry, .has_surface_deltas = has_deltas};
            status = store_prepared_page(&slot->page, &mesh, &cache_req, buffer, &slot_arena);
        }
        if (status == HC_OK) {
            slot->page_index = page_index;
            slot->lru_stamp = spill_cache_tick(spill_cache);
            const uint8_t *use_mask = slot->page.span_bounds ? mask : spill_mask;
            return stage_resident_page(vt, fr, &slot->page, page_index, use_mask, clip,
                                       (jo_3d_polygon_range *)buffer.data, scratch,
                                       resident_proj_cap, stats);
        }
        if (status != HC_CAPACITY)
            return map_fault(status, MAP_FAULT_PAGE_DECODE, page_index, page->entry.first, page->entry.count);
        /* Outlier page exceeds fixed slot capacity: emit directly from decoded scratch mesh. */
        slot->page_index = UINT32_MAX;
        uint32_t vis = 0u;
        for (uint32_t f = 0u; f < mesh.data.polygon_count; ++f) {
            const uint32_t delta = has_deltas ? (uint32_t)mesh.data.polygons[f].normal.x : f;
            if (!admitted(spill_mask, page->entry.first + delta))
                continue;
            if (vis != f) {
                mesh.data.polygons[vis] = mesh.data.polygons[f];
                mesh.data.attributes[vis] = mesh.data.attributes[f];
            }
            mesh.data.polygons[vis].normal.x = 0;
            ++vis;
        }
        mesh.data.polygon_count = vis;
        if (!vis) {
            ++stats->pages_rejected;
            return HC_OK;
        }
    } else {
        HcStatus status = decode_page(r, &page->entry, spill_mask, &buffer, layout, &mesh, NULL);
        if (status != HC_OK)
            return map_fault(status, MAP_FAULT_PAGE_DECODE, page_index, page->entry.first, page->entry.count);
        ++stats->pages_read;
        if (!mesh.data.polygon_count)
            return HC_OK;
    }
    const jo_3d_polygon_range all = {0, (unsigned short)mesh.data.polygon_count};
    if (!draw_map_mesh(vt, mesh.data.points, mesh.data.point_count,
                       NULL, NULL, 0, mesh.data.polygons, mesh.data.attributes,
                       mesh.data.polygon_count, &all, 1u, mesh.data.polygon_count,
                       UINT32_MAX, 0u,
                       (ProjectedVertex *)buffer.data, spill_proj_cap,
                       NULL, &mesh, scratch))
        return map_fault(HC_CAPACITY, MAP_FAULT_MESH_DRAW, page_index, page->entry.first, mesh.data.point_count);
    ++stats->pages_staged;
    stats->surfaces += all.count;
    return HC_OK;
}

static HC_SETUP_OS HcStatus flush_spill_misses(const HcSaturnMapRenderRequest *r, const ViewTransform *vt,
                                               const ViewFrustum *fr, const HcSaturnPreparedMap *prepared,
                                               uint16_t *misses, uint32_t count, const uint8_t *mask,
                                               uint8_t *scratch_mask, bool clip, HcBuffer buffer,
                                               const WorkspaceLayout *layout, const jo_3d_mesh *scratch,
                                               size_t resident_proj_cap, size_t spill_proj_cap,
                                               SpillPageCache *spill_cache, HcSaturnMapRenderStats *stats)
{
    sort_page_indices_by_offset(prepared->pages, misses, count);
    for (uint32_t k = 0u; k < count; ++k) {
        const uint32_t idx = misses[k];
        HcStatus status = stage_spilled_page(r, vt, fr, &prepared->pages[idx], idx,
                                             mask, scratch_mask, clip, buffer, layout, scratch,
                                             resident_proj_cap, spill_proj_cap, spill_cache, stats);
        if (status != HC_OK)
            return status;
    }
    return HC_OK;
}

static HC_SETUP_OS __attribute__((noinline)) HcStatus draw_prepared(const HcSaturnMapRenderRequest *r, const uint8_t *mask, uint8_t *scratch_mask,
                              const int32_t matrix[12], const ViewTransform *vt, HcBuffer buffer, const WorkspaceLayout *layout,
                              const jo_3d_mesh *scratch, HcSaturnMapRenderStats *stats)
{
    const HcSaturnPreparedMap *prepared = r->prepared;
    jo_3d_polygon_range *ranges = buffer.data;
    const unsigned cur_window = (unsigned)__jo_vdp1_current_window;
    const jo_vdp1_window *window = &__jo_vdp1_windows[cur_window];
    const int32_t edges[] = {window->center_x - window->left, window->right - window->center_x,
                             window->center_y - window->top, window->bottom - window->center_y};
    const int32_t projection = __jo_vdp1_projection_distance, near = __jo_vdp1_near_z;
    const bool clip = window->clip_mode == JO_VDP1_WINDOW_IN;

    ViewFrustum frustum;
    init_view_frustum(&frustum, &vt->proj, edges, clip);

    const size_t resident_proj_cap = (layout->vertex_capacity * sizeof(*scratch->data.points)) / sizeof(ProjectedVertex);
    const size_t spill_proj_cap = buffer.capacity / sizeof(ProjectedVertex);
    SpillPageCache *const spill_cache = (SpillPageCache *)prepared->spill_cache;
    /* The enclosing box bounds all page transforms. A conservative failure
       still allows the admitted pages to qualify individually. */
    const int map_in_domain = source_projection_domain(matrix, prepared->bounds, projection, near) == HC_OK;

    uint16_t spill_misses[MAX_SORTED_PAGES];
    uint32_t spill_miss_count = 0u;

    for (uint32_t i = 0; i < prepared->count; ++i) {
        const HcSaturnPreparedMapPage *page = &prepared->pages[i];
        if (!page_has_surfaces(mask, &page->entry)) {
            ++stats->pages_rejected;
            continue;
        }
        if (!map_in_domain) {
            HcStatus status = source_projection_domain(matrix, page->entry.bounds, projection, near);
            if (status != HC_OK)
                return map_fault(status, MAP_FAULT_PAGE_DOMAIN, i, page->entry.first, page->entry.count);
        }
        if (frustum_box_outside(&frustum, page->entry.bounds)) {
            ++stats->pages_rejected;
            continue;
        }
        if (page->mesh.data.points) {
            HcStatus status = stage_resident_page(vt, &frustum, page, i, mask, clip, ranges, scratch,
                                                  resident_proj_cap, stats);
            if (status != HC_OK)
                return status;
            continue;
        }
        SpillCacheSlot *hit = spill_cache_find(spill_cache, i);
        if (hit) {
            hit->lru_stamp = spill_cache_tick(spill_cache);
            HcStatus status = stage_resident_page(vt, &frustum, &hit->page, i, mask, clip, ranges, scratch,
                                                  resident_proj_cap, stats);
            if (status != HC_OK)
                return status;
            continue;
        }
        spill_misses[spill_miss_count++] = (uint16_t)i;
        if (spill_miss_count == MAX_SORTED_PAGES) {
            HcStatus status = flush_spill_misses(r, vt, &frustum, prepared, spill_misses, spill_miss_count,
                                                 mask, scratch_mask, clip, buffer, layout, scratch,
                                                 resident_proj_cap, spill_proj_cap, spill_cache, stats);
            if (status != HC_OK)
                return status;
            spill_miss_count = 0u;
        }
    }
    if (spill_miss_count > 0u) {
        HcStatus status = flush_spill_misses(r, vt, &frustum, prepared, spill_misses, spill_miss_count,
                                             mask, scratch_mask, clip, buffer, layout, scratch,
                                             resident_proj_cap, spill_proj_cap, spill_cache, stats);
        if (status != HC_OK)
            return status;
    }
    return HC_OK;
}

static HC_SETUP_OS HcStatus stage_view(const HcSaturnMapRenderRequest *r, HcSaturnMapRenderStats *out)
{
    HcSaturnMapRenderStats stats = {0};
    HcMapEntry entry;
    WorkspaceLayout layout;
    HcBuffer page;
    jo_3d_mesh mesh = {0};
    jo_fixed matrix[12];
    int32_t checked[12];
    uint8_t *mask;
    HcStatus status;
    if (!hc_saturn_scene_is_building())
        return HC_NOT_READY;
    if (!r || !out || !r->bank || !r->work.data ||
        (!r->prepared && (!r->read || !r->resolve || !r->materials)) ||
        ((uintptr_t)r->work.data & 3u) || r->bsp >= r->bank->bsps || (!r->collision != !r->visibility))
        return HC_INVALID_ARGUMENT;
    if (r->prepared && (r->prepared->bank != r->bank || r->prepared->bsp != r->bsp ||
                        !r->prepared->pages || !r->prepared->count ||
                        (r->prepared->streamed_pages && (!r->read || !r->resolve || !r->materials))))
        return HC_INVALID_ARGUMENT;
    if (r->visibility) {
        uint32_t vis_count;
        if (vis_entry_cache.valid && vis_entry_cache.bsp == r->bsp &&
            bank_cache_matches(&vis_entry_cache.bank, r->bank)) {
            vis_count = vis_entry_cache.vis_count;
        } else {
            status = hc_map_find(r->bank, HC_MAP_VISIBILITY, r->bsp, 0, &entry);
            if (status != HC_OK)
                return status;
            vis_count = entry.count;
            bank_cache_store(&vis_entry_cache.bank, r->bank);
            vis_entry_cache.bsp = r->bsp;
            vis_entry_cache.vis_count = vis_count;
            vis_entry_cache.valid = true;
        }
        if (r->visibility->bsp != r->bsp || r->visibility->surfaces != vis_count ||
            r->visibility->leaves != r->collision->leaf_count)
            return HC_INTEGRITY;
    }
    if (r->hidden_surface_count && (!r->visibility || r->hidden_surface_first > r->visibility->surfaces ||
        r->hidden_surface_count > r->visibility->surfaces - r->hidden_surface_first))
        return HC_INVALID_ARGUMENT;
    status = layout_for(r->bank, r->visibility, &layout);
    if (status != HC_OK)
        return map_fault(status, MAP_FAULT_LAYOUT, 0, r->bank->geometry_page_bytes, 0);
    if (r->work.capacity < layout.bytes)
        return map_fault(HC_CAPACITY, MAP_FAULT_LAYOUT, 0, r->work.capacity, layout.bytes);
    make_workspace(&layout, r->work.data, &page, &mesh, &mask);
    jo_3d_get_matrix(matrix);
    for (unsigned int i = 0; i < 12; ++i)
        checked[i] = matrix[i];
    ViewTransform vt;
    init_view_transform(&vt, checked, &__jo_vdp1_windows[__jo_vdp1_current_window]);
    uint8_t *scratch_mask = mask;
    if (r->hidden_surface_count && r->mask_cache && r->mask_cache->storage.data == scratch_mask)
        return HC_INVALID_ARGUMENT;
    status = make_mask(r, checked, &vt.proj, &mask, layout.mask_bytes, (uint8_t *)page.data, page.capacity, &stats);
    if (status != HC_OK)
        return map_fault(status, MAP_FAULT_VISIBILITY, 0, stats.cluster, layout.mask_bytes);
    if (!stats.pvs_applied)
        mask = NULL;
    if (r->hidden_surface_count) {
        if (!mask) memset(scratch_mask, 0xff, layout.mask_bytes);
        else if (mask != scratch_mask) memcpy(scratch_mask, mask, layout.mask_bytes);
        const uint32_t end = r->hidden_surface_first + r->hidden_surface_count;
        for (uint32_t i = r->hidden_surface_first; i < end; ++i)
            scratch_mask[i >> 3] &= (uint8_t)~bit8_lut[i & 7u];
        mask = scratch_mask;
    }
    if (r->prepared) {
        status = draw_prepared(r, mask, scratch_mask, checked, &vt, page, &layout, &mesh, &stats);
        if (status == HC_OK)
            *out = stats;
        return status;
    }
    HcMapSection geometry_kind;
    status = render_geometry_kind(r, &geometry_kind);
    if (status != HC_OK) return status;
    const size_t stream_proj_cap = page.capacity / sizeof(ProjectedVertex);
    for (uint32_t i = 0; i < r->bank->entries; ++i) {
        status = hc_map_entry_at(r->bank, i, &entry);
        if (status != HC_OK)
            return status;
        if (entry.kind != geometry_kind || entry.bsp != r->bsp)
            continue;
        if (!page_has_surfaces(mask, &entry)) {
            ++stats.pages_rejected;
            continue;
        }
        status = source_projection_domain(checked, entry.bounds, __jo_vdp1_projection_distance, __jo_vdp1_near_z);
        if (status == HC_OK)
            status = decode_page(r, &entry, mask, &page, &layout, &mesh, NULL);
        if (status != HC_OK)
            return status;
        ++stats.pages_read;
        if (mesh.data.polygon_count) {
            const jo_3d_polygon_range range = {0, (unsigned short)mesh.data.polygon_count};
            if (!draw_map_mesh(&vt, mesh.data.points, mesh.data.point_count,
                               NULL, NULL, 0, mesh.data.polygons, mesh.data.attributes,
                               mesh.data.polygon_count, &range, 1u, mesh.data.polygon_count,
                               UINT32_MAX, 0u,
                               (ProjectedVertex *)page.data, stream_proj_cap,
                               NULL, &mesh, &mesh))
                return HC_CAPACITY;
            ++stats.pages_staged;
            stats.surfaces += mesh.data.polygon_count;
        }
    }
    *out = stats;
    return HC_OK;
}

HcStatus hc_saturn_map_stage_view(const HcSaturnMapRenderRequest *request, HcSaturnMapRenderStats *stats)
{
    const uint32_t start = hc_render_profile_time();
    HcStatus status = stage_view(request, stats);
    hc_render_profile_add(HC_PROFILE_MAP0+__jo_vdp1_current_window,start);
    if (status != HC_OK)
        hc_saturn_scene_abort();
    return status;
}

#include "map_render.h"

#include "scene_transaction.h"
#include "render_profile.h"
#include "source_camera_guard.h"
#include <string.h>

typedef struct {
    size_t page_bytes, mask_bytes, vertex_capacity, polygon_capacity, bytes;
} WorkspaceLayout;

typedef struct {
    /* A source triangle repeats corner 2 in Jo and uses cooked lighting. */
    uint16_t vertices[3], color, style;
} CompactTriangle;

typedef struct {
    int16_t axes[6];
} SpillSpanBounds;

struct HcSaturnPreparedMapPage {
    HcMapEntry entry;
    jo_3d_mesh mesh;
    int32_t (*span_bounds)[6];
    SpillSpanBounds *spill_bounds;
    CompactTriangle *triangles;
    jo_3d_polygon_attribute *styles;
};

enum { SPAN_SURFACES = 32 };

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

static HcStatus layout_for(const HcMapBank *bank, const HcVisibilityView *visibility, WorkspaceLayout *out)
{
    WorkspaceLayout layout;
    size_t payload;
    if (!bank || !bank->index || !out)
        return HC_INVALID_ARGUMENT;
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
            if (entry.count > payload / HC_MAP_TRIANGLE_COMPACT_BYTES) return HC_INTEGRITY;
            const size_t triangle_bytes = (size_t)entry.count * HC_MAP_TRIANGLE_COMPACT_BYTES;
            if (triangle_bytes > entry.bytes - HC_MAP_GEOMETRY_HEADER_BYTES) return HC_INTEGRITY;
            const size_t vertices = (entry.bytes - HC_MAP_GEOMETRY_HEADER_BYTES - triangle_bytes) / 12u;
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

static HcStatus make_mask(const HcSaturnMapRenderRequest *r, const int32_t matrix[12],
                          uint8_t **mask, size_t bytes, HcSaturnMapRenderStats *stats)
{
    HcCollisionPoint point;
    HcCollisionLocation location;
    uint32_t cluster, radius;
    uint64_t residual;
    HcStatus status;
    stats->cluster = UINT32_MAX;
    if (!r->visibility)
        return HC_OK;
    status = source_camera_radius(matrix, r->eye, &radius, &residual);
    if (status == HC_NOT_READY || status == HC_CAPACITY)
        return HC_OK;
    if (status != HC_OK)
        return status;
    point.x = source_component(r->eye[0]);
    point.y = source_component(r->eye[2]);
    point.z = source_component(-(int64_t)r->eye[1]);
    status = source_camera_locate_box(r->collision, point, radius, &location);
    if (status == HC_CAPACITY)
        return HC_OK;
    if (status != HC_OK)
        return status;
    if (location.kind != HC_COLLISION_LEAF)
        return HC_OK;
    status = hc_visibility_leaf_cluster(r->visibility, location.index, &cluster);
    if (status != HC_OK || cluster == 65535)
        return status;
    HcSaturnMapMaskCache *cache = r->mask_cache;
    if (cache) {
        if (!cache->storage.data || cache->storage.capacity < bytes)
            return HC_CAPACITY;
        *mask = cache->storage.data;
        if (cache->visibility == r->visibility && cache->cluster == cluster)
            stats->pvs_reused = 1;
    }
    if (!stats->pvs_reused) {
        status = hc_visibility_cluster_mask(r->visibility, cluster, *mask, bytes);
        if (status != HC_OK) return status;
        if (cache) {
            cache->visibility = r->visibility;
            cache->cluster = cluster;
        }
    }
    stats->cluster = cluster;
    stats->pvs_applied = 1;
    return HC_OK;
}

static int admitted(const uint8_t *mask, uint32_t surface)
{
    return !mask || (mask[surface / 8u] & (1u << (surface % 8u)));
}

/* Advance over matching PVS bits. Skip whole bytes in uniform runs and
   examine only the requested bits at either end of a surface interval. */
static uint32_t skip_pvs_run(const uint8_t *mask, uint32_t first, uint32_t end, int visible)
{
    if (!mask) return visible ? end : first;
    const uint8_t full_byte = visible ? 0xffu : 0u;
    while (first < end && (first & 7u)) {
        if (!!admitted(mask,first) != visible) return first;
        ++first;
    }
    while (end-first >= 8u && mask[first/8u] == full_byte)
        first += 8u;
    while (first < end && !!admitted(mask,first) == visible)
        ++first;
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

static HcStatus decode_page(const HcSaturnMapRenderRequest *r, const HcMapEntry *entry,
                            const uint8_t *mask, HcBuffer *buffer, const WorkspaceLayout *layout,
                            jo_3d_mesh *mesh)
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
    for (uint32_t i = 0; i < page.triangle_count; ++i) {
        uint32_t triangle[6];
        jo_3d_polygon_attribute attribute = {0};
        if (!admitted(mask, page.first + i))
            continue;
        status = hc_map_triangle_at(&page, i, triangle);
        if (status != HC_OK)
            return status;
        if (triangle[4] != last_material) {
            status = hc_map_material_at(r->materials, triangle[4], &material);
            if (status != HC_OK)
                return status;
            if (material.bsp != r->bsp || material.material != triangle[4])
                return HC_INTEGRITY;
            last_material = triangle[4];
        }
        if (triangle[5] < material.first_surface || triangle[5] - material.first_surface >= material.surfaces)
            return HC_INTEGRITY;
        status = r->resolve(r->resolve_context, &material, triangle[5], &attribute);
        if (status != HC_OK)
            return status;
        if (attribute.plane > JO_3D_DUAL_PLANE ||
            ((material.flags & HC_MAP_MATERIAL_SIDEDNESS_PRESENT) &&
             (attribute.plane == JO_3D_DUAL_PLANE) != ((material.flags & HC_MAP_MATERIAL_TWO_SIDED) != 0)) ||
            ((attribute.sort & JO_3D_USE_TEXTURE) && attribute.texture_id >= jo_sprite_count()))
            return HC_INTEGRITY;
        if (attribute.sort & JO_3D_USE_LIGHT)
            return HC_NOT_READY; /* This path uses cooked source lighting. */
        mesh->data.polygons[visible] = (jo_3d_polygon){{0, 0, 0}, {triangle[0], triangle[1], triangle[2], triangle[2]}};
        mesh->data.attributes[visible++] = attribute;
    }
    if (mask && visible < page.triangle_count) {
        /* The triangle records are consumed, so the wire tail can hold the
           page-local remap while vertex positions stay readable. */
        uint16_t *remap = (uint16_t *)page.triangles;
        const size_t remap_bytes = page.vertex_count * sizeof(*remap);
        const size_t triangle_offset = (size_t)(page.triangles - (const uint8_t *)buffer->data);
        if (remap_bytes <= buffer->capacity - triangle_offset) {
            memset(remap, 0xff, remap_bytes);
            uint32_t used = 0;
            for (uint32_t i = 0; i < visible; ++i) {
                jo_3d_polygon *triangle = &mesh->data.polygons[i];
                for (unsigned c = 0; c < 3; ++c) {
                    const uint16_t source = triangle->vertices[c];
                    if (remap[source] == UINT16_MAX) {
                        int32_t vertex[3];
                        status = hc_map_position_at(&page, source, vertex);
                        if (status != HC_OK) return status;
                        mesh->data.points[used] = (jo_pos3D_fixed){vertex[0], vertex[1], vertex[2]};
                        remap[source] = (uint16_t)used++;
                    }
                    triangle->vertices[c] = remap[source];
                }
                triangle->vertices[3] = triangle->vertices[2];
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
static HcStatus compact_positions(jo_3d_mesh *mesh, HcBuffer scratch)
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

static HcStatus prepare_span_bounds(HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh, HcBuffer *arena)
{
    const uint32_t count = mesh->data.polygon_count;
    const uint32_t spans = (count + SPAN_SURFACES - 1u) / SPAN_SURFACES;
    const jo_3d_polygon *polygons = mesh->data.polygons;
    const jo_pos3D_fixed *points = mesh->data.points;
    page->span_bounds = reserve(arena, spans * sizeof(*page->span_bounds));
    if (!page->span_bounds) return HC_CAPACITY;
    for (uint32_t span = 0; span < spans; ++span) {
        const uint32_t first = span * SPAN_SURFACES;
        const uint32_t end = first + SPAN_SURFACES < count ? first + SPAN_SURFACES : count;
        int32_t *bounds = page->span_bounds[span];
        const jo_pos3D_fixed p = points[polygons[first].vertices[0]];
        bounds[0] = bounds[1] = p.x;
        bounds[2] = bounds[3] = p.y;
        bounds[4] = bounds[5] = p.z;
        for (uint32_t i = first; i < end; ++i) {
            for (unsigned k = 0; k < 3; ++k) {
                const jo_pos3D_fixed vertex = points[polygons[i].vertices[k]];
                const int32_t position[] = {vertex.x,vertex.y,vertex.z};
                for (unsigned axis = 0; axis < 3; ++axis) {
                    if (position[axis] < bounds[axis*2]) bounds[axis*2] = position[axis];
                    if (position[axis] > bounds[axis*2+1]) bounds[axis*2+1] = position[axis];
                }
            }
        }
    }
    return HC_OK;
}

static void prepare_spill_bounds(HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh, SpillSpanBounds *boxes)
{
    if (!boxes) return;
    const uint32_t count = mesh->data.polygon_count;
    const uint32_t spans = (count + SPAN_SURFACES - 1u) / SPAN_SURFACES;
    page->spill_bounds = boxes;
    for (uint32_t span = 0; span < spans; ++span) {
        const uint32_t first = span * SPAN_SURFACES;
        const uint32_t end = first + SPAN_SURFACES < count ? first + SPAN_SURFACES : count;
        for (unsigned axis = 0; axis < 3; ++axis) {
            boxes[span].axes[axis*2] = INT16_MAX;
            boxes[span].axes[axis*2+1] = INT16_MIN;
        }
        for (uint32_t i = first; i < end; ++i) {
            for (unsigned corner = 0; corner < 3; ++corner) {
                const jo_pos3D_fixed point = mesh->data.points[mesh->data.polygons[i].vertices[corner]];
                const int32_t xyz[] = {point.x, point.y, point.z};
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const int32_t value = xyz[axis];
                    const int32_t floor = value < 0 ? -1 - ((-1-value) >> 16) : value >> 16;
                    const int32_t ceil = floor + ((value & 65535) != 0);
                    if (floor < boxes[span].axes[axis*2]) boxes[span].axes[axis*2] = floor;
                    if (ceil > boxes[span].axes[axis*2+1])
                        boxes[span].axes[axis*2+1] = ceil > INT16_MAX ? INT16_MAX : ceil;
                }
            }
        }
    }
}

static void reject_spill_spans(const HcSaturnPreparedMapPage *page, uint8_t *mask,
                               const int32_t matrix[12], int32_t projection, int32_t near,
                               const int32_t edges[4])
{
    const uint32_t end = page->entry.first + page->entry.count;
    for (uint32_t span = 0, first = page->entry.first; first < end; ++span, first += SPAN_SURFACES) {
        const uint32_t last = first + SPAN_SURFACES < end ? first + SPAN_SURFACES : end;
        if (skip_pvs_run(mask, first, last, 0) == last) continue;
        const SpillSpanBounds *box = &page->spill_bounds[span];
        int32_t bounds[6];
        for (unsigned i = 0; i < 6; ++i) {
            const int32_t value = box->axes[i];
            bounds[i] = (i & 1u) && value == INT16_MAX ? INT32_MAX : value * 65536;
        }
        if (source_projection_outside(matrix, bounds, projection, near, edges))
            for (uint32_t i = first; i < last; ++i) mask[i/8u] &= (uint8_t)~(1u << (i%8u));
    }
}

static HcStatus store_compact_triangles(HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh, HcBuffer *arena)
{
    jo_3d_polygon_attribute styles[16];
    unsigned style_count = 0;
    const uint32_t count = mesh->data.polygon_count;
    page->mesh.data.polygons = NULL;
    page->triangles = reserve(arena, count * sizeof(*page->triangles));
    if (!page->triangles) return HC_CAPACITY;
    for (uint32_t face = 0; face < count; ++face) {
        CompactTriangle *dst = &page->triangles[face];
        memcpy(dst->vertices, mesh->data.polygons[face].vertices, sizeof(dst->vertices));
        if (style_count > sizeof(styles)/sizeof(*styles)) continue;
        jo_3d_polygon_attribute key = mesh->data.attributes[face];
        dst->color = key.color;
        key.color = 0;
        unsigned index = 0;
        while (index < style_count && memcmp(&styles[index], &key, sizeof(key))) ++index;
        if (index == style_count) {
            if (style_count < sizeof(styles)/sizeof(*styles)) styles[index] = key;
            ++style_count;
        }
        dst->style = (uint16_t)index;
    }
    /* Uncommon material mixes retain their full per-face attributes. */
    if (style_count > sizeof(styles)/sizeof(*styles)) return HC_OK;
    page->styles = reserve(arena, style_count * sizeof(*styles));
    if (!page->styles) return HC_CAPACITY;
    memcpy(page->styles, styles, style_count * sizeof(*styles));
    page->mesh.data.attributes = NULL;
    return HC_OK;
}

static HcStatus store_prepared_page(HcSaturnPreparedMapPage *page, const jo_3d_mesh *mesh,
                                    const HcSaturnMapRenderRequest *r, HcBuffer *arena)
{
    const size_t points = mesh->data.point_count * sizeof(*mesh->data.points);
    const size_t polygons = mesh->data.polygon_count * sizeof(*mesh->data.polygons);
    const size_t attributes = mesh->data.polygon_count * sizeof(*mesh->data.attributes);
    HcStatus status;
    page->mesh = *mesh;
    page->mesh.data.points = reserve(arena, points);
    if (!page->mesh.data.points) return HC_CAPACITY;
    memcpy(page->mesh.data.points, mesh->data.points, points);
    if (r->compact_topology) {
        status = store_compact_triangles(page, mesh, arena);
        if (status != HC_OK) return status;
    } else {
        page->mesh.data.polygons = reserve(arena, polygons);
        if (!page->mesh.data.polygons) return HC_CAPACITY;
        memcpy(page->mesh.data.polygons, mesh->data.polygons, polygons);
    }
    if (!page->styles) {
        page->mesh.data.attributes = reserve(arena, attributes);
        if (!page->mesh.data.attributes) return HC_CAPACITY;
        memcpy(page->mesh.data.attributes, mesh->data.attributes, attributes);
    }
    return r->prepare_span_bounds ? prepare_span_bounds(page, mesh, arena) : HC_OK;
}

HcStatus hc_saturn_map_prepare(const HcSaturnMapRenderRequest *r, HcBuffer *arena, HcSaturnPreparedMap *out)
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
        const size_t boxes = (r->bank->triangles / SPAN_SURFACES + count) * sizeof(SpillSpanBounds);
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
    make_workspace(&layout, r->work.data, &buffer, &mesh, &mask);
    for (uint32_t i = 0; i < r->bank->entries; ++i) {
        HcMapEntry entry;
        HcSaturnPreparedMapPage *page;
        status = hc_map_entry_at(r->bank, i, &entry);
        if (status != HC_OK)
            return status;
        if (entry.kind != geometry_kind || entry.bsp != r->bsp)
            continue;
        status = decode_page(r, &entry, NULL, &buffer, &layout, &mesh);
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
        *page = (HcSaturnPreparedMapPage){.entry = entry};
        HcBuffer candidate = staged;
        status = store_prepared_page(page, &mesh, r, &candidate);
        if (status == HC_CAPACITY && r->allow_geometry_spill) {
            *page = (HcSaturnPreparedMapPage){.entry = entry};
            if (r->prepare_span_bounds) {
                const uint32_t spans = (entry.count + SPAN_SURFACES - 1u) / SPAN_SURFACES;
                const size_t bytes = spans * sizeof(SpillSpanBounds);
                SpillSpanBounds *boxes = high_spills.data ? reserve(&high_spills, bytes) : NULL;
                if (!boxes && spill_storage.data) boxes = reserve(&spill_storage, bytes);
                prepare_spill_bounds(page, &mesh, boxes);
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
        const CompactTriangle *src = &page->triangles[face];
        const uint16_t *v = src->vertices;
        mesh->data.polygons[face] = (jo_3d_polygon){{0, 0, 0}, {v[0], v[1], v[2], v[2]}};
        if (page->styles) {
            mesh->data.attributes[face] = page->styles[src->style];
            mesh->data.attributes[face].color = src->color;
        }
    }
}

size_t hc_saturn_map_expand(HcSaturnPreparedMap *prepared, HcBuffer *arena)
{
    if (!prepared || !prepared->pages || !arena || !arena->data ||
        ((uintptr_t)arena->data & 3u) || arena->used > arena->capacity)
        return 0;
    size_t expanded = 0;
    for (uint32_t i = 0; i < prepared->count; ++i) {
        HcSaturnPreparedMapPage *page = &prepared->pages[i];
        if (!page->triangles) continue;
        jo_3d_mesh mesh = page->mesh;
        const uint32_t count = mesh.data.polygon_count;
        HcBuffer next = *arena;
        mesh.data.polygons = reserve(&next, count * sizeof(*mesh.data.polygons));
        if (!mesh.data.polygons) continue;
        if (page->styles) {
            mesh.data.attributes = reserve(&next, count * sizeof(*mesh.data.attributes));
            if (!mesh.data.attributes) continue;
        }
        expand_faces(page, &mesh, 0, count);
        page->mesh = mesh;
        page->triangles = NULL;
        page->styles = NULL;
        *arena = next;
        ++expanded;
    }
    return expanded;
}

static HcStatus draw_prepared(const HcSaturnMapRenderRequest *r, const uint8_t *mask, uint8_t *scratch_mask,
                              const int32_t matrix[12], HcBuffer buffer, const WorkspaceLayout *layout,
                              const jo_3d_mesh *scratch, HcSaturnMapRenderStats *stats)
{
    const HcSaturnPreparedMap *prepared = r->prepared;
    jo_3d_polygon_range *ranges = buffer.data;
    const jo_vdp1_window *window = &__jo_vdp1_windows[__jo_vdp1_current_window];
    const int32_t edges[] = {window->center_x-window->left,window->right-window->center_x,
                             window->center_y-window->top,window->bottom-window->center_y};
    const int32_t projection = __jo_vdp1_projection_distance, near = __jo_vdp1_near_z;
    /* The enclosing box bounds all page transforms. A conservative failure
       still allows the admitted pages to qualify individually. */
    const int map_in_domain = source_projection_domain(matrix,prepared->bounds,projection,near) == HC_OK;
    for (uint32_t i = 0; i < prepared->count; ++i) {
        const HcSaturnPreparedMapPage *page = &prepared->pages[i];
        uint32_t count = 0, admitted_count = 0;
        const int cull = page->span_bounds && window->clip_mode == JO_VDP1_WINDOW_IN;
        if (!page_has_surfaces(mask, &page->entry)) {
            ++stats->pages_rejected;
            continue;
        }
        if (!map_in_domain) {
            HcStatus status = source_projection_domain(matrix,page->entry.bounds,projection,near);
            if (status != HC_OK)
                return map_fault(status, MAP_FAULT_PAGE_DOMAIN, i, page->entry.first, page->entry.count);
        }
        if (!page->mesh.data.points) {
            const uint8_t *spill_mask = mask;
            if (window->clip_mode == JO_VDP1_WINDOW_IN) {
                if (source_projection_outside(matrix, page->entry.bounds, projection, near, edges)) {
                    ++stats->pages_rejected;
                    continue;
                }
                if (page->spill_bounds && layout->mask_bytes && mask != scratch_mask) {
                    if (!mask) memset(scratch_mask, 0xff, layout->mask_bytes);
                    else memcpy(scratch_mask, mask, layout->mask_bytes);
                    reject_spill_spans(page, scratch_mask, matrix, projection, near, edges);
                    spill_mask = scratch_mask;
                    if (!page_has_surfaces(spill_mask, &page->entry)) {
                        ++stats->pages_rejected;
                        continue;
                    }
                }
            }
            jo_3d_mesh mesh = *scratch;
            HcStatus status = decode_page(r, &page->entry, spill_mask, &buffer, layout, &mesh);
            if (status != HC_OK)
                return map_fault(status, MAP_FAULT_PAGE_DECODE, i, page->entry.first, page->entry.count);
            ++stats->pages_read;
            if (!mesh.data.polygon_count) continue;
            const jo_3d_polygon_range all = {0, mesh.data.polygon_count};
            if (!jo_3d_mesh_draw_ranges(&mesh, mesh.data.point_count, &all, 1))
                return map_fault(HC_CAPACITY, MAP_FAULT_MESH_DRAW, i, page->entry.first, mesh.data.point_count);
            ++stats->pages_staged;
            stats->surfaces += all.count;
            continue;
        }
        const uint32_t step = cull ? SPAN_SURFACES : page->entry.count;
        const uint32_t base = page->entry.first;
        for (uint32_t span = 0, start = 0; start < page->entry.count; ++span) {
            const uint32_t end = start + step < page->entry.count ? start + step : page->entry.count;
            uint32_t first = skip_pvs_run(mask,base+start,base+end,0)-base;
            start = end;
            if (first == end || (cull && source_projection_outside(matrix,page->span_bounds[span],
                                                                    projection,near,edges)))
                continue;
            do {
                const uint32_t next = skip_pvs_run(mask,base+first,base+end,1)-base;
                if (count && ranges[count-1].first + ranges[count-1].count == first)
                    ranges[count-1].count += next-first;
                else
                    ranges[count++] = (jo_3d_polygon_range){first, next-first};
                admitted_count += next-first;
                first = skip_pvs_run(mask,base+next,base+end,0)-base;
            } while (first < end);
        }
        if (!count) {
            ++stats->pages_rejected;
            continue;
        }
        const uint32_t mesh_start = hc_render_profile_time();
        jo_3d_mesh mesh = page->mesh;
        if (page->triangles) {
            mesh.data.polygons = scratch->data.polygons;
            if (page->styles) mesh.data.attributes = scratch->data.attributes;
            for (uint32_t range = 0; range < count; ++range)
                expand_faces(page, &mesh, ranges[range].first, ranges[range].first + ranges[range].count);
        }
        if (!jo_3d_mesh_draw_ranges(&mesh, mesh.data.point_count, ranges, count))
            return map_fault(HC_CAPACITY, MAP_FAULT_MESH_DRAW, i, page->entry.first, mesh.data.point_count);
        hc_render_profile_add(HC_PROFILE_MESH0+__jo_vdp1_current_window,mesh_start);
        ++stats->pages_staged;
        stats->surfaces += admitted_count;
    }
    return HC_OK;
}

static HcStatus stage_view(const HcSaturnMapRenderRequest *r, HcSaturnMapRenderStats *out)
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
        status = hc_map_find(r->bank, HC_MAP_VISIBILITY, r->bsp, 0, &entry);
        if (status != HC_OK)
            return status;
        if (r->visibility->bsp != r->bsp || r->visibility->surfaces != entry.count ||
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
    uint8_t *scratch_mask = mask;
    if (r->hidden_surface_count && r->mask_cache && r->mask_cache->storage.data == scratch_mask)
        return HC_INVALID_ARGUMENT;
    status = make_mask(r, checked, &mask, layout.mask_bytes, &stats);
    if (status != HC_OK)
        return map_fault(status, MAP_FAULT_VISIBILITY, 0, stats.cluster, layout.mask_bytes);
    if (!stats.pvs_applied)
        mask = NULL;
    if (r->hidden_surface_count) {
        if (!mask) memset(scratch_mask, 0xff, layout.mask_bytes);
        else if (mask != scratch_mask) memcpy(scratch_mask, mask, layout.mask_bytes);
        const uint32_t end = r->hidden_surface_first + r->hidden_surface_count;
        for (uint32_t i = r->hidden_surface_first; i < end; ++i)
            scratch_mask[i / 8u] &= (uint8_t)~(1u << (i % 8u));
        mask = scratch_mask;
    }
    if (r->prepared) {
        status = draw_prepared(r, mask, scratch_mask, checked, page, &layout, &mesh, &stats);
        if (status == HC_OK)
            *out = stats;
        return status;
    }
    HcMapSection geometry_kind;
    status = render_geometry_kind(r, &geometry_kind);
    if (status != HC_OK) return status;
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
            status = decode_page(r, &entry, mask, &page, &layout, &mesh);
        if (status != HC_OK)
            return status;
        ++stats.pages_read;
        if (mesh.data.polygon_count) {
            jo_3d_polygon_range range = {0, mesh.data.polygon_count};
            if (!jo_3d_mesh_draw_ranges(&mesh, mesh.data.point_count, &range, 1))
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

#include "hc/map_bank.h"

#include <string.h>

#ifdef __sh__
#pragma GCC optimize("Os")
#endif

#define MAP_BSPS_MAX 32u

static uint16_t u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int32_t i32(const uint8_t *p) {
    uint32_t n = u32(p);
    return n <= INT32_MAX ? (int32_t)n : -1 - (int32_t)(UINT32_MAX - n);
}

static int16_t i16(const uint8_t *p) {
    uint16_t n = u16(p);
    return n <= INT16_MAX ? (int16_t)n : (int16_t)(-1 - (int32_t)(UINT16_MAX - n));
}

static uint64_t align_sector(uint64_t n) {
    return (n + HC_MAP_SECTOR_BYTES - 1) & ~(uint64_t)(HC_MAP_SECTOR_BYTES - 1);
}

static int zeros(const uint8_t *p, size_t n) {
    while (n--) {
        if (*p++) return 0;
    }
    return 1;
}

#ifdef __sh__
__attribute__((optimize("O2")))
#endif
uint32_t hc_map_crc32_update(uint32_t state, const void *data, size_t bytes) {
    static const uint32_t table[16] = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu
    };
    const uint8_t *p = data;
    while (bytes--) {
        state ^= *p++;
        state = state >> 4 ^ table[state & 15u];
        state = state >> 4 ^ table[state & 15u];
    }
    return state;
}

uint32_t hc_map_crc32(const void *data, size_t bytes) {
    return ~hc_map_crc32_update(UINT32_MAX,data,bytes);
}

static HcStatus validate_index_size(uint32_t count, uint32_t header, uint32_t stride,
                                    uint32_t index, uint32_t file, const HcMapBankLimits *limits) {
    uint64_t expected = align_sector((uint64_t)header + (uint64_t)count * stride);
    if (!count || expected != index || file < index || file % HC_MAP_SECTOR_BYTES) return HC_INTEGRITY;
    if (count > limits->entries || index > limits->index_bytes || file > limits->bank_bytes) return HC_CAPACITY;
    return HC_OK;
}

HcStatus hc_map_index_size(const void *data, size_t bytes, const HcMapBankLimits *limits, uint32_t *out) {
    const uint8_t *p = data;
    HcStatus status;
    if (!p || !limits || !out) return HC_INVALID_ARGUMENT;
    if (bytes < HC_MAP_INDEX_HEADER_BYTES || memcmp(p, "HCMAP001", 8) || u32(p + 8) != 1) return HC_INTEGRITY;
    status = validate_index_size(u32(p + 40), HC_MAP_INDEX_HEADER_BYTES, HC_MAP_INDEX_ENTRY_BYTES,
                                 u32(p + 44), u32(p + 48), limits);
    if (status != HC_OK) return status;
    *out = u32(p + 44);
    return HC_OK;
}

HcStatus hc_map_file_name(uint32_t map, int textures, char out[10]) {
    if (!out || map >= HC_MAPS || (textures != 0 && textures != 1)) return HC_INVALID_ARGUMENT;
    memcpy(out, "MAP00.HCM", 10);
    out[3] = (char)('0' + map / 10);
    out[4] = (char)('0' + map % 10);
    if (textures) out[8] = 'T';
    return HC_OK;
}

static HcMapEntry decode_entry(const uint8_t *p) {
    HcMapEntry entry;
    unsigned i;
    entry.kind = u32(p);
    entry.bsp = u32(p + 4);
    entry.first = u32(p + 8);
    entry.count = u32(p + 12);
    entry.offset = u32(p + 16);
    entry.bytes = u32(p + 20);
    entry.crc32 = u32(p + 24);
    for (i = 0; i < 6; ++i) entry.bounds[i] = i32(p + 32 + i * 4);
    return entry;
}

HcStatus hc_map_open(const void *data, size_t bytes, size_t file_bytes, const HcMapBankLimits *limits,
                     HcMapBank *out) {
    const uint8_t *p = data, *directory;
    HcMapBank bank;
    HcStatus status;
    uint32_t i, last, global_sections = 0;
    uint32_t geometry[MAP_BSPS_MAX] = {0}, pvs[MAP_BSPS_MAX] = {0}, projection[MAP_BSPS_MAX] = {0};
    uint32_t collisions = 0, materials = 0, contacts = 0, ladders = 0, portals = 0;
    uint64_t total_triangles = 0, total_materials = 0;
    size_t table_bytes;
    if (!out) return HC_INVALID_ARGUMENT;
    status = hc_map_index_size(data, bytes, limits, &bank.index_bytes);
    if (status != HC_OK) return status;
    if (bytes != bank.index_bytes || file_bytes != u32(p + 48)) return HC_INTEGRITY;
    bank.index = p;
    bank.map_index = u32(p + 12);
    bank.edition = u32(p + 16);
    bank.bsps = u32(p + 20);
    bank.vertices = u32(p + 24);
    bank.triangles = u32(p + 28);
    bank.materials = u32(p + 32);
    bank.spawns = u32(p + 36);
    bank.entries = u32(p + 40);
    bank.file_bytes = u32(p + 48);
    bank.geometry_page_bytes = u32(p + 52);
    memcpy(bank.source.sha256, p + 64, 32);
    if (bank.map_index >= HC_MAPS || bank.edition > HC_PC || !bank.bsps || !bank.vertices ||
        !bank.triangles || !bank.materials || !bank.spawns || u32(p + 60) ||
        bank.geometry_page_bytes < HC_MAP_SECTOR_BYTES || bank.geometry_page_bytes > 65536 ||
        bank.geometry_page_bytes % HC_MAP_SECTOR_BYTES) return HC_INTEGRITY;
    if (bank.bsps > limits->bsps || bank.bsps > MAP_BSPS_MAX) return HC_CAPACITY;
    directory = p + HC_MAP_INDEX_HEADER_BYTES;
    table_bytes = (size_t)bank.entries * HC_MAP_INDEX_ENTRY_BYTES;
    if (hc_map_crc32(directory, table_bytes) != u32(p + 56) ||
        !zeros(directory + table_bytes, bytes - HC_MAP_INDEX_HEADER_BYTES - table_bytes)) return HC_INTEGRITY;
    last = bank.index_bytes;
    for (i = 0; i < bank.entries; ++i) {
        const uint8_t *raw = directory + i * HC_MAP_INDEX_ENTRY_BYTES;
        HcMapEntry entry = decode_entry(raw);
        uint64_t end = align_sector((uint64_t)entry.offset + entry.bytes);
        if (!entry.bytes || !entry.count || entry.offset != last || end > bank.file_bytes ||
            u32(raw + 28) || u32(raw + 56) || u32(raw + 60)) return HC_INTEGRITY;
        last = (uint32_t)end;
        if (entry.kind != HC_MAP_GEOMETRY && entry.kind != HC_MAP_PROJECTION && !zeros(raw + 32, 24))
            return HC_INTEGRITY;
        if (entry.kind == HC_MAP_SPAWNS || (entry.kind >= HC_MAP_SCENARIO && entry.kind <= HC_MAP_OBJECTS)) {
            if (entry.bsp != UINT32_MAX || entry.first || global_sections & (1u << entry.kind))
                return HC_INTEGRITY;
            global_sections |= 1u << entry.kind;
            switch (entry.kind) {
            case HC_MAP_SPAWNS:
                if (entry.count != bank.spawns || (uint64_t)16 + (uint64_t)entry.count * 32 != entry.bytes)
                    return HC_INTEGRITY;
                break;
            case HC_MAP_SCENARIO:
                if (entry.bytes < 16) return HC_INTEGRITY;
                break;
            case HC_MAP_PICKUPS:
                if ((uint64_t)24 + (uint64_t)entry.count * HC_MAP_PICKUP_BYTES > entry.bytes)
                    return HC_INTEGRITY;
                break;
            case HC_MAP_NETGAME_FLAGS:
                if ((uint64_t)16 + (uint64_t)entry.count * HC_MAP_FLAG_BYTES != entry.bytes)
                    return HC_INTEGRITY;
                break;
            case HC_MAP_OBJECTS:
                if ((uint64_t)16 + (uint64_t)entry.count * HC_MAP_OBJECT_BYTES != entry.bytes)
                    return HC_INTEGRITY;
                break;
            }
            continue;
        }
        if (entry.bsp >= bank.bsps) return HC_INTEGRITY;
        switch (entry.kind) {
        case HC_MAP_GEOMETRY:
        case HC_MAP_PROJECTION: {
            uint32_t *next = entry.kind == HC_MAP_GEOMETRY ? geometry : projection;
            if (entry.first != next[entry.bsp] || entry.count > UINT32_MAX - entry.first ||
                entry.bytes > bank.geometry_page_bytes || entry.bytes < HC_MAP_GEOMETRY_HEADER_BYTES ||
                entry.bounds[0] > entry.bounds[1] || entry.bounds[2] > entry.bounds[3] ||
                entry.bounds[4] > entry.bounds[5]) return HC_INTEGRITY;
            next[entry.bsp] += entry.count;
            if (entry.kind == HC_MAP_GEOMETRY)
                total_triangles += entry.count;
            break;
        }
        case HC_MAP_COLLISION:
            if (entry.first || entry.bytes < 32 || collisions & (1u << entry.bsp)) return HC_INTEGRITY;
            collisions |= 1u << entry.bsp;
            break;
        case HC_MAP_CONTACT_MATERIALS:
            if (entry.first || entry.bytes < 32 || contacts & (1u << entry.bsp)) return HC_INTEGRITY;
            contacts |= 1u << entry.bsp;
            break;
        case HC_MAP_LADDERS:
            if (entry.first || entry.count > HC_MAP_LADDER_LIMIT || ladders & (1u << entry.bsp) ||
                entry.bytes != 16 + entry.count * HC_MAP_LADDER_BYTES) return HC_INTEGRITY;
            ladders |= 1u << entry.bsp;
            break;
        case HC_MAP_PORTALS:
            if (entry.first || entry.bytes < HC_MAP_PORTALS_HEADER_BYTES || portals & (1u << entry.bsp))
                return HC_INTEGRITY;
            portals |= 1u << entry.bsp;
            break;
        case HC_MAP_VISIBILITY:
            if (entry.first || entry.bytes < 64 || pvs[entry.bsp]) return HC_INTEGRITY;
            pvs[entry.bsp] = entry.count;
            break;
        case HC_MAP_MATERIALS:
            if (entry.first || materials & (1u << entry.bsp) ||
                (uint64_t)16 + (uint64_t)entry.count * 40 != entry.bytes) return HC_INTEGRITY;
            materials |= 1u << entry.bsp;
            total_materials += entry.count;
            break;
        default:
            return HC_UNSUPPORTED_VERSION;
        }
    }
    if (last != bank.file_bytes || !(global_sections & (1u << HC_MAP_SPAWNS)) ||
        !(global_sections & (1u << HC_MAP_SCENARIO)) || total_triangles != bank.triangles ||
        total_materials != bank.materials) return HC_INTEGRITY;
    for (i = 0; i < bank.bsps; ++i) {
        if (!geometry[i] || geometry[i] != pvs[i] ||
            (projection[i] && projection[i] != geometry[i]) || !(collisions & (1u << i)) ||
            !(materials & (1u << i))) return HC_INTEGRITY;
    }
    *out = bank;
    return HC_OK;
}

HcStatus hc_map_entry_at(const HcMapBank *bank, uint32_t ordinal, HcMapEntry *out) {
    if (!bank || !bank->index || !out || ordinal >= bank->entries) return HC_INVALID_ARGUMENT;
    *out = decode_entry(bank->index + HC_MAP_INDEX_HEADER_BYTES + (size_t)ordinal * HC_MAP_INDEX_ENTRY_BYTES);
    return HC_OK;
}

HcStatus hc_map_find(const HcMapBank *bank, HcMapSection kind, uint32_t bsp, uint32_t ordinal, HcMapEntry *out) {
    uint32_t i;
    if (!bank || !bank->index || !out || kind < HC_MAP_GEOMETRY || kind > HC_MAP_PORTALS)
        return HC_INVALID_ARGUMENT;
    for (i = 0; i < bank->entries; ++i) {
        HcMapEntry entry = decode_entry(bank->index + HC_MAP_INDEX_HEADER_BYTES + (size_t)i * HC_MAP_INDEX_ENTRY_BYTES);
        if (entry.kind == (uint32_t)kind && entry.bsp == bsp) {
            if (!ordinal) {
                *out = entry;
                return HC_OK;
            }
            --ordinal;
        }
    }
    return HC_MISSING_SOURCE;
}

HcStatus hc_map_validate_section(const HcMapEntry *entry, const void *data, size_t bytes) {
    if (!entry || !data) return HC_INVALID_ARGUMENT;
    if (bytes != entry->bytes || hc_map_crc32(data, bytes) != entry->crc32) return HC_INTEGRITY;
    return HC_OK;
}

HcStatus hc_map_ladder_at(const HcMapTable *table, uint32_t index, HcMapLadder *out) {
    if (!table || !table->records || table->stride != HC_MAP_LADDER_BYTES || index >= table->count || !out)
        return HC_INVALID_ARGUMENT;
    const uint8_t *p = table->records + index * HC_MAP_LADDER_BYTES;
    *out = (HcMapLadder){u32(p), i32(p+4), i32(p+8), i16(p+12), i16(p+14),
                         i32(p+16), i32(p+20), i32(p+24)};
    return HC_OK;
}

HcStatus hc_map_ladders_open(const HcMapEntry *entry, const void *data, size_t bytes, HcMapTable *out) {
    const uint8_t *p = data;
    if (!out || !entry || entry->kind != HC_MAP_LADDERS) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_map_validate_section(entry, data, bytes);
    if (status != HC_OK) return status;
    if (!entry->count || entry->count > HC_MAP_LADDER_LIMIT || bytes != 16 + entry->count * HC_MAP_LADDER_BYTES ||
        memcmp(p, "HCLD", 4) || u32(p+4) != 1 || u32(p+8) != entry->count || u32(p+12) != HC_MAP_LADDER_BYTES)
        return HC_INTEGRITY;
    HcMapTable table = {p+16, entry->count, HC_MAP_LADDER_BYTES};
    uint32_t previous = 0;
    for (uint32_t i = 0; i < table.count; ++i) {
        HcMapLadder row;
        status = hc_map_ladder_at(&table, i, &row);
        if (status != HC_OK) return status;
        const int32_t limit = INT32_C(1) << 28;
        int64_t length = (int64_t)row.normal_x * row.normal_x + (int64_t)row.normal_y * row.normal_y;
        if ((i && row.source_surface <= previous) || row.x < -limit || row.x > limit ||
            row.y < -limit || row.y > limit || row.bottom < -limit || row.top > limit ||
            row.top <= row.bottom || row.half_width <= 0 || row.half_width > limit ||
            length < INT32_C(16382) * 16382 || length > INT32_C(16386) * 16386)
            return HC_INTEGRITY;
        previous = row.source_surface;
    }
    *out = table;
    return HC_OK;
}

HcStatus hc_map_portals_open(const HcMapEntry *entry, const void *data, size_t bytes, HcMapPortals *out) {
    const uint8_t *p = data;
    HcStatus status;
    uint32_t bsp, cluster_count, portal_count, vertex_count, portal_indices_count;
    uint64_t expected;
    const uint8_t *clusters_ptr, *portals_ptr, *indices_ptr;
    if (!out || !entry || entry->kind != HC_MAP_PORTALS) return HC_INVALID_ARGUMENT;
    status = hc_map_validate_section(entry, data, bytes);
    if (status != HC_OK) return status;
    if (bytes < HC_MAP_PORTALS_HEADER_BYTES || bytes > UINT32_MAX || memcmp(p, "HCPT", 4) || u32(p + 4) != 1)
        return HC_INTEGRITY;
    bsp = u32(p + 8);
    cluster_count = u32(p + 12);
    portal_count = u32(p + 16);
    vertex_count = u32(p + 20);
    portal_indices_count = u32(p + 24);
    if (bsp != entry->bsp || bsp > 65535u || !cluster_count || cluster_count > 65535u ||
        !portal_count || portal_count != entry->count || portal_count > 65535u ||
        vertex_count > 65535u || portal_indices_count > 65535u)
        return HC_INTEGRITY;
    expected = (uint64_t)HC_MAP_PORTALS_HEADER_BYTES +
               (uint64_t)cluster_count * 4u +
               (uint64_t)portal_count * 8u +
               (uint64_t)portal_indices_count * 2u +
               (uint64_t)vertex_count * 6u;
    if (expected != bytes) return HC_INTEGRITY;
    clusters_ptr = p + HC_MAP_PORTALS_HEADER_BYTES;
    portals_ptr = clusters_ptr + (size_t)cluster_count * 4u;
    indices_ptr = portals_ptr + (size_t)portal_count * 8u;
    for (uint32_t i = 0; i < portal_count; ++i) {
        const uint8_t *rec = portals_ptr + (size_t)i * 8u;
        const uint32_t front = u16(rec);
        const uint32_t back = u16(rec + 2u);
        const uint32_t first_vert = u16(rec + 4u);
        const uint32_t vert_count = u16(rec + 6u);
        if ((front != 65535u && front >= cluster_count) || (back != 65535u && back >= cluster_count) ||
            vert_count > 128u || first_vert > vertex_count || vert_count > vertex_count - first_vert)
            return HC_INTEGRITY;
    }
    for (uint32_t c = 0; c < cluster_count; ++c) {
        const uint8_t *crec = clusters_ptr + (size_t)c * 4u;
        const uint32_t first_idx = u16(crec);
        const uint32_t count = u16(crec + 2u);
        if (first_idx > portal_indices_count || count > portal_indices_count - first_idx)
            return HC_INTEGRITY;
        for (uint32_t j = 0; j < count; ++j) {
            const uint32_t pid = u16(indices_ptr + (size_t)(first_idx + j) * 2u);
            if (pid >= portal_count) return HC_INTEGRITY;
            const uint8_t *prec = portals_ptr + (size_t)pid * 8u;
            if (u16(prec) != c && u16(prec + 2u) != c) return HC_INTEGRITY;
        }
    }
    out->data = p;
    out->bytes = (uint32_t)bytes;
    out->bsp = (uint16_t)bsp;
    out->cluster_count = (uint16_t)cluster_count;
    out->portal_count = (uint16_t)portal_count;
    out->vertex_count = (uint16_t)vertex_count;
    out->portal_indices_count = (uint16_t)portal_indices_count;
    return HC_OK;
}

HcStatus hc_map_geometry_open(const HcMapEntry *entry, const void *data, size_t bytes, HcMapGeometryPage *out) {
    const uint8_t *p = data;
    HcMapGeometryPage view;
    HcStatus status;
    uint32_t i, version, prev_delta = 0;
    unsigned axis;
    if (!entry || (entry->kind != HC_MAP_GEOMETRY && entry->kind != HC_MAP_PROJECTION) || !out)
        return HC_INVALID_ARGUMENT;
    status = hc_map_validate_section(entry, data, bytes);
    if (status != HC_OK) return status;
    if (bytes < HC_MAP_GEOMETRY_HEADER_BYTES || memcmp(p, "HCGP", 4) ||
        u32(p + 8) != entry->bsp || u32(p + 12) != entry->first)
        return HC_INTEGRITY;
    version = u32(p + 4);
    view.bsp = u32(p + 8);
    view.first = u32(p + 12);
    view.triangle_count = u32(p + 16);
    view.vertex_count = u32(p + 20);
    view.vertex_stride = u32(p + 24);
    view.triangle_stride = u32(p + 28);
    if (version == 4) {
        if (entry->kind != HC_MAP_PROJECTION || !view.triangle_count || view.triangle_count > entry->count ||
            view.vertex_stride != 12 || view.triangle_stride != HC_MAP_QUAD_COMPACT_BYTES)
            return HC_INTEGRITY;
    } else if (view.triangle_count != entry->count ||
               !((version == 1 && view.triangle_stride == HC_MAP_TRIANGLE_BYTES) ||
                 ((version == 2 || version == 3) && view.triangle_stride == HC_MAP_TRIANGLE_COMPACT_BYTES)) ||
               ((version == 3) != (entry->kind == HC_MAP_PROJECTION)) ||
               (version == 3 ? view.vertex_stride != 12 : (view.vertex_stride != 40 && view.vertex_stride != 64))) {
        return HC_INTEGRITY;
    }
    if (!view.vertex_count || !view.triangle_count ||
        (version >= 2 && view.vertex_count > 65536u) ||
        entry->count > UINT32_MAX - view.first ||
        (uint64_t)HC_MAP_GEOMETRY_HEADER_BYTES + (uint64_t)view.vertex_count * view.vertex_stride +
        (uint64_t)view.triangle_count * view.triangle_stride != bytes) return HC_INTEGRITY;
    view.vertices = p + HC_MAP_GEOMETRY_HEADER_BYTES;
    view.triangles = view.vertices + (size_t)view.vertex_count * view.vertex_stride;
    for (i = 0; i < view.vertex_count; ++i) {
        const uint8_t *vertex = view.vertices + (size_t)i * view.vertex_stride;
        for (axis = 0; axis < 3; ++axis) {
            int32_t coordinate = i32(vertex + axis * 4);
            if (coordinate < entry->bounds[axis * 2] || coordinate > entry->bounds[axis * 2 + 1])
                return HC_INTEGRITY;
        }
    }
    for (i = 0; i < view.triangle_count; ++i) {
        const uint8_t *triangle = view.triangles + (size_t)i * view.triangle_stride;
        if (version == 4) {
            uint32_t delta = u16(triangle + 10);
            if (u16(triangle) >= view.vertex_count || u16(triangle + 2) >= view.vertex_count ||
                u16(triangle + 4) >= view.vertex_count || u16(triangle + 6) >= view.vertex_count ||
                delta >= entry->count || (i && delta <= prev_delta))
                return HC_INTEGRITY;
            prev_delta = delta;
        } else if (version >= 2) {
            if (u16(triangle) >= view.vertex_count || u16(triangle+2) >= view.vertex_count ||
                u16(triangle+4) >= view.vertex_count) return HC_INTEGRITY;
        } else if (u32(triangle) >= view.vertex_count || u32(triangle + 4) >= view.vertex_count ||
                   u32(triangle + 8) >= view.vertex_count || u32(triangle + 12) != view.bsp ||
                   u32(triangle + 20) != view.first + i) return HC_INTEGRITY;
    }
    *out = view;
    return HC_OK;
}

HcStatus hc_map_vertex_at(const HcMapGeometryPage *page, uint32_t index, int32_t out[7]) {
    const uint8_t *p;
    unsigned i;
    if (!page || !page->vertices || !out || index >= page->vertex_count) return HC_INVALID_ARGUMENT;
    if (page->vertex_stride < 28) return HC_NOT_READY;
    p = page->vertices + (size_t)index * page->vertex_stride;
    for (i = 0; i < 7; ++i) out[i] = i32(p + i * 4);
    return HC_OK;
}

HcStatus hc_map_position_at(const HcMapGeometryPage *page, uint32_t index, int32_t out[3]) {
    if (!page || !page->vertices || !out || index >= page->vertex_count) return HC_INVALID_ARGUMENT;
    const uint8_t *p = page->vertices + (size_t)index * page->vertex_stride;
    for (unsigned i = 0; i < 3; ++i) out[i] = i32(p + i * 4);
    return HC_OK;
}

HcStatus hc_map_triangle_at(const HcMapGeometryPage *page, uint32_t index, uint32_t out[6]) {
    const uint8_t *p;
    unsigned i;
    if (!page || !page->triangles || !out || index >= page->triangle_count) return HC_INVALID_ARGUMENT;
    p = page->triangles + (size_t)index * page->triangle_stride;
    if (page->triangle_stride == HC_MAP_TRIANGLE_COMPACT_BYTES) {
        for (i = 0; i < 3; ++i) out[i] = u16(p + i * 2);
        out[3] = page->bsp;
        out[4] = u16(p + 6);
        out[5] = page->first + index;
    } else if (page->triangle_stride == HC_MAP_QUAD_COMPACT_BYTES) {
        for (i = 0; i < 3; ++i) out[i] = u16(p + i * 2);
        out[3] = page->bsp;
        out[4] = u16(p + 8);
        out[5] = page->first + u16(p + 10);
    } else {
        for (i = 0; i < 6; ++i) out[i] = u32(p + i * 4);
    }
    return HC_OK;
}

HcStatus hc_map_quad_at(const HcMapGeometryPage *page, uint32_t index, uint32_t out[6]) {
    const uint8_t *p;
    unsigned i;
    if (!page || !page->triangles || !out || index >= page->triangle_count) return HC_INVALID_ARGUMENT;
    p = page->triangles + (size_t)index * page->triangle_stride;
    if (page->triangle_stride == HC_MAP_QUAD_COMPACT_BYTES) {
        for (i = 0; i < 6; ++i) out[i] = u16(p + i * 2);
    } else if (page->triangle_stride == HC_MAP_TRIANGLE_COMPACT_BYTES) {
        out[0] = u16(p);
        out[1] = u16(p + 2);
        out[2] = u16(p + 4);
        out[3] = out[2];
        out[4] = u16(p + 6);
        out[5] = index;
    } else if (page->triangle_stride == HC_MAP_TRIANGLE_BYTES) {
        out[0] = u32(p);
        out[1] = u32(p + 4);
        out[2] = u32(p + 8);
        out[3] = out[2];
        out[4] = u32(p + 16);
        out[5] = index;
    } else {
        return HC_INTEGRITY;
    }
    return HC_OK;
}

static HcStatus open_table(const HcMapEntry *entry, const void *data, size_t bytes,
                           uint32_t kind, const char magic[4], uint32_t stride, HcMapTable *out) {
    const uint8_t *p = data;
    HcStatus status;
    if (!entry || entry->kind != kind || !out) return HC_INVALID_ARGUMENT;
    status = hc_map_validate_section(entry, data, bytes);
    if (status != HC_OK) return status;
    if (bytes < 16 || memcmp(p, magic, 4) || u32(p + 4) != 1 || u32(p + 8) != entry->count ||
        u32(p + 12) != stride || (uint64_t)16 + (uint64_t)entry->count * stride != bytes)
        return HC_INTEGRITY;
    out->records = p + 16;
    out->count = entry->count;
    out->stride = stride;
    return HC_OK;
}

HcStatus hc_map_spawns_open(const HcMapEntry *entry, const void *data, size_t bytes, HcMapTable *out) {
    HcMapTable table;
    HcStatus status;
    uint32_t i, slayer = 0;
    if (!out) return HC_INVALID_ARGUMENT;
    status = open_table(entry, data, bytes, HC_MAP_SPAWNS, "HCSN", HC_MAP_SPAWN_BYTES, &table);
    if (status != HC_OK) return status;
    for (i = 0; i < table.count; ++i) {
        const uint8_t *p = table.records + (size_t)i * HC_MAP_SPAWN_BYTES;
        if (u32(p + 12) != i || i16(p + 20) < -1 || (u16(p + 30) & ~HC_MAP_SPAWN_SLAYER))
            return HC_INTEGRITY;
        slayer += u16(p + 30) != 0;
    }
    if (!slayer) return HC_MISSING_SOURCE;
    *out = table;
    return HC_OK;
}

HcStatus hc_map_spawn_at(const HcMapTable *table, uint32_t index, HcMapSpawn *out) {
    const uint8_t *p;
    HcMapSpawn spawn;
    unsigned i;
    if (!table || !table->records || table->stride != HC_MAP_SPAWN_BYTES || !out || index >= table->count)
        return HC_INVALID_ARGUMENT;
    p = table->records + (size_t)index * HC_MAP_SPAWN_BYTES;
    for (i = 0; i < 3; ++i) spawn.position[i] = i32(p + i * 4);
    spawn.source_index = u32(p + 12);
    spawn.yaw = u16(p + 16);
    spawn.team = i16(p + 18);
    spawn.bsp = i16(p + 20);
    for (i = 0; i < 4; ++i) spawn.types[i] = i16(p + 22 + i * 2);
    spawn.flags = u16(p + 30);
    *out = spawn;
    return HC_OK;
}

HcStatus hc_map_materials_open(const HcMapEntry *entry, const void *data, size_t bytes, HcMapTable *out) {
    HcMapTable table;
    HcStatus status;
    uint32_t i;
    if (!out) return HC_INVALID_ARGUMENT;
    status = open_table(entry, data, bytes, HC_MAP_MATERIALS, "HCMT", 40, &table);
    if (status != HC_OK) return status;
    for (i = 0; i < table.count; ++i) {
        const uint8_t *p = table.records + (size_t)i * 40;
        uint32_t flags = u32(p + 36);
        if (u32(p) != entry->bsp || u32(p + 4) != i || flags & ~7u ||
            (flags & HC_MAP_MATERIAL_TWO_SIDED && !(flags & HC_MAP_MATERIAL_SIDEDNESS_PRESENT)))
            return HC_INTEGRITY;
    }
    *out = table;
    return HC_OK;
}

HcStatus hc_map_material_at(const HcMapTable *table, uint32_t index, HcMapMaterial *out) {
    const uint8_t *p;
    HcMapMaterial m;
    if (!table || !table->records || table->stride != 40 || !out || index >= table->count)
        return HC_INVALID_ARGUMENT;
    p = table->records + (size_t)index * 40;
    m.bsp = u32(p);
    m.material = u32(p + 4);
    m.first_surface = u32(p + 8);
    m.surfaces = u32(p + 12);
    m.shader = u32(p + 16);
    m.shader_class = u32(p + 20);
    m.base_bitmap = u32(p + 24);
    m.lightmap_bitmap = u32(p + 28);
    m.lightmap_image = u32(p + 32);
    m.flags = u32(p + 36);
    *out = m;
    return HC_OK;
}

HcStatus hc_map_scenario_block(const HcMapEntry *entry, const void *data, size_t bytes,
                               uint32_t id, HcMapScenarioBlock *out) {
    const uint8_t *p = data;
    HcStatus status;
    HcMapScenarioBlock result = {0};
    size_t cursor = 16;
    uint32_t i;
    uint64_t total = 0;
    if (!entry || entry->kind != HC_MAP_SCENARIO || !out) return HC_INVALID_ARGUMENT;
    status = hc_map_validate_section(entry, data, bytes);
    if (status != HC_OK) return status;
    if (bytes < cursor || memcmp(p, "HCSR", 4) || u32(p + 4) != 1 || u32(p + 8) != entry->count)
        return HC_INTEGRITY;
    for (i = 0; i < entry->count; ++i) {
        uint32_t count, stride, crc;
        uint64_t size, padded;
        if (bytes - cursor < 16 || u32(p + cursor) != i) return HC_INTEGRITY;
        count = u32(p + cursor + 4);
        stride = u32(p + cursor + 8);
        crc = u32(p + cursor + 12);
        cursor += 16;
        size = (uint64_t)count * stride;
        if (!stride || size > bytes - cursor) return HC_INTEGRITY;
        padded = (size + 3u) & ~(uint64_t)3u;
        if (padded > bytes - cursor || hc_map_crc32(p + cursor, (size_t)size) != crc ||
            !zeros(p + cursor + (size_t)size, (size_t)(padded - size))) return HC_INTEGRITY;
        total += count;
        if (i == id) result = (HcMapScenarioBlock){p + cursor, i, count, stride};
        cursor += (size_t)padded;
    }
    if (cursor != bytes || total != u32(p + 12)) return HC_INTEGRITY;
    if (!result.records) return HC_MISSING_SOURCE;
    *out = result;
    return HC_OK;
}

HcStatus hc_map_pickups_open(const HcMapEntry *entry, const void *data, size_t bytes, HcMapPickupTable *out) {
    const uint8_t *p = data;
    HcMapPickupTable table;
    HcStatus status;
    uint32_t i;
    if (!entry || entry->kind != HC_MAP_PICKUPS || !out) return HC_INVALID_ARGUMENT;
    status = hc_map_validate_section(entry, data, bytes);
    if (status != HC_OK) return status;
    if (bytes < 24 || memcmp(p, "HCPK", 4) || u32(p + 4) != 1 || u32(p + 8) != entry->count ||
        u32(p + 12) != HC_MAP_PICKUP_BYTES || u32(p + 20) != HC_MAP_ITEM_BYTES)
        return HC_INTEGRITY;
    table.count = entry->count;
    table.item_count = u32(p + 16);
    if ((uint64_t)24 + (uint64_t)table.count * HC_MAP_PICKUP_BYTES +
        (uint64_t)table.item_count * HC_MAP_ITEM_BYTES != bytes) return HC_INTEGRITY;
    table.pickups = p + 24;
    table.items = table.pickups + (size_t)table.count * HC_MAP_PICKUP_BYTES;
    for (i = 0; i < table.count; ++i) {
        const uint8_t *record = table.pickups + (size_t)i * HC_MAP_PICKUP_BYTES;
        uint32_t collection = u32(record + 20), first = u32(record + 24), count = u32(record + 28), j;
        if (u32(record + 12) != i || (u16(record + 48) & ~HC_MAP_SPAWN_SLAYER) ||
            u16(record + 50) || first > table.item_count || count > table.item_count - first ||
            (collection == UINT32_MAX && (first || count))) return HC_INTEGRITY;
        for (j = 0; j < count; ++j) {
            const uint8_t *item = table.items + (size_t)(first + j) * HC_MAP_ITEM_BYTES;
            if (u32(item) != collection || u32(item + 4) != j) return HC_INTEGRITY;
        }
    }
    for (i = 0; i < table.item_count; ++i) {
        const uint8_t *record = table.items + (size_t)i * HC_MAP_ITEM_BYTES;
        uint32_t weight = u32(record + 16), magnitude = weight & 0x7fffffffu;
        if (magnitude >= 0x7f800000u || (magnitude && weight >> 31)) return HC_INTEGRITY;
    }
    *out = table;
    return HC_OK;
}

HcStatus hc_map_pickup_at(const HcMapPickupTable *table, uint32_t index, HcMapPickup *out) {
    const uint8_t *p;
    HcMapPickup pickup;
    unsigned i;
    if (!table || !table->pickups || !out || index >= table->count) return HC_INVALID_ARGUMENT;
    p = table->pickups + (size_t)index * HC_MAP_PICKUP_BYTES;
    for (i = 0; i < 3; ++i) pickup.position[i] = i32(p + i * 4);
    pickup.source_index = u32(p + 12);
    pickup.flags = u32(p + 16);
    pickup.collection = u32(p + 20);
    pickup.first_item = u32(p + 24);
    pickup.items = u32(p + 28);
    pickup.yaw = u16(p + 32);
    pickup.team = i16(p + 34);
    pickup.spawn_time = i16(p + 36);
    pickup.collection_spawn_time = i16(p + 38);
    for (i = 0; i < 4; ++i) pickup.types[i] = i16(p + 40 + i * 2);
    pickup.selector_flags = u16(p + 48);
    *out = pickup;
    return HC_OK;
}

HcStatus hc_map_item_at(const HcMapPickupTable *table, uint32_t index, HcMapItem *out) {
    const uint8_t *p;
    if (!table || !table->items || !out || index >= table->item_count) return HC_INVALID_ARGUMENT;
    p = table->items + (size_t)index * HC_MAP_ITEM_BYTES;
    *out = (HcMapItem){u32(p), u32(p + 4), u32(p + 8), u32(p + 12), u32(p + 16)};
    return HC_OK;
}

HcStatus hc_map_flags_open(const HcMapEntry *entry, const void *data, size_t bytes, HcMapTable *out) {
    HcMapTable table;
    HcStatus status;
    uint32_t i;
    if (!out) return HC_INVALID_ARGUMENT;
    status = open_table(entry, data, bytes, HC_MAP_NETGAME_FLAGS, "HCNF", HC_MAP_FLAG_BYTES, &table);
    if (status != HC_OK) return status;
    for (i = 0; i < table.count; ++i) {
        const uint8_t *p = table.records + (size_t)i * HC_MAP_FLAG_BYTES;
        if (u32(p + 12) != i || u16(p + 26)) return HC_INTEGRITY;
    }
    *out = table;
    return HC_OK;
}

HcStatus hc_map_flag_at(const HcMapTable *table, uint32_t index, HcMapFlag *out) {
    const uint8_t *p;
    HcMapFlag flag;
    unsigned i;
    if (!table || !table->records || table->stride != HC_MAP_FLAG_BYTES || !out || index >= table->count)
        return HC_INVALID_ARGUMENT;
    p = table->records + (size_t)index * HC_MAP_FLAG_BYTES;
    for (i = 0; i < 3; ++i) flag.position[i] = i32(p + i * 4);
    flag.source_index = u32(p + 12);
    flag.weapon_group = u32(p + 16);
    flag.yaw = u16(p + 20);
    flag.type = i16(p + 22);
    flag.usage_id = i16(p + 24);
    *out = flag;
    return HC_OK;
}

HcStatus hc_map_ctf_bases(const HcMapTable *table, HcMapFlag out[2]) {
    if (!table || !table->records || table->stride != HC_MAP_FLAG_BYTES || !out) return HC_INVALID_ARGUMENT;
    HcMapFlag bases[2];
    unsigned teams = 0;
    for (uint32_t i = 0; i < table->count; ++i) {
        HcMapFlag row;
        HcStatus status = hc_map_flag_at(table,i,&row);
        if (status != HC_OK) return status;
        if (row.type != HC_MAP_FLAG_CTF || row.usage_id < 0 || row.usage_id >= 2 ||
            (teams & (1u << row.usage_id))) continue;
        bases[row.usage_id] = row;
        teams |= 1u << row.usage_id;
    }
    if (teams != 3) return HC_MISSING_SOURCE;
    memcpy(out,bases,sizeof(bases));
    return HC_OK;
}

static const uint8_t *teleport_target(const HcMapTable *table, int16_t usage_id) {
    for (uint32_t i = 0; i < table->count; ++i) {
        const uint8_t *row = table->records + (size_t)i * HC_MAP_FLAG_BYTES;
        if (i16(row + 22) == HC_MAP_TELEPORT_TO && (usage_id == -1 || i16(row + 24) == usage_id))
            return row;
    }
    return NULL;
}

HcStatus hc_map_teleporters(const HcMapTable *table, HcMapTeleporter *out, size_t capacity, size_t *count) {
    size_t entries = 0;
    if (!table || !table->records || table->stride != HC_MAP_FLAG_BYTES || !count || (!out && capacity))
        return HC_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < table->count; ++i) {
        const uint8_t *row = table->records + (size_t)i * HC_MAP_FLAG_BYTES;
        if (i16(row + 22) != HC_MAP_TELEPORT_FROM) continue;
        if (++entries == UINT16_MAX || (out && entries > capacity)) return HC_CAPACITY;
        if (!teleport_target(table, i16(row + 24))) return HC_MISSING_SOURCE;
    }
    if (out) {
        size_t index = 0;
        for (uint32_t i = 0; i < table->count; ++i) {
            const uint8_t *row = table->records + (size_t)i * HC_MAP_FLAG_BYTES;
            if (i16(row + 22) != HC_MAP_TELEPORT_FROM) continue;
            const uint8_t *exit = teleport_target(table, i16(row + 24));
            for (unsigned axis = 0; axis < 3; ++axis) {
                out[index].entrance[axis] = i32(row + 4 * axis);
                out[index].exit[axis] = i32(exit + 4 * axis);
            }
            out[index++].yaw_delta = (uint16_t)(u16(exit + 20) - u16(row + 20));
        }
    }
    *count = entries;
    return HC_OK;
}

HcStatus hc_map_objects_open(const HcMapEntry *entry, const void *data, size_t bytes, HcMapTable *out) {
    HcMapTable table;
    HcStatus status;
    uint32_t i, kind = 0, next = 0;
    if (!out) return HC_INVALID_ARGUMENT;
    status = open_table(entry, data, bytes, HC_MAP_OBJECTS, "HCOP", HC_MAP_OBJECT_BYTES, &table);
    if (status != HC_OK) return status;
    for (i = 0; i < table.count; ++i) {
        const uint8_t *p = table.records + (size_t)i * HC_MAP_OBJECT_BYTES;
        uint32_t row_kind = u32(p + 16);
        if (row_kind < kind || row_kind >= HC_MAP_OBJECT_KINDS || u32(p + 36) & ~7u ||
            i16(p + 46) < -1 || (u32(p + 20) == UINT32_MAX) != (u32(p + 24) == UINT32_MAX))
            return HC_INTEGRITY;
        if (row_kind != kind) {
            kind = row_kind;
            next = 0;
        }
        if (u32(p + 12) != next++) return HC_INTEGRITY;
    }
    *out = table;
    return HC_OK;
}

HcStatus hc_map_object_at(const HcMapTable *table, uint32_t index, HcMapObject *out) {
    const uint8_t *p;
    HcMapObject object;
    unsigned i;
    if (!table || !table->records || table->stride != HC_MAP_OBJECT_BYTES || !out || index >= table->count)
        return HC_INVALID_ARGUMENT;
    p = table->records + (size_t)index * HC_MAP_OBJECT_BYTES;
    for (i = 0; i < 3; ++i) {
        object.position[i] = i32(p + i * 4);
        object.rotation[i] = u16(p + 40 + i * 2);
    }
    object.source_index = u32(p + 12);
    object.kind = u32(p + 16);
    object.datum = u32(p + 20);
    object.tag_class = u32(p + 24);
    object.not_placed = u32(p + 28);
    object.spawn_flags = u32(p + 32);
    object.fields_present = u32(p + 36);
    object.palette = i16(p + 46);
    object.name = i16(p + 48);
    object.desired_permutation = i16(p + 50);
    object.multiplayer_team = i16(p + 52);
    object.bsp_indices = u16(p + 54);
    *out = object;
    return HC_OK;
}

HcStatus hc_map_texture_index_size(const void *data, size_t bytes, const HcMapBankLimits *limits, uint32_t *out) {
    const uint8_t *p = data;
    HcStatus status;
    if (!p || !limits || !out) return HC_INVALID_ARGUMENT;
    if (bytes < HC_MAP_TEXTURE_HEADER_BYTES || memcmp(p, "HCTEX001", 8) || u32(p + 8) != 1)
        return HC_INTEGRITY;
    status = validate_index_size(u32(p + 12), HC_MAP_TEXTURE_HEADER_BYTES, HC_MAP_TEXTURE_ENTRY_BYTES,
                                 u32(p + 16), u32(p + 20), limits);
    if (status != HC_OK) return status;
    *out = u32(p + 16);
    return HC_OK;
}

static HcMapTexture decode_texture(const uint8_t *p) {
    HcMapTexture result = {{u32(p), u32(p + 4), u32(p + 8), u32(p + 12)},
                          u32(p + 16), u32(p + 20), u32(p + 24), u32(p + 28), u32(p + 32)};
    return result;
}

static int texture_compare(HcMapTextureKey a, HcMapTextureKey b) {
    if (a.datum != b.datum) return a.datum < b.datum ? -1 : 1;
    if (a.image != b.image) return a.image < b.image ? -1 : 1;
    if (a.face != b.face) return a.face < b.face ? -1 : 1;
    if (a.mip != b.mip) return a.mip < b.mip ? -1 : 1;
    return 0;
}

HcStatus hc_map_textures_open(const void *data, size_t bytes, size_t file_bytes, const HcMapBankLimits *limits,
                              HcMapTextures *out) {
    const uint8_t *p = data, *directory;
    HcMapTextures textures;
    HcMapTextureKey previous = {0};
    HcStatus status;
    size_t table_bytes;
    uint32_t i, last;
    if (!out) return HC_INVALID_ARGUMENT;
    status = hc_map_texture_index_size(data, bytes, limits, &textures.index_bytes);
    if (status != HC_OK) return status;
    if (bytes != textures.index_bytes || file_bytes != u32(p + 20) || u32(p + 28)) return HC_INTEGRITY;
    textures.index = p;
    textures.file_bytes = u32(p + 20);
    textures.entries = u32(p + 12);
    memcpy(textures.source.sha256, p + 32, 32);
    directory = p + HC_MAP_TEXTURE_HEADER_BYTES;
    table_bytes = (size_t)textures.entries * HC_MAP_TEXTURE_ENTRY_BYTES;
    if (hc_map_crc32(directory, table_bytes) != u32(p + 24) ||
        !zeros(directory + table_bytes, bytes - HC_MAP_TEXTURE_HEADER_BYTES - table_bytes))
        return HC_INTEGRITY;
    last = textures.index_bytes;
    for (i = 0; i < textures.entries; ++i) {
        const uint8_t *raw = directory + (size_t)i * HC_MAP_TEXTURE_ENTRY_BYTES;
        HcMapTexture entry = decode_texture(raw);
        uint64_t pixels = (uint64_t)entry.width * entry.height;
        uint64_t end = align_sector((uint64_t)entry.offset + entry.bytes);
        if (!entry.width || !entry.height || pixels > UINT32_MAX / 4u || pixels * 4 != entry.bytes ||
            entry.offset != last || end > textures.file_bytes || u32(raw + 36) ||
            (i && texture_compare(previous, entry.key) >= 0)) return HC_INTEGRITY;
        previous = entry.key;
        last = (uint32_t)end;
    }
    if (last != textures.file_bytes) return HC_INTEGRITY;
    *out = textures;
    return HC_OK;
}

HcStatus hc_map_texture_find(const HcMapTextures *textures, HcMapTextureKey key, HcMapTexture *out) {
    uint32_t low = 0, high;
    if (!textures || !textures->index || !out) return HC_INVALID_ARGUMENT;
    high = textures->entries;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        HcMapTexture entry = decode_texture(textures->index + HC_MAP_TEXTURE_HEADER_BYTES +
                                             (size_t)middle * HC_MAP_TEXTURE_ENTRY_BYTES);
        int order = texture_compare(key, entry.key);
        if (!order) {
            *out = entry;
            return HC_OK;
        }
        if (order < 0) high = middle;
        else low = middle + 1;
    }
    return HC_MISSING_SOURCE;
}

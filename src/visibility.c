#include "hc/visibility.h"
#include <string.h>

static inline uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline uint32_t index_at(const uint8_t *data, uint32_t index, size_t stride) {
    const uint8_t *p = data + (size_t)index * stride;
    return stride == 2 ? (((uint32_t)p[0] << 8) | p[1]) : be32(p);
}

static inline uint32_t leaf_at(const HcVisibilityView *v, uint32_t leaf) {
    const uint8_t *p = v->data + v->leaf_offset;
    if (v->data[3] == '2')
        return p[leaf] == 255u ? 65535u : (uint32_t)p[leaf];
    p += (size_t)leaf * 2u;
    return ((uint32_t)p[0] << 8) | p[1];
}

static int overlap(const void *a, size_t an, const void *b, size_t bn) {
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    if (!an || !bn) return 0;
    if (an > UINTPTR_MAX - x || bn > UINTPTR_MAX - y) return 1;
    return x < y + bn && y < x + an;
}

static int section(const uint8_t *p, size_t bytes, uint32_t offset, uint64_t size, size_t *end) {
    size_t i;
    if ((offset & 15u) || offset < *end || offset > bytes || size > bytes - offset) return 0;
    for (i = *end; i < offset; ++i) if (p[i]) return 0;
    *end = offset + (size_t)size;
    return 1;
}

static inline void mark(uint8_t *bits, uint32_t id) {
    bits[id >> 3] |= (uint8_t)(1u << (id & 7u));
}

static inline int marked(const uint8_t *bits, uint32_t id) {
    return (bits[id >> 3] >> (id & 7u)) & 1u;
}

/* Hoisted stride surface-marking helper: avoids per-surface stride branch and multiply. */
static void mark_surface_span(uint8_t *out, const uint8_t *base, uint32_t first,
                              uint32_t count, int compact_u16) {
    if (compact_u16) {
        const uint8_t *p = base + (size_t)first * 2u;
        const uint8_t *const end = p + (size_t)count * 2u;
        for (; p != end; p += 2u) {
            const uint32_t id = ((uint32_t)p[0] << 8) | p[1];
            out[id >> 3] |= (uint8_t)(1u << (id & 7u));
        }
    } else {
        const uint8_t *p = base + (size_t)first * 4u;
        const uint8_t *const end = p + (size_t)count * 4u;
        for (; p != end; p += 4u) {
            const uint32_t id = be32(p);
            out[id >> 3] |= (uint8_t)(1u << (id & 7u));
        }
    }
}

HcStatus hc_visibility_open(const void *data, size_t bytes, const HcVisibilityLimits *limits,
                            uint8_t *scratch, size_t capacity, HcVisibilityView *out) {
    const uint8_t *p = data;
    HcVisibilityView v;
    uint32_t i, j, first = 0, last = 0;
    size_t end = 64, need, index_stride, leaf_stride;
    if (!data || !out || !limits) return HC_INVALID_ARGUMENT;
    if (bytes > limits->bytes) return HC_CAPACITY;
    if (bytes < 64 || bytes > UINT32_MAX || be32(p + 48) != bytes || be32(p + 60)) return HC_INTEGRITY;
    if (!memcmp(p, "HCV1", 4) && be32(p + 4) == 1) {
        index_stride = 4; leaf_stride = 2;
    } else if (!memcmp(p, "HCV2", 4) && be32(p + 4) == 2) {
        index_stride = 2; leaf_stride = 1;
    } else return HC_INTEGRITY;
    v.data = p; v.bytes = bytes; v.bsp = be32(p + 8); v.clusters = be32(p + 12);
    v.surfaces = be32(p + 16); v.leaves = be32(p + 20); v.words = be32(p + 24);
    v.memberships = be32(p + 28); v.pvs_offset = be32(p + 32); v.leaf_offset = be32(p + 36);
    v.csr_offset = be32(p + 40); v.member_offset = be32(p + 44);
    v.always_offset = be32(p + 52); v.always_count = be32(p + 56);
    if (!v.clusters || v.clusters > 65535 || !v.surfaces || !v.leaves ||
        v.words != (v.clusters + 31) / 32 || v.always_count > v.surfaces ||
        (index_stride == 2 && (v.clusters > 255 || v.surfaces > 65536))) return HC_INTEGRITY;
    if (v.clusters > limits->clusters || v.surfaces > limits->surfaces ||
        v.leaves > limits->leaves || v.memberships > limits->memberships) return HC_CAPACITY;
    if (!section(p, bytes, v.pvs_offset, (uint64_t)v.clusters * v.words * 4, &end) ||
        !section(p, bytes, v.leaf_offset, (uint64_t)v.leaves * leaf_stride, &end) ||
        !section(p, bytes, v.csr_offset, (uint64_t)v.clusters * 8, &end) ||
        !section(p, bytes, v.member_offset, (uint64_t)v.memberships * index_stride, &end) ||
        !section(p, bytes, v.always_offset, (uint64_t)v.always_count * index_stride, &end) || end != bytes)
        return HC_INTEGRITY;
    need = (size_t)(v.surfaces >> 3) + ((v.surfaces & 7u) != 0u);
    if (capacity < need) return HC_CAPACITY;
    if (!scratch || overlap(p, bytes, scratch, need) || overlap(out, sizeof(*out), p, bytes) ||
        overlap(out, sizeof(*out), scratch, need) || overlap(scratch, need, limits, sizeof(*limits)) ||
        overlap(out, sizeof(*out), limits, sizeof(*limits))) return HC_INVALID_ARGUMENT;
    memset(scratch, 0, need);
    for (i = 0; i < v.clusters; ++i) {
        const uint8_t *row = p + v.pvs_offset + (size_t)i * v.words * 4;
        uint32_t start = be32(p + v.csr_offset + (size_t)i * 8), count = be32(p + v.csr_offset + (size_t)i * 8 + 4);
        if (!(be32(row + (i >> 5) * 4) & (UINT32_C(1) << (i & 31u))) ||
            ((v.clusters & 31u) && (be32(row + (v.words - 1) * 4) >> (v.clusters & 31u)))) return HC_INTEGRITY;
        if (start != first || first > v.memberships || count > v.memberships - first) return HC_INTEGRITY;
        for (j = 0; j < count; ++j) {
            uint32_t id = index_at(p + v.member_offset, first + j, index_stride);
            if (id >= v.surfaces || (j && id <= last)) return HC_INTEGRITY;
            mark(scratch, id); last = id;
        }
        first += count;
    }
    if (first != v.memberships) return HC_INTEGRITY;
    for (i = 0; i < v.always_count; ++i) {
        uint32_t id = index_at(p + v.always_offset, i, index_stride);
        if (id >= v.surfaces || (i && id <= last) || marked(scratch, id)) return HC_INTEGRITY;
        mark(scratch, id); last = id;
    }
    for (i = 0; i < v.surfaces; ++i) if (!marked(scratch, i)) return HC_INTEGRITY;
    for (i = 0; i < v.leaves; ++i) {
        uint32_t cluster = leaf_at(&v, i);
        if (cluster != 65535 && cluster >= v.clusters) return HC_INTEGRITY;
    }
    *out = v;
    return HC_OK;
}

HcStatus hc_visibility_leaf_cluster(const HcVisibilityView *v, uint32_t leaf, uint32_t *out) {
    if (!v || !out || !v->data || leaf >= v->leaves) return HC_INVALID_ARGUMENT;
    if (overlap(out, sizeof(*out), v->data, v->bytes) || overlap(out, sizeof(*out), v, sizeof(*v)))
        return HC_INVALID_ARGUMENT;
    *out = leaf_at(v, leaf);
    return HC_OK;
}

HcStatus hc_visibility_cluster_mask(const HcVisibilityView *v, uint32_t cluster, uint8_t *out, size_t bytes) {
    size_t need;
    const uint8_t *row, *csr, *members;
    int compact_u16;
    if (!v || !v->data || !out || cluster >= v->clusters) return HC_INVALID_ARGUMENT;
    need = (size_t)(v->surfaces >> 3) + ((v->surfaces & 7u) != 0u);
    if (bytes < need) return HC_CAPACITY;
    if (overlap(out, need, v, sizeof(*v)) || overlap(out, need, v->data, v->bytes))
        return HC_INVALID_ARGUMENT;
    row = v->data + v->pvs_offset + (size_t)cluster * v->words * 4u;
    csr = v->data + v->csr_offset;
    members = v->data + v->member_offset;
    compact_u16 = v->data[3] == '2';
    memset(out, 0, need);
    for (uint32_t w = 0; w < v->words; ++w) {
        uint32_t word = be32(row + (size_t)w * 4u);
        uint32_t base = w << 5;
        while (word) {
            if (!(word & 0xFFFFu)) { word >>= 16; base += 16u; }
            if (!(word & 0xFFu))   { word >>= 8;  base += 8u;  }
            if (!(word & 0xFu))    { word >>= 4;  base += 4u;  }
            while ((word & 1u) == 0u) { word >>= 1; ++base; }
            if (base >= v->clusters) break;
            const uint8_t *entry = csr + (size_t)base * 8u;
            const uint32_t first = be32(entry);
            const uint32_t count = be32(entry + 4u);
            if (count) mark_surface_span(out, members, first, count, compact_u16);
            word >>= 1;
            ++base;
        }
    }
    if (v->always_count)
        mark_surface_span(out, v->data + v->always_offset, 0u, v->always_count, compact_u16);
    return HC_OK;
}

HcStatus hc_visibility_clusters_mask(const HcVisibilityView *v, const uint8_t *cluster_bits,
                                     size_t cluster_bytes, uint8_t *out, size_t bytes) {
    size_t need, need_clusters;
    const uint8_t *csr, *members;
    int compact_u16;
    if (!v || !v->data || !cluster_bits || !out) return HC_INVALID_ARGUMENT;
    need = (size_t)(v->surfaces >> 3) + ((v->surfaces & 7u) != 0u);
    need_clusters = (size_t)(v->clusters >> 3) + ((v->clusters & 7u) != 0u);
    if (bytes < need || cluster_bytes < need_clusters) return HC_CAPACITY;
    if (overlap(out, need, v, sizeof(*v)) || overlap(out, need, v->data, v->bytes) ||
        overlap(out, need, cluster_bits, need_clusters))
        return HC_INVALID_ARGUMENT;
    csr = v->data + v->csr_offset;
    members = v->data + v->member_offset;
    compact_u16 = v->data[3] == '2';
    memset(out, 0, need);
    for (size_t b = 0; b < need_clusters; ++b) {
        uint8_t mask = cluster_bits[b];
        if (!mask) continue;
        uint32_t cid = (uint32_t)(b << 3);
        while (mask) {
            if (mask & 1u) {
                if (cid >= v->clusters) break;
                const uint8_t *entry = csr + (size_t)cid * 8u;
                const uint32_t first = be32(entry);
                const uint32_t count = be32(entry + 4u);
                if (count) mark_surface_span(out, members, first, count, compact_u16);
            }
            mask >>= 1;
            ++cid;
        }
    }
    if (v->always_count)
        mark_surface_span(out, v->data + v->always_offset, 0u, v->always_count, compact_u16);
    return HC_OK;
}

HcStatus hc_visibility_scratch_bytes(const HcVisibilityView *v, size_t *out) {
    size_t surface, clusters;
    if (!v || !out || !v->data) return HC_INVALID_ARGUMENT;
    if (overlap(out, sizeof(*out), v, sizeof(*v)) || overlap(out, sizeof(*out), v->data, v->bytes))
        return HC_INVALID_ARGUMENT;
    surface = (size_t)(v->surfaces >> 3) + ((v->surfaces & 7u) != 0u);
    clusters = (size_t)(v->clusters >> 3) + ((v->clusters & 7u) != 0u);
    if (surface > SIZE_MAX - clusters) return HC_CAPACITY;
    *out = surface + clusters;
    return HC_OK;
}

HcStatus hc_visibility_union(const HcVisibilityView *v, const HcVisibilityClusterSet *sets,
    size_t views, uint8_t *scratch, size_t scratch_bytes, uint32_t *out, size_t capacity, uint32_t *required) {
    static const uint8_t pop4[16] = {0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4};
    size_t k, n, need, out_bytes, surface_bytes, cluster_bytes;
    uint8_t *visible;
    const uint8_t *csr, *members;
    int compact_u16;
    uint32_t i, j, count = 0;
    if (!v || !v->data || !sets || !required || views < 1 || views > 2 || (!out && capacity) ||
        capacity > SIZE_MAX / sizeof(*out)) return HC_INVALID_ARGUMENT;
    if (hc_visibility_scratch_bytes(v, &need) != HC_OK) return HC_INVALID_ARGUMENT;
    compact_u16 = v->data[3] == '2';
    surface_bytes = (size_t)(v->surfaces >> 3) + ((v->surfaces & 7u) != 0u);
    cluster_bytes = need - surface_bytes;
    out_bytes = capacity * sizeof(*out);
    if (scratch_bytes < need) return HC_CAPACITY;
    if (!scratch || overlap(scratch, need, v->data, v->bytes) || overlap(scratch, need, v, sizeof(*v)) ||
        overlap(scratch, need, sets, views * sizeof(*sets)) || overlap(scratch, need, out, out_bytes) ||
        overlap(scratch, need, required, sizeof(*required)) || overlap(out, out_bytes, v->data, v->bytes) ||
        overlap(out, out_bytes, v, sizeof(*v)) || overlap(out, out_bytes, sets, views * sizeof(*sets)) ||
        overlap(out, out_bytes, required, sizeof(*required)) || overlap(required, sizeof(*required), v->data, v->bytes) ||
        overlap(required, sizeof(*required), v, sizeof(*v)) || overlap(required, sizeof(*required), sets, views * sizeof(*sets)))
        return HC_INVALID_ARGUMENT;
    for (k = 0; k < views; ++k) {
        if (!sets[k].clusters || !sets[k].count || sets[k].count > v->clusters || sets[k].count > SIZE_MAX / 4)
            return HC_INVALID_ARGUMENT;
        if (overlap(scratch, need, sets[k].clusters, sets[k].count * 4) ||
            overlap(out, out_bytes, sets[k].clusters, sets[k].count * 4) ||
            overlap(required, sizeof(*required), sets[k].clusters, sets[k].count * 4))
            return HC_INVALID_ARGUMENT;
        for (n = 0; n < sets[k].count; ++n) if (sets[k].clusters[n] >= v->clusters) return HC_INVALID_ARGUMENT;
    }
    memset(scratch, 0, need);
    visible = scratch + surface_bytes;
    for (k = 0; k < views; ++k) for (n = 0; n < sets[k].count; ++n) {
        const uint8_t *row = v->data + v->pvs_offset + (size_t)sets[k].clusters[n] * v->words * 4u;
        for (i = 0; i < v->words; ++i) {
            uint32_t word = be32(row + (size_t)i * 4u);
            for (j = 0; j < 4u && (size_t)i * 4u + j < cluster_bytes; ++j)
                visible[(size_t)i * 4u + j] |= (uint8_t)(word >> (j * 8u));
        }
    }
    if (v->always_count)
        mark_surface_span(scratch, v->data + v->always_offset, 0u, v->always_count, compact_u16);
    csr = v->data + v->csr_offset;
    members = v->data + v->member_offset;
    for (size_t b = 0; b < cluster_bytes; ++b) {
        uint8_t mask = visible[b];
        if (!mask) continue;
        uint32_t cid = (uint32_t)(b << 3);
        while (mask) {
            if (mask & 1u) {
                if (cid >= v->clusters) break;
                const uint8_t *entry = csr + (size_t)cid * 8u;
                const uint32_t first = be32(entry);
                const uint32_t span = be32(entry + 4u);
                if (span) mark_surface_span(scratch, members, first, span, compact_u16);
            }
            mask >>= 1;
            ++cid;
        }
    }
    /* Byte-wise popcount (skips zero bytes, avoids per-bit shifts). */
    for (size_t b = 0; b < surface_bytes; ++b) {
        const uint8_t mask = scratch[b];
        if (mask) count += (uint32_t)pop4[mask & 15u] + pop4[mask >> 4];
    }
    if (count > capacity) {
        *required = count;
        return HC_CAPACITY;
    }
    count = 0;
    for (size_t b = 0; b < surface_bytes; ++b) {
        uint8_t mask = scratch[b];
        if (!mask) continue;
        uint32_t sid = (uint32_t)(b << 3);
        while (mask) {
            if (mask & 1u) out[count++] = sid;
            mask >>= 1;
            ++sid;
        }
    }
    *required = count;
    return HC_OK;
}

#ifndef HC_VISIBILITY_H
#define HC_VISIBILITY_H
#include "hc/core.h"

/* Created only by open; do not construct or modify view fields. The byte
   storage must remain alive and immutable for every query.
   Hash/provenance binding and matching collision leaves are caller obligations. */
typedef struct {
    const uint8_t *data;
    size_t bytes;
    uint32_t bsp, clusters, surfaces, leaves, words, memberships;
    uint32_t pvs_offset, leaf_offset, csr_offset, member_offset;
    uint32_t always_offset, always_count;
} HcVisibilityView;
typedef struct { const uint32_t *clusters; size_t count; } HcVisibilityClusterSet;
typedef struct { size_t bytes; uint32_t clusters, surfaces, leaves, memberships; } HcVisibilityLimits;

/* Scratch requires ceil(surfaces/8) bytes and may change on failure. All other
   outputs remain unchanged on failure. Storage/scratch/output must be disjoint.
   Validates every section, CSR, PVS bit and complete surface coverage. */
HcStatus hc_visibility_open(const void *, size_t, const HcVisibilityLimits *, uint8_t *, size_t, HcVisibilityView *);
/* Unassigned leaves return 65535 explicitly; no cluster is guessed. */
HcStatus hc_visibility_leaf_cluster(const HcVisibilityView *, uint32_t, uint32_t *);
/* Exact single-cluster static surface mask, least-significant bit first.
   Includes unowned surfaces. Output requires ceil(surfaces/8) disjoint bytes. */
HcStatus hc_visibility_cluster_mask(const HcVisibilityView *, uint32_t, uint8_t *, size_t);
/* Exact surface mask for an explicit cluster bitset (least-significant bit first,
   cluster c = bit (c & 7) of cluster_bits[c >> 3]). Includes unowned surfaces.
   Output requires ceil(surfaces/8) disjoint bytes. */
HcStatus hc_visibility_clusters_mask(const HcVisibilityView *, const uint8_t *, size_t, uint8_t *, size_t);
/* One or two nonempty boundary-cluster sets. Sorted exact surface union;
   capacity failure writes only required_count, never a partial ID list.
   Scratch size is returned by scratch_bytes. No dynamic portals are applied.
   Each view set contains at most clusters entries (duplicates are permitted). */
HcStatus hc_visibility_scratch_bytes(const HcVisibilityView *, size_t *);
HcStatus hc_visibility_union(const HcVisibilityView *, const HcVisibilityClusterSet *,
    size_t, uint8_t *, size_t, uint32_t *, size_t, uint32_t *);
#endif

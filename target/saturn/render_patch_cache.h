#ifndef HC_SATURN_RENDER_PATCH_CACHE_H
#define HC_SATURN_RENDER_PATCH_CACHE_H

#include "hc/render_patch_bank.h"
#include "map_render.h"
#include "scene_transaction.h"

typedef struct {
    const HcRenderPatchBank *bank;
    HcSaturnMapRead read;
    void *read_context;
    uint8_t *sector, *needed;
    uint16_t *patch_slot, *slot_patch;
    uint32_t slots, cursor, sector_offset, vram_offset;
#ifdef HC_NEAR32
    uint32_t previous_evictions;
    uint8_t reuse_window;
    const uint8_t *verified_high, *verified_low;
    uint32_t high_bytes;
#endif
    uint32_t uploads, sector_reads, evictions, validated_ram_bytes;
#ifdef HC_RENDER_WORLD_CLIP
    uint32_t clip_vram_offset;
#endif
    int first_sprite, proxy;
    uint8_t default_plane, resident;
} HcSaturnPatchCache;

size_t hc_saturn_patch_cache_workspace(const HcRenderPatchBank *, uint32_t slots);
/* Whole patch rows leave the requested later VDP1 bytes and sprite IDs free. */
uint32_t hc_saturn_patch_cache_fit(uint32_t patches, size_t later_bytes, unsigned later_sprites);
/* After persistent sprite allocation, before scene building. A failed
   allocation releases its own reservations. Work RAM is 4-byte aligned,
   disjoint from immutable indexes and exclusive until close. */
HcStatus hc_saturn_patch_cache_open(HcSaturnPatchCache *, const HcRenderPatchBank *,
                                   HcSaturnMapRead, void *, HcBuffer, uint32_t slots, uint8_t default_plane);
/* Requires all scenes quiescent and the cache allocation at the end of the
   sprite arena. Other resources allocated later must be released first. */
HcStatus hc_saturn_patch_cache_close(HcSaturnPatchCache *);
/* Loading screen operation for a bank that fits the reserved slots. The
   renderer must be quiescent. Successful fill releases the read source and
   batch binding uses only resident patches. */
HcStatus hc_saturn_patch_cache_prefill(HcSaturnPatchCache *);
/* Mark the verified RAM-backed payload prefix (bytes from bank->index_bytes) so
   reloads from immutable validated RAM skip redundant per-load CRC-32 checks. */
void hc_saturn_patch_cache_set_validated_bytes(HcSaturnPatchCache *, uint32_t verified_bytes);
/* Query active patch cache slot budget, residency flag, and eviction counter. */
uint32_t hc_saturn_patch_cache_active_budget(uint8_t *resident_out, uint32_t *evictions_out);
HcStatus hc_saturn_patch_style(void *, const HcMapMaterial *, uint32_t, jo_3d_polygon_attribute *);
HcStatus hc_saturn_patch_bind_batch(void *, jo_vdp1_command *, size_t);
/* All slots present in the current batch. Recheck IDs and slot bounds. */
HcStatus hc_saturn_patch_bind_ready(void *, jo_vdp1_command *, size_t);

#ifdef HC_RENDER_WORLD_CLIP
#include "world_clip.h"
enum { HC_SATURN_PATCHES_PER_CLIP_BATCH = 64 };
void hc_saturn_patch_clip_reset(void);
bool hc_saturn_patch_clip_has_slot(void);
bool hc_saturn_patch_clip_has_slots(unsigned need);
bool hc_saturn_patch_clip_mark(jo_vdp1_command *, const int32_t coordinates[4][2]);
bool hc_saturn_patch_clip_mark_bc(jo_vdp1_command *, const HcSaturnPatchCoordinate corners[4]);
#ifdef HC_NEAR32
void hc_saturn_patch_clip_depth(int32_t, int32_t, int32_t, int32_t, int32_t);
#endif
bool hc_saturn_patch_clip_mark_quad(jo_vdp1_command *, const HcSaturnPatchCoordinate corners[4]);
#endif

#endif

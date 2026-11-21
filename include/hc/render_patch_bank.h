#ifndef HC_RENDER_PATCH_BANK_H
#define HC_RENDER_PATCH_BANK_H

#include "hc/map_bank.h"

enum {
    HC_RENDER_PATCH_HEADER = 112, HC_RENDER_PATCH_WIDTH = 16, HC_RENDER_PATCH_HEIGHT = 8,
    HC_RENDER_PATCH_BYTES = 96, HC_RENDER_PATCH_PER_SECTOR = 21, HC_RENDER_NO_PATCH = 65535
};

typedef struct {
    const uint8_t *index;
    uint32_t index_bytes, file_bytes, bsps, surfaces, patches, references, checksums;
    uint8_t sector_crc;
} HcRenderPatchBank;

typedef struct { uint32_t sector_offset, patch_offset, crc32; uint8_t sector_crc; } HcRenderPatch;

HcStatus hc_render_patch_index_size(const void *, size_t, uint32_t *);
/* Both banks and their provenance must remain immutable while open.
   The map hash is the verified hash of the complete HCM file. */
HcStatus hc_render_patch_open(const void *, size_t, size_t, const HcMapBank *,
                              const HcHash *, HcRenderPatchBank *);
HcStatus hc_render_patch_find(const HcRenderPatchBank *, uint32_t bsp, uint32_t surface, uint16_t *);
HcStatus hc_render_patch_at(const HcRenderPatchBank *, uint16_t, HcRenderPatch *);
/* Validate a newly read sector before using any of its patch records. */
HcStatus hc_render_patch_validate_sector(const HcRenderPatchBank *, uint32_t offset, const void *, size_t);
HcStatus hc_render_patch_validate(const HcRenderPatch *, const void *, size_t);

#endif

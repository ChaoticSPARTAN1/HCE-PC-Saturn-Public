#include "hc/render_patch_bank.h"

#include <string.h>

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t sector_count(uint32_t patches)
{
    return (patches + HC_RENDER_PATCH_PER_SECTOR - 1u) / HC_RENDER_PATCH_PER_SECTOR;
}

HcStatus hc_render_patch_index_size(const void *data, size_t bytes, uint32_t *index_bytes)
{
    const uint8_t *p = data;
    uint32_t bsps, surfaces, patches, index, total, expected, sectors;
    if (!data || !index_bytes)
        return HC_INVALID_ARGUMENT;
    if (bytes < HC_RENDER_PATCH_HEADER || be32(p + 36) != 1)
        return HC_UNSUPPORTED_VERSION;
    const uint32_t version = be32(p + 8);
    if (!((version == 1 && !memcmp(p, "HCRP0001", 8)) ||
          (version == 2 && !memcmp(p, "HCRP0002", 8))))
        return HC_UNSUPPORTED_VERSION;
    bsps = be32(p + 16);
    surfaces = be32(p + 20);
    patches = be32(p + 24);
    index = be32(p + 28);
    total = be32(p + 32);
    if (!bsps || bsps > 32 || !surfaces || surfaces > (1u << 20) ||
        !patches || patches > surfaces || patches > HC_RENDER_NO_PATCH)
        return HC_CAPACITY;
    sectors = sector_count(patches);
    expected = HC_RENDER_PATCH_HEADER + (bsps + 1u) * 4u + ((surfaces * 2u + 3u) & ~3u) +
        (version == 2 ? sectors : patches) * 4u;
    expected = (expected + HC_MAP_SECTOR_BYTES - 1u) & ~(HC_MAP_SECTOR_BYTES - 1u);
    if (expected != index || total != expected + sectors * HC_MAP_SECTOR_BYTES)
        return HC_INTEGRITY;
    *index_bytes = index;
    return HC_OK;
}

HcStatus hc_render_patch_open(const void *data, size_t bytes, size_t total, const HcMapBank *map,
                              const HcHash *map_hash, HcRenderPatchBank *out)
{
    const uint8_t *p = data;
    HcRenderPatchBank bank;
    HcStatus status;
    if (!data || !map || !map_hash || !out)
        return HC_INVALID_ARGUMENT;
    status = hc_render_patch_index_size(data, bytes, &bank.index_bytes);
    if (status != HC_OK)
        return status;
    bank.index = p;
    bank.file_bytes = be32(p + 32);
    bank.bsps = be32(p + 16);
    bank.surfaces = be32(p + 20);
    bank.patches = be32(p + 24);
    bank.sector_crc = be32(p + 8) == 2;
    if (bytes != bank.index_bytes || total != bank.file_bytes || be32(p + 12) != map->map_index ||
        bank.bsps != map->bsps || bank.surfaces != map->triangles ||
        memcmp(p + 40, map->source.sha256, 32) || memcmp(p + 72, map_hash->sha256, 32))
        return HC_INTEGRITY;
    for (uint32_t i = 104; i < HC_RENDER_PATCH_HEADER; ++i)
        if (p[i])
            return HC_INTEGRITY;
    bank.references = HC_RENDER_PATCH_HEADER + (bank.bsps + 1u) * 4u;
    bank.checksums = (bank.references + bank.surfaces * 2u + 3u) & ~3u;
    if (be32(p + HC_RENDER_PATCH_HEADER) || be32(p + HC_RENDER_PATCH_HEADER + bank.bsps * 4u) != bank.surfaces)
        return HC_INTEGRITY;
    for (uint32_t i = 0; i < bank.bsps; ++i) {
        HcMapEntry entry;
        uint32_t start = be32(p + HC_RENDER_PATCH_HEADER + i * 4u);
        uint32_t end = be32(p + HC_RENDER_PATCH_HEADER + (i + 1u) * 4u);
        status = hc_map_find(map, HC_MAP_VISIBILITY, i, 0, &entry);
        if (status != HC_OK || end <= start || end > bank.surfaces || end - start != entry.count)
            return HC_INTEGRITY;
    }
    for (uint32_t i = 0; i < bank.surfaces; ++i) {
        uint16_t id = be16(p + bank.references + i * 2u);
        if (id != HC_RENDER_NO_PATCH && id >= bank.patches)
            return HC_INTEGRITY;
    }
    for (uint32_t i = bank.references + bank.surfaces * 2u; i < bank.checksums; ++i)
        if (p[i])
            return HC_INTEGRITY;
    uint32_t checksums = bank.sector_crc ? sector_count(bank.patches) : bank.patches;
    for (uint32_t i = bank.checksums + checksums * 4u; i < bank.index_bytes; ++i)
        if (p[i])
            return HC_INTEGRITY;
    *out = bank;
    return HC_OK;
}

HcStatus hc_render_patch_find(const HcRenderPatchBank *bank, uint32_t bsp, uint32_t surface, uint16_t *out)
{
    uint32_t first, count;
    uint16_t id;
    if (!bank || !bank->index || !out || bsp >= bank->bsps)
        return HC_INVALID_ARGUMENT;
    first = be32(bank->index + HC_RENDER_PATCH_HEADER + bsp * 4u);
    count = be32(bank->index + HC_RENDER_PATCH_HEADER + (bsp + 1u) * 4u) - first;
    if (surface >= count)
        return HC_INVALID_ARGUMENT;
    id = be16(bank->index + bank->references + (first + surface) * 2u);
    if (id == HC_RENDER_NO_PATCH)
        return HC_NOT_READY;
    *out = id;
    return HC_OK;
}

HcStatus hc_render_patch_at(const HcRenderPatchBank *bank, uint16_t id, HcRenderPatch *out)
{
    if (!bank || !bank->index || !out || id >= bank->patches)
        return HC_INVALID_ARGUMENT;
    *out = (HcRenderPatch){
        bank->index_bytes + (id / HC_RENDER_PATCH_PER_SECTOR) * HC_MAP_SECTOR_BYTES,
        (id % HC_RENDER_PATCH_PER_SECTOR) * HC_RENDER_PATCH_BYTES,
        bank->sector_crc ? 0 : be32(bank->index + bank->checksums + id * 4u),
        bank->sector_crc
    };
    return HC_OK;
}

HcStatus hc_render_patch_validate_sector(const HcRenderPatchBank *bank, uint32_t offset,
                                         const void *data, size_t bytes)
{
    if (!bank || !bank->index || !data || bytes != HC_MAP_SECTOR_BYTES ||
        offset < bank->index_bytes || offset >= bank->file_bytes || offset % HC_MAP_SECTOR_BYTES)
        return HC_INVALID_ARGUMENT;
    if (!bank->sector_crc) return HC_OK;
    const uint32_t sector = (offset - bank->index_bytes) / HC_MAP_SECTOR_BYTES;
    const uint32_t expected = be32(bank->index + bank->checksums + sector * 4u);
    return hc_map_crc32(data, bytes) == expected ? HC_OK : HC_INTEGRITY;
}

HcStatus hc_render_patch_validate(const HcRenderPatch *patch, const void *data, size_t bytes)
{
    const uint8_t *p = data;
    if (!patch || !p)
        return HC_INVALID_ARGUMENT;
    if (bytes != HC_RENDER_PATCH_BYTES || (!patch->sector_crc && hc_map_crc32(data, bytes) != patch->crc32) ||
        be16(p) != 0 || be16(p + 30) != 0)
        return HC_INTEGRITY;
    for (uint32_t i = 32; i < HC_RENDER_PATCH_BYTES; ++i) {
        uint8_t high = p[i] >> 4, low = p[i] & 15u;
        if (high == 15 || low == 15 || (high && !(p[2u * high] & 128u)) ||
            (low && !(p[2u * low] & 128u)))
            return HC_INTEGRITY;
    }
    return HC_OK;
}

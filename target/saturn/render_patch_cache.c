#include "render_patch_cache.h"

#include <string.h>

enum { POOL_WIDTH = 384, PATCHES_PER_POOL_ROW = POOL_WIDTH * 2 / HC_RENDER_PATCH_BYTES };
enum {
    PATCH_WORKSPACE = 1, PATCH_SPRITES, PATCH_BATCH, PATCH_EVICTION, PATCH_READ,
    PATCH_INDEX, PATCH_SECTOR_CRC, PATCH_RECORD_CRC, PATCH_COMMAND, PATCH_SLOT
};
volatile uint32_t hc_render_patch_fault[5];

static void record_fault(unsigned operation, unsigned slots, unsigned patches,
                         unsigned argument, unsigned offset)
{
    hc_render_patch_fault[0] = operation;
    hc_render_patch_fault[1] = slots;
    hc_render_patch_fault[2] = patches;
    hc_render_patch_fault[3] = argument;
    hc_render_patch_fault[4] = offset;
}

#ifdef HC_RENDER_WORLD_CLIP
#include "world_clip.h"
enum {
    CLIP_PATCH_BYTES = HC_RENDER_PATCH_WIDTH * HC_RENDER_PATCH_HEIGHT / 2,
    CLIP_SPRITE_ROWS = (HC_SATURN_PATCHES_PER_CLIP_BATCH * CLIP_PATCH_BYTES + POOL_WIDTH * 2 - 1) / (POOL_WIDTH * 2),
    CLIP_PRIMITIVES = 768, CLIP_CACHE_COUNT = 64
};
_Static_assert(CLIP_SPRITE_ROWS * POOL_WIDTH * 2 >= HC_SATURN_PATCHES_PER_CLIP_BATCH * CLIP_PATCH_BYTES,
               "Clip sprite reservation must fit its last patch");
static HcSaturnPatchCoordinate clip_coordinates[CLIP_PRIMITIVES][4];
typedef struct {
    HcSaturnPatchCoordinate corners[4];
    uint32_t pixels[CLIP_PATCH_BYTES / sizeof(uint32_t)];
    uint16_t source_patch;
    uint8_t valid;
} ClipCacheEntry;
static ClipCacheEntry clip_cache[CLIP_CACHE_COUNT];
static uint32_t clip_batch[HC_SATURN_PATCHES_PER_CLIP_BATCH][CLIP_PATCH_BYTES / sizeof(uint32_t)];
static unsigned clip_count;

void hc_saturn_patch_clip_reset(void)
{
    clip_count = 0;
}

bool hc_saturn_patch_clip_mark(jo_vdp1_command *command, const int32_t coordinates[4][2])
{
    if (clip_count == CLIP_PRIMITIVES) return false;
    HcSaturnPatchCoordinate *out = clip_coordinates[clip_count];
    for (unsigned i = 0; i < 4; ++i) {
        const int32_t u = coordinates[i][0];
        const int32_t v = coordinates[i][1];
        const uint16_t c = v < 0 ? 0 : v >= 65536 ? 32768 : (uint16_t)(v / 2);
        const uint16_t b = u <= v ? 0 : u >= 65536 ? 32768 - c : (uint16_t)((u - v) / 2);
        out[i] = (HcSaturnPatchCoordinate){b,c};
    }
    command->reserved = (uint16_t)++clip_count;
    return true;
}
#endif

size_t hc_saturn_patch_cache_workspace(const HcRenderPatchBank *bank, uint32_t slots)
{
    if (!bank || !bank->index || !slots || slots > 4700u || slots > bank->patches)
        return 0;
    return HC_MAP_SECTOR_BYTES + 2u * (slots + bank->patches) + (bank->patches + 7u) / 8u;
}

uint32_t hc_saturn_patch_cache_fit(uint32_t patches, size_t later_bytes, unsigned later_sprites)
{
    size_t available = jo_sprite_free_memory();
    const size_t overhead = 1024u
#ifdef HC_RENDER_WORLD_CLIP
        + CLIP_SPRITE_ROWS * POOL_WIDTH * 2u
#endif
        ;
    unsigned ids = JO_MAX_SPRITE - jo_sprite_count();
    const unsigned fixed_ids = 1u
#ifdef HC_RENDER_WORLD_CLIP
        + 1u
#endif
        ;
    if (available < overhead || later_bytes > available - overhead ||
        ids < fixed_ids || later_sprites > ids - fixed_ids)
        return 0;
    available -= overhead + later_bytes;
    ids -= fixed_ids + later_sprites;
    size_t rows = available / (POOL_WIDTH * 2u);
    if (rows > (size_t)ids*255u) rows = (size_t)ids*255u;
    uint32_t slots = rows * PATCHES_PER_POOL_ROW;
    if (slots > 4700u) slots = 4700u;
    return slots < patches ? slots : patches;
}

HcStatus hc_saturn_patch_cache_open(HcSaturnPatchCache *out, const HcRenderPatchBank *bank,
                                   HcSaturnMapRead read, void *read_context, HcBuffer arena,
                                   uint32_t slots, uint8_t default_plane)
{
    HcSaturnPatchCache cache = {0};
    size_t required = hc_saturn_patch_cache_workspace(bank, slots);
    uint32_t remaining, offset = 0;
    if (!out || !read || !arena.data || ((uintptr_t)arena.data & 3u) ||
        default_plane > JO_3D_DUAL_PLANE || !required || hc_saturn_scene_is_building())
        return HC_INVALID_ARGUMENT;
    if (arena.capacity < required || hc_saturn_patch_cache_fit(slots, 0, 0) < slots) {
        record_fault(PATCH_WORKSPACE, slots, bank->patches, arena.capacity, jo_sprite_free_memory());
        return HC_CAPACITY;
    }
    cache.bank = bank;
    cache.read = read;
    cache.read_context = read_context;
    cache.sector = arena.data;
    cache.sector_offset = UINT32_MAX;
    cache.patch_slot = (uint16_t *)(cache.sector + HC_MAP_SECTOR_BYTES);
    cache.slot_patch = cache.patch_slot + bank->patches;
    cache.needed = (uint8_t *)(cache.slot_patch + slots);
    cache.slots = slots;
    cache.default_plane = default_plane;
    cache.first_sprite = jo_sprite_count();
    remaining = slots;
    while (remaining) {
        uint32_t rows = (remaining + PATCHES_PER_POOL_ROW - 1u) / PATCHES_PER_POOL_ROW;
        uint32_t span;
        int id;
        if (rows > 255)
            rows = 255;
        jo_img pool = {.width = POOL_WIDTH, .height = rows, .data = NULL};
        id = jo_sprite_add(&pool);
        if (id < 0)
            goto allocation_failed;
        if (remaining == slots)
            cache.vram_offset = (uint32_t)__jo_sprite_def[id].adr * 8u;
        if ((uint32_t)__jo_sprite_def[id].adr * 8u != cache.vram_offset + offset)
            goto allocation_failed;
        span = rows * PATCHES_PER_POOL_ROW;
        offset += span * HC_RENDER_PATCH_BYTES;
        remaining = span < remaining ? remaining - span : 0;
    }
#ifdef HC_RENDER_WORLD_CLIP
    jo_img clip = {.width = POOL_WIDTH, .height = CLIP_SPRITE_ROWS, .data = NULL};
    const int clip_sprite = jo_sprite_add(&clip);
    if (clip_sprite < 0)
        goto allocation_failed;
    cache.clip_vram_offset = (uint32_t)__jo_sprite_def[clip_sprite].adr * 8u;
    memset(clip_cache, 0, sizeof(clip_cache));
#endif
    cache.proxy = __jo_sprite_add_4bits(NULL, HC_RENDER_PATCH_WIDTH, HC_RENDER_PATCH_HEIGHT, 0);
    if (cache.proxy < 0)
        goto allocation_failed;
    memset(cache.patch_slot, 255, bank->patches * sizeof(*cache.patch_slot));
    memset(cache.slot_patch, 255, slots * sizeof(*cache.slot_patch));
    *out = cache;
    return HC_OK;

allocation_failed:
    record_fault(PATCH_SPRITES, slots, bank->patches, remaining, offset);
    if (jo_sprite_count() > cache.first_sprite)
        jo_sprite_free_from(cache.first_sprite);
    return HC_CAPACITY;
}

HcStatus hc_saturn_patch_cache_close(HcSaturnPatchCache *cache)
{
    if (!cache || !cache->bank)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || jo_sprite_count() != cache->proxy + 1)
        return HC_NOT_READY;
    jo_sprite_free_from(cache->first_sprite);
    memset(cache, 0, sizeof(*cache));
    return HC_OK;
}

HcStatus hc_saturn_patch_style(void *context, const HcMapMaterial *material, uint32_t surface,
                              jo_3d_polygon_attribute *out)
{
    HcSaturnPatchCache *cache = context;
    uint16_t patch;
    uint8_t plane;
    HcStatus status;
    if (!cache || !cache->bank || !material || !out)
        return HC_INVALID_ARGUMENT;
    status = hc_render_patch_find(cache->bank, material->bsp, surface, &patch);
    if (status != HC_OK)
        return status;
    plane = cache->default_plane;
    if (material->flags & HC_MAP_MATERIAL_SIDEDNESS_PRESENT)
        plane = material->flags & HC_MAP_MATERIAL_TWO_SIDED ? JO_3D_DUAL_PLANE : JO_3D_SINGLE_PLANE;
    *out = (jo_3d_polygon_attribute)JO_3D_ATTRIBUTE(
        plane, JO_3D_SORT_CENTER, cache->proxy, patch, JO_VDP1_NO_GOURAUD,
        JO_VDP1_COLOR_MODE_16_LOOKUP | JO_VDP1_END_CODE_DISABLE, JO_VDP1_SPRITE_NO_FLIP, JO_3D_NO_OPTION);
    return HC_OK;
}

static int needed(const HcSaturnPatchCache *cache, uint16_t id)
{
    return id != HC_RENDER_NO_PATCH && (cache->needed[id / 8u] & (1u << (id % 8u)));
}

static int proxy(uint16_t address, const jo_vdp1_command *command)
{
    return (command->ctrl & 15u) == JO_VDP1_CMD_DISTORTED_SPRITE &&
           command->srca == address;
}

static HcStatus load_patch(HcSaturnPatchCache *cache, uint16_t id)
{
    HcRenderPatch patch;
    const uint8_t *pixels;
    uint16_t evicted;
    uint32_t slot = cache->cursor;
    HcStatus status = hc_render_patch_at(cache->bank, id, &patch);
    if (status != HC_OK) {
        record_fault(PATCH_INDEX, cache->slots, cache->bank->patches, id, status);
        return status;
    }
    if (cache->sector_offset != patch.sector_offset) {
        HcBuffer buffer = {cache->sector, HC_MAP_SECTOR_BYTES, 0};
        cache->sector_offset = UINT32_MAX;
        status = cache->read(cache->read_context, patch.sector_offset, HC_MAP_SECTOR_BYTES, &buffer);
        if (status != HC_OK) {
            record_fault(PATCH_READ, cache->slots, cache->bank->patches, id, patch.sector_offset);
            return status;
        }
        if (buffer.data != cache->sector || buffer.used != HC_MAP_SECTOR_BYTES) {
            record_fault(PATCH_READ, cache->slots, cache->bank->patches, id, patch.sector_offset);
            return HC_IO_ERROR;
        }
        status = hc_render_patch_validate_sector(cache->bank, patch.sector_offset, cache->sector, buffer.used);
        if (status != HC_OK) {
            record_fault(PATCH_SECTOR_CRC, cache->slots, cache->bank->patches, id, patch.sector_offset);
            return status;
        }
        cache->sector_offset = patch.sector_offset;
        ++cache->sector_reads;
    }
    pixels = cache->sector + patch.patch_offset;
    status = hc_render_patch_validate(&patch, pixels, HC_RENDER_PATCH_BYTES);
    if (status != HC_OK) {
        record_fault(PATCH_RECORD_CRC, cache->slots, cache->bank->patches, id, patch.sector_offset);
        return status;
    }
    for (uint32_t i = 0; needed(cache, cache->slot_patch[slot]); ++i) {
        if (i >= cache->slots) {
            record_fault(PATCH_EVICTION, cache->slots, cache->bank->patches, id, slot);
            return HC_CAPACITY;
        }
        if (++slot == cache->slots)
            slot = 0;
    }
    evicted = cache->slot_patch[slot];
    jo_dma_copy(pixels, (void *)(JO_VDP1_VRAM + cache->vram_offset + slot * HC_RENDER_PATCH_BYTES),
                HC_RENDER_PATCH_BYTES);
    if (evicted != HC_RENDER_NO_PATCH) {
        cache->patch_slot[evicted] = HC_RENDER_NO_PATCH;
        ++cache->evictions;
    }
    cache->slot_patch[slot] = id;
    cache->patch_slot[id] = (uint16_t)slot;
    cache->cursor = slot + 1 == cache->slots ? 0 : slot + 1;
    ++cache->uploads;
    return HC_OK;
}

HcStatus hc_saturn_patch_cache_prefill(HcSaturnPatchCache *cache)
{
    if (!cache || !cache->bank || hc_saturn_scene_is_building())
        return HC_INVALID_ARGUMENT;
    if (cache->resident)
        return HC_OK;
    if (cache->slots < cache->bank->patches)
        return HC_CAPACITY;
    memset(cache->needed, 0, (cache->bank->patches + 7u) / 8u);
    for (uint32_t i = 0; i < cache->bank->patches; ++i) {
        HcStatus status;
        if (cache->patch_slot[i] != HC_RENDER_NO_PATCH)
            continue;
        status = load_patch(cache, (uint16_t)i);
        if (status != HC_OK)
            return status;
    }
    jo_dma_wait();
    cache->resident = 1;
    cache->read = NULL;
    cache->read_context = NULL;
    return HC_OK;
}

static inline HcStatus bind_patch(const HcSaturnPatchCache *cache, jo_vdp1_command *command
#ifdef HC_RENDER_WORLD_CLIP
                                  , unsigned *clip_slot
#endif
                                  )
{
    const uint16_t id = command->colr;
    const uint16_t slot = cache->patch_slot[id];
    if (slot >= cache->slots) {
        record_fault(PATCH_SLOT, cache->slots, cache->bank->patches, id, slot);
        return HC_INTEGRITY;
    }
    const uint32_t address = cache->vram_offset + slot * HC_RENDER_PATCH_BYTES;
    command->colr = (uint16_t)(address / 8u);
    command->srca = (uint16_t)((address + 32u) / 8u);
#ifdef HC_RENDER_WORLD_CLIP
    if (command->reserved) {
        if (command->reserved > clip_count || *clip_slot >= HC_SATURN_PATCHES_PER_CLIP_BATCH)
            return HC_INTEGRITY;
        const HcSaturnPatchCoordinate *corners = clip_coordinates[command->reserved - 1];
        uint32_t hash = id;
        for (unsigned i = 0; i < 4; ++i)
            hash = hash * 31u + corners[i].b * 3u + corners[i].c;
        hash ^= hash >> 12;
        ClipCacheEntry *entry = &clip_cache[hash & (CLIP_CACHE_COUNT - 1u)];
        if (!entry->valid || entry->source_patch != id || memcmp(entry->corners,corners,sizeof(entry->corners))) {
            const volatile uint32_t *source = (const volatile uint32_t *)(JO_VDP1_VRAM + address + 32u);
            uint32_t patch[CLIP_PATCH_BYTES / sizeof(uint32_t)];
            for (unsigned i = 0; i < sizeof(patch) / sizeof(*patch); ++i)
                patch[i] = source[i];
            hc_saturn_world_clip_patch((const uint8_t *)patch, corners, (uint8_t *)entry->pixels);
            memcpy(entry->corners,corners,sizeof(entry->corners));
            entry->source_patch = id;
            entry->valid = 1;
        }
        memcpy(clip_batch[*clip_slot],entry->pixels,sizeof(entry->pixels));
        const uint32_t clipped = cache->clip_vram_offset + (*clip_slot)++ * CLIP_PATCH_BYTES;
        command->srca = (uint16_t)(clipped / 8u);
        command->reserved = 0;
    }
#endif
    return HC_OK;
}

HcStatus hc_saturn_patch_bind_batch(void *context, jo_vdp1_command *commands, size_t count)
{
    HcSaturnPatchCache *cache = context;
    uint32_t distinct = 0;
    size_t mask_bytes;
#ifdef HC_RENDER_WORLD_CLIP
    unsigned clip_slot = 0;
# define BIND_PATCH(command) bind_patch(cache, command, &clip_slot)
#else
# define BIND_PATCH(command) bind_patch(cache, command)
#endif
    if (!cache || !cache->bank || !commands || count > HC_SATURN_SCENE_LIST_LIMIT)
        return HC_INVALID_ARGUMENT;
    const uint16_t proxy_address = __jo_sprite_def[cache->proxy].adr;
    const uint16_t proxy_size = __jo_sprite_def[cache->proxy].size;
    const int resident = cache->resident;
    mask_bytes = (cache->bank->patches + 7u) / 8u;
    if (!resident)
        memset(cache->needed, 0, mask_bytes);
    for (size_t i = 0; i < count; ++i) {
        jo_vdp1_command *command = &commands[i];
        uint16_t id = command->colr;
        if (!proxy(proxy_address, command))
            continue;
        if (id >= cache->bank->patches || command->size != proxy_size ||
            (command->pmod & JO_VDP1_COLOR_MODE_MASK) != JO_VDP1_COLOR_MODE_16_LOOKUP) {
            record_fault(PATCH_COMMAND, cache->slots, cache->bank->patches, id, i);
            return HC_INTEGRITY;
        }
        if (resident) {
            const HcStatus status = BIND_PATCH(command);
            if (status != HC_OK)
                return status;
        } else if (!needed(cache, id)) {
            cache->needed[id / 8u] |= (uint8_t)(1u << (id % 8u));
            ++distinct;
        }
    }
    if (resident) {
#ifdef HC_RENDER_WORLD_CLIP
        if (clip_slot)
            jo_dma_copy(clip_batch, (void *)(JO_VDP1_VRAM + cache->clip_vram_offset), clip_slot * CLIP_PATCH_BYTES);
#endif
        return HC_OK;
    }
    if (distinct > cache->slots) {
        record_fault(PATCH_BATCH, cache->slots, cache->bank->patches, distinct, 0);
        return HC_CAPACITY;
    }
    for (size_t b = 0; b < mask_bytes; ++b) {
        uint8_t bits = cache->needed[b];
        for (unsigned int bit = 0; bits; bits >>= 1, ++bit) {
            uint16_t id = (uint16_t)(b * 8u + bit);
            HcStatus status;
            if (!(bits & 1u) || cache->patch_slot[id] != HC_RENDER_NO_PATCH)
                continue;
            status = load_patch(cache, id);
            if (status != HC_OK)
                return status;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        jo_vdp1_command *command = &commands[i];
        if (!proxy(proxy_address, command))
            continue;
        const HcStatus status = BIND_PATCH(command);
        if (status != HC_OK)
            return status;
    }
#ifdef HC_RENDER_WORLD_CLIP
    if (clip_slot)
        jo_dma_copy(clip_batch, (void *)(JO_VDP1_VRAM + cache->clip_vram_offset), clip_slot * CLIP_PATCH_BYTES);
#endif
    return HC_OK;
#undef BIND_PATCH
}

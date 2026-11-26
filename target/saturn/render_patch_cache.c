#include "render_patch_cache.h"

#include <string.h>

enum { POOL_WIDTH = 384, PATCHES_PER_POOL_ROW = POOL_WIDTH * 2 / HC_RENDER_PATCH_BYTES };
enum {
    PATCH_WORKSPACE = 1, PATCH_SPRITES, PATCH_BATCH, PATCH_EVICTION, PATCH_READ,
    PATCH_INDEX, PATCH_SECTOR_CRC, PATCH_RECORD_CRC, PATCH_COMMAND, PATCH_SLOT
};
volatile uint32_t hc_render_patch_fault[5];
static const HcSaturnPatchCache *active_patch_cache;

_Static_assert(HC_RENDER_PATCH_BYTES % 8u == 0u, "Patch byte stride must be 8-byte aligned");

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
    CLIP_PRIMITIVES = 192, CLIP_CACHE_COUNT = 8,
    CLIP_QUAD_FLAG = 0x8000u
};
_Static_assert(CLIP_SPRITE_ROWS * POOL_WIDTH * 2 >= HC_SATURN_PATCHES_PER_CLIP_BATCH * CLIP_PATCH_BYTES,
               "Clip sprite reservation must fit its last patch");
/* Q7 (0..128) stores 1/8-texel barycentrics/UVs for a 16x16 patch in 2 bytes.
   clip_coordinates lives in the Low WRAM patch-cache workspace (0 B High WRAM .bss). */
typedef struct {
    uint8_t b, c;
} PackedPatchCoord;
typedef struct {
    PackedPatchCoord corners[4];
    uint32_t pixels[CLIP_PATCH_BYTES / sizeof(uint32_t)];
    uint16_t source_patch;
    uint8_t valid; /* 0 = empty, 1 = triangle, 2 = quad */
} ClipCacheEntry;
static PackedPatchCoord (*clip_coordinates)[4];
static ClipCacheEntry *clip_cache;
static unsigned clip_count;
_Static_assert(sizeof(clip_coordinates) + sizeof(clip_cache) + sizeof(clip_count) <= 16u,
               "Clip cache static .bss must stay bounded in High WRAM");

static void pack_corners(const HcSaturnPatchCoordinate in[4], PackedPatchCoord out[4], bool is_quad)
{
    for (unsigned i = 0; i < 4; ++i) {
        unsigned b = in[i].b >= HC_SATURN_PATCH_COORDINATE_ONE ? 128u : ((unsigned)in[i].b + 128u) >> 8;
        unsigned c = in[i].c >= HC_SATURN_PATCH_COORDINATE_ONE ? 128u : ((unsigned)in[i].c + 128u) >> 8;
        if (!is_quad && b + c > 128u) b = 128u - c;
        out[i] = (PackedPatchCoord){(uint8_t)b, (uint8_t)c};
    }
}

static void unpack_corners(const PackedPatchCoord in[4], HcSaturnPatchCoordinate out[4])
{
    for (unsigned i = 0; i < 4; ++i)
        out[i] = (HcSaturnPatchCoordinate){(uint16_t)((unsigned)in[i].b << 8),
                                           (uint16_t)((unsigned)in[i].c << 8)};
}

void hc_saturn_patch_clip_reset(void)
{
    clip_count = 0;
}

bool hc_saturn_patch_clip_has_slot(void)
{
    return clip_coordinates != NULL && clip_count < CLIP_PRIMITIVES;
}

bool hc_saturn_patch_clip_has_slots(unsigned need)
{
    return clip_coordinates != NULL && need <= CLIP_PRIMITIVES && clip_count <= CLIP_PRIMITIVES - need;
}

bool hc_saturn_patch_clip_mark_bc(jo_vdp1_command *command, const HcSaturnPatchCoordinate corners[4])
{
    if (!clip_coordinates || clip_count == CLIP_PRIMITIVES) return false;
    pack_corners(corners, clip_coordinates[clip_count], false);
    command->reserved = (uint16_t)++clip_count;
    return true;
}

bool hc_saturn_patch_clip_mark_quad(jo_vdp1_command *command, const HcSaturnPatchCoordinate corners[4])
{
    if (!clip_coordinates || clip_count == CLIP_PRIMITIVES) return false;
    pack_corners(corners, clip_coordinates[clip_count], true);
    command->reserved = (uint16_t)(CLIP_QUAD_FLAG | ++clip_count);
    return true;
}

bool hc_saturn_patch_clip_mark(jo_vdp1_command *command, const int32_t coordinates[4][2])
{
    HcSaturnPatchCoordinate out[4];
    for (unsigned i = 0; i < 4; ++i) {
        const int32_t u = coordinates[i][0];
        const int32_t v = coordinates[i][1];
        const uint16_t c = v < 0 ? 0 : v >= 65536 ? 32768 : (uint16_t)(v / 2);
        const uint16_t b = u <= v ? 0 : u >= 65536 ? 32768 - c : (uint16_t)((u - v) / 2);
        out[i] = (HcSaturnPatchCoordinate){b,c};
    }
    return hc_saturn_patch_clip_mark_bc(command, out);
}
#endif

#define HC_PATCH_COLD __attribute__((cold, optimize("Os")))

HC_PATCH_COLD size_t hc_saturn_patch_cache_workspace(const HcRenderPatchBank *bank, uint32_t slots)
{
    if (!bank || !bank->index || !slots || slots > 4700u || slots > bank->patches)
        return 0;
    size_t bytes = HC_MAP_SECTOR_BYTES + 2u * (slots + bank->patches) + (bank->patches + 7u) / 8u;
#ifdef HC_RENDER_WORLD_CLIP
    bytes = ((bytes + 3u) & ~(size_t)3u) + CLIP_PRIMITIVES * 4u * sizeof(PackedPatchCoord) +
            CLIP_CACHE_COUNT * sizeof(ClipCacheEntry);
#endif
    return bytes;
}

HC_PATCH_COLD uint32_t hc_saturn_patch_cache_fit(uint32_t patches, size_t later_bytes, unsigned later_sprites)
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

HC_PATCH_COLD HcStatus hc_saturn_patch_cache_open(HcSaturnPatchCache *out, const HcRenderPatchBank *bank,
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
    clip_count = 0;
    jo_img clip = {.width = POOL_WIDTH, .height = CLIP_SPRITE_ROWS, .data = NULL};
    const int clip_sprite = jo_sprite_add(&clip);
    if (clip_sprite < 0)
        goto allocation_failed;
    cache.clip_vram_offset = (uint32_t)__jo_sprite_def[clip_sprite].adr * 8u;
#endif
    cache.proxy = __jo_sprite_add_4bits(NULL, HC_RENDER_PATCH_WIDTH, HC_RENDER_PATCH_HEIGHT, 0);
    if (cache.proxy < 0)
        goto allocation_failed;
    memset(cache.patch_slot, 255, bank->patches * sizeof(*cache.patch_slot));
    memset(cache.slot_patch, 255, slots * sizeof(*cache.slot_patch));
#ifdef HC_RENDER_WORLD_CLIP
    const size_t clip_offset = ((HC_MAP_SECTOR_BYTES + 2u * (slots + bank->patches) +
                                (bank->patches + 7u) / 8u) + 3u) & ~(size_t)3u;
    clip_coordinates = (PackedPatchCoord (*)[4])((uint8_t *)arena.data + clip_offset);
    clip_cache = (ClipCacheEntry *)((uint8_t *)clip_coordinates + CLIP_PRIMITIVES * 4u * sizeof(PackedPatchCoord));
    memset(clip_cache, 0, CLIP_CACHE_COUNT * sizeof(*clip_cache));
#endif
    *out = cache;
    active_patch_cache = out;
    return HC_OK;

allocation_failed:
    record_fault(PATCH_SPRITES, slots, bank->patches, remaining, offset);
    if (jo_sprite_count() > cache.first_sprite)
        jo_sprite_free_from(cache.first_sprite);
    return HC_CAPACITY;
}

HC_PATCH_COLD HcStatus hc_saturn_patch_cache_close(HcSaturnPatchCache *cache)
{
    if (!cache || !cache->bank)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || jo_sprite_count() != cache->proxy + 1)
        return HC_NOT_READY;
    jo_sprite_free_from(cache->first_sprite);
#ifdef HC_RENDER_WORLD_CLIP
    clip_count = 0;
    if (active_patch_cache == cache) {
        clip_coordinates = NULL;
        clip_cache = NULL;
    }
#endif
    if (active_patch_cache == cache)
        active_patch_cache = NULL;
    memset(cache, 0, sizeof(*cache));
    return HC_OK;
}

HC_PATCH_COLD void hc_saturn_patch_cache_set_validated_bytes(HcSaturnPatchCache *cache, uint32_t verified_bytes)
{
    if (!cache || !cache->bank)
        return;
    const uint32_t payload_bytes = cache->bank->file_bytes - cache->bank->index_bytes;
    if (verified_bytes > payload_bytes)
        verified_bytes = payload_bytes;
    cache->validated_ram_bytes = verified_bytes & ~(uint32_t)(HC_MAP_SECTOR_BYTES - 1u);
}

uint32_t hc_saturn_patch_cache_active_budget(uint8_t *resident_out, uint32_t *evictions_out)
{
    const HcSaturnPatchCache *cache = active_patch_cache;
    if (!cache || !cache->bank) {
        if (resident_out) *resident_out = 1u;
        if (evictions_out) *evictions_out = 0u;
        return 0u;
    }
    if (resident_out) *resident_out = cache->resident;
    if (evictions_out) *evictions_out = cache->evictions;
    return cache->slots;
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

static inline int needed(const HcSaturnPatchCache *cache, uint16_t id)
{
    return id != HC_RENDER_NO_PATCH && (cache->needed[id >> 3] & (1u << (id & 7u)));
}

static inline int proxy(uint16_t address, const jo_vdp1_command *command)
{
    return command->srca == address &&
           (command->ctrl & 15u) == JO_VDP1_CMD_DISTORTED_SPRITE;
}

static __attribute__((optimize("O2"))) HcStatus load_patch(HcSaturnPatchCache *cache, uint16_t id)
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
    const bool ram_verified = (patch.sector_offset - cache->bank->index_bytes) < cache->validated_ram_bytes;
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
        if (!ram_verified) {
            status = hc_render_patch_validate_sector(cache->bank, patch.sector_offset, cache->sector, buffer.used);
            if (status != HC_OK) {
                record_fault(PATCH_SECTOR_CRC, cache->slots, cache->bank->patches, id, patch.sector_offset);
                return status;
            }
        }
        cache->sector_offset = patch.sector_offset;
        ++cache->sector_reads;
    }
    pixels = cache->sector + patch.patch_offset;
    if (!ram_verified) {
        status = hc_render_patch_validate(&patch, pixels, HC_RENDER_PATCH_BYTES);
        if (status != HC_OK) {
            record_fault(PATCH_RECORD_CRC, cache->slots, cache->bank->patches, id, patch.sector_offset);
            return status;
        }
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

HC_PATCH_COLD HcStatus hc_saturn_patch_cache_prefill(HcSaturnPatchCache *cache)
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

#ifdef HC_RENDER_WORLD_CLIP
static __attribute__((noinline, optimize("Os"))) HcStatus bind_clipped_patch(const HcSaturnPatchCache *cache, jo_vdp1_command *command,
                                   uint16_t id, uint32_t address, unsigned *clip_slot)
{
    const uint16_t tag = command->reserved;
    const bool is_quad = (tag & CLIP_QUAD_FLAG) != 0u;
    const unsigned slot_index = (unsigned)(tag & ~CLIP_QUAD_FLAG);
    if (!clip_coordinates || !clip_cache || !slot_index || slot_index > clip_count)
        return HC_INTEGRITY;
    if (*clip_slot >= HC_SATURN_PATCHES_PER_CLIP_BATCH) {
        command->reserved = 0;
        return HC_OK;
    }
    const PackedPatchCoord *corners = clip_coordinates[slot_index - 1u];
    const uint8_t kind = is_quad ? 2u : 1u;
    uint32_t hash = (uint32_t)id ^ ((uint32_t)kind << 16);
    for (unsigned i = 0; i < 4; ++i)
        hash = hash * 31u + (uint32_t)corners[i].b * 3u + corners[i].c;
    hash ^= hash >> 12;
    ClipCacheEntry *entry = &clip_cache[hash & (CLIP_CACHE_COUNT - 1u)];
    if (entry->valid != kind || entry->source_patch != id || memcmp(entry->corners, corners, sizeof(entry->corners))) {
        const volatile uint32_t *source = (const volatile uint32_t *)(JO_VDP1_VRAM + address + 32u);
        uint32_t patch[CLIP_PATCH_BYTES / sizeof(uint32_t)];
        HcSaturnPatchCoordinate full_corners[4];
        for (unsigned i = 0; i < sizeof(patch) / sizeof(*patch); ++i)
            patch[i] = source[i];
        unpack_corners(corners, full_corners);
        if (is_quad)
            hc_saturn_world_clip_quad_patch((const uint8_t *)patch, full_corners, (uint8_t *)entry->pixels);
        else
            hc_saturn_world_clip_patch((const uint8_t *)patch, full_corners, (uint8_t *)entry->pixels);
        memcpy(entry->corners, corners, sizeof(entry->corners));
        entry->source_patch = id;
        entry->valid = kind;
    }
    const uint32_t clipped = cache->clip_vram_offset + (*clip_slot)++ * CLIP_PATCH_BYTES;
    volatile uint32_t *dst = (volatile uint32_t *)(JO_VDP1_VRAM + clipped);
    for (unsigned i = 0; i < CLIP_PATCH_BYTES / sizeof(uint32_t); ++i)
        dst[i] = entry->pixels[i];
    command->srca = (uint16_t)(clipped >> 3);
    command->reserved = 0;
    return HC_OK;
}
#endif

static inline HcStatus bind_patch(const HcSaturnPatchCache *cache, jo_vdp1_command *command,
                                  uint32_t vram_base_div8, uint32_t slots
#ifdef HC_RENDER_WORLD_CLIP
                                  , unsigned *clip_slot
#endif
                                  )
{
    const uint16_t id = command->colr;
    const uint16_t slot = cache->patch_slot[id];
    if (slot >= slots) {
        record_fault(PATCH_SLOT, slots, cache->bank->patches, id, slot);
        return HC_INTEGRITY;
    }
    const uint32_t patch_div8 = vram_base_div8 + (uint32_t)slot * (HC_RENDER_PATCH_BYTES / 8u);
    command->colr = (uint16_t)patch_div8;
    command->srca = (uint16_t)(patch_div8 + 4u);
#ifdef HC_RENDER_WORLD_CLIP
    if (__builtin_expect(command->reserved != 0u, 0))
        return bind_clipped_patch(cache, command, id, patch_div8 << 3, clip_slot);
#endif
    return HC_OK;
}

__attribute__((optimize("O2"))) HcStatus hc_saturn_patch_bind_batch(void *context, jo_vdp1_command *commands, size_t count)
{
    HcSaturnPatchCache *cache = context;
    uint32_t distinct = 0;
    size_t mask_bytes;
#ifdef HC_RENDER_WORLD_CLIP
    unsigned clip_slot = 0;
# define BIND_PATCH(command) bind_patch(cache, command, vram_base_div8, slots, &clip_slot)
#else
# define BIND_PATCH(command) bind_patch(cache, command, vram_base_div8, slots)
#endif
    if (!cache || !cache->bank || !commands || count > HC_SATURN_SCENE_LIST_LIMIT)
        return HC_INVALID_ARGUMENT;
    const uint16_t proxy_address = __jo_sprite_def[cache->proxy].adr;
    const uint16_t proxy_size = __jo_sprite_def[cache->proxy].size;
    const uint32_t patches = cache->bank->patches;
    const uint32_t slots = cache->slots;
    const uint32_t vram_base_div8 = cache->vram_offset >> 3;
    if (cache->resident) {
        const uint16_t *const patch_slot = cache->patch_slot;
        for (size_t i = 0; i < count; ++i) {
            jo_vdp1_command *command = &commands[i];
            if (!proxy(proxy_address, command))
                continue;
            const uint16_t id = command->colr;
            if (__builtin_expect(id >= patches || command->size != proxy_size ||
                                 (command->pmod & JO_VDP1_COLOR_MODE_MASK) != JO_VDP1_COLOR_MODE_16_LOOKUP, 0)) {
                record_fault(PATCH_COMMAND, slots, patches, id, i);
                return HC_INTEGRITY;
            }
            const uint16_t slot = patch_slot[id];
            if (__builtin_expect(slot >= slots, 0)) {
                record_fault(PATCH_SLOT, slots, patches, id, slot);
                return HC_INTEGRITY;
            }
            const uint32_t patch_div8 = vram_base_div8 + (uint32_t)slot * (HC_RENDER_PATCH_BYTES / 8u);
            command->colr = (uint16_t)patch_div8;
            command->srca = (uint16_t)(patch_div8 + 4u);
#ifdef HC_RENDER_WORLD_CLIP
            if (__builtin_expect(command->reserved != 0u, 0)) {
                const HcStatus status = bind_clipped_patch(cache, command, id, patch_div8 << 3, &clip_slot);
                if (status != HC_OK)
                    return status;
            }
#endif
        }
        return HC_OK;
    }
    mask_bytes = (patches + 7u) / 8u;
    memset(cache->needed, 0, mask_bytes);
    uint8_t *const needed_bits = cache->needed;
    for (size_t i = 0; i < count; ++i) {
        jo_vdp1_command *command = &commands[i];
        if (!proxy(proxy_address, command))
            continue;
        const uint16_t id = command->colr;
        if (__builtin_expect(id >= patches || command->size != proxy_size ||
                             (command->pmod & JO_VDP1_COLOR_MODE_MASK) != JO_VDP1_COLOR_MODE_16_LOOKUP, 0)) {
            record_fault(PATCH_COMMAND, slots, patches, id, i);
            return HC_INTEGRITY;
        }
        const uint8_t bit = (uint8_t)(1u << (id & 7u));
        if (!(needed_bits[id >> 3] & bit)) {
            needed_bits[id >> 3] |= bit;
            ++distinct;
        }
    }
    if (distinct > slots) {
        record_fault(PATCH_BATCH, slots, patches, distinct, 0);
        return HC_CAPACITY;
    }
    int loaded = 0;
    for (size_t b = 0; b < mask_bytes; ++b) {
        uint8_t bits = needed_bits[b];
        if (!bits)
            continue;
        const uint16_t base_id = (uint16_t)(b << 3);
        for (unsigned int bit = 0; bits; bits >>= 1, ++bit) {
            if (!(bits & 1u))
                continue;
            const uint16_t id = (uint16_t)(base_id + bit);
            if (cache->patch_slot[id] != HC_RENDER_NO_PATCH)
                continue;
            const HcStatus status = load_patch(cache, id);
            if (status != HC_OK)
                return status;
            loaded = 1;
        }
    }
#ifdef HC_RENDER_WORLD_CLIP
    if (loaded)
        jo_dma_wait();
#else
    (void)loaded;
#endif
    for (size_t i = 0; i < count; ++i) {
        jo_vdp1_command *command = &commands[i];
        if (!proxy(proxy_address, command))
            continue;
        const HcStatus status = BIND_PATCH(command);
        if (status != HC_OK)
            return status;
    }
    return HC_OK;
#undef BIND_PATCH
}

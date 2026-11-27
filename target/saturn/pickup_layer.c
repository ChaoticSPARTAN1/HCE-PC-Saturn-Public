#include "pickup_layer.h"

#include <string.h>
#include "disc_io.h"
#include "hc/collision_sweep.h"
#include "hc/map_bank.h"
#include "scene_transaction.h"

#if defined(__GNUC__) && !defined(__clang__)
#define HC_PICKUP_COLD __attribute__((optimize("Os"), noinline))
#define HC_PICKUP_OS __attribute__((optimize("Os")))
#else
#define HC_PICKUP_COLD
#define HC_PICKUP_OS
#endif

_Static_assert(sizeof(HcSaturnPickupLayer) <= 600u,
               "HcSaturnPickupLayer must stay within High WRAM .bss budget");
_Static_assert(HC_MATCH_WEAPON_SITES + HC_MATCH_GRENADE_SITES + HC_MATCH_DROPPED_WEAPONS <=
               HC_SATURN_PICKUP_LOS_WORDS * 32u,
               "Pickup LOS bitset must cover all pickup sites");
_Static_assert(HC_DISC_SECTOR_BYTES == 2048u,
               "Sector shift arithmetic assumes 2048-byte CD sectors");

enum {
    HCPU_HEADER_BYTES = 32u,
    HCPU_ENTRY_BYTES = 24u,
    HCPU_TABLE_OFFSET = 32u,
    HCPU_SLAB_START = 768u,
    HCPU_CLUT_BYTES = 32u,
    HCPU_SLAB_ROW_BYTES = 128u,
    HCPU_VERSION = 1u,
    PICKUP_HEADROOM_COMMANDS = 32u,
    /* Q8.8 squared-distance cull thresholds (zero 64-bit math). */
    CULL_WEAPON_Q8 = 28 * 256,
    CULL_GRENADE_Q8 = 18 * 256,
    CULL_WEAPON_SQ_Q8 = (uint32_t)CULL_WEAPON_Q8 * (uint32_t)CULL_WEAPON_Q8,
    CULL_GRENADE_SQ_Q8 = (uint32_t)CULL_GRENADE_Q8 * (uint32_t)CULL_GRENADE_Q8,
    /* Floor lift offsets in Q16.16 Halo world units. */
    LIFT_GROUND_Q16 = 655,   /* +0.01 wu */
    LIFT_POWERUP_Q16 = 1311, /* +0.02 wu */
    /* Per-view BSP LOS occlusion cache thresholds. */
    LOS_MOVE_THRESHOLD_Q16 = 12288u, /* 0.1875 wu Manhattan distance */
    LOS_TTL_TICKS = 16u,
    LOS_CLEAR_FRACTION = 65024u,     /* 99.22%: blocks thin-wall bleed */
    LOS_PROBE_BUDGET = 6u,           /* Max BSP LOS sweeps per view/frame */
    LOS_PROBE_BUDGET_BOOT = 16u,     /* Initial visibility warm-up budget */
    LOS_PROBE_MIN_HALF_H_Q16 = 4096, /* 0.0625 wu */
    LOS_SITE_GRENADE_BASE = HC_MATCH_WEAPON_SITES,
    LOS_SITE_DROP_BASE = HC_MATCH_WEAPON_SITES + HC_MATCH_GRENADE_SITES
};

/* Subtle 16-entry hover bob offset in Q16.16 (+/-0.0075 wu) for Overshield & Active Camo. */
static const int16_t k_powerup_bob_q16[16] = {
        0,   188,   348,   455,   492,   455,   348,   188,
        0,  -188,  -348,  -455,  -492,  -455,  -348,  -188
};

typedef struct {
    HcBuffer scratch;
    uint32_t sector;
    bool loaded;
} DiscWindow;

typedef struct {
    uint32_t xbox_slab_bytes;
    uint32_t pc_slab_bytes;
    uint32_t xbox_slab_offset;
    uint32_t pc_slab_offset;
    uint32_t file_bytes;
    uint32_t crc32;
} HcpuHeader;

typedef struct {
    uint16_t depth;
    uint8_t slot;
    uint8_t frame;
    int16_t x0, y0, x1, y1;
} PickupCandidate;

static uint16_t read_be16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)read_be16(p) << 16) | read_be16(p + 2);
}

static bool valid_pickup_dims(uint8_t w, uint8_t h)
{
    if ((w == 16u && h == 16u) || (w == 24u && h == 24u) ||
        (w == 32u && h == 32u) || (w == 40u && h == 24u))
        return true;
    return false;
}

static bool valid_pickup_extent(HcBillboardExtent e)
{
    return e.width > 0 && e.height > 0 &&
           e.width <= 2 * 65536 && e.height <= 2 * 65536 &&
           e.anchor_x >= 0 && e.anchor_x <= e.width &&
           e.anchor_y >= 0 && e.anchor_y <= e.height;
}

static HC_PICKUP_OS HcStatus disc_copy(HcSaturnDiscFile *file, DiscWindow *win,
                                       uint32_t byte_offset, uint8_t *dst, uint32_t len)
{
    while (len) {
        const uint32_t sec = byte_offset >> 11u;
        const uint32_t off = byte_offset & (HC_DISC_SECTOR_BYTES - 1u);
        uint32_t chunk = HC_DISC_SECTOR_BYTES - off;
        if (chunk > len) chunk = len;
        if (!win->loaded || win->sector != sec) {
            const uint32_t sec_off = sec << 11u;
            uint32_t read_len = HC_DISC_SECTOR_BYTES;
            if (sec_off >= file->bytes) return HC_INTEGRITY;
            if (read_len > file->bytes - sec_off) read_len = file->bytes - sec_off;
            HcBuffer view = {win->scratch.data, read_len, 0u};
            HcStatus status = hc_saturn_disc_read(file, sec_off, read_len, &view);
            if (status != HC_OK) return status;
            win->sector = sec;
            win->loaded = true;
        }
        memcpy(dst, (const uint8_t *)win->scratch.data + off, chunk);
        dst += chunk;
        byte_offset += chunk;
        len -= chunk;
    }
    return HC_OK;
}

static HC_PICKUP_OS HcStatus parse_header(const uint8_t raw[HCPU_HEADER_BYTES],
                                          uint32_t file_bytes, HcpuHeader *out)
{
    if (memcmp(raw, "HCPU", 4) != 0 ||
        read_be16(raw + 4) != HCPU_VERSION ||
        read_be16(raw + 6) != HC_SATURN_PICKUP_SLOTS)
        return HC_INTEGRITY;

    const HcpuHeader h = {
        .xbox_slab_bytes = read_be32(raw + 8),
        .pc_slab_bytes = read_be32(raw + 12),
        .xbox_slab_offset = read_be32(raw + 16),
        .pc_slab_offset = read_be32(raw + 20),
        .file_bytes = read_be32(raw + 24),
        .crc32 = read_be32(raw + 28)
    };
    if (h.xbox_slab_bytes < HCPU_SLAB_ROW_BYTES || h.xbox_slab_bytes > HC_SATURN_PICKUP_MAX_VRAM_BYTES ||
        (h.xbox_slab_bytes & (HCPU_SLAB_ROW_BYTES - 1u)) != 0u)
        return HC_INTEGRITY;
    if (h.pc_slab_bytes < HCPU_SLAB_ROW_BYTES || h.pc_slab_bytes > HC_SATURN_PICKUP_MAX_VRAM_BYTES ||
        (h.pc_slab_bytes & (HCPU_SLAB_ROW_BYTES - 1u)) != 0u)
        return HC_INTEGRITY;
    if (h.xbox_slab_offset != HCPU_SLAB_START ||
        h.pc_slab_offset != h.xbox_slab_offset + h.xbox_slab_bytes ||
        h.file_bytes != h.pc_slab_offset + h.pc_slab_bytes ||
        h.file_bytes != file_bytes)
        return HC_INTEGRITY;

    *out = h;
    return HC_OK;
}

HC_PICKUP_COLD HcStatus hc_saturn_pickups_budget_disc(HcEdition edition, HcBuffer scratch,
                                                      size_t *bytes, unsigned *sprites)
{
    if ((unsigned)edition > HC_PC || !bytes || !sprites) return HC_INVALID_ARGUMENT;
    if (!scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES) return HC_CAPACITY;

    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "PICKUPS.HCP");
    if (status != HC_OK) return status;

    uint8_t raw[HCPU_HEADER_BYTES];
    DiscWindow win = {.scratch = scratch, .sector = 0u, .loaded = false};
    HcpuHeader hdr = {0};
    if (file.bytes < HCPU_SLAB_START) status = HC_INTEGRITY;
    if (status == HC_OK) status = disc_copy(&file, &win, 0u, raw, sizeof(raw));
    if (status == HC_OK) status = parse_header(raw, file.bytes, &hdr);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;

    *bytes = (edition == HC_XBOX) ? hdr.xbox_slab_bytes : hdr.pc_slab_bytes;
    *sprites = 1u;
    return HC_OK;
}

HC_PICKUP_COLD HcStatus hc_saturn_pickups_open_disc(HcSaturnPickupLayer *out, HcEdition edition,
                                                    HcBuffer scratch)
{
    if (!out || out->ready || (unsigned)edition > HC_PC) return HC_INVALID_ARGUMENT;
    if (!scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES) return HC_CAPACITY;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "PICKUPS.HCP");
    if (status != HC_OK) return status;

    DiscWindow win = {.scratch = scratch, .sector = 0u, .loaded = false};
    uint8_t raw_hdr[HCPU_HEADER_BYTES];
    HcpuHeader hdr = {0};
    if (file.bytes < HCPU_SLAB_START) status = HC_INTEGRITY;
    if (status == HC_OK) status = disc_copy(&file, &win, 0u, raw_hdr, sizeof(raw_hdr));
    if (status == HC_OK) status = parse_header(raw_hdr, file.bytes, &hdr);

    /* Stream IEEE CRC32 over payload [32..file_bytes) with zero heap usage. */
    if (status == HC_OK) {
        uint32_t crc = UINT32_MAX;
        uint32_t pos = HCPU_HEADER_BYTES;
        uint8_t chunk[256] __attribute__((aligned(4)));
        while (pos < file.bytes && status == HC_OK) {
            uint32_t n = file.bytes - pos;
            if (n > sizeof(chunk)) n = sizeof(chunk);
            status = disc_copy(&file, &win, pos, chunk, n);
            if (status == HC_OK) crc = hc_map_crc32_update(crc, chunk, n);
            pos += n;
        }
        if (status == HC_OK && ~crc != hdr.crc32)
            status = HC_INTEGRITY;
    }

    const uint32_t slab_bytes = (edition == HC_XBOX) ? hdr.xbox_slab_bytes : hdr.pc_slab_bytes;
    const uint32_t slab_offset = (edition == HC_XBOX) ? hdr.xbox_slab_offset : hdr.pc_slab_offset;
    const uint32_t table_base = HCPU_TABLE_OFFSET +
                                (uint32_t)edition * HC_SATURN_PICKUP_SLOTS * HCPU_ENTRY_BYTES;

    HcSaturnPickupLayer layer = {0};
    uint16_t clut_div8[HC_SATURN_PICKUP_SLOTS];
    uint16_t pix_div8[HC_SATURN_PICKUP_SLOTS];
    memset(clut_div8, 0, sizeof(clut_div8));
    memset(pix_div8, 0, sizeof(pix_div8));

    for (unsigned s = 0u; status == HC_OK && s < HC_SATURN_PICKUP_SLOTS; ++s) {
        uint8_t row[HCPU_ENTRY_BYTES];
        status = disc_copy(&file, &win, table_base + s * HCPU_ENTRY_BYTES, row, sizeof(row));
        if (status != HC_OK) break;
        const uint8_t w = row[0];
        const uint8_t h = row[1];
        const uint8_t frames = row[2];
        const uint8_t flags = row[3];
        const uint16_t c_div8 = read_be16(row + 4);
        const uint16_t p_div8 = read_be16(row + 6);
        const HcBillboardExtent extent = {
            .width = (int32_t)read_be32(row + 8),
            .height = (int32_t)read_be32(row + 12),
            .anchor_x = (int32_t)read_be32(row + 16),
            .anchor_y = (int32_t)read_be32(row + 20)
        };
        if (!(flags & HC_PICKUP_FLAG_PRESENT)) {
            if (w || h || frames || flags || c_div8 || p_div8) {
                status = HC_INTEGRITY;
                break;
            }
            continue;
        }
        if (!valid_pickup_dims(w, h) || (frames != 1u && frames != 4u) || !valid_pickup_extent(extent)) {
            status = HC_INTEGRITY;
            break;
        }
        const uint32_t c_off = (uint32_t)c_div8 << 3u;
        const uint32_t p_off = (uint32_t)p_div8 << 3u;
        const uint32_t frame_bytes = ((uint32_t)w * (uint32_t)h) >> 1u;
        if ((c_off & 31u) || (p_off & 31u) ||
            c_off + HCPU_CLUT_BYTES > slab_bytes ||
            p_off + frame_bytes * (uint32_t)frames > slab_bytes) {
            status = HC_INTEGRITY;
            break;
        }
        clut_div8[s] = c_div8;
        pix_div8[s] = p_div8;
        layer.slots[s] = (HcSaturnPickupSlot){
            .extent = extent,
            .srca = 0u,
            .lut = 0u,
            .size = (uint16_t)(((unsigned)(w >> 3u) << 8) | h),
            .frame_stride = (uint16_t)(frame_bytes >> 3u),
            .frame_count = frames,
            .flags = flags
        };
    }

    const int first_id = jo_sprite_count();
    uint16_t base_adr = 0u;
    if (status == HC_OK) {
        const uint32_t slab_h = slab_bytes >> 7u;
        if (!slab_h || slab_h > 511u || jo_sprite_free_memory() < slab_bytes) {
            status = HC_CAPACITY;
        } else {
            const jo_img slab = {.width = 64u, .height = (unsigned short)slab_h, .data = NULL};
            const int id = jo_sprite_add(&slab);
            if (id < 0) {
                status = HC_CAPACITY;
            } else {
                base_adr = __jo_sprite_def[id].adr;
                const uintptr_t vram_base = JO_VDP1_VRAM + 8u * (uintptr_t)base_adr;
                uint32_t copied = 0u;
                uint8_t dma_buf[512] __attribute__((aligned(4)));
                while (copied < slab_bytes && status == HC_OK) {
                    uint32_t n = slab_bytes - copied;
                    if (n > sizeof(dma_buf)) n = sizeof(dma_buf);
                    status = disc_copy(&file, &win, slab_offset + copied, dma_buf, n);
                    if (status == HC_OK)
                        jo_dma_copy(dma_buf, (void *)(vram_base + copied), n);
                    copied += n;
                }
            }
        }
    }
    hc_saturn_disc_close(&file);

    if (status != HC_OK) {
        if (jo_sprite_count() != first_id)
            jo_sprite_free_from(first_id);
        return status;
    }

    for (unsigned s = 0u; s < HC_SATURN_PICKUP_SLOTS; ++s) {
        if (layer.slots[s].flags & HC_PICKUP_FLAG_PRESENT) {
            layer.slots[s].lut = (uint16_t)(base_adr + clut_div8[s]);
            layer.slots[s].srca = (uint16_t)(base_adr + pix_div8[s]);
        }
    }
    layer.command_budget = HC_SATURN_SCENE_LIST_LIMIT;
    layer.vram_bytes = slab_bytes;
    layer.first_sprite = first_id;
    layer.end_sprite = jo_sprite_count();
    layer.edition = (uint8_t)edition;
    layer.ready = true;
    *out = layer;
    return HC_OK;
}

HC_PICKUP_COLD HcStatus hc_saturn_pickups_close(HcSaturnPickupLayer *layer)
{
    if (!layer || !layer->ready) return HC_OK;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite)
        return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    *layer = (HcSaturnPickupLayer){0};
    return HC_OK;
}

void hc_saturn_pickups_set_command_budget(HcSaturnPickupLayer *layer, uint32_t command_budget)
{
    if (layer && command_budget)
        layer->command_budget = command_budget;
}

static bool within_cull_q8(HcCollisionPoint pos, HcCollisionPoint camera,
                           int32_t max_q8, uint32_t max_sq_q8)
{
    const int32_t dx = (pos.x - camera.x) >> 8;
    const int32_t dy = (pos.y - camera.y) >> 8;
    const int32_t dz = (pos.z - camera.z) >> 8;
    if (dx < -max_q8 || dx > max_q8 || dy < -max_q8 || dy > max_q8 || dz < -max_q8 || dz > max_q8)
        return false;
    const uint32_t dsq = (uint32_t)(dx * dx) + (uint32_t)(dy * dy) + (uint32_t)(dz * dz);
    return dsq <= max_sq_q8;
}

static uint32_t point_manhattan(HcCollisionPoint a, HcCollisionPoint b)
{
    const uint32_t dx = a.x >= b.x ? (uint32_t)a.x - (uint32_t)b.x : (uint32_t)b.x - (uint32_t)a.x;
    const uint32_t dy = a.y >= b.y ? (uint32_t)a.y - (uint32_t)b.y : (uint32_t)b.y - (uint32_t)a.y;
    const uint32_t dz = a.z >= b.z ? (uint32_t)a.z - (uint32_t)b.z : (uint32_t)b.z - (uint32_t)a.z;
    return dx + dy + dz;
}

static bool pickup_bsp_visible(HcSaturnPickupLayer *layer, const HcMatch *match,
                               uint8_t view, unsigned site_id,
                               HcCollisionPoint camera, HcCollisionPoint probe,
                               unsigned *los_budget)
{
    if (!match->config.collision || !match->config.collision_scratch)
        return true;
    const bool use_cache = site_id < (unsigned)LOS_SITE_DROP_BASE;
    const unsigned word = site_id >> 5u;
    const uint32_t bit = 1u << (site_id & 31u);
    if (use_cache && (layer->los_valid[view][word] & bit))
        return (layer->los_vis[view][word] & bit) != 0u;
    if (use_cache && *los_budget == 0u)
        return (layer->los_vis[view][word] & bit) != 0u;
    if (*los_budget > 0u) --(*los_budget);

    HcSweepHit hit = {0};
    const HcStatus st = hc_collision_sweep(match->config.collision, camera, probe,
                                           (HcSweepBody){0, 0},
                                           match->config.collision_scratch, &hit);
    const bool visible = (st != HC_OK) || !hit.hit || hit.fraction >= LOS_CLEAR_FRACTION;
    if (use_cache) {
        layer->los_valid[view][word] |= bit;
        if (visible) layer->los_vis[view][word] |= bit;
        else layer->los_vis[view][word] &= ~bit;
    }
    return visible;
}

static void try_insert_pickup(HcSaturnPickupLayer *layer, const HcMatch *match, uint8_t view,
                              unsigned site_id, const int32_t matrix[12],
                              const jo_vdp1_window *window, HcCollisionPoint camera,
                              HcCollisionPoint pos, uint8_t slot, uint32_t tick, uint8_t phase,
                              PickupCandidate *nearest, unsigned *count, unsigned cap,
                              unsigned *los_budget)
{
    if (slot >= HC_SATURN_PICKUP_SLOTS) return;
    const HcSaturnPickupSlot *s = &layer->slots[slot];
    if (!(s->flags & HC_PICKUP_FLAG_PRESENT) || !s->frame_count) return;

    const bool is_grenade = (s->flags & HC_PICKUP_FLAG_GRENADE) != 0u;
    if (!within_cull_q8(pos, camera,
                        is_grenade ? CULL_GRENADE_Q8 : CULL_WEAPON_Q8,
                        is_grenade ? CULL_GRENADE_SQ_Q8 : CULL_WEAPON_SQ_Q8))
        return;

    if (s->flags & HC_PICKUP_FLAG_POWERUP) {
        pos.z += LIFT_POWERUP_Q16 + (int32_t)k_powerup_bob_q16[((tick >> 2u) + phase) & 15u];
    } else {
        pos.z += LIFT_GROUND_Q16;
    }

    HcEffectRect rect;
    uint16_t depth;
    if (hc_grenade_billboard(matrix, __jo_vdp1_projection_distance, __jo_vdp1_near_z,
                             window->center_x, window->center_y, pos, s->extent, &rect, &depth) != HC_OK)
        return;

    const int x0 = rect.x - window->origin_x;
    const int y0 = rect.y - window->origin_y;
    const int x1 = rect.x + (int)rect.width - 1 - window->origin_x;
    const int y1 = rect.y + (int)rect.height - 1 - window->origin_y;
    const int wl = window->left - window->origin_x;
    const int wr = window->right - window->origin_x;
    const int wt = window->top - window->origin_y;
    const int wb = window->bottom - window->origin_y;
    if (x1 < wl || x0 > wr || y1 < wt || y0 > wb) return;
    if (x0 < -1024 || x1 > 1023 || y0 < -1024 || y1 > 1023) return;

    unsigned cnt = *count;
    if (cnt == cap && depth >= nearest[cnt - 1u].depth) return;

    int32_t half_vis_h = s->extent.anchor_y >> 1;
    if (half_vis_h < LOS_PROBE_MIN_HALF_H_Q16) half_vis_h = LOS_PROBE_MIN_HALF_H_Q16;
    const HcCollisionPoint probe = { pos.x, pos.y, pos.z + half_vis_h };
    if (!pickup_bsp_visible(layer, match, view, site_id, camera, probe, los_budget))
        return;

    unsigned ins = (cnt < cap) ? cnt++ : (cap - 1u);
    while (ins && depth < nearest[ins - 1u].depth) {
        nearest[ins] = nearest[ins - 1u];
        --ins;
    }
    const uint8_t frame = (s->frame_count > 1u) ? (uint8_t)((tick >> 3u) & 3u) : 0u;
    nearest[ins] = (PickupCandidate){
        .depth = depth,
        .slot = slot,
        .frame = frame,
        .x0 = (int16_t)x0,
        .y0 = (int16_t)y0,
        .x1 = (int16_t)x1,
        .y1 = (int16_t)y1
    };
    *count = cnt;
}

HC_PICKUP_OS HcStatus hc_saturn_pickups_stage(HcSaturnPickupLayer *layer, const HcMatch *match,
                                              uint8_t view, HcCollisionPoint camera,
                                              uint8_t split_screen, unsigned *staged_count)
{
    if (staged_count) *staged_count = 0u;
    if (!layer || !layer->ready) return HC_OK;
    if (!match || view >= HC_VIEWS || __jo_vdp1_current_window != (int)view)
        return HC_INVALID_ARGUMENT;

    const uint32_t used_now = hc_saturn_scene_command_mark();
    const uint32_t available = (layer->command_budget > used_now + PICKUP_HEADROOM_COMMANDS)
                               ? (layer->command_budget - used_now - PICKUP_HEADROOM_COMMANDS) : 0u;
    unsigned cap = split_screen ? HC_SATURN_PICKUP_MAX_SPLIT : HC_SATURN_PICKUP_MAX_SOLO;
    if (available < cap) cap = (unsigned)available;
    if (!cap) return HC_OK;

    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0u; i < 12u; ++i) matrix[i] = native[i];

    PickupCandidate nearest[HC_SATURN_PICKUP_MAX_SOLO];
    unsigned count = 0u;
    const uint32_t tick = match->tick;

    /* Maintain compact per-view BSP LOS cache (invalidates on >0.25 wu move or >=15 ticks). */
    const void *col_data = match->config.collision ? match->config.collision->data : NULL;
    if (layer->los_collision != col_data) {
        layer->los_collision = col_data;
        layer->los_ready_mask = 0u;
        memset(layer->los_valid, 0, sizeof(layer->los_valid));
        memset(layer->los_vis, 0, sizeof(layer->los_vis));
    }
    const uint8_t view_bit = (uint8_t)(1u << view);
    const bool cold_view = !(layer->los_ready_mask & view_bit) || tick == 0u;
    if (cold_view ||
        point_manhattan(camera, layer->los_eye[view]) > LOS_MOVE_THRESHOLD_Q16 ||
        tick < layer->los_tick[view] ||
        (tick - layer->los_tick[view]) >= LOS_TTL_TICKS) {
        layer->los_eye[view] = camera;
        layer->los_tick[view] = tick;
        layer->los_ready_mask |= view_bit;
        memset(layer->los_valid[view], 0, sizeof(layer->los_valid[view]));
        if (cold_view) memset(layer->los_vis[view], 0, sizeof(layer->los_vis[view]));
    }
    unsigned los_budget = cold_view ? (unsigned)LOS_PROBE_BUDGET_BOOT : (unsigned)LOS_PROBE_BUDGET;

    /* 1. Authored map weapon & powerup pickup sites (disappear on pickup, return on respawn). */
    if (match->config.weapon_sites && match->config.weapon_site_count) {
        size_t n = match->config.weapon_site_count;
        if (n > HC_MATCH_WEAPON_SITES) n = HC_MATCH_WEAPON_SITES;
        for (size_t i = 0u; i < n; ++i) {
            if (match->weapon_available_at[i] > tick) continue;
            const HcMatchWeaponSite *site = &match->config.weapon_sites[i];
            uint8_t site_kind = site->kind, site_weapon = site->weapon;
            hc_match_weapon_site_current(match, i, &site_kind, &site_weapon);
            uint8_t slot = HC_SATURN_PICKUP_SLOTS;
            if (site_kind == HC_PICKUP_WEAPON) {
                if (site_weapon < HC_WEAPONS) slot = site_weapon;
            } else if (site_kind == HC_PICKUP_HEALTH) {
                slot = HC_SATURN_PICKUP_SLOT_HEALTH;
            } else if (site_kind == HC_PICKUP_OVERSHIELD) {
                slot = HC_SATURN_PICKUP_SLOT_OVERSHIELD;
            } else if (site_kind == HC_PICKUP_CAMO) {
                slot = HC_SATURN_PICKUP_SLOT_CAMO;
            }
            try_insert_pickup(layer, match, view, (unsigned)i, matrix, window, camera,
                              site->position, slot, tick, (uint8_t)((i * 3u) & 15u),
                              nearest, &count, cap, &los_budget);
        }
    }

    /* 2. Authored map grenade pickup sites (Frag -> slot 10, Plasma -> slot 11). */
    if (match->config.grenade_sites && match->config.grenade_site_count) {
        size_t n = match->config.grenade_site_count;
        if (n > HC_MATCH_GRENADE_SITES) n = HC_MATCH_GRENADE_SITES;
        for (size_t i = 0u; i < n; ++i) {
            if (match->grenade_available_at[i] > tick) continue;
            const HcMatchGrenadeSite *site = &match->config.grenade_sites[i];
            uint8_t slot = HC_SATURN_PICKUP_SLOTS;
            if (site->grenade == HC_FRAG) slot = HC_SATURN_PICKUP_SLOT_FRAG;
            else if (site->grenade == HC_PLASMA_GRENADE) slot = HC_SATURN_PICKUP_SLOT_PLASMA;
            try_insert_pickup(layer, match, view, (unsigned)LOS_SITE_GRENADE_BASE + (unsigned)i,
                              matrix, window, camera, site->position, slot, tick, 0u,
                              nearest, &count, cap, &los_budget);
        }
    }

    /* 3. Dynamic dropped weapons on the ground while active and unexpired. */
    for (unsigned i = 0u; i < HC_MATCH_DROPPED_WEAPONS; ++i) {
        const HcMatchDroppedWeapon *drop = &match->dropped_weapons[i];
        if (!drop->active || tick >= drop->despawn_at) continue;
        if (drop->weapon.id >= HC_WEAPONS) continue;
        try_insert_pickup(layer, match, view, (unsigned)LOS_SITE_DROP_BASE + i,
                          matrix, window, camera, drop->position, drop->weapon.id,
                          tick, 0u, nearest, &count, cap, &los_budget);
    }

    int min_key = (int)(__jo_vdp1_near_z >> 16) + __jo_vdp1_depth_bias;
    if (min_key < 2) min_key = 2;

    unsigned emitted = 0u;
    for (unsigned i = 0u; i < count; ++i) {
        const PickupCandidate *c = &nearest[i];
        const HcSaturnPickupSlot *s = &layer->slots[c->slot];
        uint16_t pmod = (uint16_t)(JO_VDP1_COLOR_MODE_16_LOOKUP |
                                   JO_VDP1_END_CODE_DISABLE |
                                   JO_VDP1_WINDOW_IN);
        if (s->flags & HC_PICKUP_FLAG_HALF_TRANS)
            pmod |= JO_VDP1_COLOR_CALC_HALF_TRANSPARENT;

        const jo_vdp1_command cmd = {
            .ctrl = JO_VDP1_CMD_SCALED_SPRITE,
            .pmod = pmod,
            .colr = s->lut,
            .srca = (uint16_t)(s->srca + (uint16_t)c->frame * s->frame_stride),
            .size = s->size,
            .xa = c->x0, .ya = c->y0,
            .xc = c->x1, .yc = c->y1
        };
        /* Bias confirmed-LOS grounded pickups slightly closer so large floor quads never overdraw them,
           while clamping >= min_key (>= 2) so 1P viewmodel (0) and muzzle flash (1) always win. */
        int key_raw = (int)c->depth + __jo_vdp1_depth_bias - 2;
        if (key_raw < min_key) key_raw = min_key;
        const uint16_t key = key_raw > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key_raw;
        HcStatus st = hc_saturn_scene_append(&cmd, key);
        if (st != HC_OK) return st;
        ++emitted;
    }

    if (staged_count) *staged_count = emitted;
    return HC_OK;
}

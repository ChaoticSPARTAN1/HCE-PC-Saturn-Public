#include <jo/jo.h>
#include <string.h>

#include "disc_io.h"
#include "hc/grenade_vfx.h"
#include "hc/map_bank.h"
#include "scene_transaction.h"
#include "vehicle_layer.h"

#if defined(__GNUC__) && !defined(__clang__)
#define HC_VEH_COLD __attribute__((optimize("Os"), noinline))
#define HC_VEH_OS __attribute__((optimize("Os")))
#else
#define HC_VEH_COLD
#define HC_VEH_OS
#endif

enum {
    VEHICLE_DIRECTIONS = 8,
    HYBRID_ACTIVE_SLOTS = 6,
    HYBRID_WHEEL_SLOTS = 2,
    MAX_VEHICLE_SITES = 20,
    HYBRID_HEADROOM_COMMANDS = 64,
    HCVH_VERSION = 3u,
    HCVH_HEADER_BYTES = 20,
    HCVH_ROW_BYTES = 40,
    HCVH_PARTS_HEADER_BYTES = 44, /* 3*u16 + 2 pad + 3*3*i32 */
    HCVH_FACE_BYTES = 12,
    HCVH_WHEEL_TABLE_BYTES = 256,
    HCVH_VRAM_HEADROOM = 16u * 1024u,
    VDP1_SIZE_8X8 = 0x0108u,
    VDP1_SIZE_16X8 = 0x0208u
};

typedef struct { uint16_t first, count; uint32_t bytes; uint16_t variants; } VehicleMap;
typedef struct {
    HcCollisionPoint position;
    uint16_t rotation[3];
    int16_t basis[2];
    uint16_t source;
    uint8_t variant;
} VehicleSite;
typedef struct {
    uint32_t offset, crc, scale;
    uint16_t width, height, anchor_x, anchor_y;
} VehicleFrame;

#include "vehicle_source.h"
#ifdef HC_MATCH_WARTHOGS
#include "vehicle_drive_source.h"
#endif

/* Compact 28-byte slot descriptor: 1 VDP1 atlas slab + up to 8 CLUT4 palettes.
   Zero per-face tex_ids[] in High Work RAM .bss (saves >2.16 KiB). */
typedef struct {
    const HcSaturnVehicleHybridModel *model;
    uint16_t atlas_base_adr;
    uint16_t palette_adrs[HC_SATURN_VEHICLE_MAX_PALETTES];
    uint8_t palette_count;
    int8_t wheel_slot;
    uint8_t ready;
} LoadedHybridModel;

typedef struct {
    HcSaturnVehiclePose pose;
    uint16_t site_source;
} PoseEntry;

static const VehicleMap *placed;
static uint16_t textures[HC_VEHICLE_COUNT][VEHICLE_DIRECTIONS];
static HcEdition edition;
static int first_sprite, end_sprite;

#ifndef HC_RENDER_PROBE_VEHICLE_HYBRID_DISC
static const HcSaturnVehicleHybridBank *hybrid_bank;
#endif
static HcSaturnVehicleHybridModel disc_hybrid_descs[HYBRID_ACTIVE_SLOTS];
static LoadedHybridModel hybrid_models[HYBRID_ACTIVE_SLOTS];
/* Contiguous CLUT4 VDP1 wheel slabs (1 Jo sprite ID per wheel bank, 0 per-frame .bss). */
static uint16_t hybrid_wheel_base_adr[HYBRID_WHEEL_SLOTS];
static uint16_t hybrid_wheel_frame_units[HYBRID_WHEEL_SLOTS];
static uint32_t hybrid_wheel_crc[HYBRID_WHEEL_SLOTS];
static uint16_t hybrid_wheel_frames[HYBRID_WHEEL_SLOTS];
static uint8_t hybrid_wheel_cell[HYBRID_WHEEL_SLOTS];
static int8_t hybrid_slot_for_kind[HC_VEHICLE_COUNT];
static uint8_t near_state[HC_VIEWS][MAX_VEHICLE_SITES];
#ifndef HC_MATCH_WARTHOGS
static int32_t wheel_accum[MAX_VEHICLE_SITES];
static uint32_t last_spin_tick;
static uint8_t spin_tick_valid;
#endif
static uint32_t command_budget = HC_SATURN_SCENE_LIST_LIMIT;
static PoseEntry pose_overrides[MAX_VEHICLE_SITES];
static unsigned pose_count;
static HcSaturnVehicleStats vehicle_stats;

#ifndef HC_RENDER_PROBE_VEHICLE_HYBRID_DISC
static bool valid_hybrid_model(const HcSaturnVehicleHybridModel *m)
{
    if (!m || !m->vertices || !m->faces || !m->palettes || !m->atlas_bytes) return false;
    if (!m->vertices_count || m->vertices_count > HC_SATURN_VEHICLE_MAX_VERTS) return false;
    if (!m->faces_count || m->faces_count > HC_SATURN_VEHICLE_MAX_FACES) return false;
    if (!m->palette_count || m->palette_count > HC_SATURN_VEHICLE_MAX_PALETTES) return false;
    if (!m->atlas_size || (m->atlas_size & 7u)) return false;
    if (m->part_vert_end[0] > m->part_vert_end[1] ||
        m->part_vert_end[1] > m->part_vert_end[2] ||
        m->part_vert_end[2] != m->vertices_count)
        return false;
    if (m->axes > HC_VEHICLE_AXES_NATIVE || m->bounding_radius <= 0) return false;
    if (m->has_wheels) {
        if (!m->wheel_centers || !m->wheel_pixels || !m->wheel_table) return false;
        if (m->wheel_cell < 8u || m->wheel_cell > 64u || (m->wheel_cell & 7u)) return false;
        if (!m->wheel_frame_count || m->wheel_frame_count > HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES) return false;
        if (m->wheel_radius <= 0) return false;
    }
    return true;
}
#endif

static uint32_t hybrid_wheel_frame_bytes(uint8_t wheel_cell)
{
    return (32u + (((uint32_t)wheel_cell * wheel_cell) >> 1) + 31u) & ~31u;
}

static size_t hybrid_wheel_slab_vram_bytes(uint8_t wheel_cell, uint16_t wheel_frames)
{
    const size_t raw = (size_t)wheel_frames * hybrid_wheel_frame_bytes(wheel_cell);
    const size_t align = (raw > 511u * 128u) ? 512u : 128u;
    return (raw + align - 1u) & ~(align - 1u);
}

static size_t hybrid_atlas_vram_bytes(uint8_t palette_count, uint32_t atlas_size)
{
    const size_t raw = (size_t)palette_count * 32u + (size_t)atlas_size;
    return (raw + 127u) & ~(size_t)127u;
}

#ifndef HC_RENDER_PROBE_VEHICLE_HYBRID_DISC
static size_t hybrid_model_vram_estimate(const HcSaturnVehicleHybridModel *m, bool include_wheels,
                                         unsigned *out_sprites)
{
    size_t bytes = hybrid_atlas_vram_bytes(m->palette_count, m->atlas_size);
    unsigned sprites = 1u;
    if (m->has_wheels && include_wheels) {
        bytes += hybrid_wheel_slab_vram_bytes(m->wheel_cell, m->wheel_frame_count);
        sprites += 1u;
    }
    *out_sprites = sprites;
    return bytes;
}
#endif

#ifndef HC_RENDER_PROBE_VEHICLE_HYBRID_DISC
HC_VEH_COLD HcStatus hc_saturn_vehicles_set_hybrid_bank(const HcSaturnVehicleHybridBank *bank)
{
    if (placed) return HC_NOT_READY;
    if (bank) {
        for (unsigned kind = 0; kind < HC_VEHICLE_COUNT; ++kind) {
            if (bank->models[kind] && !valid_hybrid_model(bank->models[kind]))
                return HC_INVALID_ARGUMENT;
        }
    }
    hybrid_bank = bank;
    return HC_OK;
}
#endif

HC_VEH_COLD void hc_saturn_vehicles_set_command_budget(uint32_t command_capacity)
{
    if (command_capacity)
        command_budget = command_capacity;
}

HC_VEH_COLD HcStatus hc_saturn_vehicles_set_pose(uint16_t site_source, const HcSaturnVehiclePose *pose)
{
    if (!pose) return HC_INVALID_ARGUMENT;
    for (unsigned i = 0; i < pose_count; ++i) {
        if (pose_overrides[i].site_source == site_source) {
            pose_overrides[i].pose = *pose;
            return HC_OK;
        }
    }
    if (pose_count >= MAX_VEHICLE_SITES) return HC_CAPACITY;
    pose_overrides[pose_count++] = (PoseEntry){.pose = *pose, .site_source = site_source};
    return HC_OK;
}

void hc_saturn_vehicles_clear_poses(void)
{
    pose_count = 0;
}

void hc_saturn_vehicles_stats(HcSaturnVehicleStats *out)
{
    if (out) *out = vehicle_stats;
}

static const HcSaturnVehiclePose *find_pose_override(uint16_t site_source)
{
    for (unsigned i = 0; i < pose_count; ++i)
        if (pose_overrides[i].site_source == site_source && pose_overrides[i].pose.active)
            return &pose_overrides[i].pose;
    return NULL;
}

HC_VEH_COLD void hc_saturn_vehicle_budget(unsigned map, HcGameMode mode, size_t *bytes, unsigned *sprites)
{
    if (map >= HC_MAPS || mode != HC_GAME_SLAYER || !bytes || !sprites) return;
    const VehicleMap *range = &vehicle_maps[map];
    *bytes += range->bytes;
#ifndef HC_RENDER_PROBE_VEHICLE_HYBRID_DISC
    unsigned used_hybrid = 0, used_wheels = 0;
    uint8_t shared_wcell[HYBRID_WHEEL_SLOTS] = {0};
    uint16_t shared_wframes[HYBRID_WHEEL_SLOTS] = {0};
    uint32_t shared_wcrc[HYBRID_WHEEL_SLOTS] = {0};
#endif
    for (unsigned kind = 0; kind < HC_VEHICLE_COUNT; ++kind) {
        if (!(range->variants & (1u << kind))) continue;
        *sprites += VEHICLE_DIRECTIONS;
#ifndef HC_RENDER_PROBE_VEHICLE_HYBRID_DISC
        if (hybrid_bank && hybrid_bank->models[kind] && used_hybrid < HYBRID_ACTIVE_SLOTS) {
            const HcSaturnVehicleHybridModel *m = hybrid_bank->models[kind];
            bool share_wheel = false;
            uint32_t wcrc = 0u;
            if (m->has_wheels) {
                const size_t wbytes = (size_t)m->wheel_frame_count * m->wheel_cell * m->wheel_cell * sizeof(jo_color);
                wcrc = hc_map_crc32((const uint8_t *)m->wheel_pixels, wbytes);
                for (unsigned ws = 0u; ws < used_wheels; ++ws) {
                    if (m->wheel_cell == shared_wcell[ws] &&
                        m->wheel_frame_count == shared_wframes[ws] &&
                        wcrc == shared_wcrc[ws]) {
                        share_wheel = true;
                        break;
                    }
                }
            }
            if (m->has_wheels && !share_wheel && used_wheels >= HYBRID_WHEEL_SLOTS) continue;
            unsigned extra_sprites = 0;
            *bytes += hybrid_model_vram_estimate(m, !share_wheel, &extra_sprites);
            *sprites += extra_sprites;
            ++used_hybrid;
            if (m->has_wheels && !share_wheel) {
                shared_wcell[used_wheels] = m->wheel_cell;
                shared_wframes[used_wheels] = m->wheel_frame_count;
                shared_wcrc[used_wheels] = wcrc;
                ++used_wheels;
            }
        }
#endif
    }
}

static HC_VEH_COLD void reset_hybrid_state(void)
{
    memset(hybrid_models, 0, sizeof(hybrid_models));
    memset(disc_hybrid_descs, 0, sizeof(disc_hybrid_descs));
    memset(hybrid_wheel_base_adr, 0, sizeof(hybrid_wheel_base_adr));
    memset(hybrid_wheel_frame_units, 0, sizeof(hybrid_wheel_frame_units));
    memset(hybrid_wheel_crc, 0, sizeof(hybrid_wheel_crc));
    memset(hybrid_wheel_frames, 0, sizeof(hybrid_wheel_frames));
    memset(hybrid_wheel_cell, 0, sizeof(hybrid_wheel_cell));
    for (unsigned kind = 0; kind < HC_VEHICLE_COUNT; ++kind)
        hybrid_slot_for_kind[kind] = -1;
}

static HC_VEH_OS HcStatus alloc_wheel_slab(uint8_t cell, uint16_t frame_count,
                                             uint16_t *out_base_adr, uint16_t *out_frame_units,
                                             uint32_t *out_vram_base, uint32_t *out_frame_bytes)
{
    const uint32_t fbytes = hybrid_wheel_frame_bytes(cell);
    const uint32_t total_raw = (uint32_t)frame_count * fbytes;
    uint16_t slab_w = 64u;
    uint32_t row_bytes = 128u;
    uint32_t slab_h = (total_raw + 127u) >> 7;
    if (slab_h > 511u) {
        slab_w = 256u;
        row_bytes = 512u;
        slab_h = (total_raw + 511u) >> 9;
    }
    const uint32_t vram_needed = slab_h * row_bytes;
    if (!slab_h || slab_h > 511u || jo_sprite_free_memory() < vram_needed)
        return HC_CAPACITY;
    const jo_img slab = {.width = slab_w, .height = (unsigned short)slab_h, .data = NULL};
    const int wid = jo_sprite_add(&slab);
    if (wid < 0) return HC_CAPACITY;
    const uint16_t base_adr = __jo_sprite_def[wid].adr;
    *out_base_adr = base_adr;
    *out_frame_units = (uint16_t)(fbytes >> 3);
    *out_vram_base = JO_VDP1_VRAM + 8u * (uint32_t)base_adr;
    *out_frame_bytes = fbytes;
    return HC_OK;
}

static uint8_t wheel_color_index(jo_color c, const jo_color lut[16], unsigned count)
{
    if (!c || count <= 1u) return 0u;
    for (unsigned k = 1u; k < count; ++k) {
        if (lut[k] == c) return (uint8_t)k;
    }
    return 1u;
}

#ifndef HC_RENDER_PROBE_VEHICLE_HYBRID_DISC
static HC_VEH_COLD void encode_wheel_clut4_frame_mem(const jo_color *src, uint8_t cell,
                                                     uint32_t vram_dst)
{
    jo_color lut[16];
    memset(lut, 0, sizeof(lut));
    unsigned count = 1u; /* index 0 = transparent (0x0000), 1..14 = opaque RGB555, 15 = end-code safe */
    const unsigned texels = (unsigned)cell * (unsigned)cell;
    for (unsigned i = 0u; i < texels; ++i) {
        const jo_color c = src[i];
        if (!c) continue;
        bool found = false;
        for (unsigned k = 1u; k < count; ++k) {
            if (lut[k] == c) { found = true; break; }
        }
        if (!found && count < 15u)
            lut[count++] = c;
    }
    volatile uint16_t *const vram16 = (volatile uint16_t *)(uintptr_t)vram_dst;
    for (unsigned k = 0u; k < 16u; ++k)
        vram16[k] = lut[k];
    volatile uint16_t *const pix16 = vram16 + 16u;
    for (unsigned i = 0u; i < texels; i += 4u) {
        const uint16_t n0 = wheel_color_index(src[i + 0u], lut, count);
        const uint16_t n1 = wheel_color_index(src[i + 1u], lut, count);
        const uint16_t n2 = wheel_color_index(src[i + 2u], lut, count);
        const uint16_t n3 = wheel_color_index(src[i + 3u], lut, count);
        pix16[i >> 2] = (uint16_t)((n0 << 12) | (n1 << 8) | (n2 << 4) | n3);
    }
}

static HC_VEH_COLD HcStatus upload_hybrid_model(const HcSaturnVehicleHybridModel *m, unsigned slot,
                                                int8_t wheel_slot, bool *used_new_wheel)
{
    LoadedHybridModel *dst = &hybrid_models[slot];
    const int base_sprite = jo_sprite_count();
    const unsigned free_before = jo_sprite_free_memory();
    int8_t assigned_wheel = -1;
    if (used_new_wheel) *used_new_wheel = false;

    const uint32_t pal_bytes = (uint32_t)m->palette_count * 32u;
    const uint32_t total_raw = pal_bytes + m->atlas_size;
    const uint32_t slab_h = (total_raw + 127u) >> 7; /* 64 px RGB = 128 B/row */
    const uint32_t vram_needed = slab_h * 128u;
    if (!slab_h || slab_h > 511u || jo_sprite_free_memory() < vram_needed)
        return HC_CAPACITY;

    const jo_img slab = {.width = 64u, .height = (unsigned short)slab_h, .data = NULL};
    int id = jo_sprite_add(&slab);
    if (id < 0) return HC_CAPACITY;
    const uint16_t base_adr = __jo_sprite_def[id].adr;
    const uint32_t vram_base = JO_VDP1_VRAM + 8u * (uint32_t)base_adr;

    jo_dma_copy((void *)(uintptr_t)m->palettes, (void *)vram_base, pal_bytes);
    jo_dma_copy((void *)(uintptr_t)m->atlas_bytes, (void *)(vram_base + pal_bytes), m->atlas_size);

    for (unsigned p = 0u; p < m->palette_count; ++p)
        dst->palette_adrs[p] = (uint16_t)(base_adr + p * 4u);
    for (unsigned p = m->palette_count; p < HC_SATURN_VEHICLE_MAX_PALETTES; ++p)
        dst->palette_adrs[p] = dst->palette_adrs[0];
    dst->atlas_base_adr = (uint16_t)(base_adr + pal_bytes / 8u);
    dst->palette_count = m->palette_count;

    if (m->has_wheels) {
        const size_t cell_texels = (size_t)m->wheel_cell * m->wheel_cell;
        const size_t total_wheel_bytes = (size_t)m->wheel_frame_count * cell_texels * sizeof(jo_color);
        const uint32_t wcrc = hc_map_crc32((const uint8_t *)m->wheel_pixels, total_wheel_bytes);
        for (int8_t ws = 0; ws < HYBRID_WHEEL_SLOTS; ++ws) {
            if (hybrid_wheel_frames[ws] == m->wheel_frame_count &&
                hybrid_wheel_cell[ws] == m->wheel_cell &&
                hybrid_wheel_crc[ws] == wcrc) {
                assigned_wheel = ws;
                break;
            }
        }
        if (assigned_wheel < 0) {
            if (wheel_slot < 0 || wheel_slot >= HYBRID_WHEEL_SLOTS) {
                if (jo_sprite_count() != base_sprite) jo_sprite_free_from(base_sprite);
                return HC_CAPACITY;
            }
            uint16_t wbase_adr = 0u, wframe_units = 0u;
            uint32_t wvram_base = 0u, wfbytes = 0u;
            if (alloc_wheel_slab(m->wheel_cell, m->wheel_frame_count,
                                 &wbase_adr, &wframe_units, &wvram_base, &wfbytes) != HC_OK) {
                if (jo_sprite_count() != base_sprite) jo_sprite_free_from(base_sprite);
                return HC_CAPACITY;
            }
            for (unsigned w = 0u; w < m->wheel_frame_count; ++w) {
                const jo_color *pixels = m->wheel_pixels + (size_t)w * cell_texels;
                encode_wheel_clut4_frame_mem(pixels, m->wheel_cell, wvram_base + w * wfbytes);
            }
            hybrid_wheel_base_adr[wheel_slot] = wbase_adr;
            hybrid_wheel_frame_units[wheel_slot] = wframe_units;
            hybrid_wheel_crc[wheel_slot] = wcrc;
            hybrid_wheel_frames[wheel_slot] = m->wheel_frame_count;
            hybrid_wheel_cell[wheel_slot] = m->wheel_cell;
            assigned_wheel = wheel_slot;
            if (used_new_wheel) *used_new_wheel = true;
        }
    }

    dst->model = m;
    dst->wheel_slot = assigned_wheel;
    dst->ready = 1u;
    vehicle_stats.hull_vram_bytes += free_before - jo_sprite_free_memory();
    vehicle_stats.indexed_faces += m->faces_count;
    return HC_OK;
}
#endif

HC_VEH_COLD HcStatus hc_saturn_vehicles_open(unsigned map, HcEdition source_edition, HcMatch *match, HcBuffer scratch)
{
    if (map >= HC_MAPS || (unsigned)source_edition > HC_PC || !match || placed) return HC_INVALID_ARGUMENT;
    const VehicleMap *range = &vehicle_maps[map];
    if (match->config.mode != HC_GAME_SLAYER || !range->count) return HC_OK;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK) return HC_NOT_READY;

    memset(&vehicle_stats, 0, sizeof(vehicle_stats));
    memset(near_state, 0, sizeof(near_state));
#ifndef HC_MATCH_WARTHOGS
    memset(wheel_accum, 0, sizeof(wheel_accum));
    spin_tick_valid = 0u;
    last_spin_tick = 0u;
#endif
    reset_hybrid_state();
    pose_count = 0u;

    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "VEHICLES.HCS");
    const int first = jo_sprite_count();
    if (status == HC_OK && file.bytes != VEHICLE_DISC_BYTES) status = HC_INTEGRITY;
    for (unsigned kind = 0; kind < HC_VEHICLE_COUNT && status == HC_OK; ++kind) {
        if (!(range->variants & (1u << kind))) continue;
        for (unsigned d = 0; d < VEHICLE_DIRECTIONS; ++d) {
            const VehicleFrame *frame = &vehicle_frames[source_edition][kind][d];
            if (!frame->width || !frame->height) { status = HC_MISSING_SOURCE; break; }
            uint32_t bytes = (uint32_t)frame->width * frame->height * 2u;
            uint32_t leading = frame->offset % HC_DISC_SECTOR_BYTES;
            status = hc_saturn_disc_read(&file, frame->offset - leading, leading + bytes, &scratch);
            if (status != HC_OK) break;
            uint8_t *pixels = (uint8_t *)scratch.data + leading;
            if (hc_map_crc32(pixels, bytes) != frame->crc) { status = HC_INTEGRITY; break; }
            const jo_img image = {.width = frame->width, .height = frame->height, .data = (jo_color *)pixels};
            int id = jo_sprite_add(&image);
            if (id < 0) { status = HC_CAPACITY; break; }
            textures[kind][d] = __jo_sprite_def[id].adr;
        }
    }
    hc_saturn_disc_close(&file);

    /* Upload optional hybrid CLUT4 atlas hulls + wheels; roll back cleanly to far sprites if VRAM is tight. */
#ifndef HC_RENDER_PROBE_VEHICLE_HYBRID_DISC
    if (status == HC_OK && hybrid_bank) {
        unsigned next_slot = 0u;
        int8_t next_wheel = 0;
        for (unsigned kind = 0; kind < HC_VEHICLE_COUNT && next_slot < HYBRID_ACTIVE_SLOTS; ++kind) {
            if (!(range->variants & (1u << kind))) continue;
            const HcSaturnVehicleHybridModel *m = hybrid_bank->models[kind];
            if (!m) continue;
            const int8_t wslot = (m->has_wheels && next_wheel < HYBRID_WHEEL_SLOTS) ? next_wheel : (int8_t)-1;
            bool used_new_wheel = false;
            if (upload_hybrid_model(m, next_slot, wslot, &used_new_wheel) == HC_OK) {
                hybrid_slot_for_kind[kind] = (int8_t)next_slot;
                ++next_slot;
                if (used_new_wheel) ++next_wheel;
            }
        }
    }
#endif

#ifdef HC_MATCH_WARTHOGS
    for (unsigned i = 0; i < range->count && status == HC_OK; ++i) {
        const VehicleSite *site = &vehicle_sites[range->first + i];
        if (site->variant >= HC_VEHICLE_COUNT) continue;
        const HcMatchWarthogSource *source = warthog_sources[map][site->variant];
        if (!source) continue;
        /* Scenario origins may lie on the BSP surface. Resolve the source
           mass spheres before the first frame so seats, collision and both
           render paths share the same parked position. */
        HcWarthogMotion parked = {.position = site->position, .yaw = site->rotation[0]};
        status = hc_warthog_place(&parked, &source->chassis,
                                  match->config.collision, match->config.collision_scratch);
        if (status == HC_NOT_READY) parked.position = site->position;
        else if (status != HC_OK) break;
        status = hc_match_warthog_add(match, site->source, parked.position, parked.yaw, source);
        if (status == HC_CAPACITY) status = HC_OK;
    }
#endif
    if (status != HC_OK) {
#ifdef HC_MATCH_WARTHOGS
        match->warthog_count = 0;
#endif
        if (jo_sprite_count() != first) jo_sprite_free_from(first);
        return status;
    }
    first_sprite = first;
    end_sprite = jo_sprite_count();
    edition = source_edition;
    placed = range;
    return HC_OK;
}

HC_VEH_COLD HcStatus hc_saturn_vehicles_close(void)
{
    if (!placed) return HC_OK;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK || jo_sprite_count() != end_sprite)
        return HC_NOT_READY;
    jo_sprite_free_from(first_sprite);
    placed = NULL;
    pose_count = 0u;
    reset_hybrid_state();
    return HC_OK;
}

typedef struct {
    uint16_t vehicle_id;
    uint16_t vcount;
    uint16_t fcount;
    uint8_t palette_count;
    uint8_t axes;
    uint8_t has_wheels;
    uint8_t wheel_cell;
    uint16_t wheel_frames;
    int32_t wheel_radius;
    int32_t bounding_radius;
    int32_t ground_offset;
    uint32_t atlas_bytes;
    uint32_t offset;
    uint32_t nbytes;
    uint32_t crc;
    uint32_t wheel_crc;
} HcvhRow;

static uint16_t hcvh_u16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t hcvh_u32(const uint8_t *p)
{
    return ((uint32_t)hcvh_u16(p) << 16) | hcvh_u16(p + 2);
}

static size_t hcvh_geom_bytes(const HcvhRow *r)
{
    size_t bytes = (size_t)r->vcount * sizeof(jo_pos3D_fixed) +
                   (size_t)r->fcount * sizeof(HcSaturnVehicleFace);
    if (r->has_wheels)
        bytes += (size_t)HC_SATURN_VEHICLE_WHEELS * sizeof(jo_pos3D_fixed) + HCVH_WHEEL_TABLE_BYTES;
    return (bytes + 3u) & ~(size_t)3u;
}

static size_t hcvh_vram_estimate(const HcvhRow *r, bool include_wheels, unsigned *out_sprites)
{
    size_t bytes = hybrid_atlas_vram_bytes(r->palette_count, r->atlas_bytes);
    unsigned sprites = 1u;
    if (r->has_wheels && include_wheels) {
        bytes += hybrid_wheel_slab_vram_bytes(r->wheel_cell, r->wheel_frames);
        sprites += 1u;
    }
    *out_sprites = sprites;
    return bytes;
}

static HC_VEH_COLD HcStatus read_hcvh_directory(HcSaturnDiscFile *file, HcBuffer scratch,
                                                HcvhRow rows[HC_VEHICLE_COUNT], unsigned *out_count)
{
    if (!scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES) return HC_CAPACITY;
    HcStatus status = hc_saturn_disc_read(file, 0u, HC_DISC_SECTOR_BYTES, &scratch);
    if (status != HC_OK) return status;
    const uint8_t *p = (const uint8_t *)scratch.data;
    if (file->bytes < HCVH_HEADER_BYTES || memcmp(p, "HCVH", 4) != 0 ||
        hcvh_u32(p + 4) != HCVH_VERSION || hcvh_u32(p + 16) != file->bytes)
        return HC_INTEGRITY;
    const uint32_t count = hcvh_u32(p + 8);
    const uint32_t data_start = hcvh_u32(p + 12);
    if (!count || count > HC_VEHICLE_COUNT ||
        data_start != HCVH_HEADER_BYTES + count * HCVH_ROW_BYTES ||
        data_start > HC_DISC_SECTOR_BYTES)
        return HC_INTEGRITY;

    uint32_t seen_mask = 0u;
    uint32_t expected_off = data_start;
    for (unsigned i = 0u; i < count; ++i) {
        const uint8_t *r = p + HCVH_HEADER_BYTES + (size_t)i * HCVH_ROW_BYTES;
        HcvhRow row = {
            .vehicle_id = hcvh_u16(r + 0),
            .vcount = hcvh_u16(r + 2),
            .fcount = hcvh_u16(r + 4),
            .palette_count = r[6],
            .axes = r[7],
            .has_wheels = r[8],
            .wheel_cell = r[9],
            .wheel_frames = hcvh_u16(r + 10),
            .wheel_radius = (int32_t)hcvh_u32(r + 12),
            .bounding_radius = (int32_t)hcvh_u32(r + 16),
            .ground_offset = (int32_t)hcvh_u32(r + 20),
            .atlas_bytes = hcvh_u32(r + 24),
            .offset = hcvh_u32(r + 28),
            .nbytes = hcvh_u32(r + 32),
            .crc = hcvh_u32(r + 36)
        };
        if (row.vehicle_id >= HC_VEHICLE_COUNT || (seen_mask & (1u << row.vehicle_id)))
            return HC_INTEGRITY;
        seen_mask |= 1u << row.vehicle_id;
        if (!row.vcount || row.vcount > HC_SATURN_VEHICLE_MAX_VERTS ||
            !row.fcount || row.fcount > HC_SATURN_VEHICLE_MAX_FACES ||
            !row.palette_count || row.palette_count > HC_SATURN_VEHICLE_MAX_PALETTES ||
            !row.atlas_bytes || (row.atlas_bytes & 7u) ||
            row.atlas_bytes > HC_SATURN_VEHICLE_HYBRID_VRAM_CAP ||
            row.atlas_bytes > file->bytes ||
            row.axes > HC_VEHICLE_AXES_NATIVE || row.bounding_radius <= 0 || row.has_wheels > 1u)
            return HC_INTEGRITY;
        uint32_t expected_size = HCVH_PARTS_HEADER_BYTES +
                                 (uint32_t)row.vcount * 12u +
                                 (uint32_t)row.fcount * HCVH_FACE_BYTES +
                                 (uint32_t)row.palette_count * 32u +
                                 row.atlas_bytes;
        if (row.has_wheels) {
            if (row.wheel_cell < 8u || row.wheel_cell > 64u || (row.wheel_cell & 7u) ||
                row.wheel_radius <= 0 || !row.wheel_frames ||
                row.wheel_frames > HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES)
                return HC_INTEGRITY;
            expected_size += (uint32_t)HC_SATURN_VEHICLE_WHEELS * 12u +
                             (uint32_t)row.wheel_frames * row.wheel_cell * row.wheel_cell * 2u +
                             HCVH_WHEEL_TABLE_BYTES;
        }
        if (row.nbytes != expected_size || row.offset != expected_off || (row.offset & 3u) ||
            row.offset > file->bytes || row.nbytes > file->bytes - row.offset)
            return HC_INTEGRITY;
        expected_off += row.nbytes;
        rows[i] = row;
    }
    if (expected_off != file->bytes) return HC_INTEGRITY;
    *out_count = (unsigned)count;
    return HC_OK;
}

typedef struct {
    HcSaturnDiscFile *file;
    HcBuffer scratch;
    uint32_t sector_off;
    uint32_t valid_bytes;
} HcvhDiscWin;

static HC_VEH_COLD HcStatus hcvh_win_ensure(HcvhDiscWin *win, uint32_t off,
                                            const uint8_t **out_ptr, uint32_t *out_avail)
{
    const uint32_t chunk_cap = (uint32_t)(win->scratch.capacity & ~(size_t)(HC_DISC_SECTOR_BYTES - 1u));
    if (!chunk_cap) return HC_CAPACITY;
    if (off >= win->file->bytes) return HC_INTEGRITY;
    if (!win->valid_bytes || off < win->sector_off || off >= win->sector_off + win->valid_bytes) {
        const uint32_t sec = off & ~(uint32_t)(HC_DISC_SECTOR_BYTES - 1u);
        uint32_t take = win->file->bytes - sec;
        if (take > chunk_cap) take = chunk_cap;
        HcStatus st = hc_saturn_disc_read(win->file, sec, take, &win->scratch);
        if (st != HC_OK) {
            win->valid_bytes = 0u;
            return st;
        }
        win->sector_off = sec;
        win->valid_bytes = take;
    }
    const uint32_t in_buf = off - win->sector_off;
    if (in_buf >= win->valid_bytes) return HC_INTEGRITY;
    *out_ptr = (const uint8_t *)win->scratch.data + in_buf;
    *out_avail = win->valid_bytes - in_buf;
    return HC_OK;
}

static HC_VEH_COLD HcStatus hcvh_win_read(HcvhDiscWin *win, uint32_t off, void *dst, uint32_t len)
{
    uint8_t *out = (uint8_t *)dst;
    while (len > 0u) {
        const uint8_t *src = NULL;
        uint32_t avail = 0u;
        HcStatus st = hcvh_win_ensure(win, off, &src, &avail);
        if (st != HC_OK) return st;
        if (avail > len) avail = len;
        memcpy(out, src, avail);
        out += avail;
        off += avail;
        len -= avail;
    }
    return HC_OK;
}

static HC_VEH_COLD HcStatus hcvh_win_crc32(HcvhDiscWin *win, uint32_t off, uint32_t len, uint32_t *out_crc)
{
    uint32_t crc_state = UINT32_MAX;
    while (len > 0u) {
        const uint8_t *src = NULL;
        uint32_t avail = 0u;
        HcStatus st = hcvh_win_ensure(win, off, &src, &avail);
        if (st != HC_OK) return st;
        if (avail > len) avail = len;
        crc_state = hc_map_crc32_update(crc_state, src, avail);
        off += avail;
        len -= avail;
    }
    *out_crc = ~crc_state;
    return HC_OK;
}

static HC_VEH_OS HcStatus hcvh_win_copy_vram32(HcvhDiscWin *win, uint32_t off, uint32_t vram_dst, uint32_t len)
{
    uint32_t buf[64];
    volatile uint32_t *dst32 = (volatile uint32_t *)(uintptr_t)vram_dst;
    while (len > 0u) {
        const uint32_t take = len > sizeof(buf) ? (uint32_t)sizeof(buf) : len;
        HcStatus st = hcvh_win_read(win, off, buf, take);
        if (st != HC_OK) return st;
        const uint32_t words = take >> 2;
        for (uint32_t i = 0u; i < words; ++i)
            *dst32++ = buf[i];
        off += take;
        len -= take;
    }
    return HC_OK;
}

static HC_VEH_OS HcStatus encode_wheel_clut4_frame_stream(HcvhDiscWin *win, uint32_t frame_off,
                                                            uint8_t cell, uint32_t vram_dst)
{
    uint8_t raw[512]; /* 256 RGB555 texels per chunk (always multiple of 4 texels) */
    jo_color lut[16];
    memset(lut, 0, sizeof(lut));
    unsigned count = 1u;
    const uint32_t texels = (uint32_t)cell * (uint32_t)cell;
    volatile uint16_t *const vram16 = (volatile uint16_t *)(uintptr_t)vram_dst;
    volatile uint16_t *pix16 = vram16 + 16u;
    for (unsigned pass = 0u; pass < 2u; ++pass) {
        uint32_t done = 0u;
        while (done < texels) {
            const uint32_t n = (texels - done) > 256u ? 256u : (texels - done);
            HcStatus st = hcvh_win_read(win, frame_off + done * 2u, raw, n * 2u);
            if (st != HC_OK) return st;
            if (pass == 0u) {
                for (uint32_t i = 0u; i < n; ++i) {
                    const jo_color c = hcvh_u16(raw + i * 2u);
                    if (!c) continue;
                    unsigned k = 1u;
                    for (; k < count && lut[k] != c; ++k) {}
                    if (k == count && count < 15u) lut[count++] = c;
                }
            } else {
                for (uint32_t i = 0u; i < n; i += 4u) {
                    uint16_t word = 0u;
                    for (unsigned s = 0u; s < 4u; ++s)
                        word = (uint16_t)((word << 4) | wheel_color_index(hcvh_u16(raw + (i + s) * 2u), lut, count));
                    *pix16++ = word;
                }
            }
            done += n;
        }
        if (pass == 0u) {
            for (unsigned k = 0u; k < 16u; ++k) vram16[k] = lut[k];
        }
    }
    return HC_OK;
}

static HC_VEH_COLD HcStatus hash_hcvh_wheels(HcSaturnDiscFile *file, HcBuffer scratch, uint16_t variants,
                                             HcvhRow rows[HC_VEHICLE_COUNT], unsigned row_count)
{
    HcvhDiscWin win = {.file = file, .scratch = scratch, .sector_off = 0u, .valid_bytes = 0u};
    for (unsigned i = 0u; i < row_count; ++i) {
        HcvhRow *r = &rows[i];
        if (!r->has_wheels || !(variants & (1u << r->vehicle_id))) continue;
        const uint32_t wheel_off = r->offset +
            HCVH_PARTS_HEADER_BYTES +
            (uint32_t)r->vcount * 12u + (uint32_t)r->fcount * HCVH_FACE_BYTES +
            (uint32_t)r->palette_count * 32u + r->atlas_bytes +
            (uint32_t)HC_SATURN_VEHICLE_WHEELS * 12u;
        const uint32_t rem = (uint32_t)r->wheel_frames * r->wheel_cell * r->wheel_cell * 2u;
        HcStatus st = hcvh_win_crc32(&win, wheel_off, rem, &r->wheel_crc);
        if (st != HC_OK) return st;
    }
    return HC_OK;
}

static HC_VEH_COLD void pick_hcvh_rows(uint16_t variants, const HcvhRow all_rows[HC_VEHICLE_COUNT], unsigned row_count,
                                       HcvhRow picked[HYBRID_ACTIVE_SLOTS], unsigned *picked_count,
                                       size_t *out_vram, unsigned *out_sprites, size_t *out_geom)
{
    unsigned count = 0u, wheels_used = 0u, total_sprites = 0u;
    size_t total_vram = 0u, total_geom = 0u;
    uint32_t chosen_mask = 0u;
    uint8_t shared_wcell[HYBRID_WHEEL_SLOTS] = {0};
    uint16_t shared_wframes[HYBRID_WHEEL_SLOTS] = {0};
    uint32_t shared_wcrc[HYBRID_WHEEL_SLOTS] = {0};

    /* Pass 0: wheeled vehicles (Warthog + Rocket Warthog share 1 CLUT4 tire bank);
       Pass 1: hull-only vehicles (Ghost, Scorpion, Banshee, Shade Turret). */
    for (unsigned pass = 0u; pass < 2u && count < HYBRID_ACTIVE_SLOTS; ++pass) {
        for (unsigned i = 0u; i < row_count && count < HYBRID_ACTIVE_SLOTS; ++i) {
            const HcvhRow *r = &all_rows[i];
            if (!(variants & (1u << r->vehicle_id)) || (chosen_mask & (1u << r->vehicle_id)))
                continue;
            if (pass == 0u && !r->has_wheels) continue;
            if (pass == 1u && r->has_wheels) continue;
            bool share_wheel = false;
            if (r->has_wheels) {
                for (unsigned ws = 0u; ws < wheels_used; ++ws) {
                    if (r->wheel_cell == shared_wcell[ws] &&
                        r->wheel_frames == shared_wframes[ws] &&
                        r->wheel_crc == shared_wcrc[ws]) {
                        share_wheel = true;
                        break;
                    }
                }
            }
            if (r->has_wheels && !share_wheel && wheels_used >= HYBRID_WHEEL_SLOTS) continue;

            unsigned spr = 0u;
            const size_t vram = hcvh_vram_estimate(r, !share_wheel, &spr);
            if (total_vram + vram > HC_SATURN_VEHICLE_HYBRID_VRAM_CAP ||
                total_sprites + spr > HC_SATURN_VEHICLE_HYBRID_SPRITE_CAP)
                continue;

            picked[count++] = *r;
            chosen_mask |= 1u << r->vehicle_id;
            total_vram += vram;
            total_sprites += spr;
            total_geom += hcvh_geom_bytes(r);
            if (r->has_wheels && !share_wheel) {
                shared_wcell[wheels_used] = r->wheel_cell;
                shared_wframes[wheels_used] = r->wheel_frames;
                shared_wcrc[wheels_used] = r->wheel_crc;
                ++wheels_used;
            }
        }
    }
    *picked_count = count;
    if (out_vram) *out_vram = total_vram;
    if (out_sprites) *out_sprites = total_sprites;
    if (out_geom) *out_geom = total_geom;
}

/* Called once for validated disc geometry, after the bank checksum and
   all face indices have passed. Only the private draw copy is compacted.
   Keep each part in its original order and preserve pivots and bounds. */
static HC_VEH_COLD void compact_draw_vertices(HcSaturnVehicleHybridModel *model,
                                              jo_pos3D_fixed *verts, HcSaturnVehicleFace *faces)
{
    _Static_assert(HC_SATURN_VEHICLE_MAX_VERTS <= 256, "Draw index width");
    uint8_t index[HC_SATURN_VEHICLE_MAX_VERTS] = {0};
    for (unsigned f=0; f<model->faces_count; ++f)
        for (unsigned j=0; j<4; ++j)
            index[faces[f].v[j]]=1;
    unsigned read=0, written=0;
    for (unsigned part=0; part<HC_SATURN_VEHICLE_MAX_PARTS; ++part) {
        const unsigned end=model->part_vert_end[part];
        for (; read<end; ++read) {
            if (!index[read]) continue;
            if (written!=read) verts[written]=verts[read];
            index[read]=(uint8_t)written++;
        }
        model->part_vert_end[part]=(uint16_t)written;
    }
    model->vertices_count=(uint16_t)written;
    for (unsigned f=0; f<model->faces_count; ++f)
        for (unsigned j=0; j<4; ++j)
            faces[f].v[j]=index[faces[f].v[j]];
}

HC_VEH_COLD HcStatus hc_saturn_vehicles_budget_hybrid_disc(unsigned map, HcGameMode mode, HcBuffer scratch,
                                                           size_t *vram_bytes, unsigned *sprites,
                                                           size_t *geom_bytes)
{
    if (vram_bytes) *vram_bytes = 0u;
    if (sprites) *sprites = 0u;
    if (geom_bytes) *geom_bytes = 0u;
    if (map >= HC_MAPS || !vram_bytes || !sprites || !geom_bytes) return HC_INVALID_ARGUMENT;
    const VehicleMap *range = &vehicle_maps[map];
    if (mode != HC_GAME_SLAYER || !range->count || !range->variants) return HC_OK;

    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "VEHHYBR.HCB");
    if (status != HC_OK) return status;
    HcvhRow all_rows[HC_VEHICLE_COUNT];
    unsigned row_count = 0u;
    status = read_hcvh_directory(&file, scratch, all_rows, &row_count);
    if (status == HC_OK)
        status = hash_hcvh_wheels(&file, scratch, range->variants, all_rows, row_count);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;

    HcvhRow picked[HYBRID_ACTIVE_SLOTS];
    unsigned picked_count = 0u;
    pick_hcvh_rows(range->variants, all_rows, row_count, picked, &picked_count,
                   vram_bytes, sprites, geom_bytes);
    return HC_OK;
}

HC_VEH_COLD HcStatus hc_saturn_vehicles_open_hybrid_disc(unsigned map, HcGameMode mode,
                                                         HcBuffer geom_arena, HcBuffer scratch)
{
    if (map >= HC_MAPS) return HC_INVALID_ARGUMENT;
    const VehicleMap *range = &vehicle_maps[map];
    if (mode != HC_GAME_SLAYER || !range->count || !range->variants) return HC_OK;
    if (!placed || placed != range) return HC_NOT_READY;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != end_sprite)
        return HC_NOT_READY;
    if (!geom_arena.data || ((uintptr_t)geom_arena.data & 3u) || !scratch.data)
        return HC_OK; /* Graceful far-sprite fallback if caller has no geometry arena/scratch. */

    const uintptr_t raw_s = (uintptr_t)scratch.data;
    const size_t align_pad = (4u - (raw_s & 3u)) & 3u;
    if (align_pad >= scratch.capacity) return HC_OK;
    HcBuffer aligned_scratch = {(uint8_t *)scratch.data + align_pad, scratch.capacity - align_pad, 0u};
    if (aligned_scratch.capacity < HC_DISC_SECTOR_BYTES) return HC_OK;

    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "VEHHYBR.HCB");
    if (status == HC_MISSING_SOURCE) return HC_OK;
    if (status != HC_OK) return status;

    HcvhRow all_rows[HC_VEHICLE_COUNT];
    unsigned row_count = 0u;
    status = read_hcvh_directory(&file, aligned_scratch, all_rows, &row_count);
    if (status == HC_OK)
        status = hash_hcvh_wheels(&file, aligned_scratch, range->variants, all_rows, row_count);
    if (status != HC_OK) {
        hc_saturn_disc_close(&file);
        return status;
    }

    HcvhRow picked[HYBRID_ACTIVE_SLOTS];
    unsigned picked_count = 0u;
    pick_hcvh_rows(range->variants, all_rows, row_count, picked, &picked_count, NULL, NULL, NULL);

    unsigned next_slot = 0u;
    int8_t next_wheel = 0;
    for (unsigned s = 0u; s < HYBRID_ACTIVE_SLOTS; ++s) {
        if (hybrid_models[s].ready) {
            next_slot = s + 1u;
            if (hybrid_models[s].wheel_slot >= next_wheel)
                next_wheel = (int8_t)(hybrid_models[s].wheel_slot + 1);
        }
    }

    HcvhDiscWin win = {.file = &file, .scratch = aligned_scratch, .sector_off = 0u, .valid_bytes = 0u};
    size_t geom_used = 0u;
    for (unsigned i = 0u; i < picked_count && next_slot < HYBRID_ACTIVE_SLOTS; ++i) {
        const HcvhRow *r = &picked[i];
        if (hybrid_slot_for_kind[r->vehicle_id] >= 0) continue;
        int8_t assigned_wheel = -1;
        if (r->has_wheels) {
            for (int8_t ws = 0; ws < HYBRID_WHEEL_SLOTS; ++ws) {
                if (hybrid_wheel_frames[ws] == r->wheel_frames &&
                    hybrid_wheel_cell[ws] == r->wheel_cell &&
                    hybrid_wheel_crc[ws] == r->wheel_crc) {
                    assigned_wheel = ws;
                    break;
                }
            }
            if (assigned_wheel < 0 && next_wheel >= HYBRID_WHEEL_SLOTS) continue;
        }
        const bool need_new_wheel = r->has_wheels && assigned_wheel < 0;

        const size_t need_geom = hcvh_geom_bytes(r);
        if (need_geom > geom_arena.capacity - geom_used) continue;

        unsigned est_sprites = 0u;
        const size_t est_vram = hcvh_vram_estimate(r, need_new_wheel, &est_sprites);
        if (jo_sprite_free_memory() < est_vram + HCVH_VRAM_HEADROOM) continue;

        uint32_t payload_crc = 0u;
        status = hcvh_win_crc32(&win, r->offset, r->nbytes, &payload_crc);
        if (status != HC_OK) break;
        if (payload_crc != r->crc) {
            status = HC_INTEGRITY;
            break;
        }

        uint32_t cur_off = r->offset;
        struct {
            uint16_t pve[HC_SATURN_VEHICLE_MAX_PARTS];
            uint16_t pad;
            jo_pos3D_fixed piv[HC_SATURN_VEHICLE_MAX_PARTS];
        } phdr;
        _Static_assert(sizeof(phdr) == HCVH_PARTS_HEADER_BYTES, "Parts header wire layout");
        status = hcvh_win_read(&win, cur_off, &phdr, sizeof(phdr));
        if (status != HC_OK) break;
        cur_off += HCVH_PARTS_HEADER_BYTES;
        if (phdr.pve[0] > phdr.pve[1] ||
            phdr.pve[1] > phdr.pve[2] ||
            phdr.pve[2] != r->vcount) {
            status = HC_INTEGRITY;
            break;
        }

        /* Unpack persistent geometry into caller's 4-byte-aligned Low Work RAM arena. */
        uint8_t *dst = (uint8_t *)geom_arena.data + geom_used;
        const uint32_t vbytes = (uint32_t)r->vcount * (uint32_t)sizeof(jo_pos3D_fixed);
        jo_pos3D_fixed *verts = (jo_pos3D_fixed *)(void *)dst;
        status = hcvh_win_read(&win, cur_off, verts, vbytes);
        if (status != HC_OK) break;
        dst += vbytes;
        cur_off += vbytes;

        _Static_assert(sizeof(HcSaturnVehicleFace) == HCVH_FACE_BYTES, "Face wire layout");
        const uint32_t fbytes = (uint32_t)r->fcount * HCVH_FACE_BYTES;
        HcSaturnVehicleFace *faces = (HcSaturnVehicleFace *)(void *)dst;
        status = hcvh_win_read(&win, cur_off, faces, fbytes);
        if (status != HC_OK) break;
        cur_off += fbytes;
        const uint32_t atlas_units = r->atlas_bytes >> 3;
        bool face_ok = true;
        for (unsigned f = 0u; f < r->fcount; ++f) {
            const HcSaturnVehicleFace *fc = &faces[f];
            const uint32_t patch_units = ((fc->size_code & HC_VEHICLE_PATCH_SIZE_MASK) == HC_VEHICLE_PATCH_16X8) ? 8u : 4u;
            const uint8_t pal_id = (uint8_t)((fc->meta >> 5) & 7u);
            if (fc->v[0] >= r->vcount || fc->v[1] >= r->vcount ||
                fc->v[2] >= r->vcount || fc->v[3] >= r->vcount ||
                (fc->size_code & (uint8_t)~(HC_VEHICLE_PATCH_SIZE_MASK | HC_VEHICLE_PATCH_HALF_TRANS)) != 0u ||
                pal_id >= r->palette_count ||
                (uint32_t)fc->tex_off_div8 + patch_units > atlas_units) {
                face_ok = false;
                status = HC_INTEGRITY;
                break;
            }
        }
        if (!face_ok) break;
        dst += fbytes;

        const uint32_t pal_bytes = (uint32_t)r->palette_count * 32u;
        const uint32_t total_raw = pal_bytes + r->atlas_bytes;
        const uint32_t pal_off = cur_off;
        cur_off += total_raw;

        jo_pos3D_fixed *wheel_centers = NULL;
        uint32_t wf_off = 0u;
        uint8_t *wheel_table = NULL;
        if (r->has_wheels) {
            const uint32_t wc_bytes = (uint32_t)HC_SATURN_VEHICLE_WHEELS * (uint32_t)sizeof(jo_pos3D_fixed);
            wheel_centers = (jo_pos3D_fixed *)(void *)dst;
            status = hcvh_win_read(&win, cur_off, wheel_centers, wc_bytes);
            if (status != HC_OK) break;
            dst += wc_bytes;
            cur_off += wc_bytes;

            wf_off = cur_off;
            cur_off += (uint32_t)r->wheel_frames * r->wheel_cell * r->wheel_cell * 2u;

            wheel_table = dst;
            status = hcvh_win_read(&win, cur_off, wheel_table, HCVH_WHEEL_TABLE_BYTES);
            if (status != HC_OK) break;
        }

        const int base_sprite = jo_sprite_count();
        const unsigned free_before = jo_sprite_free_memory();
        const uint32_t slab_h = (total_raw + 127u) >> 7; /* 64 px RGB = 128 B/row */
        const uint32_t vram_needed = slab_h * 128u;
        if (!slab_h || slab_h > 511u || jo_sprite_free_memory() < vram_needed)
            continue;

        const jo_img slab = {.width = 64u, .height = (unsigned short)slab_h, .data = NULL};
        const int id = jo_sprite_add(&slab);
        if (id < 0) continue;
        const uint16_t base_adr = __jo_sprite_def[id].adr;
        const uint32_t vram_base = JO_VDP1_VRAM + 8u * (uint32_t)base_adr;

        HcStatus up = hcvh_win_copy_vram32(&win, pal_off, vram_base, total_raw);

        bool used_new_wheel = false;
        if (up == HC_OK && need_new_wheel) {
            uint16_t wbase_adr = 0u, wframe_units = 0u;
            uint32_t wvram_base = 0u, wfbytes = 0u;
            up = alloc_wheel_slab(r->wheel_cell, r->wheel_frames,
                                  &wbase_adr, &wframe_units, &wvram_base, &wfbytes);
            if (up == HC_OK) {
                const uint32_t frame_src_bytes = (uint32_t)r->wheel_cell * r->wheel_cell * 2u;
                for (unsigned w = 0u; w < r->wheel_frames && up == HC_OK; ++w) {
                    up = encode_wheel_clut4_frame_stream(&win, wf_off + w * frame_src_bytes,
                                                         r->wheel_cell, wvram_base + w * wfbytes);
                }
                if (up == HC_OK) {
                    hybrid_wheel_base_adr[next_wheel] = wbase_adr;
                    hybrid_wheel_frame_units[next_wheel] = wframe_units;
                    hybrid_wheel_crc[next_wheel] = r->wheel_crc;
                    hybrid_wheel_frames[next_wheel] = r->wheel_frames;
                    hybrid_wheel_cell[next_wheel] = r->wheel_cell;
                    assigned_wheel = next_wheel;
                    used_new_wheel = true;
                }
            }
        }

        if (up != HC_OK) {
            if (jo_sprite_count() != base_sprite) jo_sprite_free_from(base_sprite);
            if (up != HC_CAPACITY) { status = up; break; }
            continue;
        }

        HcSaturnVehicleHybridModel *dm = &disc_hybrid_descs[next_slot];
        memset(dm, 0, sizeof(*dm));
        dm->vertices = verts;
        dm->faces = faces;
        dm->atlas_size = r->atlas_bytes;
        dm->vertices_count = r->vcount;
        dm->faces_count = r->fcount;
        for (unsigned p = 0u; p < HC_SATURN_VEHICLE_MAX_PARTS; ++p) {
            dm->part_vert_end[p] = phdr.pve[p];
            dm->part_pivots[p] = phdr.piv[p];
        }
        dm->palette_count = r->palette_count;
        dm->axes = r->axes;
        dm->has_wheels = r->has_wheels;
        dm->wheel_cell = r->wheel_cell;
        dm->wheel_centers = wheel_centers;
        dm->wheel_radius = r->wheel_radius;
        dm->wheel_frame_count = r->wheel_frames;
        dm->wheel_table = wheel_table;
        dm->bounding_radius = r->bounding_radius;
        dm->ground_offset = r->ground_offset;
        compact_draw_vertices(dm, verts, faces);

        LoadedHybridModel *lm = &hybrid_models[next_slot];
        for (unsigned p = 0u; p < r->palette_count; ++p)
            lm->palette_adrs[p] = (uint16_t)(base_adr + p * 4u);
        for (unsigned p = r->palette_count; p < HC_SATURN_VEHICLE_MAX_PALETTES; ++p)
            lm->palette_adrs[p] = lm->palette_adrs[0];
        lm->atlas_base_adr = (uint16_t)(base_adr + (pal_bytes >> 3));
        lm->palette_count = r->palette_count;
        lm->model = &disc_hybrid_descs[next_slot];
        lm->wheel_slot = assigned_wheel;
        lm->ready = 1u;
        vehicle_stats.hull_vram_bytes += free_before - jo_sprite_free_memory();
        vehicle_stats.indexed_faces += r->fcount;
        hybrid_slot_for_kind[r->vehicle_id] = (int8_t)next_slot;
        ++next_slot;
        if (used_new_wheel) ++next_wheel;
        geom_used += need_geom;
    }

    hc_saturn_disc_close(&file);
    end_sprite = jo_sprite_count();
    return status;
}

/* Nearest 45-degree source view, sampled from the vehicle toward the observer. */
static HC_VEH_OS unsigned direction8(HcCollisionPoint position, int32_t cosine, int32_t sine, HcCollisionPoint camera)
{
    const int64_t dx = (int64_t)camera.x - position.x;
    const int64_t dy = (int64_t)camera.y - position.y;
    const int64_t x = dx * cosine + dy * sine;
    const int64_t y = dy * cosine - dx * sine;
    const int64_t ax = (x < 0 ? -x : x) >> 15;
    const int64_t ay = (y < 0 ? -y : y) >> 15;
    unsigned d;
    if (ay * 65536 <= ax * 27146) d = x < 0 ? 4 : 0;
    else if (ax * 65536 <= ay * 27146) d = 2;
    else d = x < 0 ? 3 : 1;
    return (y < 0 ? 8 - d : d) & 7u;
}

/* Nearest 22.5-degree source view (0..15) for hybrid spinning wheel sprite selection. */
static HC_VEH_OS unsigned direction16(HcCollisionPoint position, int32_t cosine, int32_t sine, HcCollisionPoint camera)
{
    const int64_t dx = (int64_t)camera.x - position.x;
    const int64_t dy = (int64_t)camera.y - position.y;
    const int64_t x = dx * cosine + dy * sine;
    const int64_t y = dy * cosine - dx * sine;
    const int64_t ax = (x < 0 ? -x : x) >> 15;
    const int64_t ay = (y < 0 ? -y : y) >> 15;
    unsigned d;
    if (ay * 65536 <= ax * 13036) d = 0u;
    else if (ay * 65536 <= ax * 43790) d = 1u;
    else if (ax * 65536 <= ay * 13036) d = 4u;
    else if (ax * 65536 <= ay * 43790) d = 3u;
    else d = 2u;
    if (x < 0) d = 8u - d;
    return (y < 0 ? 16u - d : d) & 15u;
}

static HC_VEH_OS bool transform_world_to_view(const int32_t matrix[12], HcCollisionPoint position, int32_t ground_offset,
                                              int32_t out[3])
{
    const int64_t src[3] = {
        (int64_t)position.x * 16,
        -(int64_t)position.z * 16 + ground_offset,
        (int64_t)position.y * 16
    };
    for (unsigned axis = 0; axis < 3; ++axis) {
        if (src[axis] < INT32_MIN || src[axis] > INT32_MAX) return false;
    }
    for (unsigned axis = 0; axis < 3; ++axis) {
        int64_t sum = 0;
        for (unsigned j = 0; j < 3; ++j)
            sum += (int64_t)matrix[j * 3u + axis] * src[j];
        sum = (sum >> 16) + matrix[9u + axis];
        if (sum < INT32_MIN || sum > INT32_MAX) return false;
        out[axis] = (int32_t)sum;
    }
    return true;
}

static HC_VEH_OS bool sphere_outside_viewport(const int32_t view[3], int32_t radius, const jo_vdp1_window *window)
{
    const int32_t near_z = __jo_vdp1_near_z;
    if ((int64_t)view[2] + radius <= near_z) return true;
    if (view[2] <= radius) return false;
    const int64_t focal = __jo_vdp1_projection_distance;
    const int64_t z = view[2];
    const int64_t left_edge = (int64_t)(window->center_x - window->left + 2);
    const int64_t right_edge = (int64_t)(window->right - window->center_x + 2);
    const int64_t top_edge = (int64_t)(window->center_y - window->top + 2);
    const int64_t bottom_edge = (int64_t)(window->bottom - window->center_y + 2);
    if (((int64_t)view[0] + radius) * focal < -left_edge * z * 65536) return true;
    if (((int64_t)view[0] - radius) * focal > right_edge * z * 65536) return true;
    if (((int64_t)view[1] + radius) * focal < -top_edge * z * 65536) return true;
    if (((int64_t)view[1] - radius) * focal > bottom_edge * z * 65536) return true;
    return false;
}

static HC_VEH_OS HcStatus stage_wheel_sprite(const jo_pos3D_fixed *local_center, jo_fixed radius,
                                             uint8_t cell, uint16_t lut_adr, uint16_t src_adr,
                                             bool flip, const jo_vdp1_window *window)
{
    jo_pos3D_fixed center;
    jo_3d_transform_point(local_center, &center);
    const int32_t focal = __jo_vdp1_projection_distance;
    if (center.z <= __jo_vdp1_near_z || focal <= 0 || center.z <= (focal >> 14)) return HC_OK;
    const int origin_x = window->center_x - window->origin_x;
    const int origin_y = window->center_y - window->origin_y;
    const int32_t inv_z = jo_fixed_div(focal, center.z);
    if (inv_z <= 0) return HC_OK;
    const int32_t x0 = origin_x + (int32_t)((((int64_t)center.x - radius) * inv_z) >> 32);
    const int32_t y0 = origin_y + (int32_t)((((int64_t)center.y - radius) * inv_z) >> 32);
    const int32_t x1 = origin_x + (int32_t)((((int64_t)center.x + radius) * inv_z) >> 32) - 1;
    const int32_t y1 = origin_y + (int32_t)((((int64_t)center.y + radius) * inv_z) >> 32) - 1;
    if (x0 > x1 || y0 > y1) return HC_OK;
    if (x0 < -1024 || x1 > 1023 || y0 < -1024 || y1 > 1023) return HC_OK;
    const int wl = window->left - window->origin_x;
    const int wr = window->right - window->origin_x;
    const int wt = window->top - window->origin_y;
    const int wb = window->bottom - window->origin_y;
    if (x1 < wl || x0 > wr || y1 < wt || y0 > wb) return HC_OK;
    const jo_vdp1_command command = {
        .ctrl = (unsigned short)(JO_VDP1_CMD_SCALED_SPRITE | (flip ? JO_VDP1_H_FLIP : 0u)),
        .pmod = (unsigned short)(JO_VDP1_COLOR_MODE_16_LOOKUP |
                                 JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN),
        .colr = lut_adr,
        .srca = src_adr,
        .size = (unsigned short)(((unsigned)cell / 8u) << 8 | cell),
        .xa = (short)x0, .ya = (short)y0,
        .xc = (short)x1, .yc = (short)y1
    };
    /* Sort at outer tire tread surface rather than inner axle so wheel wells never swallow tires. */
    const int32_t front_z = center.z > (radius >> 1) ? (center.z - (radius >> 1)) : center.z;
    const int key = (int)(front_z >> 16) + __jo_vdp1_depth_bias;
    return hc_saturn_scene_append(&command, key < 0 ? 0u : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
}

typedef struct {
    short sx, sy;
    uint16_t z_q1; /* (view.z >> 15) in 1..32767; 0 = behind near plane or outside VDP1 range */
} HybridProjVert;

typedef struct {
    jo_fixed cols[3][3];
    jo_fixed tx, ty, tz;
    int32_t focal, near_z, min_div_z, max_z;
    int origin_x, origin_y;
} HybridProjCtx;

static HC_VEH_COLD void project_hybrid_vert(const jo_pos3D_fixed *lp, const HybridProjCtx *ctx,
                                            HybridProjVert *out)
{
    const jo_fixed vz = jo_fixed_dot((const jo_fixed *)lp, ctx->cols[2]) + ctx->tz;
    if (vz <= ctx->near_z || vz <= ctx->min_div_z || vz >= ctx->max_z) {
        out->z_q1 = 0u;
        return;
    }
    /* As in the map transform, overlap the two independent dot products
       with the hardware divide. Both eyes retain their own focal length. */
#ifdef __sh__
    JO_SH2_DVSR = vz;
    JO_SH2_DVDNTH = ctx->focal >> 16;
    JO_SH2_DVDNTL = (uint32_t)ctx->focal << 16;
    __asm__ volatile("" ::: "memory");
#endif
    jo_fixed vx = jo_fixed_dot((const jo_fixed *)lp, ctx->cols[0]) + ctx->tx;
    jo_fixed vy = jo_fixed_dot((const jo_fixed *)lp, ctx->cols[1]) + ctx->ty;
#ifdef __sh__
    __asm__ volatile("" : "+r"(vx), "+r"(vy));
    const jo_fixed inv_z = (jo_fixed)JO_SH2_DVDNTL;
#else
    const jo_fixed inv_z = jo_fixed_div(ctx->focal, vz);
#endif
    const int32_t sx = ctx->origin_x + jo_fixed_mult_to_int(vx, inv_z);
    const int32_t sy_px = ctx->origin_y + jo_fixed_mult_to_int(vy, inv_z);
    if (sx < -1024 || sx > 1023 || sy_px < -1024 || sy_px > 1023) {
        out->z_q1 = 0u;
        return;
    }
    const uint32_t zq = (uint32_t)vz >> 15;
    out->sx = (short)sx;
    out->sy = (short)sy_px;
    out->z_q1 = (uint16_t)(zq ? zq : 1u);
}

static HC_VEH_OS bool push_vehicle_matrix(const HcSaturnVehicleHybridModel *m, HcCollisionPoint position,
                                            uint16_t yaw, int16_t pitch, int16_t roll)
{
    const int64_t tx = (int64_t)position.x * 16;
    const int64_t ty = -(int64_t)position.z * 16 + m->ground_offset;
    const int64_t tz = (int64_t)position.y * 16;
    if (tx < INT32_MIN || tx > INT32_MAX || ty < INT32_MIN || ty > INT32_MAX ||
        tz < INT32_MIN || tz > INT32_MAX)
        return false;

    jo_3d_push_matrix();
    jo_3d_translate_matrix_fixed((jo_fixed)tx, (jo_fixed)ty, (jo_fixed)tz);
    if (yaw) __jo_3d_rotate(JO_3D_AXIS_Y, (jo_angle)(-(int32_t)yaw));
    /* Jo Z-axis rotation turns +X toward +Y (down), so negate +pitch to lift nose upward (-Y). */
    if (pitch) __jo_3d_rotate(JO_3D_AXIS_Z, (jo_angle)(-(int32_t)pitch));
    if (roll) __jo_3d_rotate(JO_3D_AXIS_X, (jo_angle)roll);

    jo_fixed (*mat)[3] = __jo_3d_current_matrix();
    if (m->axes == HC_VEHICLE_AXES_Y_UP_Z_FWD) {
        /* Proper right-handed basis mapping (det = +1):
           Source hull (+X left, +Y up, +Z forward) -> Jo (+Z left, -Y up, +X forward). */
        for (unsigned c = 0; c < 3; ++c) {
            const jo_fixed rx = mat[0][c], ry = mat[1][c], rz = mat[2][c];
            mat[0][c] = rz;
            mat[1][c] = -ry;
            mat[2][c] = rx;
        }
    }

    return true;
}

#ifdef HC_MATCH_WARTHOGS
/* Return the minimum shift needed to keep the driver's tires in view.
   Use the same pose, lens and wheel sprite extents as the actual draw. */
HC_VEH_COLD int hc_saturn_driver_overflow(const HcMatchWarthog *car, const jo_vdp1_window *window)
{
    if (!placed || !car || car->source->chassis.vehicle_class != HC_VCLASS_WARTHOG) return 0;
    const LoadedHybridModel *loaded = NULL;
    for (unsigned i = 0; i < placed->count; ++i) {
        const VehicleSite *site = &vehicle_sites[placed->first + i];
        if (site->source != car->site || site->variant >= HC_VEHICLE_COUNT) continue;
        const int slot = hybrid_slot_for_kind[site->variant];
        if (slot >= 0) loaded = &hybrid_models[slot];
        break;
    }
    if (!loaded || !loaded->ready || loaded->wheel_slot < 0 || !loaded->model->has_wheels) return 0;
    const HcSaturnVehicleHybridModel *m = loaded->model;
    if (!push_vehicle_matrix(m, car->motion.position, car->motion.yaw, car->motion.pitch, car->motion.roll))
        return 0;
    int overflow = 0;
    const int lower = window->bottom - window->center_y;
    for (unsigned i = 0; i < HC_SATURN_VEHICLE_WHEELS; ++i) {
        jo_pos3D_fixed center;
        jo_3d_transform_point(&m->wheel_centers[i], &center);
        if (center.z <= __jo_vdp1_near_z || center.z <= (__jo_vdp1_projection_distance >> 14)) {
            overflow = 0;
            break;
        }
        const int32_t inv_z = jo_fixed_div(__jo_vdp1_projection_distance, center.z);
        const int bottom = (int)((((int64_t)center.y + m->wheel_radius) * inv_z) >> 32) - 1;
        if (bottom > lower + overflow) overflow = bottom - lower;
    }
    jo_3d_pop_matrix();
    /* A wall can force the camera inside the vehicle. Never move the
       projection axis outside its window in that case. */
    return overflow < window->center_y - window->top ? overflow : 0;
}
#endif

static __attribute__((noinline)) HcStatus stage_hybrid_vehicle(const LoadedHybridModel *loaded, HcCollisionPoint position,
                                     uint16_t yaw, int16_t pitch, int16_t roll,
                                     uint16_t turret_yaw, int16_t turret_pitch, int32_t barrel_recoil_q16,
                                     int32_t cosine, int32_t sine, uint8_t wheel_spin, int16_t steering,
                                     HcCollisionPoint camera, const jo_vdp1_window *window)
{
    const HcSaturnVehicleHybridModel *m = loaded->model;
    const int32_t focal = __jo_vdp1_projection_distance;
    if (focal <= 0) return HC_OK;

    if (!push_vehicle_matrix(m, position, yaw, pitch, roll)) return HC_NOT_READY;
    jo_fixed (*mat)[3] = __jo_3d_current_matrix();

    /* Pre-transpose the 3x3 rotation matrix once per vehicle for SH-2 MAC.L dot products. */
    HybridProjCtx ctx;
    for (unsigned c = 0u; c < 3u; ++c) {
        ctx.cols[c][0] = mat[0][c];
        ctx.cols[c][1] = mat[1][c];
        ctx.cols[c][2] = mat[2][c];
    }
    ctx.tx = mat[3][0];
    ctx.ty = mat[3][1];
    ctx.tz = mat[3][2];
    ctx.focal = focal;
    ctx.near_z = __jo_vdp1_near_z;
    ctx.min_div_z = focal >> 14;
    ctx.max_z = (int32_t)(16000u << 16);
    ctx.origin_x = window->center_x - window->origin_x;
    ctx.origin_y = window->center_y - window->origin_y;
    const int wl = window->left - window->origin_x;
    const int wr = window->right - window->origin_x;
    const int wt = window->top - window->origin_y;
    const int wb = window->bottom - window->origin_y;

    const uint16_t delta_yaw = (uint16_t)(turret_yaw - yaw);
    const unsigned p0_end = m->part_vert_end[0];
    const unsigned p1_end = m->part_vert_end[1];
    const unsigned vcount = m->vertices_count;
    const jo_pos3D_fixed * const verts = m->vertices;
    const bool has_p2_anim = (delta_yaw != 0u || turret_pitch != 0 || barrel_recoil_q16 != 0);
    const unsigned rigid_end = delta_yaw ? p0_end : (has_p2_anim ? p1_end : vcount);

    /* Transform and project all articulated vertices:
       part 0 = chassis, part 1 = yaw turret, part 2 = pitch gun/barrel/pod mounted on part 1. */
    HybridProjVert pv[HC_SATURN_VEHICLE_MAX_VERTS];
    for (unsigned v = 0u; v < rigid_end; ++v)
        project_hybrid_vert(&verts[v], &ctx, &pv[v]);
    if (rigid_end < vcount) {
        const jo_fixed cy = delta_yaw ? jo_cos_angle((jo_angle)delta_yaw) : JO_FIXED_1;
        const jo_fixed sy = delta_yaw ? jo_sin_angle((jo_angle)delta_yaw) : 0;
        const jo_fixed cp = turret_pitch ? jo_cos_angle((jo_angle)turret_pitch) : JO_FIXED_1;
        const jo_fixed sp = turret_pitch ? jo_sin_angle((jo_angle)turret_pitch) : 0;
        const jo_pos3D_fixed p1 = m->part_pivots[1];
        const jo_pos3D_fixed p2 = m->part_pivots[2];
        for (unsigned v = rigid_end; v < vcount; ++v) {
            jo_pos3D_fixed lp = verts[v];
            if (v >= p1_end && (turret_pitch || barrel_recoil_q16)) {
                const jo_fixed dy = lp.y - p2.y;
                const jo_fixed dz = lp.z - p2.z - barrel_recoil_q16;
                lp.y = p2.y + jo_fixed_mult(dy, cp) + jo_fixed_mult(dz, sp);
                lp.z = p2.z + jo_fixed_mult(dz, cp) - jo_fixed_mult(dy, sp);
            }
            if (delta_yaw) {
                const jo_fixed dx = lp.x - p1.x;
                const jo_fixed dz = lp.z - p1.z;
                lp.x = p1.x + jo_fixed_mult(dx, cy) + jo_fixed_mult(dz, sy);
                lp.z = p1.z + jo_fixed_mult(dz, cy) - jo_fixed_mult(dx, sy);
            }
            project_hybrid_vert(&lp, &ctx, &pv[v]);
        }
    }

    HcStatus status = HC_OK;
    const uint16_t atlas_base = loaded->atlas_base_adr;
    const uint16_t * const pal_adrs = loaded->palette_adrs;
    const int depth_bias = __jo_vdp1_depth_bias;
    /* No draws can interleave within a hull. Reserve the same upper bound
       admitted by the per-view budget and commit only the surviving faces. */
    if (!hc_saturn_scene_is_building()) {
        jo_3d_pop_matrix();
        return HC_NOT_READY;
    }
    unsigned reserved=0, written=0;
    uint16_t *keys;
    jo_vdp1_command *commands=hc_saturn_scene_reserve(m->faces_count,&keys,&reserved);
    if (reserved<m->faces_count) {
        if (reserved) hc_saturn_scene_commit(0);
        jo_3d_pop_matrix();
        HcStatus fault=hc_saturn_scene_status();
        return fault==HC_OK ? HC_CAPACITY : fault;
    }
    for (unsigned f = 0u; f < m->faces_count; ++f) {
        const HcSaturnVehicleFace *face = &m->faces[f];
        const HybridProjVert *v0 = &pv[face->v[0]];
        const HybridProjVert *v1 = &pv[face->v[1]];
        const HybridProjVert *v2 = &pv[face->v[2]];
        const HybridProjVert *v3 = &pv[face->v[3]];
        if (!v0->z_q1 || !v1->z_q1 || !v2->z_q1 || !v3->z_q1) continue;

        short x0 = v0->sx, y0 = v0->sy;
        short x1 = v1->sx, y1 = v1->sy;
        short x2 = v2->sx, y2 = v2->sy;
        short x3 = v3->sx, y3 = v3->sy;

        /* Viewport bounds reject. */
        if ((x0 < wl && x1 < wl && x2 < wl && x3 < wl) ||
            (x0 > wr && x1 > wr && x2 > wr && x3 > wr) ||
            (y0 < wt && y1 < wt && y2 < wt && y3 < wt) ||
            (y0 > wb && y1 > wb && y2 > wb && y3 > wb))
            continue;

        const uint8_t flags = face->meta & 7u;
        const int32_t cross = (int32_t)(x2 - x0) * (int32_t)(y3 - y1) -
                              (int32_t)(x3 - x1) * (int32_t)(y2 - y0);
        if (cross < 0) {
            if (!(flags & HC_VEHICLE_FACE_TWO_SIDED)) continue;
            /* Dual-plane backface: mirror vertex order so VDP1 draws CW cleanly. */
            short tmp = x0; x0 = x1; x1 = tmp;
            tmp = y0; y0 = y1; y1 = tmp;
            tmp = x2; x2 = x3; x3 = tmp;
            tmp = y2; y2 = y3; y3 = tmp;
        }

        /* Unbiased Z-sort depth: (z0+z1+z2+z3)/4 for native quads, (z0+z1+z2)/3 for triangles. */
        int z_int;
        if (flags & HC_VEHICLE_FACE_IS_TRI)
            z_int = (int)((((uint32_t)v0->z_q1 + v1->z_q1 + v2->z_q1) * 21845u) >> 17);
        else
            z_int = (int)(((uint32_t)v0->z_q1 + v1->z_q1 + v2->z_q1 + v3->z_q1) >> 3);
        const int key = z_int + depth_bias;
        const uint8_t pal_id = (uint8_t)((face->meta >> 5) & 7u);
        const uint8_t sc = face->size_code;
        const uint16_t pmod = (uint16_t)(JO_VDP1_COLOR_MODE_16_LOOKUP |
                                         JO_VDP1_END_CODE_DISABLE |
                                         JO_VDP1_WINDOW_IN |
                                         ((sc & HC_VEHICLE_PATCH_HALF_TRANS)
                                             ? JO_VDP1_COLOR_CALC_HALF_TRANSPARENT : 0u));
        jo_vdp1_command *cmd=commands+written;
        cmd->ctrl=JO_VDP1_CMD_DISTORTED_SPRITE;
        cmd->link=0;
        cmd->pmod=pmod;
        cmd->colr=pal_adrs[pal_id];
        cmd->srca=(unsigned short)(atlas_base+face->tex_off_div8);
        cmd->size=(sc & HC_VEHICLE_PATCH_SIZE_MASK)==HC_VEHICLE_PATCH_16X8
                   ? VDP1_SIZE_16X8 : VDP1_SIZE_8X8;
        cmd->xa=x0; cmd->ya=y0;
        cmd->xb=x1; cmd->yb=y1;
        cmd->xc=x2; cmd->yc=y2;
        cmd->xd=x3; cmd->yd=y3;
        cmd->grda=0;
        cmd->reserved=0;
        keys[written++]=key<0 ? 0u : key>JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key;
    }
    hc_saturn_scene_commit(written);
    status=hc_saturn_scene_status();
    if (status!=HC_OK) {
        jo_3d_pop_matrix();
        return status;
    }

    if (m->has_wheels && loaded->wheel_slot >= 0) {
        const unsigned yaw16 = direction16(position, cosine, sine, camera);
        /* Front tires (indices 0 = right-front, 2 = left-front) turn visibly with steering lock. */
        int steer_step = steering / 3600;
        if (steer_step > 2) steer_step = 2;
        if (steer_step < -2) steer_step = -2;
        const uint16_t wbase_adr = hybrid_wheel_base_adr[loaded->wheel_slot];
        const uint16_t wstride = hybrid_wheel_frame_units[loaded->wheel_slot];
        for (unsigned w = 0; w < HC_SATURN_VEHICLE_WHEELS && status == HC_OK; ++w) {
            const unsigned wyaw = (w == 0u || w == 2u)
                ? ((yaw16 + (unsigned)(16 - steer_step)) & 15u)
                : yaw16;
            const unsigned cell = m->wheel_table[wyaw * 16u + (wheel_spin & 7u) * 2u + (w / 2u)];
            const unsigned frame_id = cell >> 1;
            if (frame_id >= m->wheel_frame_count) {
                status = HC_INTEGRITY;
                break;
            }
            const uint16_t lut_adr = (uint16_t)(wbase_adr + frame_id * wstride);
            const uint16_t src_adr = (uint16_t)(lut_adr + 4u);
            status = stage_wheel_sprite(&m->wheel_centers[w], m->wheel_radius,
                                        m->wheel_cell, lut_adr, src_adr, (cell & 1u) != 0, window);
        }
    }
    jo_3d_pop_matrix();
    return status;
}

#ifndef HC_MATCH_WARTHOGS
static HC_VEH_COLD void update_wheel_spin(const HcMatch *match)
{
    (void)match;
}
#endif

#ifdef HC_MATCH_WARTHOGS
static HC_VEH_COLD void apply_vehicle_recoil(const HcMatchWarthog *car, uint8_t variant,
                                             uint16_t turret_yaw, HcCollisionPoint *position,
                                             int16_t *pitch, int16_t *turret_pitch,
                                             int32_t *barrel_recoil_q16)
{
    if (!car || !car->source || !car->source->primary_weapon || !car->primary_wait_q16)
        return;
    const uint32_t iv = car->source->primary_weapon->interval_q16;
    if (variant == HC_SCORPION) {
        /* Crisp 90mm cannon recoil kickback on articulated part 2 barrel + hull kick. */
        const uint32_t recoil_win = 8u * 65536u;
        if (iv > recoil_win && car->primary_wait_q16 > iv - recoil_win) {
            const uint32_t rem_q16 = car->primary_wait_q16 - (iv - recoil_win);
            const int32_t kick = (int32_t)(rem_q16 >> 16); /* 1..8 */
            const int32_t rc = (int32_t)(jo_cos_angle((jo_angle)turret_yaw) >> 1);
            const int32_t rs = (int32_t)(jo_sin_angle((jo_angle)turret_yaw) >> 1);
            *barrel_recoil_q16 = kick * 32768; /* Up to 0.25 wu bore recoil on part 2 */
            position->x -= (int32_t)(((int64_t)rc * kick * 900) >> 15);
            position->y -= (int32_t)(((int64_t)rs * kick * 900) >> 15);
            *pitch = (int16_t)(*pitch - kick * 90);
        }
    } else if (variant == HC_GUN_TURRET) {
        /* Authentic Shade Turret firing recoil on articulated part 2 twin-plasma gun pod:
           snappy backward kick (-Z in Y_UP_Z_FWD) + upward muzzle pitch kickback,
           smoothly recovering over primary_weapon->interval_q16. */
        const uint32_t iv_s = iv >> 12;
        if (iv_s > 0u) {
            uint32_t rem_s = car->primary_wait_q16 >> 12;
            if (rem_s > iv_s) rem_s = iv_s;
#ifdef __sh__
            uint32_t q8 = (uint32_t)jo_int_div((int)(rem_s * 255u), (int)iv_s);
#else
            uint32_t q8 = (rem_s * 255u) / iv_s;
#endif
            if (q8 > 255u) q8 = 255u;
            *barrel_recoil_q16 = (int32_t)(q8 * 448u);
            int32_t tp = (int32_t)*turret_pitch + (int32_t)((q8 * 940u) >> 8);
            if (tp > 12000) tp = 12000;
            *turret_pitch = (int16_t)tp;
        }
    }
}
#endif

HC_VEH_OS HcStatus hc_saturn_vehicles_stage(const HcMatch *match, unsigned view, HcCollisionPoint camera, uint32_t *mask)
{
    if (!mask) return HC_INVALID_ARGUMENT;
    *mask = 0;
    if (!placed) return HC_OK;
    if (!match || view >= match->config.roster.humans || view >= HC_VIEWS || __jo_vdp1_current_window != (int)view)
        return HC_INVALID_ARGUMENT;
#ifndef HC_MATCH_WARTHOGS
    update_wheel_spin(match);
#endif

    HcStatus status;
    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];

#ifdef HC_MATCH_WARTHOGS
    HcVehicleSeat occupied_seat = HC_VSEAT_NONE;
    const HcMatchWarthog *occupied = hc_match_vehicle_occupant(match, view, &occupied_seat);
    (void)occupied_seat;
    const unsigned first_pass = occupied ? 0u : 1u;
#else
    const unsigned first_pass = 1u;
#endif

    for (unsigned pass = first_pass; pass < 2u; ++pass) {
    for (unsigned i = 0; i < placed->count; ++i) {
        const VehicleSite *site = &vehicle_sites[placed->first + i];
#ifdef HC_MATCH_WARTHOGS
        const bool is_driven = (occupied != NULL && occupied->site == site->source);
#else
        const bool is_driven = false;
#endif
        if ((pass == 0u) != is_driven) continue;

        HcCollisionPoint position = site->position;
        uint16_t yaw = site->rotation[0];
        uint16_t turret_yaw = yaw;
        int16_t pitch = (int16_t)site->rotation[1];
        int16_t roll = (int16_t)site->rotation[2];
        int16_t turret_pitch = 0;
        int32_t barrel_recoil_q16 = 0;
        int32_t cosine = site->basis[0], sine = site->basis[1];
#ifdef HC_MATCH_WARTHOGS
        uint8_t spin = 0u;
#else
        uint8_t spin = (i < MAX_VEHICLE_SITES) ? (uint8_t)(((uint32_t)wheel_accum[i] >> 13) & 7u) : 0u;
#endif
        int16_t steering = 0;
        bool yaw_changed = false;

#ifdef HC_MATCH_WARTHOGS
        const HcMatchWarthog *car = hc_match_warthog_site(match, site->source);
#endif
        const HcSaturnVehiclePose *override = find_pose_override(site->source);
        if (override) {
            position = override->position;
            if (override->yaw != yaw) {
                yaw = override->yaw;
                yaw_changed = true;
            }
            pitch = override->pitch;
            roll = override->roll;
            turret_yaw = override->turret_yaw;
            turret_pitch = override->turret_pitch;
            spin = override->wheel_spin & 7u;
        }
#ifdef HC_MATCH_WARTHOGS
        else if (car) {
            position = car->motion.position;
            if (car->motion.yaw != yaw) {
                yaw = car->motion.yaw;
                yaw_changed = true;
            }
            pitch = car->motion.pitch;
            roll = car->motion.roll;
            turret_yaw = car->motion.turret_yaw;
            turret_pitch = car->motion.turret_pitch;
        }
        if (car) {
            /* Drive tire spin, front wheel steering, and turret pitch from authoritative motion. */
            spin = (uint8_t)((car->motion.wheel_spin >> 13) & 7u);
            steering = car->motion.steering;
            if (!turret_pitch) turret_pitch = car->motion.turret_pitch;
        }
        if (car && (site->variant == HC_SCORPION || site->variant == HC_GUN_TURRET))
            apply_vehicle_recoil(car, site->variant, turret_yaw, &position, &pitch,
                                 &turret_pitch, &barrel_recoil_q16);
#endif
        const int8_t hslot = (site->variant < HC_VEHICLE_COUNT) ? hybrid_slot_for_kind[site->variant] : (int8_t)-1;
        if (hslot >= 0 && hybrid_models[hslot].ready) {
            const LoadedHybridModel *loaded = &hybrid_models[hslot];
            const HcSaturnVehicleHybridModel *m = loaded->model;
            int32_t view_pos[3];
            if (transform_world_to_view(matrix, position, m->ground_offset, view_pos)) {
                if (!is_driven && sphere_outside_viewport(view_pos, m->bounding_radius, window)) {
                    if (i < MAX_VEHICLE_SITES) near_state[view][i] = 0u;
                    continue;
                }
                int span;
                if (is_driven || view_pos[2] <= __jo_vdp1_near_z) {
                    span = HC_SATURN_VEHICLE_ENTER_PX;
                } else {
                    const int32_t focal_px = __jo_vdp1_projection_distance >> 16;
                    int32_t r_q8 = m->bounding_radius >> 8;
                    int32_t z_q8 = view_pos[2] >> 8;
                    if (focal_px <= 0 || r_q8 <= 0) {
                        span = 0;
                    } else if (z_q8 <= 0) {
                        span = 1024;
                    } else {
                        const int32_t scale2 = 2 * focal_px;
                        while (r_q8 > INT32_MAX / scale2) {
                            r_q8 >>= 1;
                            z_q8 >>= 1;
                        }
                        if (z_q8 <= 0) {
                            span = 1024;
                        } else {
                            const int32_t projected = (r_q8 * scale2) / z_q8;
                            span = projected > 1024 ? 1024 : (int)projected;
                        }
                    }
                }
                const bool was_near = (i < MAX_VEHICLE_SITES) && near_state[view][i] != 0u;
                const bool split_view = (window->bottom - window->top) < 160;
                const int enter_px = split_view ? ((HC_SATURN_VEHICLE_ENTER_PX * 2) / 3) : HC_SATURN_VEHICLE_ENTER_PX;
                const int leave_px = split_view ? ((HC_SATURN_VEHICLE_LEAVE_PX * 2) / 3) : HC_SATURN_VEHICLE_LEAVE_PX;
                const bool prefer_near = is_driven || span >= enter_px ||
                                         (was_near && span > leave_px);
                if (prefer_near) {
                    const uint32_t used_now = hc_saturn_scene_command_mark();
                    const uint32_t remaining = is_driven ? 0u : ((placed->count - 1u - i) + HYBRID_HEADROOM_COMMANDS);
                    const uint32_t available = (command_budget > used_now + remaining)
                                               ? (command_budget - used_now - remaining) : 0u;
                    const uint32_t needed = (uint32_t)m->faces_count +
                                            (m->has_wheels ? (uint32_t)HC_SATURN_VEHICLE_WHEELS : 0u);
                    if (available >= needed) {
                        if (yaw_changed && m->has_wheels && loaded->wheel_slot >= 0) {
                            cosine = (int32_t)(jo_cos_angle((jo_angle)yaw) >> 1);
                            sine = (int32_t)(jo_sin_angle((jo_angle)yaw) >> 1);
                            if (cosine > 32767) cosine = 32767;
                            if (cosine < -32767) cosine = -32767;
                            if (sine > 32767) sine = 32767;
                            if (sine < -32767) sine = -32767;
                            yaw_changed = false;
                        }
                        status = stage_hybrid_vehicle(loaded, position, yaw, pitch, roll,
                                                      turret_yaw, turret_pitch, barrel_recoil_q16,
                                                      cosine, sine, spin, steering, camera, window);
                        if (status == HC_OK) {
                            if (i < MAX_VEHICLE_SITES) near_state[view][i] = 1u;
                            ++vehicle_stats.near_staged[view];
                            *mask |= 1u << site->variant;
                            continue;
                        }
                        if (status != HC_NOT_READY && status != HC_CAPACITY) return status;
                    }
                    ++vehicle_stats.budget_fallbacks[view];
                }
            }
        }
        if (i < MAX_VEHICLE_SITES) near_state[view][i] = 0u;

        int32_t far_cos = cosine, far_sin = sine;
        if (site->variant == HC_GUN_TURRET && turret_yaw != yaw) {
            far_cos = (int32_t)(jo_cos_angle((jo_angle)turret_yaw) >> 1);
            far_sin = (int32_t)(jo_sin_angle((jo_angle)turret_yaw) >> 1);
        } else if (yaw_changed) {
            far_cos = (int32_t)(jo_cos_angle((jo_angle)yaw) >> 1);
            far_sin = (int32_t)(jo_sin_angle((jo_angle)yaw) >> 1);
            if (far_cos > 32767) far_cos = 32767;
            if (far_cos < -32767) far_cos = -32767;
            if (far_sin > 32767) far_sin = 32767;
            if (far_sin < -32767) far_sin = -32767;
        }
        unsigned d = direction8(position, far_cos, far_sin, camera);
        const VehicleFrame *frame = &vehicle_frames[edition][site->variant][d];
        const HcBillboardExtent extent = {frame->scale * frame->width, frame->scale * frame->height,
                                         frame->scale * frame->anchor_x, frame->scale * frame->anchor_y};
        HcEffectRect rect;
        uint16_t depth;
        status = hc_grenade_billboard(matrix, __jo_vdp1_projection_distance, __jo_vdp1_near_z,
            window->center_x, window->center_y, position, extent, &rect, &depth);
        if (status == HC_NOT_READY) continue;
        if (status != HC_OK) return status;
        const int right = rect.x + rect.width - 1, bottom = rect.y + rect.height - 1;
        if (right < window->left || rect.x > window->right || bottom < window->top || rect.y > window->bottom)
            continue;
        const jo_vdp1_command command = {
            .ctrl = JO_VDP1_CMD_SCALED_SPRITE,
            .pmod = JO_VDP1_COLOR_MODE_RGB | JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN,
            .srca = textures[site->variant][d], .size = (unsigned short)((frame->width / 8u) << 8 | frame->height),
            .xa = (short)(rect.x - window->origin_x), .ya = (short)(rect.y - window->origin_y),
            .xc = (short)(right - window->origin_x), .yc = (short)(bottom - window->origin_y),
        };
        int key = (int)depth + __jo_vdp1_depth_bias;
        status = hc_saturn_scene_append(&command, key < 0 ? 0u : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
        if (status != HC_OK) return status;
        ++vehicle_stats.far_staged[view];
        *mask |= 1u << site->variant;
    }
    }
    return HC_OK;
}

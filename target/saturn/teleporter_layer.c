#include "teleporter_layer.h"

#include <string.h>
#include "disc_io.h"
#include "hc/map_bank.h"
#include "scene_transaction.h"
#ifdef HC_RENDER_PROBE_SKYBOX
#include "skybox_layer.h"
#endif

enum {
    HCTP_HEADER_BYTES = 16,
    HCTP_ROW_BYTES = 40,
    HCTP_CLUT_BYTES = 32,
    PAD_MERGE_RADIUS_Q16 = 32768, /* 0.5 source units: merge coincident two-way portal pads */
    PORTAL_HEADROOM_COMMANDS = 16
};

typedef struct {
    uint16_t width;
    uint16_t height;
    uint8_t format;
    uint8_t blend;
    uint8_t frame_ticks;
    uint8_t flags;
    HcBillboardExtent extent;
    uint32_t offset;
    uint32_t bytes;
    uint32_t crc;
} DiscFrameRow;

typedef struct {
    uint16_t depth;
    uint16_t pad_index;
    int16_t x0, y0, x1, y1;
} StagedCandidate;

static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t read_u32(const uint8_t *p)
{
    return ((uint32_t)read_u16(p) << 16) | read_u16(p + 2);
}

static bool valid_extent(HcBillboardExtent e)
{
    return e.width > 0 && e.height > 0 &&
           e.width <= 4 * 65536 && e.height <= 4 * 65536 &&
           e.anchor_x >= 0 && e.anchor_x <= e.width &&
           e.anchor_y >= 0 && e.anchor_y <= e.height;
}

static bool valid_dimensions(uint16_t width, uint16_t height, uint8_t format)
{
    if (width < 8u || width > 64u || (width & 7u) || height < 8u || height > 64u)
        return false;
    return format == HC_TELEPORTER_TEX_RGB555 || format == HC_TELEPORTER_TEX_CLUT4;
}

static uint16_t build_pmod(uint8_t format, uint8_t blend_mode)
{
    uint16_t pmod = (format == HC_TELEPORTER_TEX_CLUT4 ? JO_VDP1_COLOR_MODE_16_LOOKUP : JO_VDP1_COLOR_MODE_RGB) |
                    JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN;
    if (blend_mode == HC_TELEPORTER_BLEND_HALF)
        pmod |= JO_VDP1_COLOR_CALC_HALF_TRANSPARENT;
    else if (blend_mode == HC_TELEPORTER_BLEND_MESH)
        pmod |= JO_VDP1_MESH;
    return pmod;
}

static size_t frame_payload_bytes(uint16_t width, uint16_t height, uint8_t format)
{
    if (format == HC_TELEPORTER_TEX_CLUT4)
        return HCTP_CLUT_BYTES + ((size_t)width * height / 2u);
    return (size_t)width * height * 2u;
}

static size_t frame_vram_bytes(uint16_t width, uint16_t height, uint8_t format)
{
    const size_t raw = frame_payload_bytes(width, height, format);
    return (raw + 31u) & ~(size_t)31u;
}

static HcStatus read_disc_index(const HcSaturnDiscFile *file, const uint8_t *p, HcEdition edition,
                                DiscFrameRow rows[HC_SATURN_TELEPORTER_MAX_FRAMES], unsigned *out_count)
{
    const uint32_t version = read_u32(p + 4);
    if (memcmp(p, "HCTP", 4) != 0 || (version != 1u && version != 2u) || read_u32(p + 12) != file->bytes)
        return HC_INTEGRITY;
    const uint32_t total_rows = read_u32(p + 8);
    if (!total_rows || total_rows > 2u * HC_SATURN_TELEPORTER_MAX_FRAMES ||
        HCTP_HEADER_BYTES + (size_t)total_rows * HCTP_ROW_BYTES > HC_DISC_SECTOR_BYTES)
        return HC_INTEGRITY;

    uint32_t expected_offset = version * HC_DISC_SECTOR_BYTES;
    unsigned matched = 0u;
    for (uint32_t i = 0; i < total_rows; ++i) {
        const uint8_t *r = p + HCTP_HEADER_BYTES + (size_t)i * HCTP_ROW_BYTES;
        const uint16_t row_edition = read_u16(r + 0);
        const uint16_t frame_idx = read_u16(r + 2);
        const uint16_t width = read_u16(r + 4);
        const uint16_t height = read_u16(r + 6);
        const uint8_t format = r[8];
        const uint8_t blend = r[9];
        const uint8_t frame_ticks = r[10];
        const uint8_t flags = r[11];
        const HcBillboardExtent extent = {
            (int32_t)read_u32(r + 12), (int32_t)read_u32(r + 16),
            (int32_t)read_u32(r + 20), (int32_t)read_u32(r + 24)
        };
        const uint32_t offset = read_u32(r + 28);
        const uint32_t bytes = read_u32(r + 32);
        const uint32_t crc = read_u32(r + 36);
        if (row_edition > HC_PC || frame_idx >= HC_SATURN_TELEPORTER_MAX_FRAMES ||
            !valid_dimensions(width, height, format) || blend > HC_TELEPORTER_BLEND_OPAQUE ||
            !frame_ticks || frame_ticks > 30u || !valid_extent(extent) ||
            bytes != frame_payload_bytes(width, height, format) ||
            offset != expected_offset || offset > file->bytes || bytes > file->bytes - offset)
            return HC_INTEGRITY;
        const uint32_t sectors = (bytes + HC_DISC_SECTOR_BYTES - 1u) / HC_DISC_SECTOR_BYTES;
        if (sectors > (file->bytes - offset) / HC_DISC_SECTOR_BYTES)
            return HC_INTEGRITY;
        expected_offset += sectors * HC_DISC_SECTOR_BYTES;
        if (row_edition == (uint16_t)edition) {
            if (frame_idx != matched || matched >= HC_SATURN_TELEPORTER_MAX_FRAMES)
                return HC_INTEGRITY;
            rows[matched++] = (DiscFrameRow){
                .width = width, .height = height, .format = format, .blend = blend,
                .frame_ticks = frame_ticks, .flags = flags, .extent = extent,
                .offset = offset, .bytes = bytes, .crc = crc
            };
        }
    }
    if (expected_offset != file->bytes) return HC_INTEGRITY;
    if (!matched) return HC_MISSING_SOURCE;
    if (version == 2u) {
        if (matched <= HC_RECEIVER_ROWS) return HC_INTEGRITY;
        const unsigned first = matched - HC_RECEIVER_ROWS;
        for (unsigned i = 0; i < matched; ++i) {
            const DiscFrameRow *row = &rows[i];
            if (i < first) {
                if (row->flags & 12u) return HC_INTEGRITY;
                continue;
            }
            const bool cone = ((i - first) & 1u) != 0;
            if (row->flags != (cone ? 8u : 4u) ||
                row->format != HC_TELEPORTER_TEX_CLUT4 ||
                row->blend != (cone ? HC_TELEPORTER_BLEND_HALF : HC_TELEPORTER_BLEND_OPAQUE) ||
                memcmp(&row->extent, &rows[first].extent, sizeof(row->extent))) return HC_INTEGRITY;
        }
    }
    *out_count = matched;
    return HC_OK;
}

static HcStatus open_disc_index(HcSaturnDiscFile *file, HcEdition edition, unsigned map,
                                HcSaturnTeleporterLayer *layer, HcBuffer scratch,
                                DiscFrameRow rows[HC_SATURN_TELEPORTER_MAX_FRAMES], unsigned *count)
{
    if (!scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES)
        return HC_CAPACITY;
    HcStatus status = hc_saturn_disc_open(file, "TELEPORT.HCT");
    if (status == HC_OK) status = hc_saturn_disc_read(file, 0u, HC_DISC_SECTOR_BYTES, &scratch);
    if (status == HC_OK) status = read_disc_index(file, scratch.data, edition, rows, count);
    if (status != HC_OK || read_u32((const uint8_t *)scratch.data + 4) == 1u) return status;
    if (map >= HC_MAPS) return HC_INVALID_ARGUMENT;
    status = hc_saturn_disc_read(file, HC_DISC_SECTOR_BYTES, HC_DISC_SECTOR_BYTES, &scratch);
    if (status != HC_OK) return status;
    const uint8_t *p = scratch.data;
    if (read_u32(p) != 14u || hc_map_crc32(p+8, HC_DISC_SECTOR_BYTES-8) != read_u32(p+4))
        return HC_INTEGRITY;
    unsigned sites = 0;
    for (unsigned i = 0; i < 14u; ++i) {
        const uint8_t *r = p+8+i*28u;
        if (read_u32(r) >= HC_MAPS) return HC_INTEGRITY;
        if (read_u32(r) != map) continue;
        if (sites >= HC_RECEIVER_SITES) return HC_INTEGRITY;
        if (layer) {
            layer->receivers[sites].exit = (HcCollisionPoint){
                (int32_t)read_u32(r+4), (int32_t)read_u32(r+8), (int32_t)read_u32(r+12)};
            layer->receivers[sites].origin = (HcCollisionPoint){
                (int32_t)read_u32(r+16), (int32_t)read_u32(r+20), (int32_t)read_u32(r+24)};
        }
        ++sites;
    }
    if (layer) {
        layer->has_sites = 1;
        layer->receiver_count = (uint8_t)sites;
        layer->receiver_extent = rows[*count-HC_RECEIVER_ROWS].extent;
    }
    if (!sites) *count -= HC_RECEIVER_ROWS;
    return HC_OK;
}

HcStatus hc_saturn_teleporters_budget_disc(HcEdition edition, unsigned map, HcBuffer scratch,
                                           size_t *bytes, unsigned *sprites)
{
    if ((unsigned)edition > HC_PC || !bytes || !sprites) return HC_INVALID_ARGUMENT;
    HcSaturnDiscFile file = {0};
    DiscFrameRow rows[HC_SATURN_TELEPORTER_MAX_FRAMES];
    unsigned count = 0u;
    HcStatus status = open_disc_index(&file, edition, map, NULL, scratch, rows, &count);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    size_t total = 0u;
    for (unsigned i = 0; i < count; ++i)
        total += frame_vram_bytes(rows[i].width, rows[i].height, rows[i].format);
    *bytes = total;
    *sprites = count;
    return HC_OK;
}

HcStatus hc_saturn_teleporters_budget_bank(const HcSaturnTeleporterSourceBank *bank,
                                           size_t *bytes, unsigned *sprites)
{
    if (!bank || !bank->frames || !bank->frame_count || bank->frame_count > HC_SATURN_TELEPORTER_MAX_FRAMES ||
        !bank->frame_ticks || bank->frame_ticks > 30u || bank->blend_mode > HC_TELEPORTER_BLEND_OPAQUE ||
        !valid_extent(bank->extent) || !bytes || !sprites)
        return HC_INVALID_ARGUMENT;
    size_t total = 0u;
    for (unsigned i = 0; i < bank->frame_count; ++i) {
        const HcSaturnTeleporterSourceFrame *f = &bank->frames[i];
        if (!f->pixels || !valid_dimensions(f->width, f->height, f->format))
            return HC_INVALID_ARGUMENT;
        if (f->format == HC_TELEPORTER_TEX_CLUT4 && !f->palette)
            return HC_INVALID_ARGUMENT;
        total += frame_vram_bytes(f->width, f->height, f->format);
    }
    *bytes = total;
    *sprites = bank->frame_count;
    return HC_OK;
}

static HcStatus upload_frame(const void *pixels, const jo_color *palette,
                             uint16_t width, uint16_t height, uint8_t format, uint8_t blend,
                             HcSaturnTeleporterSprite *out)
{
    const size_t needed = frame_vram_bytes(width, height, format);
    if (jo_sprite_free_memory() < needed)
        return HC_CAPACITY;
    int id;
    if (format == HC_TELEPORTER_TEX_CLUT4) {
        id = jo_sprite_add_4bits_lut((const unsigned char *)pixels, width, height, palette);
    } else {
        const jo_img image = {.width = width, .height = height, .data = (jo_color *)(uintptr_t)pixels};
        id = jo_sprite_add(&image);
    }
    if (id < 0)
        return HC_CAPACITY;
    out->address = __jo_sprite_def[id].adr;
    out->lut = (format == HC_TELEPORTER_TEX_CLUT4) ? __jo_sprite_lut[id] : JO_VDP1_NO_PALETTE;
    out->size = (uint16_t)(((unsigned)width / 8u) << 8 | height);
    out->pmod = build_pmod(format, blend);
    return HC_OK;
}

static void init_layer_defaults(HcSaturnTeleporterLayer *layer, int first_sprite, unsigned vram_used,
                                uint8_t frame_count, uint8_t frame_ticks, uint8_t flags,
                                HcBillboardExtent extent)
{
    layer->first_sprite = first_sprite;
    layer->end_sprite = jo_sprite_count();
    layer->vram_bytes = vram_used;
    layer->frame_count = frame_count;
    layer->frame_ticks = frame_ticks;
    layer->flags = flags;
    layer->extent = extent;
    layer->max_per_view = HC_SATURN_TELEPORTER_DEFAULT_MAX_PER_VIEW;
    layer->max_distance_q16 = HC_SATURN_TELEPORTER_DEFAULT_MAX_DIST_Q16;
    layer->command_budget = HC_SATURN_SCENE_LIST_LIMIT;
    layer->ready = true;
}

HcStatus hc_saturn_teleporters_open_disc(HcSaturnTeleporterLayer *out, HcEdition edition, unsigned map,
                                         HcBuffer scratch)
{
    if (!out || out->ready || (unsigned)edition > HC_PC || !scratch.data)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    HcSaturnDiscFile file = {0};
    DiscFrameRow rows[HC_SATURN_TELEPORTER_MAX_FRAMES];
    unsigned count = 0u;
    const int first = jo_sprite_count();
    const unsigned free_before = jo_sprite_free_memory();
    HcSaturnTeleporterLayer layer = {0};

    HcStatus status = open_disc_index(&file, edition, map, &layer, scratch, rows, &count);
    for (unsigned i = 0; status == HC_OK && i < count; ++i) {
        const DiscFrameRow *row = &rows[i];
        if (scratch.capacity < row->bytes) {
            status = HC_CAPACITY;
            break;
        }
        status = hc_saturn_disc_read(&file, row->offset, row->bytes, &scratch);
        if (status != HC_OK) break;
        if (hc_map_crc32(scratch.data, row->bytes) != row->crc) {
            status = HC_INTEGRITY;
            break;
        }
        if (row->format == HC_TELEPORTER_TEX_CLUT4) {
            jo_color palette[16];
            const uint8_t *raw = (const uint8_t *)scratch.data;
            for (unsigned c = 0; c < 16u; ++c)
                palette[c] = (jo_color)read_u16(raw + c * 2u);
            status = upload_frame(raw + HCTP_CLUT_BYTES, palette, row->width, row->height,
                                  row->format, row->blend, &layer.frames[i]);
        } else {
            status = upload_frame(scratch.data, NULL, row->width, row->height,
                                  row->format, row->blend, &layer.frames[i]);
        }
    }
    hc_saturn_disc_close(&file);
    if (status != HC_OK) {
        if (jo_sprite_count() != first) jo_sprite_free_from(first);
        return status;
    }
    init_layer_defaults(&layer, first, free_before - jo_sprite_free_memory(),
                        (uint8_t)(count - (layer.receiver_count ? HC_RECEIVER_ROWS : 0u)), rows[0].frame_ticks, rows[0].flags, rows[0].extent);
    *out = layer;
    return HC_OK;
}

HcStatus hc_saturn_teleporters_open_bank(HcSaturnTeleporterLayer *out,
                                         const HcSaturnTeleporterSourceBank *bank)
{
    size_t vram_needed = 0u;
    unsigned sprite_needed = 0u;
    if (!out || out->ready) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_saturn_teleporters_budget_bank(bank, &vram_needed, &sprite_needed);
    if (status != HC_OK) return status;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    const int first = jo_sprite_count();
    const unsigned free_before = jo_sprite_free_memory();
    HcSaturnTeleporterLayer layer = {0};
    for (unsigned i = 0; status == HC_OK && i < bank->frame_count; ++i) {
        const HcSaturnTeleporterSourceFrame *f = &bank->frames[i];
        status = upload_frame(f->pixels, f->palette, f->width, f->height,
                              f->format, bank->blend_mode, &layer.frames[i]);
    }
    if (status != HC_OK) {
        if (jo_sprite_count() != first) jo_sprite_free_from(first);
        return status;
    }
    init_layer_defaults(&layer, first, free_before - jo_sprite_free_memory(),
                        bank->frame_count, bank->frame_ticks, bank->flags, bank->extent);
    *out = layer;
    return HC_OK;
}

HcStatus hc_saturn_teleporters_close(HcSaturnTeleporterLayer *layer)
{
    if (!layer || !layer->ready) return HC_OK;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite)
        return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    *layer = (HcSaturnTeleporterLayer){0};
    return HC_OK;
}

static bool pad_near(HcCollisionPoint a, HcCollisionPoint b)
{
    const int64_t dx = (int64_t)a.x - b.x;
    const int64_t dy = (int64_t)a.y - b.y;
    const int64_t dz = (int64_t)a.z - b.z;
    if (dx < -PAD_MERGE_RADIUS_Q16 || dx > PAD_MERGE_RADIUS_Q16 ||
        dy < -PAD_MERGE_RADIUS_Q16 || dy > PAD_MERGE_RADIUS_Q16 ||
        dz < -PAD_MERGE_RADIUS_Q16 || dz > PAD_MERGE_RADIUS_Q16)
        return false;
    return dx * dx + dy * dy + dz * dz <= (int64_t)PAD_MERGE_RADIUS_Q16 * PAD_MERGE_RADIUS_Q16;
}

static void add_unique_pad(HcSaturnTeleporterLayer *layer, HcCollisionPoint pos, uint8_t is_exit_only)
{
    for (unsigned i = 0; i < layer->pad_count; ++i) {
        if (pad_near(layer->pads[i].position, pos)) {
            if (!is_exit_only) layer->pads[i].is_exit_only = 0u;
            return;
        }
    }
    if (layer->pad_count >= HC_SATURN_TELEPORTER_MAX_PORTALS) return;
    const uint8_t idx = layer->pad_count++;
    layer->pads[idx] = (HcSaturnTeleporterPad){
        .position = pos,
        .is_exit_only = is_exit_only,
        .phase = (uint8_t)((idx * 3u) & 15u)
    };
}

HcStatus hc_saturn_teleporters_bind_map(HcSaturnTeleporterLayer *layer,
                                        const HcMapTeleporter *teleporters, size_t count)
{
    if (!layer || (count && !teleporters)) return HC_INVALID_ARGUMENT;
    layer->pad_count = 0u;
    layer->bound_source = teleporters;
    layer->bound_count = count;
    for (size_t i = 0; i < count; ++i) {
        const HcCollisionPoint ent = {teleporters[i].entrance[0], teleporters[i].entrance[1], teleporters[i].entrance[2]};
        add_unique_pad(layer, ent, 0u);
    }
    if (!(layer->flags & HC_TELEPORTER_FLAG_ENTRANCES_ONLY)) {
        for (size_t i = 0; i < count; ++i) {
            const HcCollisionPoint ex = {teleporters[i].exit[0], teleporters[i].exit[1], teleporters[i].exit[2]};
            if (!layer->has_sites) {
                add_unique_pad(layer, ex, 1u);
                continue;
            }
            /* Match the gameplay destination exactly, but draw at the authored scenery pivot. */
            for (unsigned j = 0; j < layer->receiver_count; ++j) {
                const HcCollisionPoint key = layer->receivers[j].exit;
                if (ex.x == key.x && ex.y == key.y && ex.z == key.z) {
                    add_unique_pad(layer, layer->receivers[j].origin, 1u);
                    break;
                }
            }
        }
    }
    return HC_OK;
}

void hc_saturn_teleporters_set_limits(HcSaturnTeleporterLayer *layer,
                                      uint8_t max_per_view,
                                      uint32_t max_distance_q16,
                                      uint32_t command_budget)
{
    if (!layer) return;
    if (max_per_view)
        layer->max_per_view = max_per_view > HC_SATURN_TELEPORTER_MAX_PER_VIEW
                              ? HC_SATURN_TELEPORTER_MAX_PER_VIEW : max_per_view;
    if (max_distance_q16)
        layer->max_distance_q16 = max_distance_q16;
    if (command_budget)
        layer->command_budget = command_budget;
}

static bool within_distance(HcCollisionPoint a, HcCollisionPoint b, int64_t limit)
{
    const int64_t dx = (int64_t)a.x - b.x;
    const int64_t dy = (int64_t)a.y - b.y;
    const int64_t dz = (int64_t)a.z - b.z;
    if (dx < -limit || dx > limit || dy < -limit || dy > limit || dz < -limit || dz > limit)
        return false;
    return true;
}

HcStatus hc_saturn_teleporters_stage(HcSaturnTeleporterLayer *layer, const HcMatch *match,
                                     uint8_t view, HcCollisionPoint camera,
                                     unsigned *staged_count)
{
    if (staged_count) *staged_count = 0u;
    /* Fail-closed: never emit synthetic quads when no verified source bank is open. */
    if (!layer || !layer->ready) return HC_OK;
    if (!match || view >= match->config.roster.humans || view >= HC_VIEWS ||
        __jo_vdp1_current_window != (int)view)
        return HC_INVALID_ARGUMENT;
    if (!match->config.teleporter_count || !match->config.teleporters)
        return HC_OK;

    if (layer->bound_source != match->config.teleporters || layer->bound_count != match->config.teleporter_count) {
        HcStatus bind_status = hc_saturn_teleporters_bind_map(layer, match->config.teleporters,
                                                              match->config.teleporter_count);
        if (bind_status != HC_OK) return bind_status;
    }
    if (!layer->pad_count) return HC_OK;

    const uint32_t used_now = hc_saturn_scene_command_mark();
    const uint32_t available = (layer->command_budget > used_now + PORTAL_HEADROOM_COMMANDS)
                               ? (layer->command_budget - used_now - PORTAL_HEADROOM_COMMANDS) : 0u;
    unsigned cap = layer->max_per_view;
    if (cap > HC_SATURN_TELEPORTER_MAX_PER_VIEW) cap = HC_SATURN_TELEPORTER_MAX_PER_VIEW;
    if (available < cap) cap = (unsigned)available;
    if (!cap) return HC_OK;

    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];

    StagedCandidate nearest[HC_SATURN_TELEPORTER_MAX_PER_VIEW];
    unsigned count = 0u;
    const int64_t max_dist = (int64_t)layer->max_distance_q16;

    for (unsigned i = 0; i < layer->pad_count; ++i) {
        const HcSaturnTeleporterPad *pad = &layer->pads[i];
        if (!within_distance(pad->position, camera, max_dist)) continue;
        HcEffectRect rect;
        uint16_t depth;
        HcStatus status = hc_grenade_billboard(matrix, __jo_vdp1_projection_distance, __jo_vdp1_near_z,
                                               window->center_x, window->center_y,
                                               pad->position, pad->is_exit_only && layer->receiver_count
                                                   ? layer->receiver_extent : layer->extent, &rect, &depth);
        if (status == HC_NOT_READY) continue;
        if (status != HC_OK) return status;
        const int x0 = rect.x - window->origin_x;
        const int y0 = rect.y - window->origin_y;
        const int x1 = rect.x + (int)rect.width - 1 - window->origin_x;
        const int y1 = rect.y + (int)rect.height - 1 - window->origin_y;
        const int wl = window->left - window->origin_x;
        const int wr = window->right - window->origin_x;
        const int wt = window->top - window->origin_y;
        const int wb = window->bottom - window->origin_y;
        if (x1 < wl || x0 > wr || y1 < wt || y0 > wb) continue;
        if (x0 < -1024 || x1 > 1023 || y0 < -1024 || y1 > 1023) continue;

        /* Keep only the nearest `cap` visible portals to bound Chiron TL-34 split-screen cost. */
        if (count == cap && depth >= nearest[count - 1u].depth) continue;
        unsigned pos = (count < cap) ? count++ : (cap - 1u);
        while (pos && depth < nearest[pos - 1u].depth) {
            nearest[pos] = nearest[pos - 1u];
            --pos;
        }
        nearest[pos] = (StagedCandidate){
            .depth = depth, .pad_index = (uint16_t)i,
            .x0 = (int16_t)x0, .y0 = (int16_t)y0, .x1 = (int16_t)x1, .y1 = (int16_t)y1
        };
    }

    const uint32_t anim_step = match->tick / (layer->frame_ticks ? layer->frame_ticks : 1u);
    const unsigned nframes = layer->frame_count;
    const bool pingpong = (layer->flags & HC_TELEPORTER_FLAG_PINGPONG_FLIP) != 0u;
    unsigned emitted = 0u;
#ifdef HC_RENDER_PROBE_SKYBOX
    static HcSkyGlow cones[HC_VIEWS][HC_RECEIVER_SITES];
    unsigned cone_count = 0u;
#endif

    for (unsigned i = 0; i < count; ++i) {
        const StagedCandidate *c = &nearest[i];
        const HcSaturnTeleporterPad *pad = &layer->pads[c->pad_index];
        const uint32_t step = anim_step + pad->phase;
        const bool receiver = pad->is_exit_only && layer->receiver_count;
        const unsigned passes = receiver ? 2u : 1u;
        if (passes > available - emitted) break;
        const unsigned fidx = receiver ? nframes + 2u*(step % (HC_RECEIVER_ROWS/2u)) : step % nframes;
        const bool hflip = !receiver && pingpong && (((step / nframes) & 1u) != 0u);
        for (unsigned pass = 0; pass < passes; ++pass) {
            const HcSaturnTeleporterSprite *spr = &layer->frames[fidx+pass];
            const jo_vdp1_command command = {
                .ctrl = (unsigned short)(JO_VDP1_CMD_SCALED_SPRITE | (hflip ? JO_VDP1_H_FLIP : 0u)),
                .pmod = spr->pmod,
                .colr = spr->lut,
                .srca = spr->address,
                .size = spr->size,
                .xa = c->x0, .ya = c->y0,
                .xc = c->x1, .yc = c->y1
            };
            /* Sort the pad by its front edge to limit floor triangles cutting the base.
               One world unit is 16 Jo depth units. Keep the cone in front of the pad. */
            const int radius = receiver ? (layer->receiver_extent.width + 8191) >> 13 : 0;
            int key = (int)c->depth + __jo_vdp1_depth_bias - radius - (int)pass;
            if (receiver && key < 3 - (int)pass) key = 3 - (int)pass;
            const uint16_t depth = key < 0 ? 0u : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key;
#ifdef HC_RENDER_PROBE_SKYBOX
            /* Only the second receiver layer carries the additive dust.
               Keep the opaque diamond, ordinary doors and oversized close
               views on VDP1. The paint context survives until view flush. */
            if (receiver && pass && cone_count < HC_RECEIVER_SITES) {
                unsigned width = (unsigned)(c->x1 - c->x0 + 1);
                unsigned height = (unsigned)(c->y1 - c->y0 + 1);
                if (width && height && width <= 255u && height <= 255u && width * height <= 8192u) {
                    HcSkyGlow *g = &cones[view][cone_count];
                    *g = (HcSkyGlow){(int16_t)(c->x0 + window->origin_x), (int16_t)(c->y0 + window->origin_y),
                        spr->address, spr->lut, (uint8_t)width, (uint8_t)height,
                        (uint8_t)((spr->size >> 8) * 8u), (uint8_t)spr->size, 0u, 0u};
                    HcStatus paint = hc_saturn_scene_paint(hc_sky_paint_glow,g,depth);
                    if (paint == HC_OK) { ++cone_count; ++emitted; continue; }
                    if (paint != HC_CAPACITY) return paint;
                }
            }
#endif
            HcStatus status = hc_saturn_scene_append(&command,depth);
            if (status != HC_OK) return status;
            ++emitted;
        }
    }
    if (staged_count) *staged_count = emitted;
    return HC_OK;
}

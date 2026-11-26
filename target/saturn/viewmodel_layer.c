#include "viewmodel_layer.h"
#include "scene_transaction.h"
#include "hc/map_bank.h"
#include <string.h>
#ifdef HC_RENDER_VIEWMODEL_RESERVE
#include "viewmodel_reserve.h"
#endif

enum {
    POOL_WIDTH = 320,
    POOL_ROW_BYTES = POOL_WIDTH * 2,
    CAMO_GOURAUD_RGB555 = 0x8000u | 23u | (25u << 5) | (28u << 10),
    CAMO_COLOR_CALC = JO_VDP1_COLOR_CALC_GOURAUD | JO_VDP1_COLOR_CALC_HALF_TRANSPARENT,
    BASE_POSES = (1u << HC_FP_IDLE) | (1u << HC_FP_FIRE) | (1u << HC_FP_RELOAD_EMPTY) | (1u << HC_FP_RELOAD_FULL),
    ALL_POSES = BASE_POSES | (1u << HC_FP_OVERHEATED) | (1u << HC_FP_OVERCHARGED) | (1u << HC_FP_MELEE) |
        (1u << HC_FP_SECONDARY_FIRE) | (1u << HC_FP_OVERHEATING) |
        (1u << HC_FP_OVERHEATED_EXIT) | (1u << HC_FP_OVERHEATED_RECOIL)
};

static const HcFpPose poses[] = {HC_FP_IDLE, HC_FP_FIRE, HC_FP_RELOAD_EMPTY, HC_FP_RELOAD_FULL,
    HC_FP_OVERHEATED, HC_FP_OVERCHARGED, HC_FP_SECONDARY_FIRE, HC_FP_OVERHEATING, HC_FP_OVERHEATED_EXIT,
    HC_FP_OVERHEATED_RECOIL};
#ifndef HC_RENDER_PROBE_VIEWMODEL_BANDED
static const HcFpPose thermal_poses[HC_VIEWMODEL_BASE_POSES] = {
    HC_FP_IDLE, HC_FP_FIRE, HC_FP_OVERHEATED, HC_FP_OVERHEATING};
static const HcFpPose shotgun_poses[HC_VIEWMODEL_SHOTGUN_POSES] = {HC_FP_IDLE, HC_FP_FIRE,
    HC_FP_RELOAD_EMPTY, HC_FP_RELOAD_FULL, HC_FP_RELOAD_ENTER, HC_FP_RELOAD_EXIT_EMPTY, HC_FP_RELOAD_EXIT_FULL};
#endif

static int16_t viewmodel_offset_x[HC_VIEWS];
static int16_t viewmodel_offset_y[HC_VIEWS];
static uint8_t vm_active_subframe[HC_VIEWS];
static uint8_t vm_reload_q8[HC_VIEWS];
static uint8_t vm_reload_explicit[HC_VIEWS];

static uint32_t sector_pad(uint32_t bytes)
{
    return (bytes + HC_FP_SPRITE_SECTOR - 1u) & ~(uint32_t)(HC_FP_SPRITE_SECTOR - 1u);
}

static HcEdition weapon_edition(HcEdition map_edition, HcWeaponId weapon)
{
    return weapon >= HC_FUEL_ROD ? HC_PC : map_edition;
}

void hc_saturn_viewmodels_set_offset(unsigned eye, int16_t dx, int16_t dy)
{
    if (eye < HC_VIEWS) {
        viewmodel_offset_x[eye] = dx;
        viewmodel_offset_y[eye] = dy;
    }
}

void hc_saturn_viewmodels_get_offset(unsigned eye, int16_t *dx, int16_t *dy)
{
    if (eye < HC_VIEWS) {
        if (dx) *dx = viewmodel_offset_x[eye];
        if (dy) *dy = viewmodel_offset_y[eye];
    } else {
        if (dx) *dx = 0;
        if (dy) *dy = 0;
    }
}

uint8_t hc_saturn_viewmodels_get_subframe(unsigned eye)
{
    return eye < HC_VIEWS ? vm_active_subframe[eye] : 0u;
}

void hc_saturn_viewmodels_set_reload_progress(unsigned eye, uint8_t progress_q8, bool active)
{
    if (eye < HC_VIEWS) {
        vm_reload_q8[eye] = progress_q8;
        vm_reload_explicit[eye] = active ? 1u : 0u;
    }
}

uint8_t hc_saturn_viewmodel_needler_subframe(unsigned loaded)
{
    if (loaded == 0u) return 4u;
    if (loaded <= 5u) return 3u;
    if (loaded <= 10u) return 2u;
    if (loaded <= 15u) return 1u;
    return 0u;
}

uint8_t hc_saturn_viewmodel_reload_subframe(unsigned reload_wait, unsigned reload_ticks)
{
    if (!reload_ticks || reload_wait >= reload_ticks) return 0u;
    const unsigned elapsed = reload_ticks - reload_wait;
    const unsigned third = reload_ticks / 3u;
    if (!third || elapsed < third) return 0u;
    if (elapsed < third * 2u) return 1u;
    return 2u;
}

uint8_t hc_saturn_viewmodel_melee_subframe(unsigned melee_wait, unsigned melee_ticks, unsigned melee_key)
{
    if (!melee_ticks || melee_wait >= melee_ticks) return 0u;
    const unsigned elapsed = melee_ticks - melee_wait;
    const unsigned impact = (melee_key > 0u && melee_key < melee_ticks) ? melee_key : (melee_ticks / 4u);
    if (elapsed < impact) return 0u;
    if (elapsed <= impact + 3u) return 1u;
    return 2u;
}

uint8_t hc_saturn_viewmodel_overheat_subframe(unsigned heat_u8, uint32_t tick, bool overheated)
{
    if (overheated)
        return (uint8_t)((tick >> 3) & 1u);
    return heat_u8 >= 220u ? 1u : 0u;
}

static bool is_thermal_weapon(HcWeaponId weapon)
{
    return weapon == HC_PLASMA_RIFLE || weapon == HC_FUEL_ROD;
}

#ifndef HC_RENDER_PROBE_VIEWMODEL_BANDED
static bool valid_fp_pose(HcFpPose pose)
{
    if (pose == HC_FP_MELEE) return true;
    for (unsigned i = 0; i < HC_VIEWMODEL_POSES; ++i)
        if (poses[i] == pose) return true;
    for (unsigned i = 0; i < HC_VIEWMODEL_SHOTGUN_POSES; ++i)
        if (shotgun_poses[i] == pose) return true;
    return false;
}
#endif

/* Allocate 1 static 8-byte cool-silver Gouraud table in VDP1 VRAM: (23, 25, 28) x 4 corners.
   Used with VDP1 color_calc = 7 (GOURAUD | HALF_TRANSPARENT) for translucent glass 1P Active Camo. */
static int alloc_camo_gouraud_table(uint16_t *out_grda)
{
    jo_img tbl = {.width = 8, .height = 1, .data = NULL};
    if (jo_sprite_free_memory() < 16u) return -1;
    int id = jo_sprite_add(&tbl);
    if (id < 0) return -1;
    const uint16_t adr = __jo_sprite_def[id].adr;
    volatile uint16_t *vram = (volatile uint16_t *)(JO_VDP1_VRAM + 8u * (uint32_t)adr);
    vram[0] = CAMO_GOURAUD_RGB555;
    vram[1] = CAMO_GOURAUD_RGB555;
    vram[2] = CAMO_GOURAUD_RGB555;
    vram[3] = CAMO_GOURAUD_RGB555;
    *out_grda = adr;
    return id;
}

static HcStatus read_index(HcSaturnDiscFile *file, HcBuffer index, HcFpSpriteIndex *out)
{
    uint32_t index_bytes;
    HcStatus status = hc_saturn_disc_read(file, 0, HC_FP_SPRITE_SECTOR, &index);
    if (status == HC_OK)
        status = hc_fp_sprite_index_size(index.data, index.used, file->bytes, &index_bytes);
    if (status != HC_OK) return status;
    if (index_bytes > index.capacity) return HC_CAPACITY;
    if (index_bytes > index.used) {
        HcBuffer tail = {(uint8_t *)index.data + index.used, index_bytes - index.used, 0};
        status = hc_saturn_disc_read(file, index.used, tail.capacity, &tail);
        if (status != HC_OK) return status;
        index.used += tail.used;
    }
#ifdef HC_RENDER_VIEWMODEL_RESERVE
    if (hc_map_crc32(index.data, index.used) != HC_VIEWMODEL_INDEX_CRC)
        return HC_INTEGRITY;
#endif
    return hc_fp_sprite_index_open(index.data, index.used, file->bytes, out);
}

static HcStatus read_banded_index(HcSaturnDiscFile *file, HcBuffer index, HcFpSpriteIndex *out)
{
    uint32_t index_bytes;
    HcStatus status = hc_saturn_disc_read(file, 0, HC_FP_SPRITE_SECTOR, &index);
    if (status == HC_OK)
        status = hc_fp_banded_index_size(index.data, index.used, file->bytes, &index_bytes);
    if (status != HC_OK) return status;
    if (index_bytes > index.capacity) return HC_CAPACITY;
    if (index_bytes > index.used) {
        HcBuffer tail = {(uint8_t *)index.data + index.used, index_bytes - index.used, 0};
        status = hc_saturn_disc_read(file, index.used, tail.capacity, &tail);
        if (status != HC_OK) return status;
        index.used += tail.used;
    }
    return hc_fp_banded_index_open(index.data, index.used, file->bytes, out);
}

static HcStatus open_viewmodel(HcSaturnViewmodel *out, HcBuffer index,
                               unsigned views, size_t bytes_per_eye, int packed)
{
    HcSaturnViewmodel layer = {0};
    HcStatus status;
    unsigned rows;
    if (!out || out->file.handle || !index.data || ((uintptr_t)index.data & 3u) ||
        index.capacity < HC_FP_SPRITE_SECTOR || !views || views > HC_VIEWS ||
        !bytes_per_eye || bytes_per_eye > POOL_ROW_BYTES * 255u)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    rows = (bytes_per_eye + POOL_ROW_BYTES - 1u) / POOL_ROW_BYTES;
    if (jo_sprite_free_memory() < views * rows * POOL_ROW_BYTES + 16u)
        return HC_CAPACITY;
    status = hc_saturn_disc_open(&layer.file, packed ? "PLASMAFP.HCB" : "MATCHFP.HCF");
    if (status != HC_OK)
        return status;
    layer.first_sprite = jo_sprite_count();
    if (packed) {
        status = read_banded_index(&layer.file, index, &layer.index);
    } else {
        status = read_index(&layer.file, index, &layer.index);
    }
    if (status != HC_OK)
        goto fail;
    if (alloc_camo_gouraud_table(&layer.camo_grda) < 0) {
        status = HC_CAPACITY;
        goto fail;
    }
    for (unsigned i = 0; i < views; ++i) {
        jo_img pool = {.width = POOL_WIDTH, .height = rows, .data = NULL};
        int id = jo_sprite_add(&pool);
        if (id < 0) {
            status = HC_CAPACITY;
            goto fail;
        }
        layer.eye[i].address = __jo_sprite_def[id].adr;
        layer.eye[i].capacity = rows * POOL_ROW_BYTES;
    }
    layer.end_sprite = jo_sprite_count();
    layer.views = views;
    layer.packed = packed != 0;
    *out = layer;
    return HC_OK;

fail:
    if (jo_sprite_count() > layer.first_sprite)
        jo_sprite_free_from(layer.first_sprite);
    hc_saturn_disc_close(&layer.file);
    return status;
}

HcStatus hc_saturn_viewmodel_open(HcSaturnViewmodel *out, HcBuffer index,
                                 unsigned views, size_t bytes_per_eye)
{
    return open_viewmodel(out, index, views, bytes_per_eye, 0);
}

HcStatus hc_saturn_viewmodel_open_packed(HcSaturnViewmodel *out, HcBuffer index,
                                        unsigned views, size_t bytes_per_eye)
{
    return open_viewmodel(out, index, views, bytes_per_eye, 1);
}

static HcStatus load_poses(HcSaturnViewmodel *layer, unsigned eye, HcEdition edition,
                           HcWeaponId weapon, unsigned mask, int require_selected, HcBuffer scratch,
                           HcSaturnDiscStream *service)
{
    HcSaturnViewmodelPose staged[HC_VIEWMODEL_POSES] = {0};
    HcBytes pixels[HC_VIEWMODEL_POSES];
    HcSaturnDiscStream stream;
    size_t used = 0, vram = 0;
    uint32_t start = 0;
    HcSaturnViewmodelEye *target;
    HcFpLayout layout;
    HcStatus status;
    if (!layer || layer->packed || eye >= layer->views || !scratch.data || ((uintptr_t)scratch.data & 3u) ||
        !mask || (mask & ~(unsigned)ALL_POSES))
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    target = &layer->eye[eye];
    layout = layer->views == 1u ? HC_FP_FULL : HC_FP_SPLIT;
    if (service) {
        stream = *service;
        stream.file = &layer->file;
    }
    for (unsigned i = 0; i < HC_VIEWMODEL_POSES; ++i) {
        HcFpSprite *sprite = &staged[i].sprite;
        size_t padded, offset;
        if (!(mask & (1u << poses[i]))) continue;
        status = hc_fp_sprite_find_pose(&layer->index, edition, layout, weapon, poses[i], sprite);
        if (status == HC_MISSING_SOURCE && i && !require_selected)
            continue;
        if (status != HC_OK)
            return status;
        padded = sector_pad(sprite->bytes);
        if (!used) start = sprite->offset;
        offset = sprite->offset - start;
        if (offset < used) return HC_INTEGRITY;
        if (offset > scratch.capacity || padded > scratch.capacity - offset || sprite->bytes > target->capacity - vram)
            return HC_CAPACITY;
        staged[i].present = 1;
        staged[i].address = target->address + (uint16_t)(vram / 8u);
        used = offset + padded;
        vram += sprite->bytes;
    }
    status = service ? hc_saturn_disc_stream_read(&stream, start, used, &scratch) :
                       hc_saturn_disc_read(&layer->file, start, used, &scratch);
    if (status != HC_OK)
        return status;
    for (unsigned i = 0; i < HC_VIEWMODEL_POSES; ++i) {
        const HcFpSprite *sprite = &staged[i].sprite;
        if (!staged[i].present) continue;
        size_t padded = sector_pad(sprite->bytes);
        status = hc_fp_sprite_pixels_open(sprite, (const uint8_t *)scratch.data + (sprite->offset - start),
                                          padded, &pixels[i]);
        if (status != HC_OK) return status;
    }
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    for (unsigned i = 0; i < HC_VIEWMODEL_POSES; ++i)
        if (staged[i].present)
            jo_dma_copy(pixels[i].data, (void *)(JO_VDP1_VRAM + 8u * staged[i].address), pixels[i].bytes);
    memcpy(target->poses, staged, sizeof(staged));
    target->bands.count = 0;
    return HC_OK;
}

HcStatus hc_saturn_viewmodel_load(HcSaturnViewmodel *layer, unsigned eye, HcEdition edition,
                                 HcWeaponId weapon, HcBuffer scratch, HcSaturnDiscStream *service)
{
    return load_poses(layer, eye, edition, weapon, BASE_POSES, 0, scratch, service);
}

HcStatus hc_saturn_viewmodel_load_poses(HcSaturnViewmodel *layer, unsigned eye, HcEdition edition,
                                       HcWeaponId weapon, unsigned pose_mask, HcBuffer scratch,
                                       HcSaturnDiscStream *service)
{
    return load_poses(layer, eye, edition, weapon, pose_mask, 1, scratch, service);
}

static void compact_bands(const HcFpSprite *sprite, HcBytes pixels, const HcFpBandPlan *bands, uint16_t *packed);

HcStatus hc_saturn_viewmodel_load_bands(HcSaturnViewmodel *layer, unsigned eye, HcEdition edition,
                                      HcWeaponId weapon, HcFpPose pose, HcBuffer scratch)
{
    HcFpSprite sprite;
    HcFpBandPlan bands;
    HcBytes pixels;
    HcStatus status;
    if (!layer || eye >= layer->views || !scratch.data || ((uintptr_t)scratch.data & 3u))
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    HcFpLayout layout = layer->views == 1u ? HC_FP_FULL : HC_FP_SPLIT;
    status = hc_fp_sprite_find_pose(&layer->index, edition, layout, weapon, pose, &sprite);
    if (status != HC_OK) return status;
    uint32_t padded = sector_pad(sprite.bytes);
    if (padded > scratch.capacity) return HC_CAPACITY;
    status = hc_saturn_disc_read(&layer->file, sprite.offset, padded, &scratch);
    if (status != HC_OK) return status;
    if (layer->packed) {
        status = hc_fp_banded_pixels_open(&sprite, scratch.data, scratch.used, &bands, &pixels);
    } else {
        status = hc_fp_sprite_pixels_open(&sprite, scratch.data, scratch.used, &pixels);
        if (status == HC_OK) status = hc_fp_sprite_band_plan(&sprite, pixels, &bands);
    }
    if (status != HC_OK) return status;
    HcSaturnViewmodelEye *target = &layer->eye[eye];
    if (bands.bytes > target->capacity) return HC_CAPACITY;
    const void *texture = pixels.data;
    if (!layer->packed) {
        compact_bands(&sprite, pixels, &bands, scratch.data);
        texture = scratch.data;
    }
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    jo_dma_copy(texture, (void *)(JO_VDP1_VRAM + 8u * target->address), bands.bytes);
    memset(target->poses, 0, sizeof(target->poses));
    target->bands = bands;
    target->band_x = sprite.x;
    target->band_y = sprite.y;
    target->band_pose = pose;
    return HC_OK;
}

void hc_saturn_viewmodel_set_camo(HcSaturnViewmodel *layer, unsigned eye, uint8_t camo_active)
{
    if (layer && eye < HC_VIEWS)
        layer->camo_active[eye] = camo_active ? 1u : 0u;
}

static HcStatus stage_sprite(const HcFpSprite *sprite, uint16_t address, unsigned eye,
                             unsigned views, uint8_t camo_active, uint16_t camo_grda)
{
    const jo_vdp1_window *window = &__jo_vdp1_windows[eye];
    const int width = window->right - window->left + 1;
    const int height = window->bottom - window->top + 1;
    const int baked_height = views == 1u ? 224 : 112;
    if (width <= 0 || width > 320 || height <= 0 || height > baked_height)
        return HC_INVALID_ARGUMENT;
    const int dx = (eye < HC_VIEWS) ? (int)viewmodel_offset_x[eye] : 0;
    const int dy = (eye < HC_VIEWS) ? (int)viewmodel_offset_y[eye] : 0;
    const int top = window->bottom + 1 - baked_height + (int)sprite->y + dy;
    const unsigned rows = top < window->top ? (unsigned)(window->top - top) : 0u;
    if (rows >= sprite->height || top > window->bottom) return HC_OK;
    unsigned visible = sprite->height - rows;
    const unsigned available = (unsigned)(window->bottom - (top + (int)rows) + 1);
    if (visible > available) visible = available;
    const bool use_camo = camo_active != 0u && camo_grda != JO_VDP1_NO_GOURAUD;
    const unsigned short pmod = (unsigned short)(JO_VDP1_COLOR_MODE_RGB |
        JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN | (use_camo ? CAMO_COLOR_CALC : 0u));
    const jo_vdp1_command command = {
        .ctrl = JO_VDP1_CMD_NORMAL_SPRITE,
        .pmod = pmod,
        .srca = (unsigned short)(address + rows * sprite->width / 4u),
        .size = (unsigned short)((sprite->width / 8u) << 8 | visible),
        .xa = (short)(window->left - window->origin_x + (int)sprite->x + dx - (320 - width) / 2),
        .ya = (short)(top + (int)rows - window->origin_y),
        .grda = use_camo ? camo_grda : JO_VDP1_NO_GOURAUD
    };
    return hc_saturn_scene_append(&command, 0);
}

static HcStatus stage_sprite_scaled(const HcFpSprite *sprite, uint16_t address, unsigned eye,
                                    unsigned views, uint8_t camo_active, uint16_t camo_grda,
                                    uint8_t sx, uint8_t sy)
{
    const jo_vdp1_window *window = &__jo_vdp1_windows[eye];
    const int width = window->right - window->left + 1;
    const int height = window->bottom - window->top + 1;
    const int baked_height = views == 1u ? 224 : 112;
    if (width <= 0 || width > 320 || height <= 0 || height > baked_height)
        return HC_INVALID_ARGUMENT;
    const int dx = (eye < HC_VIEWS) ? (int)viewmodel_offset_x[eye] : 0;
    const int dy = (eye < HC_VIEWS) ? (int)viewmodel_offset_y[eye] : 0;
    const int x0 = window->left + (int)sprite->x + dx - (320 - width) / 2;
    const int y0 = window->bottom + 1 - baked_height + (int)sprite->y + dy;
    const int x1 = x0 + (int)sprite->width * (int)sx - 1;
    const int y1 = y0 + (int)sprite->height * (int)sy - 1;
    if (x1 < window->left || x0 > window->right || y1 < window->top || y0 > window->bottom)
        return HC_OK;
    const bool use_camo = camo_active != 0u && camo_grda != JO_VDP1_NO_GOURAUD;
    const unsigned short pmod = (unsigned short)(JO_VDP1_COLOR_MODE_RGB |
        JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN | (use_camo ? CAMO_COLOR_CALC : 0u));
    const jo_vdp1_command command = {
        .ctrl = JO_VDP1_CMD_SCALED_SPRITE,
        .pmod = pmod,
        .srca = address,
        .size = (unsigned short)((sprite->width / 8u) << 8 | sprite->height),
        .xa = (short)(x0 - window->origin_x),
        .ya = (short)(y0 - window->origin_y),
        .xc = (short)(x1 - window->origin_x),
        .yc = (short)(y1 - window->origin_y),
        .grda = use_camo ? camo_grda : JO_VDP1_NO_GOURAUD
    };
    return hc_saturn_scene_append(&command, 0);
}

static HcStatus stage_bands(const HcFpBandPlan *plan, unsigned x, unsigned y,
                            uint16_t address, unsigned eye, unsigned views,
                            uint8_t camo_active, uint16_t camo_grda,
                            uint8_t sx, uint8_t sy)
{
    if (!sx) sx = 1u;
    if (!sy) sy = 1u;
    for (unsigned i = 0; i < plan->count; ++i) {
        const HcFpBand *band = &plan->bands[i];
        HcFpSprite sprite = {
            .x = (uint16_t)(x + (unsigned)band->x * sx),
            .y = (uint16_t)(y + (unsigned)band->y * sy),
            .width = band->width,
            .height = band->height
        };
        HcStatus status = (sx > 1u || sy > 1u)
            ? stage_sprite_scaled(&sprite, address, eye, views, camo_active, camo_grda, sx, sy)
            : stage_sprite(&sprite, address, eye, views, camo_active, camo_grda);
        if (status != HC_OK) return status;
        address += (uint16_t)(band->width * band->height / 4u);
    }
    return HC_OK;
}

static void compact_bands(const HcFpSprite *sprite, HcBytes pixels, const HcFpBandPlan *bands, uint16_t *packed)
{
    for (unsigned i = 0; i < bands->count; ++i) {
        const HcFpBand *band = &bands->bands[i];
        const uint16_t *row = (const uint16_t *)pixels.data + band->y * sprite->width + band->x;
        /* Forward copies can overlap the current row, never a later row. */
        for (unsigned y = 0; y < band->height; ++y, row += sprite->width)
            for (unsigned x = 0; x < band->width; ++x) *packed++ = row[x];
    }
}

HcStatus hc_saturn_viewmodel_stage(const HcSaturnViewmodel *layer, unsigned eye, HcFpPose pose)
{
    if (!layer || eye >= layer->views || __jo_vdp1_current_window != (int)eye)
        return HC_INVALID_ARGUMENT;
    const HcSaturnViewmodelEye *target = &layer->eye[eye];
    const uint8_t camo = layer->camo_active[eye];
    if (target->bands.count && target->band_pose == pose)
        return stage_bands(&target->bands, target->band_x, target->band_y, target->address,
                           eye, layer->views, camo, layer->camo_grda, 1u, 1u);
    for (unsigned i = 0; i < HC_VIEWMODEL_POSES; ++i)
        if (poses[i] == pose) {
            const HcSaturnViewmodelPose *entry = &layer->eye[eye].poses[i];
            return entry->present
                ? stage_sprite(&entry->sprite, entry->address, eye, layer->views, camo, layer->camo_grda)
                : HC_MISSING_SOURCE;
        }
    return HC_INVALID_ARGUMENT;
}

HcStatus hc_saturn_viewmodel_close(HcSaturnViewmodel *layer)
{
    if (!layer || !layer->file.handle)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK || jo_sprite_count() != layer->end_sprite)
        return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    hc_saturn_disc_close(&layer->file);
    memset(layer, 0, sizeof(*layer));
    memset(viewmodel_offset_x, 0, sizeof(viewmodel_offset_x));
    memset(viewmodel_offset_y, 0, sizeof(viewmodel_offset_y));
    memset(vm_active_subframe, 0, sizeof(vm_active_subframe));
    memset(vm_reload_q8, 0, sizeof(vm_reload_q8));
    memset(vm_reload_explicit, 0, sizeof(vm_reload_explicit));
    return HC_OK;
}

/* ============================================================================
   Universal Dynamic Single-Slot Per-Eye Banded Viewmodels (MATCHFP.HCB v4)
   ============================================================================ */

void hc_saturn_viewmodels_vram_budget(unsigned views, size_t *bytes_out, unsigned *slots_out)
{
    const unsigned clamped = views > 1u ? 2u : 1u;
    const size_t per_eye = clamped == 1u ? HC_VIEWMODEL_SLOT_SOLO_BYTES : HC_VIEWMODEL_SLOT_SPLIT_BYTES;
    const unsigned rows = (unsigned)((per_eye + POOL_ROW_BYTES - 1u) / POOL_ROW_BYTES);
    /* Each eye allocates 1 fixed pool sprite (<= 56 KiB solo, <= 24 KiB per eye split),
       plus 1 tiny 16-byte static cool-silver Gouraud table for 1P Active Camo. */
    if (bytes_out) *bytes_out = clamped * (size_t)rows * POOL_ROW_BYTES + 16u;
    if (slots_out) *slots_out = clamped + 1u;
}

static HcStatus disc_read_aligned(HcSaturnDiscFile *file, const HcSaturnDiscStream *service,
                                  uint32_t offset, uint32_t bytes, HcBuffer *dest)
{
    if (service && service->service) {
        HcSaturnDiscStream stream = *service;
        stream.file = file;
        return hc_saturn_disc_stream_read(&stream, offset, bytes, dest);
    }
    return hc_saturn_disc_read(file, offset, bytes, dest);
}

static bool row_verified(const HcSaturnViewmodelSet *set, uint32_t row_idx)
{
    const uint32_t word = row_idx >> 5;
    if (word >= HC_VIEWMODEL_VERIFIED_WORDS) return false;
    return (set->verified_mask[word] & (UINT32_C(1) << (row_idx & 31u))) != 0u;
}

static void mark_row_verified(HcSaturnViewmodelSet *set, uint32_t row_idx)
{
    const uint32_t word = row_idx >> 5;
    if (word < HC_VIEWMODEL_VERIFIED_WORDS)
        set->verified_mask[word] |= (UINT32_C(1) << (row_idx & 31u));
}

/* Parse an already CRC32-verified banded payload in RAM without re-hashing every pixel. */
static __attribute__((optimize("Os"))) HcStatus parse_verified_bands(const HcFpSprite *sprite, const uint8_t *p,
                                     HcFpBandPlan *out, HcBytes *pixels)
{
    HcFpBandPlan plan = {0};
    const uint32_t count = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                           ((uint32_t)p[2] << 8) | p[3];
    if (!count || count > HC_FP_MAX_BANDS) return HC_INTEGRITY;
    const uint32_t offset = 8u + 8u * count;
    if (offset > sprite->bytes) return HC_INTEGRITY;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *row = p + 8u + 8u * i;
        HcFpBand b = {
            (uint16_t)((uint16_t)row[0] << 8 | row[1]),
            (uint16_t)((uint16_t)row[2] << 8 | row[3]),
            (uint16_t)((uint16_t)row[4] << 8 | row[5]),
            (uint16_t)((uint16_t)row[6] << 8 | row[7])
        };
        plan.bands[i] = b;
        plan.bytes += 2u * b.width * b.height;
    }
    if (plan.bytes != sprite->bytes - offset) return HC_INTEGRITY;
    plan.count = (uint8_t)count;
    *pixels = (HcBytes){p + offset, plan.bytes};
    *out = plan;
    return HC_OK;
}

static __attribute__((optimize("Os"))) uint32_t find_row_index(const HcFpSpriteIndex *index, HcEdition edition,
                               HcFpLayout layout, HcWeaponId weapon, HcFpPose pose, uint8_t sub_frame)
{
    const uint32_t wanted = ((uint32_t)edition << 24) | ((uint32_t)layout << 16) |
                            ((uint32_t)weapon << 8) | (uint32_t)pose;
    uint32_t lo = 0, hi = index->count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const uint8_t *r = index->rows + mid * 32u;
        const uint32_t rk = ((uint32_t)r[0] << 24) | ((uint32_t)r[1] << 16) |
                            ((uint32_t)r[2] << 8) | r[3];
        const uint8_t rsf = index->version >= 4u ? r[28] : 0u;
        if (rk < wanted || (rk == wanted && rsf < sub_frame)) lo = mid + 1u;
        else hi = mid;
    }
    return lo < index->count ? lo : UINT32_MAX;
}

static __attribute__((optimize("Os"))) HcStatus resolve_banded_pose(const HcSaturnViewmodelSet *set, HcWeaponId weapon,
                                    HcFpPose requested, uint8_t sub_frame,
                                    HcFpPose *out_pose, uint8_t *out_sf,
                                    HcFpSprite *out_sprite, uint32_t *out_row)
{
    const HcEdition ed = weapon_edition(set->map_edition, weapon);
    const HcFpLayout layout = set->views == 1u ? HC_FP_FULL : HC_FP_SPLIT;
    const bool needler_fire_sub = (weapon == HC_NEEDLER && requested == HC_FP_FIRE && sub_frame > 0u);
    const HcFpPose tries_pose[5] = {
        requested,
        needler_fire_sub ? HC_FP_IDLE : requested,
        (is_thermal_weapon(weapon) && (requested == HC_FP_OVERHEATED_EXIT || requested == HC_FP_OVERHEATED_RECOIL))
            ? HC_FP_OVERHEATED : HC_FP_IDLE,
        HC_FP_IDLE,
        HC_FP_IDLE
    };
    const uint8_t tries_sf[5] = {
        sub_frame,
        needler_fire_sub ? sub_frame : 0u,
        0u,
        weapon == HC_NEEDLER ? sub_frame : 0u,
        0u
    };
    for (unsigned t = 0; t < 5u; ++t) {
        HcFpSprite s;
        if (tries_sf[t] >= HC_FP_SUBFRAME_MAX) continue;
        HcStatus st = hc_fp_sprite_find_frame(&set->banded_index, ed, layout, weapon,
                                              tries_pose[t], tries_sf[t], &s);
        if (st == HC_OK) {
            *out_pose = tries_pose[t];
            *out_sf = tries_sf[t];
            *out_sprite = s;
            *out_row = find_row_index(&set->banded_index, ed, layout, weapon, tries_pose[t], tries_sf[t]);
            return HC_OK;
        }
    }
    return HC_MISSING_SOURCE;
}

static __attribute__((optimize("Os"))) void init_cache_pool(HcSaturnVmCachePool *pool, uint8_t *base, size_t capacity)
{
    memset(pool, 0, sizeof(*pool));
    if (!base || !capacity) return;
    const uintptr_t aligned = ((uintptr_t)base + 3u) & ~(uintptr_t)3u;
    const size_t shift = aligned - (uintptr_t)base;
    if (shift >= capacity) return;
    size_t sectors = (capacity - shift) >> 11;
    if (!sectors) return;
    if (sectors > 0x7FFFu) sectors = 0x7FFFu;
    pool->data = (uint8_t *)aligned;
    pool->capacity_sectors = (uint16_t)sectors;
    pool->cursor_sector = 0u;
}

static __attribute__((optimize("Os"))) void setup_ram_cache_slots(HcSaturnViewmodelSet *set, uint8_t *base, size_t capacity, unsigned views)
{
    (void)views;
    memset(set->cache_pools, 0, sizeof(set->cache_pools));
    memset(set->cache_entries, 0, sizeof(set->cache_entries));
    set->active_pool = 0u;
    init_cache_pool(&set->cache_pools[0], base, capacity);
}

__attribute__((optimize("Os"), noinline))
void hc_saturn_viewmodels_attach_cache(HcSaturnViewmodelSet *set, HcBuffer extra)
{
    if (!set || !set->unified || set->resident_all || !extra.data || extra.capacity < (24u << 10))
        return;
    HcSaturnVmCachePool pool;
    init_cache_pool(&pool, (uint8_t *)extra.data, extra.capacity);
    if (pool.capacity_sectors < 12u) return;
    for (unsigned i = 0u; i < HC_VIEWMODEL_CACHE_ENTRIES; ++i) {
        if (set->cache_entries[i].sector_count && (set->cache_entries[i].pool_sector >> 15) == 1u)
            set->cache_entries[i].sector_count = 0u;
    }
    set->cache_pools[1] = pool;
    if (pool.capacity_sectors >= set->cache_pools[0].capacity_sectors)
        set->active_pool = 1u;
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_viewmodels_open_banded(HcSaturnViewmodelSet *out, HcEdition edition,
                                          unsigned views, HcBuffer index, HcBuffer ram_cache,
                                          HcBuffer *expansion, const HcSaturnDiscStream *service)
{
    HcStatus status;
    if (!out || out->views || (unsigned)edition > HC_PC || !views || views > HC_VIEWS ||
        !index.data || ((uintptr_t)index.data & 3u) || index.capacity < HC_FP_SPRITE_SECTOR)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    const size_t slot_cap = views == 1u ? HC_VIEWMODEL_SLOT_SOLO_BYTES : HC_VIEWMODEL_SLOT_SPLIT_BYTES;
    const unsigned rows = (unsigned)((slot_cap + POOL_ROW_BYTES - 1u) / POOL_ROW_BYTES);
    size_t vram_need = 0u;
    hc_saturn_viewmodels_vram_budget(views, &vram_need, NULL);
    if (jo_sprite_free_memory() < vram_need)
        return HC_CAPACITY;

    /* Initialize directly into *out (zeroed on failure) to avoid a multi-KiB SH-2 stack frame. */
    memset(out, 0, sizeof(*out));
    status = hc_saturn_disc_open(&out->banded_file, "MATCHFP.HCB");
    if (status != HC_OK) {
        memset(out, 0, sizeof(*out));
        return status;
    }

    out->first_sprite = jo_sprite_count();
    status = read_banded_index(&out->banded_file, index, &out->banded_index);
    if (status != HC_OK || out->banded_index.version != 4u) {
        if (status == HC_OK) status = HC_UNSUPPORTED_VERSION;
        goto fail;
    }

    if (alloc_camo_gouraud_table(&out->camo_grda) < 0) {
        status = HC_CAPACITY;
        goto fail;
    }
    for (unsigned e = 0; e < views; ++e) {
        jo_img pool = {.width = POOL_WIDTH, .height = rows, .data = NULL};
        int id = jo_sprite_add(&pool);
        if (id < 0) {
            status = HC_CAPACITY;
            goto fail;
        }
        out->dyn_eye[e].vram_address = __jo_sprite_def[id].adr;
        out->dyn_eye[e].vram_capacity = rows * POOL_ROW_BYTES;
        out->dyn_eye[e].uploaded_key = UINT32_MAX;
    }
    out->end_sprite = jo_sprite_count();
    out->views = views;
    out->map_edition = edition;
    out->unified = 1u;
    if (service) {
        out->stream_service = *service;
        out->has_stream_service = 1u;
    }

    /* Compute active disc spans for this (edition, layout).
       On Xbox maps, weapons 0..7 come from (HC_XBOX, layout) and PC-exclusive weapons 8..9
       come from (HC_PC, layout, HC_FUEL_ROD..HC_FLAMETHROWER). */
    const HcFpLayout layout = views == 1u ? HC_FP_FULL : HC_FP_SPLIT;
    uint32_t s0_off = 0, s0_len = 0, s1_off = 0, s1_len = 0;
    status = hc_fp_sprite_layout_span(&out->banded_index, edition, layout, &s0_off, &s0_len);
    if (status != HC_OK) goto fail;
    if (edition == HC_XBOX) {
        uint32_t f_off = 0, f_len = 0, fl_off = 0, fl_len = 0;
        if (hc_fp_sprite_weapon_span(&out->banded_index, HC_PC, layout, HC_FUEL_ROD, &f_off, &f_len) == HC_OK) {
            s1_off = f_off;
            s1_len = f_len;
            if (hc_fp_sprite_weapon_span(&out->banded_index, HC_PC, layout, HC_FLAMETHROWER, &fl_off, &fl_len) == HC_OK) {
                const uint32_t end = fl_off + fl_len;
                if (fl_off < s1_off) s1_off = fl_off;
                if (end > s1_off + s1_len) s1_len = end - s1_off;
            }
        }
    }

    /* 4 MB Expansion RAM residency: load entire active slice(s) at match open -> 0 disc reads! */
    const uint32_t total_resident = s0_len + s1_len;
    const size_t min_cache_bytes = sector_pad((uint32_t)slot_cap + 88u);
    if (expansion && expansion->data && expansion->used <= expansion->capacity) {
        const size_t start = (expansion->used + 3u) & ~(size_t)3u;
        const size_t avail = start <= expansion->capacity ? expansion->capacity - start : 0u;
        if (avail >= total_resident) {
            uint8_t *dst0 = (uint8_t *)expansion->data + start;
            HcBuffer b0 = {dst0, s0_len, 0};
            status = disc_read_aligned(&out->banded_file, NULL, s0_off, s0_len, &b0);
            if (status != HC_OK) goto fail;
            out->slice_data[0] = dst0;
            out->slice_base[0] = s0_off;
            out->slice_bytes[0] = s0_len;
            size_t cursor = start + s0_len;
            if (s1_len) {
                uint8_t *dst1 = (uint8_t *)expansion->data + cursor;
                HcBuffer b1 = {dst1, s1_len, 0};
                status = disc_read_aligned(&out->banded_file, NULL, s1_off, s1_len, &b1);
                if (status != HC_OK) goto fail;
                out->slice_data[1] = dst1;
                out->slice_base[1] = s1_off;
                out->slice_bytes[1] = s1_len;
                cursor += s1_len;
            }
            expansion->used = cursor;
            out->resident_all = 1u;
            hc_saturn_disc_close(&out->banded_file);
        } else if (avail >= min_cache_bytes) {
            /* Partial Expansion RAM headroom: dedicate LRU slots in Cart RAM (pose- or weapon-sized). */
            const size_t max_take = (views == 1u ? (4u * 448u) : (4u * 196u)) << 10;
            const size_t take = (avail < max_take ? avail : max_take) & ~(size_t)(HC_FP_SPRITE_SECTOR - 1u);
            if (take >= min_cache_bytes) {
                setup_ram_cache_slots(out, (uint8_t *)expansion->data + start, take, views);
                expansion->used = start + take;
            }
        }
    }

    /* 2 MB Standard Saturn fallback: use compact caller-owned RAM cache buffer. */
    if (!out->resident_all && !out->cache_pools[0].data) {
        if (!ram_cache.data || ram_cache.capacity < min_cache_bytes) {
            status = HC_CAPACITY;
            goto fail;
        }
        setup_ram_cache_slots(out, ram_cache.data, ram_cache.capacity, views);
        if (!out->cache_pools[0].data) {
            status = HC_CAPACITY;
            goto fail;
        }
    }

    return HC_OK;

fail:
    if (jo_sprite_count() > out->first_sprite)
        jo_sprite_free_from(out->first_sprite);
    hc_saturn_disc_close(&out->banded_file);
    memset(out, 0, sizeof(*out));
    return status;
}

static const uint8_t *lookup_resident_payload(const HcSaturnViewmodelSet *set,
                                              uint32_t disc_offset, uint32_t padded_bytes)
{
    for (unsigned s = 0; s < 2u; ++s) {
        if (!set->slice_data[s]) continue;
        if (disc_offset >= set->slice_base[s] &&
            disc_offset - set->slice_base[s] <= set->slice_bytes[s] &&
            padded_bytes <= set->slice_bytes[s] - (disc_offset - set->slice_base[s])) {
            return set->slice_data[s] + (disc_offset - set->slice_base[s]);
        }
    }
    return NULL;
}

static __attribute__((optimize("Os"))) void evict_pool_range(HcSaturnViewmodelSet *set, unsigned pool_idx,
                             uint16_t start_sec, uint16_t len_sec)
{
    const uint32_t end_sec = (uint32_t)start_sec + len_sec;
    for (unsigned i = 0u; i < HC_VIEWMODEL_CACHE_ENTRIES; ++i) {
        HcSaturnVmCacheEntry *e = &set->cache_entries[i];
        if (!e->sector_count || (unsigned)(e->pool_sector >> 15) != pool_idx)
            continue;
        const uint32_t es = e->pool_sector & 0x7FFFu;
        const uint32_t ee = es + e->sector_count;
        if (es < end_sec && start_sec < ee)
            e->sector_count = 0u;
    }
}

static __attribute__((optimize("Os"), noinline)) HcStatus fetch_payload_ram(HcSaturnViewmodelSet *set, HcWeaponId weapon,
                                  const HcFpSprite *sprite, const uint8_t **out_ptr, bool *from_cache_hit)
{
    const uint32_t padded = sector_pad(sprite->bytes);
    *from_cache_hit = false;

    /* 1. 4 MB Expansion RAM full resident hit (0 disc reads). */
    const uint8_t *resident = lookup_resident_payload(set, sprite->offset, padded);
    if (resident) {
        *out_ptr = resident;
        *from_cache_hit = true;
        return HC_OK;
    }

    if ((sprite->offset & (HC_FP_SPRITE_SECTOR - 1u)) != 0u)
        return HC_INTEGRITY;
    const uint32_t sp_sec32 = sprite->offset >> 11;
    const uint32_t sp_len32 = padded >> 11;
    if (sp_sec32 > UINT16_MAX || sp_len32 > 0x7FFFu || !sp_len32)
        return HC_CAPACITY;
    const uint16_t sp_sec = (uint16_t)sp_sec32;
    const uint16_t sp_len = (uint16_t)sp_len32;

    /* 2. Packed 2-pool variable-size LRU RAM cache hit (0 disc reads, 0 CRC-32 if verified). */
    const uint16_t clock = (uint16_t)(++set->cache_clock);
    for (unsigned i = 0u; i < HC_VIEWMODEL_CACHE_ENTRIES; ++i) {
        HcSaturnVmCacheEntry *e = &set->cache_entries[i];
        if (!e->sector_count) continue;
        if (sp_sec >= e->disc_sector &&
            (uint32_t)(sp_sec - e->disc_sector) + sp_len <= (uint32_t)e->sector_count) {
            const unsigned p = (unsigned)(e->pool_sector >> 15);
            const uint32_t pool_off_sec = (uint32_t)(e->pool_sector & 0x7FFFu) +
                                          (uint32_t)(sp_sec - e->disc_sector);
            e->lru_stamp = clock;
            set->active_pool = (uint8_t)p;
            *out_ptr = set->cache_pools[p].data + (pool_off_sec << 11);
            *from_cache_hit = true;
            return HC_OK;
        }
    }

    /* 3. Cache miss: prefer streaming the entire active weapon contiguous span into a pool
       that fits it (eliminates ALL future mid-combat seeks), else pack this pose tightly
       into the 2-pool ring so IDLE + FIRE + RELOAD + MELEE stay simultaneously resident. */
    const HcEdition ed = weapon_edition(set->map_edition, weapon);
    const HcFpLayout layout = set->views == 1u ? HC_FP_FULL : HC_FP_SPLIT;
    uint16_t read_sec_off = sp_sec;
    uint16_t read_sec_len = sp_len;
    unsigned pool_idx = HC_VIEWMODEL_CACHE_POOLS;

    uint32_t wep_off = 0u, wep_len = 0u;
    if (hc_fp_sprite_weapon_span(&set->banded_index, ed, layout, weapon, &wep_off, &wep_len) == HC_OK &&
        (wep_off & (HC_FP_SPRITE_SECTOR - 1u)) == 0u && wep_len >= padded) {
        const uint32_t wep_sec_len = sector_pad(wep_len) >> 11;
        const uint32_t wep_sec_off = wep_off >> 11;
        /* Cap blocking whole-weapon prefetch (128 KiB solo / 96 KiB split) so analog
           pad ring never overflows DEFERRED_PAD_CAPACITY on 2x CD-ROM or SAROO. */
        const uint32_t max_whole = set->views == 1u ? 64u : 48u;
        if (wep_sec_off <= UINT16_MAX && wep_sec_len <= max_whole &&
            sp_sec >= wep_sec_off && (uint32_t)(sp_sec - wep_sec_off) + sp_len <= wep_sec_len) {
            /* Prefer the pool that does NOT hold the most recently used weapon so
               2-weapon swapping keeps both equipped weapons resident simultaneously. */
            const unsigned preferred = (set->active_pool < HC_VIEWMODEL_CACHE_POOLS)
                ? (set->active_pool ^ 1u) : 0u;
            if (set->cache_pools[preferred].data &&
                set->cache_pools[preferred].capacity_sectors >= wep_sec_len) {
                pool_idx = preferred;
            } else {
                for (unsigned p = 0u; p < HC_VIEWMODEL_CACHE_POOLS; ++p) {
                    if (set->cache_pools[p].data && set->cache_pools[p].capacity_sectors >= wep_sec_len) {
                        pool_idx = p;
                        break;
                    }
                }
            }
            if (pool_idx < HC_VIEWMODEL_CACHE_POOLS) {
                read_sec_off = (uint16_t)wep_sec_off;
                read_sec_len = (uint16_t)wep_sec_len;
                set->active_pool = (uint8_t)pool_idx;
            }
        }
    }

    if (pool_idx == HC_VIEWMODEL_CACHE_POOLS) {
        unsigned p = set->active_pool < HC_VIEWMODEL_CACHE_POOLS ? set->active_pool : 0u;
        if (!set->cache_pools[p].data || set->cache_pools[p].capacity_sectors < read_sec_len)
            p ^= 1u;
        if (!set->cache_pools[p].data || set->cache_pools[p].capacity_sectors < read_sec_len)
            return HC_CAPACITY;
        if ((uint32_t)set->cache_pools[p].cursor_sector + read_sec_len > set->cache_pools[p].capacity_sectors) {
            const unsigned other = p ^ 1u;
            if (set->cache_pools[other].data && set->cache_pools[other].capacity_sectors >= read_sec_len) {
                p = other;
            }
        }
        pool_idx = p;
        set->active_pool = (uint8_t)pool_idx;
    }

    HcSaturnVmCachePool *pool = &set->cache_pools[pool_idx];
    if ((uint32_t)pool->cursor_sector + read_sec_len > pool->capacity_sectors)
        pool->cursor_sector = 0u;
    const uint16_t write_sec = pool->cursor_sector;
    const uint32_t read_off = (uint32_t)read_sec_off << 11;
    const uint32_t read_len = (uint32_t)read_sec_len << 11;
    evict_pool_range(set, pool_idx, write_sec, read_sec_len);
    HcBuffer dst = {pool->data + ((uint32_t)write_sec << 11), read_len, 0};
    HcStatus status = disc_read_aligned(&set->banded_file,
                                        set->has_stream_service ? &set->stream_service : NULL,
                                        read_off, read_len, &dst);
    if (status != HC_OK)
        return status;

    pool->cursor_sector = (uint16_t)(write_sec + read_sec_len);
    unsigned slot_idx = 0u;
    uint16_t oldest_age = 0u;
    for (unsigned i = 0u; i < HC_VIEWMODEL_CACHE_ENTRIES; ++i) {
        if (!set->cache_entries[i].sector_count) {
            slot_idx = i;
            break;
        }
        const uint16_t age = (uint16_t)(clock - set->cache_entries[i].lru_stamp);
        if (age >= oldest_age) {
            oldest_age = age;
            slot_idx = i;
        }
    }
    set->cache_entries[slot_idx] = (HcSaturnVmCacheEntry){
        .disc_sector = read_sec_off,
        .sector_count = read_sec_len,
        .pool_sector = (uint16_t)((pool_idx << 15) | write_sec),
        .lru_stamp = clock
    };
    /* Invalidate verified_mask for freshly streamed rows so CRC-32 runs on the new bytes. */
    for (uint32_t ri = 0u; ri < set->banded_index.count; ++ri) {
        const uint8_t *r = set->banded_index.rows + ri * 32u;
        const uint32_t roff = ((uint32_t)r[4] << 24) | ((uint32_t)r[5] << 16) |
                              ((uint32_t)r[6] << 8) | r[7];
        if (roff >= read_off && roff - read_off < read_len) {
            const uint32_t word = ri >> 5;
            if (word < HC_VIEWMODEL_VERIFIED_WORDS)
                set->verified_mask[word] &= ~(UINT32_C(1) << (ri & 31u));
        }
    }
    *out_ptr = pool->data + (((uint32_t)write_sec + (uint32_t)(sp_sec - read_sec_off)) << 11);
    return HC_OK;
}

__attribute__((optimize("Os")))
HcStatus hc_saturn_viewmodels_prepare(HcSaturnViewmodelSet *set, unsigned eye,
                                      HcWeaponId weapon, HcFpPose pose, uint8_t sub_frame)
{
    if (!set || !set->views || eye >= set->views || (unsigned)weapon >= HC_WEAPONS)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    if (!set->unified) {
#ifdef HC_RENDER_PROBE_VIEWMODEL_BANDED
        return HC_INVALID_ARGUMENT;
#else
        return hc_saturn_viewmodels_prepare_plasma(set, pose);
#endif
    }

    HcSaturnDynamicEye *slot = &set->dyn_eye[eye];
    const uint32_t req_key = ((uint32_t)weapon << 16) | ((uint32_t)pose << 8) | (uint32_t)sub_frame;
    if (slot->valid && slot->uploaded_key == req_key) {
        vm_active_subframe[eye] = sub_frame;
        return HC_OK;
    }

    HcFpPose resolved_pose = HC_FP_IDLE;
    uint8_t resolved_sf = 0u;
    HcFpSprite sprite;
    uint32_t row_idx = UINT32_MAX;
    HcStatus status = resolve_banded_pose(set, weapon, pose, sub_frame,
                                          &resolved_pose, &resolved_sf, &sprite, &row_idx);
    if (status != HC_OK) return status;

    const uint32_t key = ((uint32_t)weapon << 16) | ((uint32_t)resolved_pose << 8) | (uint32_t)resolved_sf;
    if (slot->valid && slot->uploaded_key == key) {
        vm_active_subframe[eye] = resolved_sf;
        return HC_OK;
    }

    const uint8_t *raw = NULL;
    bool from_hit = false;
    status = fetch_payload_ram(set, weapon, &sprite, &raw, &from_hit);
    if (status != HC_OK) return status;

    HcFpBandPlan bands;
    HcBytes pixels;
    if (from_hit && row_idx != UINT32_MAX && row_verified(set, row_idx)) {
        status = parse_verified_bands(&sprite, raw, &bands, &pixels);
    } else {
        status = hc_fp_banded_pixels_open(&sprite, raw, sector_pad(sprite.bytes), &bands, &pixels);
        if (status == HC_OK && row_idx != UINT32_MAX)
            mark_row_verified(set, row_idx);
    }
    if (status != HC_OK) return status;
    if (bands.bytes > slot->vram_capacity) return HC_CAPACITY;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    jo_dma_copy(pixels.data, (void *)(JO_VDP1_VRAM + 8u * (uint32_t)slot->vram_address), bands.bytes);
    slot->sprite = sprite;
    slot->bands = bands;
    slot->uploaded_key = key;
    slot->uploaded_weapon = (uint8_t)weapon;
    slot->uploaded_pose = (uint8_t)resolved_pose;
    slot->uploaded_sub_frame = resolved_sf;
    slot->valid = 1u;
    vm_active_subframe[eye] = resolved_sf;
    return HC_OK;
}

HcStatus hc_saturn_viewmodels_stage_frame(const HcSaturnViewmodelSet *set, unsigned eye,
                                          HcWeaponId weapon, HcFpPose requested,
                                          uint8_t sub_frame, uint8_t zoom_level, HcFpPose *drawn)
{
    if (!set || !drawn || eye >= set->views || __jo_vdp1_current_window != (int)eye ||
        (unsigned)weapon >= HC_WEAPONS)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_viewmodel_hidden_for_zoom(weapon, zoom_level)) {
        vm_active_subframe[eye] = 0u;
        *drawn = HC_FP_IDLE;
        return HC_OK;
    }
    if (!set->unified) {
        (void)sub_frame;
#ifdef HC_RENDER_PROBE_VIEWMODEL_BANDED
        (void)requested;
        return HC_INVALID_ARGUMENT;
#else
        return hc_saturn_viewmodels_stage(set, eye, weapon, requested, drawn);
#endif
    }
    const HcSaturnDynamicEye *slot = &set->dyn_eye[eye];
    if (!slot->valid || slot->uploaded_weapon != (uint8_t)weapon)
        return HC_NOT_READY;
    const uint8_t camo = set->camo_active[eye];
    HcStatus status = stage_bands(&slot->bands, slot->sprite.x, slot->sprite.y,
                                  slot->vram_address, eye, set->views, camo, set->camo_grda,
                                  slot->sprite.scale_x, slot->sprite.scale_y);
    if (status == HC_OK) {
        vm_active_subframe[eye] = slot->uploaded_sub_frame;
        *drawn = (HcFpPose)slot->uploaded_pose;
    }
    return status;
}

void hc_saturn_viewmodels_set_camo(HcSaturnViewmodelSet *set, unsigned eye, uint8_t camo_active)
{
    if (set && eye < HC_VIEWS)
        set->camo_active[eye] = camo_active ? 1u : 0u;
}

bool hc_saturn_viewmodel_hidden_for_zoom(HcWeaponId weapon, uint8_t zoom_level)
{
    return (unsigned)weapon < HC_WEAPONS && zoom_level > 0u;
}

/* ============================================================================
   Legacy Fallback Openers (MATCHFP.HCF + PLASMAFP.HCB compatibility)
   ============================================================================ */
#ifndef HC_RENDER_PROBE_VIEWMODEL_BANDED

static volatile const uint16_t *texture_at(uint16_t address)
{
    return (volatile const uint16_t *)(JO_VDP1_VRAM + 8u * address);
}

static int texture_matches(uint16_t address, const uint16_t *source, size_t bytes)
{
    volatile const uint16_t *pixels = texture_at(address);
    for (size_t i = 0; i < bytes / 2u; ++i)
        if (pixels[i] != source[i]) return 0;
    return 1;
}

static int same_pixels(const HcSaturnViewmodelPose *resident, const HcFpSprite *sprite,
                       const uint16_t *source)
{
    if (!resident->present || resident->sprite.bytes != sprite->bytes ||
        resident->sprite.crc32 != sprite->crc32) return 0;
    return texture_matches(resident->address, source, sprite->bytes);
}

static __attribute__((optimize("Os"), noinline)) HcStatus preload_weapon(HcSaturnViewmodelPose *entries,
                               HcSaturnDiscFile *file, const HcFpSpriteIndex *index,
                               HcEdition edition, HcFpLayout layout, HcWeaponId weapon, HcBuffer scratch,
                               HcFpBandPlan *compact)
{
    const HcFpPose *requested = weapon == HC_SHOTGUN ? shotgun_poses :
        is_thermal_weapon(weapon) ? thermal_poses : poses;
    const unsigned count = weapon == HC_SHOTGUN ? HC_VIEWMODEL_SHOTGUN_POSES :
        weapon == HC_PLASMA_PISTOL ? 2 : HC_VIEWMODEL_BASE_POSES;
    for (unsigned i = 0; i < count; ++i) {
        HcFpSprite sprite;
        HcBytes pixels;
        HcStatus status = hc_fp_sprite_find_pose(index, edition, layout, weapon, requested[i], &sprite);
        if (i && weapon != HC_SHOTGUN && status == HC_MISSING_SOURCE) continue;
        if (status != HC_OK) return status;
        const uint32_t padded = sector_pad(sprite.bytes);
        status = hc_saturn_disc_read(file, sprite.offset, padded, &scratch);
        if (status == HC_OK) status = hc_fp_sprite_pixels_open(&sprite, scratch.data, scratch.used, &pixels);
        if (status != HC_OK) return status;
        if (compact) {
            status = hc_fp_sprite_band_plan(&sprite, pixels, &compact[i]);
            if (status != HC_OK) return status;
            compact_bands(&sprite, pixels, &compact[i], scratch.data);
            pixels = (HcBytes){scratch.data, compact[i].bytes};
        }
        unsigned j = 0;
        while (j < i) {
            const int match = compact ?
                compact[j].bytes == pixels.bytes && texture_matches(entries[j].address, pixels.data, pixels.bytes) :
                same_pixels(&entries[j], &sprite, pixels.data);
            if (match) break;
            ++j;
        }
        uint16_t address;
        if (j < i) {
            address = entries[j].address;
        } else {
            jo_img texture = {.width = sprite.width, .height = sprite.height, .data = NULL};
            if (compact) {
                texture.width = POOL_WIDTH;
                texture.height = (pixels.bytes + POOL_ROW_BYTES - 1u) / POOL_ROW_BYTES;
            }
            if (jo_sprite_free_memory() < 2u * texture.width * texture.height) return HC_CAPACITY;
            int id = jo_sprite_add(&texture);
            if (id < 0) return HC_CAPACITY;
            address = __jo_sprite_def[id].adr;
            jo_dma_copy(pixels.data, (void *)(JO_VDP1_VRAM + 8u * address), pixels.bytes);
        }
        entries[i] = (HcSaturnViewmodelPose){sprite, address, 1};
    }
    return HC_OK;
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_viewmodels_open(HcSaturnViewmodelSet *out, HcEdition edition, unsigned views,
                                  uint16_t weapons, HcBuffer index, HcBuffer scratch)
{
    HcSaturnDiscFile file = {0};
    HcFpSpriteIndex parsed;
    HcSaturnViewmodelSet layer = {0};
    if (!out || out->views || !views || views > HC_VIEWS || !weapons ||
        (unsigned)edition > HC_PC || (weapons >> HC_WEAPONS))
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK) return HC_NOT_READY;
    layer.views = views;
    layer.map_edition = edition;
    layer.first_sprite = jo_sprite_count();
    HcStatus status = hc_saturn_disc_open(&file, "MATCHFP.HCF");
    if (status != HC_OK) return status;
    status = read_index(&file, index, &parsed);
    if (status == HC_OK && alloc_camo_gouraud_table(&layer.camo_grda) < 0)
        status = HC_CAPACITY;
    for (unsigned id = 0; status == HC_OK && id < HC_WEAPONS; ++id)
        if (weapons & (1u << id)) {
            const HcEdition wep_ed = weapon_edition(edition, (HcWeaponId)id);
            status = preload_weapon(id == HC_SHOTGUN ? layer.shotgun : layer.weapon[id], &file, &parsed, wep_ed,
                                    views == 1u ? HC_FP_FULL : HC_FP_SPLIT, (HcWeaponId)id, scratch,
                                    id == HC_SHOTGUN ? layer.shotgun_bands : NULL);
        }
    hc_saturn_disc_close(&file);
    layer.end_sprite = jo_sprite_count();
    if (status == HC_OK)
        *out = layer;
    else if (layer.first_sprite != layer.end_sprite)
        jo_sprite_free_from(layer.first_sprite);
    return status;
}

static void free_plasma_pixels(HcSaturnBandedPose *p)
{
    for (unsigned i = HC_VIEWMODEL_PLASMA_POSES; i-- > 0;) {
        const void *pixels = p[i].pixels;
        if (!pixels) continue;
        unsigned j = 0;
        while (j < i && p[j].pixels != pixels) ++j;
        if (j == i) jo_free(pixels);
    }
}

static int reserve_plasma_texture(size_t bytes)
{
    const unsigned rows = (bytes + POOL_ROW_BYTES - 1u) / POOL_ROW_BYTES;
    if (jo_sprite_free_memory() < rows * POOL_ROW_BYTES) return -1;
    jo_img pool = {.width = POOL_WIDTH, .height = rows, .data = NULL};
    return jo_sprite_add(&pool);
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_viewmodels_preload_plasma(HcSaturnViewmodelSet *layer, HcEdition edition,
                                             HcBuffer index, HcBuffer scratch)
{
    if (!layer || !layer->views || (unsigned)edition > HC_PC) return HC_INVALID_ARGUMENT;
    if (layer->unified) return HC_OK;
    HcSaturnDiscFile file = {0};
    HcFpSpriteIndex parsed;
    HcSaturnBandedPose staged[HC_VIEWMODEL_PLASMA_POSES] = {0};
    size_t maximum = 0;
    if (!layer->weapon[HC_PLASMA_PISTOL][0].present || layer->plasma[0].bands.count)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite) return HC_NOT_READY;
    HcStatus status = hc_saturn_disc_open(&file, "PLASMAFP.HCB");
    if (status != HC_OK) return status;
    status = hc_saturn_disc_read(&file, 0, HC_FP_SPRITE_SECTOR, &index);
    if (status == HC_OK) status = hc_fp_banded_index_open(index.data, index.used, file.bytes, &parsed);
#ifdef HC_RENDER_VIEWMODEL_RESERVE
    if (status == HC_OK && hc_map_crc32(index.data, index.used) != HC_PLASMA_INDEX_CRC)
        status = HC_INTEGRITY;
#endif
#ifdef HC_RENDER_PROBE_COMBINED
    const bool upload = false;
#else
    const bool upload = layer->views == 1u;
#endif
    const HcFpLayout layout = layer->views == 1u ? HC_FP_FULL : HC_FP_SPLIT;
    for (unsigned i = 0; status == HC_OK && i < HC_VIEWMODEL_PLASMA_POSES; ++i) {
        HcSaturnBandedPose *entry = &staged[i];
        HcBytes pixels;
        status = hc_fp_sprite_find_pose(&parsed, edition, layout, HC_PLASMA_PISTOL,
                                         poses[i + HC_VIEWMODEL_BASE_POSES], &entry->sprite);
        if (status != HC_OK) break;
        const uint32_t padded = sector_pad(entry->sprite.bytes);
        status = hc_saturn_disc_read(&file, entry->sprite.offset, padded, &scratch);
        if (status == HC_OK)
            status = hc_fp_banded_pixels_open(&entry->sprite, scratch.data, scratch.used, &entry->bands, &pixels);
        if (status != HC_OK) break;
        if (pixels.bytes > maximum) maximum = pixels.bytes;
        unsigned j = 0;
        for (; j < i; ++j) {
            if (staged[j].bands.bytes != pixels.bytes) continue;
            if (staged[j].pixels ? !memcmp(staged[j].pixels, pixels.data, pixels.bytes) :
                texture_matches(staged[j].address, pixels.data, pixels.bytes)) break;
        }
        if (j < i) {
            entry->address = staged[j].address;
            entry->pixels = staged[j].pixels;
            continue;
        }
        if (upload) {
            void *resident = jo_malloc(pixels.bytes);
            if (!resident) { status = HC_CAPACITY; break; }
            memcpy(resident, pixels.data, pixels.bytes);
            entry->pixels = resident;
        } else {
            int id = reserve_plasma_texture(pixels.bytes);
            if (id < 0) { status = HC_CAPACITY; break; }
            entry->address = __jo_sprite_def[id].adr;
            jo_dma_copy(pixels.data, (void *)(JO_VDP1_VRAM + 8u * entry->address), pixels.bytes);
        }
    }
    hc_saturn_disc_close(&file);
    if (status == HC_OK && upload) {
        const int id = reserve_plasma_texture(maximum);
        if (id < 0) {
            status = HC_CAPACITY;
        } else {
            layer->plasma_upload_address = __jo_sprite_def[id].adr;
        }
    }
    if (status == HC_OK) {
        memcpy(layer->plasma, staged, sizeof(staged));
        layer->end_sprite = jo_sprite_count();
    } else {
        free_plasma_pixels(staged);
        if (jo_sprite_count() != layer->end_sprite) jo_sprite_free_from(layer->end_sprite);
    }
    return status;
}

HcStatus hc_saturn_viewmodels_prepare_plasma(HcSaturnViewmodelSet *layer, HcFpPose pose)
{
    if (!layer || !layer->views) return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK) return HC_NOT_READY;
    if (layer->unified) return HC_OK;
    if (!layer->plasma_upload_address || pose == HC_FP_IDLE || pose == HC_FP_FIRE) return HC_OK;
    for (unsigned i = 0; i < HC_VIEWMODEL_PLASMA_POSES; ++i) {
        if (poses[i + HC_VIEWMODEL_BASE_POSES] != pose) continue;
        const HcSaturnBandedPose *entry = &layer->plasma[i];
        if (!entry->pixels) return HC_MISSING_SOURCE;
        if (entry->pixels != layer->plasma_uploaded) {
            jo_dma_copy(entry->pixels, (void *)(JO_VDP1_VRAM + 8u * layer->plasma_upload_address), entry->bands.bytes);
            layer->plasma_uploaded = entry->pixels;
        }
        return HC_OK;
    }
    return HC_INVALID_ARGUMENT;
}

HcStatus hc_saturn_viewmodels_stage(const HcSaturnViewmodelSet *layer, unsigned eye,
                                   HcWeaponId weapon, HcFpPose requested, HcFpPose *drawn)
{
    if (!layer || !drawn || eye >= layer->views || __jo_vdp1_current_window != (int)eye ||
        (unsigned)weapon >= HC_WEAPONS) return HC_INVALID_ARGUMENT;
    if (layer->unified)
        return hc_saturn_viewmodels_stage_frame(layer, eye, weapon, requested, 0u, 0u, drawn);
    const HcSaturnViewmodelPose *entries = weapon == HC_SHOTGUN ? layer->shotgun : layer->weapon[weapon];
    const HcFpPose *available = weapon == HC_SHOTGUN ? shotgun_poses :
        is_thermal_weapon(weapon) ? thermal_poses : poses;
    const unsigned count = weapon == HC_SHOTGUN ? HC_VIEWMODEL_SHOTGUN_POSES : HC_VIEWMODEL_BASE_POSES;
    const uint8_t camo = layer->camo_active[eye];
    if (!entries[0].present) return HC_MISSING_SOURCE;

    HcFpPose lookup = requested;
    if (is_thermal_weapon(weapon) &&
        (requested == HC_FP_OVERHEATED_EXIT || requested == HC_FP_OVERHEATED_RECOIL)) {
        lookup = HC_FP_OVERHEATED;
    }

    for (unsigned i = 0; i < count; ++i) {
        if (available[i] != lookup) continue;
        const unsigned use = entries[i].present ? i : 0u;
        const HcFpSprite *sprite = &entries[use].sprite;
        HcStatus status = weapon == HC_SHOTGUN
            ? stage_bands(&layer->shotgun_bands[use], sprite->x, sprite->y, entries[use].address,
                          eye, layer->views, camo, layer->camo_grda, 1u, 1u)
            : stage_sprite(sprite, entries[use].address, eye, layer->views, camo, layer->camo_grda);
        if (status == HC_OK) {
            vm_active_subframe[eye] = 0u;
            *drawn = available[use];
        }
        return status;
    }
    if (weapon == HC_PLASMA_PISTOL) {
        for (unsigned i = 0; i < HC_VIEWMODEL_PLASMA_POSES; ++i) {
            if (poses[i + HC_VIEWMODEL_BASE_POSES] != requested) continue;
            const HcFpBandPlan *plan = &layer->plasma[i].bands;
            const HcFpSprite *sprite = &layer->plasma[i].sprite;
            if (!plan->count) return HC_MISSING_SOURCE;
            const HcSaturnBandedPose *entry = &layer->plasma[i];
            if (entry->pixels && entry->pixels != layer->plasma_uploaded) return HC_NOT_READY;
            const uint16_t address = entry->pixels ? layer->plasma_upload_address : entry->address;
            HcStatus status = stage_bands(plan, sprite->x, sprite->y, address,
                                          eye, layer->views, camo, layer->camo_grda, 1u, 1u);
            if (status == HC_OK) {
                vm_active_subframe[eye] = 0u;
                *drawn = requested;
            }
            return status;
        }
    }
    if (!valid_fp_pose(requested)) return HC_INVALID_ARGUMENT;
    /* Graceful fallback to resident idle pose for valid poses absent from this weapon's bank. */
    const HcFpSprite *idle = &entries[0].sprite;
    HcStatus status = weapon == HC_SHOTGUN
        ? stage_bands(&layer->shotgun_bands[0], idle->x, idle->y, entries[0].address,
                      eye, layer->views, camo, layer->camo_grda, 1u, 1u)
        : stage_sprite(idle, entries[0].address, eye, layer->views, camo, layer->camo_grda);
    if (status == HC_OK) {
        vm_active_subframe[eye] = 0u;
        *drawn = HC_FP_IDLE;
    }
    return status;
}

HcStatus hc_saturn_viewmodels_stage_zoomed(const HcSaturnViewmodelSet *layer, unsigned eye,
                                           HcWeaponId weapon, HcFpPose requested, uint8_t zoom_level,
                                           HcFpPose *drawn)
{
    if (!layer || !drawn || eye >= layer->views || __jo_vdp1_current_window != (int)eye ||
        (unsigned)weapon >= HC_WEAPONS)
        return HC_INVALID_ARGUMENT;
    if (layer->unified)
        return hc_saturn_viewmodels_stage_frame(layer, eye, weapon, requested, 0u, zoom_level, drawn);
    if (hc_saturn_viewmodel_hidden_for_zoom(weapon, zoom_level)) {
        vm_active_subframe[eye] = 0u;
        *drawn = HC_FP_IDLE;
        return HC_OK;
    }
    return hc_saturn_viewmodels_stage(layer, eye, weapon, requested, drawn);
}
#endif

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_viewmodels_close(HcSaturnViewmodelSet *layer)
{
    if (!layer || !layer->views) return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite) return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    if (layer->banded_file.handle) hc_saturn_disc_close(&layer->banded_file);
#ifndef HC_RENDER_PROBE_VIEWMODEL_BANDED
    free_plasma_pixels(layer->plasma);
#endif
    memset(layer, 0, sizeof(*layer));
    memset(viewmodel_offset_x, 0, sizeof(viewmodel_offset_x));
    memset(viewmodel_offset_y, 0, sizeof(viewmodel_offset_y));
    memset(vm_active_subframe, 0, sizeof(vm_active_subframe));
    memset(vm_reload_q8, 0, sizeof(vm_reload_q8));
    memset(vm_reload_explicit, 0, sizeof(vm_reload_explicit));
    return HC_OK;
}

/* ============================================================================
   1P Arm-Only Fresnel Shield Mask (FPARMS.HCM, Low WRAM, ZERO VDP1 VRAM)
   ============================================================================ */

enum {
    FP_ARM_HEADER_BYTES = 32,
    FP_ARM_ENTRY_BYTES = 12,
    FP_ARM_NOISE_DIM = 32,
    FP_ARM_NOISE_BYTES = 512
};

typedef struct {
    uint16_t x, data_offset;
    uint8_t y, cell_w, cell_h;
} FpArmMaskEntry;

static uint16_t arm_u16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t arm_u32(const uint8_t *p)
{
    return ((uint32_t)arm_u16(p) << 16) | arm_u16(p + 2);
}

__attribute__((optimize("Os"), noinline))
HcStatus hc_saturn_fp_arm_mask_open(HcSaturnFpArmMask *mask, HcEdition edition, HcBuffer storage)
{
    if (!mask || (unsigned)edition > HC_PC || !storage.data || ((uintptr_t)storage.data & 3u))
        return HC_INVALID_ARGUMENT;
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "FPARMS.HCM");
    if (status != HC_OK) return status;
    const uint32_t file_bytes = file.bytes;
    if (file_bytes < FP_ARM_HEADER_BYTES + FP_ARM_NOISE_BYTES || file_bytes > HC_SATURN_FP_ARM_MASK_BYTES) {
        hc_saturn_disc_close(&file);
        return HC_CAPACITY;
    }
    if (file_bytes > storage.capacity) {
        hc_saturn_disc_close(&file);
        return HC_CAPACITY;
    }
    status = hc_saturn_disc_read(&file, 0u, file_bytes, &storage);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;

    const uint8_t *raw = (const uint8_t *)storage.data;
    if (memcmp(raw, "HCFA", 4) != 0 || arm_u16(raw + 4) != 1u || arm_u32(raw + 8) != file_bytes)
        return HC_INTEGRITY;
    const uint16_t count = arm_u16(raw + 6);
    const uint32_t crc = arm_u32(raw + 12);
    const uint32_t noise_offset = arm_u32(raw + 16);
    const uint16_t noise_dim = arm_u16(raw + 20);
    if (!count || noise_dim != FP_ARM_NOISE_DIM ||
        noise_offset < FP_ARM_HEADER_BYTES + (uint32_t)count * FP_ARM_ENTRY_BYTES ||
        noise_offset > file_bytes || file_bytes - noise_offset < FP_ARM_NOISE_BYTES)
        return HC_INTEGRITY;
    if (hc_map_crc32(raw + 16, file_bytes - 16u) != crc)
        return HC_INTEGRITY;

    const uint32_t payload_min = noise_offset + FP_ARM_NOISE_BYTES;
    const uint8_t *dir = raw + FP_ARM_HEADER_BYTES;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *r = dir + i * FP_ARM_ENTRY_BYTES;
        const uint8_t ed = r[0], layout = r[1], wep = r[2];
        const uint16_t x = arm_u16(r + 4);
        const uint8_t y = r[6], cw = r[7], ch = r[8];
        const uint16_t off = arm_u16(r + 10);
        const uint32_t cells = (uint32_t)cw * (uint32_t)ch;
        const uint32_t bytes = (cells + 3u) >> 2;
        if (ed > HC_PC || layout >= HC_VIEWS || wep >= HC_WEAPONS ||
            !cw || cw > 160u || !ch || ch > 112u ||
            x >= 320u || y >= (layout == 0u ? 224u : 112u) ||
            off < payload_min || off > file_bytes || bytes > file_bytes - off)
            return HC_INTEGRITY;
    }

    *mask = (HcSaturnFpArmMask){
        .data = raw,
        .entries = dir,
        .noise_tile = raw + noise_offset,
        .bytes = file_bytes,
        .entry_count = count,
        .edition = edition,
        .ready = 1u
    };
    return HC_OK;
}

void hc_saturn_fp_arm_mask_close(HcSaturnFpArmMask *mask)
{
    if (mask) memset(mask, 0, sizeof(*mask));
}

static bool find_arm_entry(const HcSaturnFpArmMask *mask, unsigned views,
                           HcWeaponId weapon, HcFpPose pose, FpArmMaskEntry *out)
{
    if (!mask || !mask->ready || !views || views > HC_VIEWS || (unsigned)weapon >= HC_WEAPONS)
        return false;
    const uint8_t ed = (uint8_t)(weapon >= HC_FUEL_ROD ? HC_PC : mask->edition);
    const uint8_t layout = views == 1u ? 0u : 1u;
    const uint8_t target_wep = (uint8_t)weapon;
    const uint8_t target_pose = (uint8_t)pose;
    const uint32_t key = ((uint32_t)ed << 24) | ((uint32_t)layout << 16) |
                         ((uint32_t)target_wep << 8) | target_pose;
    unsigned lo = 0u, hi = mask->entry_count;
    while (lo < hi) {
        const unsigned mid = (lo + hi) >> 1;
        const uint8_t *r = mask->entries + mid * FP_ARM_ENTRY_BYTES;
        const uint32_t rk = ((uint32_t)r[0] << 24) | ((uint32_t)r[1] << 16) |
                            ((uint32_t)r[2] << 8) | r[3];
        if (rk < key) lo = mid + 1u;
        else if (rk > key) hi = mid;
        else {
            out->x = arm_u16(r + 4);
            out->y = r[6];
            out->cell_w = r[7];
            out->cell_h = r[8];
            out->data_offset = arm_u16(r + 10);
            return true;
        }
    }
    return false;
}

bool hc_saturn_fp_arm_mask_bounds_offset(const HcSaturnFpArmMask *mask, unsigned views, unsigned eye,
                                         HcWeaponId weapon, HcFpPose pose,
                                         int16_t dx, int16_t dy, jo_vdp1_window *out_clip)
{
    FpArmMaskEntry entry;
    if (!out_clip || eye >= HC_VIEWS || !find_arm_entry(mask, views, weapon, pose, &entry))
        return false;
    const jo_vdp1_window *window = &__jo_vdp1_windows[eye];
    const int vw = window->right - window->left + 1;
    const int vh = window->bottom - window->top + 1;
    const int baked_h = views == 1u ? 224 : 112;
    if (vw <= 0 || vw > 320 || vh <= 0 || vh > baked_h) return false;
    int x0 = window->left - (320 - vw) / 2 + (int)entry.x + (int)dx;
    int y0 = window->bottom + 1 - baked_h + (int)entry.y + (int)dy;
    int x1 = x0 + (int)entry.cell_w * 2 - 1;
    int y1 = y0 + (int)entry.cell_h * 2 - 1;
    if (x0 < window->left) x0 = window->left;
    if (y0 < window->top) y0 = window->top;
    if (x1 > window->right) x1 = window->right;
    if (y1 > window->bottom) y1 = window->bottom;
    if (x0 > x1 || y0 > y1) return false;
    *out_clip = (jo_vdp1_window){.left = x0, .top = y0, .right = x1, .bottom = y1};
    return true;
}

bool hc_saturn_fp_arm_mask_bounds(const HcSaturnFpArmMask *mask, unsigned views, unsigned eye,
                                  HcWeaponId weapon, HcFpPose pose, jo_vdp1_window *out_clip)
{
    if (eye >= HC_VIEWS) return false;
    return hc_saturn_fp_arm_mask_bounds_offset(mask, views, eye, weapon, pose,
                                               viewmodel_offset_x[eye], viewmodel_offset_y[eye],
                                               out_clip);
}

static inline unsigned arm_noise_sample(const uint8_t *tile, unsigned x, unsigned y)
{
    const unsigned idx = ((y & 31u) << 5) | (x & 31u);
    const uint8_t b = tile[idx >> 1];
    return (idx & 1u) ? (b & 15u) : (b >> 4);
}

unsigned hc_saturn_fp_arm_mask_paint_offset(const HcSaturnFpArmMask *mask, volatile uint16_t *surface,
                                            unsigned stride, const jo_vdp1_window *window,
                                            unsigned views, HcWeaponId weapon, HcFpPose pose,
                                            int16_t dx, int16_t dy,
                                            HcSaturnFpArmFxMode mode, uint8_t recharge_q8, uint32_t tick)
{
    FpArmMaskEntry entry;
    if (!surface || !window || mode == HC_FP_ARM_FX_NONE ||
        !find_arm_entry(mask, views, weapon, pose, &entry))
        return 0u;
    const int vw = window->right - window->left + 1;
    const int vh = window->bottom - window->top + 1;
    const int baked_h = views == 1u ? 224 : 112;
    if (vw <= 0 || vw > 320 || vh <= 0 || vh > baked_h) return 0u;

    const int base_x = window->left - (320 - vw) / 2 + (int)entry.x + (int)dx;
    const int base_y = window->bottom + 1 - baked_h + (int)entry.y + (int)dy;
    const uint8_t *packed = mask->data + entry.data_offset;
    const uint8_t *noise = mask->noise_tile;
    const unsigned cw = entry.cell_w, ch = entry.cell_h;

    const uint16_t hit_gold = JO_COLOR_SATURN_RGB(31, 17, 8);
    const uint16_t hit_gold_hi = JO_COLOR_SATURN_RGB(31, 24, 12);
    const uint16_t hit_blue = JO_COLOR_SATURN_RGB(2, 2, 31);
    const uint16_t hit_cyan = JO_COLOR_SATURN_RGB(10, 22, 31);
    const uint16_t dep_yellow = JO_COLOR_SATURN_RGB(31, 30, 10);
    const uint16_t dep_cyan = JO_COLOR_SATURN_RGB(12, 30, 31);
    const uint16_t rech_lead = JO_COLOR_SATURN_RGB(28, 31, 31);
    const uint16_t rech_gold = JO_COLOR_SATURN_RGB(31, 27, 14);
    const uint16_t rech_cyan = JO_COLOR_SATURN_RGB(8, 28, 31);

    const unsigned pulse = (tick & 15u) < 8u ? (tick & 7u) : (15u - (tick & 15u));
    const uint16_t os_rim = JO_COLOR_SATURN_RGB(31, 27u + (pulse >> 1), 14u + pulse);
    const uint16_t os_mid = JO_COLOR_SATURN_RGB(31, 23u + (pulse >> 2), 8u + (pulse >> 1));
    const uint16_t os_glint = JO_COLOR_SATURN_RGB(31, 30, 22);

    const int wipe_row = (int)ch - (int)(((uint32_t)ch * (uint32_t)recharge_q8) >> 8);
    int wipe_band = (int)(ch / 3u);
    if (wipe_band < 4) wipe_band = 4;
    if (wipe_band > 11) wipe_band = 11;

    const unsigned sx = (mode == HC_FP_ARM_FX_SHIELD_DEPLETED) ? (tick * 5u) :
                        (mode == HC_FP_ARM_FX_OVERSHIELD) ? (tick) : (tick * 3u);
    const unsigned sy = (mode == HC_FP_ARM_FX_SHIELD_DEPLETED) ? (tick * 3u) :
                        (mode == HC_FP_ARM_FX_OVERSHIELD) ? (tick >> 1) : (tick * 2u);

    unsigned drawn = 0u;
    unsigned idx = 0u;
    for (unsigned cy = 0u; cy < ch; ++cy) {
        const int py0 = base_y + (int)(cy * 2u);
        const int py1 = py0 + 1;
        const bool y0_ok = py0 >= window->top && py0 <= window->bottom;
        const bool y1_ok = py1 >= window->top && py1 <= window->bottom;
        if (!y0_ok && !y1_ok) {
            idx += cw;
            continue;
        }
        volatile uint16_t *row0 = surface + (unsigned)py0 * stride;
        volatile uint16_t *row1 = surface + (unsigned)py1 * stride;
        const int dist_below_wipe = (int)cy - wipe_row;
        for (unsigned cx = 0u; cx < cw; ++cx, ++idx) {
            const unsigned lvl = (packed[idx >> 2] >> (6u - 2u * (idx & 3u))) & 3u;
            if (!lvl) continue;
            const int px0 = base_x + (int)(cx * 2u);
            const int px1 = px0 + 1;
            const bool x0_ok = px0 >= window->left && px0 <= window->right;
            const bool x1_ok = px1 >= window->left && px1 <= window->right;
            if (!x0_ok && !x1_ok) continue;

            const unsigned n0 = arm_noise_sample(noise, cx * 2u + sx, cy * 2u - sy);
            const unsigned n1 = arm_noise_sample(noise, cx * 2u + 1u - sx, cy * 2u + sy);
            uint16_t p00 = 0u, p01 = 0u, p10 = 0u, p11 = 0u;

            if (mode == HC_FP_ARM_FX_SHIELD_HIT) {
                if (lvl == 3u) {
                    p00 = (n0 >= 6u) ? hit_gold_hi : hit_cyan;
                    p11 = (n1 >= 7u) ? hit_gold : hit_blue;
                    p01 = (n0 >= 10u) ? hit_gold : (n1 <= 4u ? hit_blue : 0u);
                    p10 = (n1 >= 10u) ? hit_cyan : (n0 <= 4u ? hit_gold : 0u);
                } else if (lvl == 2u) {
                    if (n0 >= 7u) p00 = (n0 >= 11u) ? hit_gold : hit_blue;
                    if (n1 >= 8u) p11 = (n1 >= 11u) ? hit_cyan : hit_gold;
                    if (((n0 + n1) & 15u) >= 12u) p01 = hit_blue;
                } else {
                    if (n0 >= 11u) p00 = hit_blue;
                    else if (n1 >= 12u) p11 = hit_gold;
                }
            } else if (mode == HC_FP_ARM_FX_SHIELD_DEPLETED) {
                if (lvl == 3u) {
                    if (n0 >= 5u) p00 = (n0 >= 10u) ? dep_yellow : dep_cyan;
                    if (n1 >= 6u) p11 = (n1 >= 11u) ? dep_cyan : dep_yellow;
                    if (((n0 ^ n1) & 7u) >= 5u) p10 = dep_yellow;
                } else if (lvl == 2u) {
                    if (n0 >= 10u) p01 = dep_cyan;
                    if (n1 >= 11u) p10 = dep_yellow;
                } else {
                    if (n0 >= 13u && n1 >= 10u) p00 = dep_cyan;
                }
            } else if (mode == HC_FP_ARM_FX_SHIELD_RECHARGE) {
                if (dist_below_wipe >= -1 && dist_below_wipe <= 1) {
                    p00 = rech_lead;
                    p01 = (lvl >= 2u || n0 >= 6u) ? rech_gold : rech_cyan;
                    p10 = (lvl >= 2u || n1 >= 6u) ? rech_cyan : rech_gold;
                    p11 = rech_lead;
                } else if (dist_below_wipe > 1 && dist_below_wipe <= wipe_band) {
                    const unsigned fade = (unsigned)(dist_below_wipe * 12 / wipe_band);
                    if (lvl == 3u) {
                        if (n0 + 4u >= fade) p00 = rech_gold;
                        if (n1 + 3u >= fade) p11 = rech_cyan;
                    } else if (n0 >= fade + 2u) {
                        p00 = (n1 >= 8u) ? rech_gold : rech_cyan;
                    }
                }
            } else if (mode == HC_FP_ARM_FX_OVERSHIELD) {
                if (lvl == 3u) {
                    p00 = os_rim;
                    p11 = (n1 + (pulse >> 1) >= 5u) ? os_rim : os_mid;
                    p01 = (n0 + pulse >= 11u) ? os_glint : 0u;
                    p10 = (n1 + pulse >= 12u) ? os_mid : 0u;
                } else if (lvl == 2u) {
                    if (n0 + (pulse >> 1) >= 9u) p00 = os_mid;
                    if (n1 + (pulse >> 1) >= 11u) p11 = os_glint;
                } else {
                    if (n0 >= 13u && pulse >= 4u) p00 = os_glint;
                }
            }

            if (y0_ok) {
                if (x0_ok) { row0[px0] = p00; if (p00) ++drawn; }
                if (x1_ok) { row0[px1] = p01; if (p01) ++drawn; }
            }
            if (y1_ok) {
                if (x0_ok) { row1[px0] = p10; if (p10) ++drawn; }
                if (x1_ok) { row1[px1] = p11; if (p11) ++drawn; }
            }
        }
    }
    return drawn;
}

unsigned hc_saturn_fp_arm_mask_paint(const HcSaturnFpArmMask *mask, volatile uint16_t *surface,
                                     unsigned stride, const jo_vdp1_window *window,
                                     unsigned views, HcWeaponId weapon, HcFpPose pose,
                                     HcSaturnFpArmFxMode mode, uint8_t recharge_q8, uint32_t tick)
{
    unsigned eye = 0u;
    if (window) {
        for (unsigned e = 0u; e < HC_VIEWS; ++e) {
            if (window == &__jo_vdp1_windows[e] ||
                (window->top == __jo_vdp1_windows[e].top && window->bottom == __jo_vdp1_windows[e].bottom)) {
                eye = e;
                break;
            }
        }
    }
    return hc_saturn_fp_arm_mask_paint_offset(mask, surface, stride, window, views, weapon, pose,
                                              viewmodel_offset_x[eye], viewmodel_offset_y[eye],
                                              mode, recharge_q8, tick);
}

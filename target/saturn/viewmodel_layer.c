#include "viewmodel_layer.h"
#include "scene_transaction.h"
#include <string.h>
#ifdef HC_RENDER_VIEWMODEL_RESERVE
#include "hc/map_bank.h"
#include "viewmodel_reserve.h"
#endif

enum { POOL_WIDTH = 320, POOL_ROW_BYTES = POOL_WIDTH * 2,
       BASE_POSES = (1u << HC_FP_IDLE) | (1u << HC_FP_FIRE) | (1u << HC_FP_RELOAD_EMPTY) | (1u << HC_FP_RELOAD_FULL),
       ALL_POSES = BASE_POSES | (1u << HC_FP_OVERHEATED) | (1u << HC_FP_OVERCHARGED) | (1u << HC_FP_SECONDARY_FIRE) |
           (1u << HC_FP_OVERHEATING) | (1u << HC_FP_OVERHEATED_EXIT) | (1u << HC_FP_OVERHEATED_RECOIL) };
static const HcFpPose poses[] = {HC_FP_IDLE, HC_FP_FIRE, HC_FP_RELOAD_EMPTY, HC_FP_RELOAD_FULL,
    HC_FP_OVERHEATED, HC_FP_OVERCHARGED, HC_FP_SECONDARY_FIRE, HC_FP_OVERHEATING, HC_FP_OVERHEATED_EXIT,
    HC_FP_OVERHEATED_RECOIL};
static const HcFpPose shotgun_poses[HC_VIEWMODEL_SHOTGUN_POSES] = {HC_FP_IDLE, HC_FP_FIRE,
    HC_FP_RELOAD_EMPTY, HC_FP_RELOAD_FULL, HC_FP_RELOAD_ENTER, HC_FP_RELOAD_EXIT_EMPTY, HC_FP_RELOAD_EXIT_FULL};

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
    if (hc_map_crc32(index.data,index.used) != HC_VIEWMODEL_INDEX_CRC)
        return HC_INTEGRITY;
#endif
    return hc_fp_sprite_index_open(index.data,index.used,file->bytes,out);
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
    if (jo_sprite_free_memory() < views * rows * POOL_ROW_BYTES)
        return HC_CAPACITY;
    status = hc_saturn_disc_open(&layer.file, packed ? "PLASMAFP.HCB" : "MATCHFP.HCF");
    if (status != HC_OK)
        return status;
    layer.first_sprite = jo_sprite_count();
    if (packed) {
        status = hc_saturn_disc_read(&layer.file,0,HC_FP_SPRITE_SECTOR,&index);
        if (status == HC_OK)
            status = hc_fp_banded_index_open(index.data,index.used,layer.file.bytes,&layer.index);
    } else status = read_index(&layer.file,index,&layer.index);
    if (status != HC_OK)
        goto fail;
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
    return open_viewmodel(out,index,views,bytes_per_eye,0);
}

HcStatus hc_saturn_viewmodel_open_packed(HcSaturnViewmodel *out, HcBuffer index,
                                        unsigned views, size_t bytes_per_eye)
{
    return open_viewmodel(out,index,views,bytes_per_eye,1);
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
    layout = layer->views == 1 ? HC_FP_FULL : HC_FP_SPLIT;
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
        padded = (sprite->bytes + HC_FP_SPRITE_SECTOR - 1u) & ~(HC_FP_SPRITE_SECTOR - 1u);
        if (!used) start = sprite->offset;
        offset = sprite->offset - start;
        if (offset < used) return HC_INTEGRITY;
        if (offset > scratch.capacity || padded > scratch.capacity - offset || sprite->bytes > target->capacity - vram)
            return HC_CAPACITY;
        staged[i].present = 1;
        staged[i].address = target->address + vram / 8u;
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
        size_t padded = (sprite->bytes + HC_FP_SPRITE_SECTOR - 1u) & ~(HC_FP_SPRITE_SECTOR - 1u);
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
    HcFpLayout layout = layer->views == 1 ? HC_FP_FULL : HC_FP_SPLIT;
    status = hc_fp_sprite_find_pose(&layer->index,edition,layout,weapon,pose,&sprite);
    if (status != HC_OK) return status;
    uint32_t padded = (sprite.bytes + HC_FP_SPRITE_SECTOR - 1u) & ~(HC_FP_SPRITE_SECTOR - 1u);
    if (padded > scratch.capacity) return HC_CAPACITY;
    status = hc_saturn_disc_read(&layer->file,sprite.offset,padded,&scratch);
    if (status != HC_OK) return status;
    if (layer->packed) {
        status = hc_fp_banded_pixels_open(&sprite,scratch.data,scratch.used,&bands,&pixels);
    } else {
        status = hc_fp_sprite_pixels_open(&sprite,scratch.data,scratch.used,&pixels);
        if (status == HC_OK) status = hc_fp_sprite_band_plan(&sprite,pixels,&bands);
    }
    if (status != HC_OK) return status;
    HcSaturnViewmodelEye *target = &layer->eye[eye];
    if (bands.bytes > target->capacity) return HC_CAPACITY;
    const void *texture = pixels.data;
    if (!layer->packed) {
        compact_bands(&sprite,pixels,&bands,scratch.data);
        texture = scratch.data;
    }
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    jo_dma_copy(texture,(void *)(JO_VDP1_VRAM + 8u*target->address),bands.bytes);
    memset(target->poses,0,sizeof(target->poses));
    target->bands = bands;
    target->band_x = sprite.x;
    target->band_y = sprite.y;
    target->band_pose = pose;
    return HC_OK;
}

static HcStatus stage_sprite(const HcFpSprite *sprite, uint16_t address, unsigned eye, unsigned views)
{
    const jo_vdp1_window *window = &__jo_vdp1_windows[eye];
    const int width = window->right-window->left+1, height = window->bottom-window->top+1;
    const int baked_height = views == 1 ? 224 : 112;
    if (width <= 0 || width > 320 || height <= 0 || height > baked_height)
        return HC_INVALID_ARGUMENT;
    /* Keep the original pose centered and anchored to the bottom of the eye.
       Skip cropped source rows explicitly so the VDP1 receives matching
       source and screen extents even when an animation starts above the eye. */
    const int top = window->bottom + 1 - baked_height + sprite->y;
    const unsigned rows = top < window->top ? (unsigned)(window->top - top) : 0u;
    if (rows >= sprite->height || top > window->bottom) return HC_OK;
    unsigned visible = sprite->height - rows;
    const unsigned available = (unsigned)(window->bottom - (top + (int)rows) + 1);
    if (visible > available) visible = available;
    const jo_vdp1_command command = {.ctrl = JO_VDP1_CMD_NORMAL_SPRITE,
        .pmod = JO_VDP1_COLOR_MODE_RGB | JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN,
        .srca = address + rows * sprite->width / 4u, .size = (sprite->width / 8u) << 8 | visible,
        .xa = window->left-window->origin_x+sprite->x-(320-width)/2,
        .ya = top + (int)rows - window->origin_y};
    return hc_saturn_scene_append(&command, 0);
}

static HcStatus stage_bands(const HcFpBandPlan *plan, unsigned x, unsigned y,
                            uint16_t address, unsigned eye, unsigned views)
{
    for (unsigned i = 0; i < plan->count; ++i) {
        const HcFpBand *band = &plan->bands[i];
        HcFpSprite sprite = {.x=x+band->x,.y=y+band->y,.width=band->width,.height=band->height};
        HcStatus status = stage_sprite(&sprite,address,eye,views);
        if (status != HC_OK) return status;
        address += band->width*band->height/4u;
    }
    return HC_OK;
}

static void compact_bands(const HcFpSprite *sprite, HcBytes pixels, const HcFpBandPlan *bands, uint16_t *packed)
{
    for (unsigned i = 0; i < bands->count; ++i) {
        const HcFpBand *band = &bands->bands[i];
        const uint16_t *row = (const uint16_t *)pixels.data + band->y*sprite->width + band->x;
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
    if (target->bands.count && target->band_pose == pose)
        return stage_bands(&target->bands,target->band_x,target->band_y,target->address,eye,layer->views);
    for (unsigned i = 0; i < HC_VIEWMODEL_POSES; ++i)
        if (poses[i] == pose) {
            const HcSaturnViewmodelPose *entry = &layer->eye[eye].poses[i];
            return entry->present ? stage_sprite(&entry->sprite,entry->address,eye,layer->views) : HC_MISSING_SOURCE;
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
    return HC_OK;
}

static volatile const uint16_t *texture_at(uint16_t address)
{
    return (volatile const uint16_t *)(JO_VDP1_VRAM + 8u*address);
}

static int texture_matches(uint16_t address, const uint16_t *source, size_t bytes)
{
    volatile const uint16_t *pixels = texture_at(address);
    for (size_t i = 0; i < bytes/2u; ++i)
        if (pixels[i] != source[i]) return 0;
    return 1;
}

static int same_pixels(const HcSaturnViewmodelPose *resident, const HcFpSprite *sprite,
                       const uint16_t *source)
{
    if (!resident->present || resident->sprite.bytes != sprite->bytes ||
        resident->sprite.crc32 != sprite->crc32) return 0;
    return texture_matches(resident->address,source,sprite->bytes);
}

static HcStatus preload_weapon(HcSaturnViewmodelPose *entries,
                               HcSaturnDiscFile *file, const HcFpSpriteIndex *index,
                               HcEdition edition, HcFpLayout layout, HcWeaponId weapon, HcBuffer scratch,
                               HcFpBandPlan *compact)
{
    const HcFpPose *requested = weapon == HC_SHOTGUN ? shotgun_poses : poses;
    const unsigned count = weapon == HC_SHOTGUN ? HC_VIEWMODEL_SHOTGUN_POSES :
        weapon == HC_PLASMA_PISTOL ? 2 : HC_VIEWMODEL_BASE_POSES;
    for (unsigned i = 0; i < count; ++i) {
        HcFpSprite sprite;
        HcBytes pixels;
        HcStatus status = hc_fp_sprite_find_pose(index,edition,layout,weapon,requested[i],&sprite);
        if (i && weapon != HC_SHOTGUN && status == HC_MISSING_SOURCE) continue;
        if (status != HC_OK) return status;
        const uint32_t padded = (sprite.bytes + HC_FP_SPRITE_SECTOR-1u) & ~(HC_FP_SPRITE_SECTOR-1u);
        status = hc_saturn_disc_read(file,sprite.offset,padded,&scratch);
        if (status == HC_OK) status = hc_fp_sprite_pixels_open(&sprite,scratch.data,scratch.used,&pixels);
        if (status != HC_OK) return status;
        if (compact) {
            status = hc_fp_sprite_band_plan(&sprite,pixels,&compact[i]);
            if (status != HC_OK) return status;
            compact_bands(&sprite,pixels,&compact[i],scratch.data);
            pixels = (HcBytes){scratch.data,compact[i].bytes};
        }
        unsigned j = 0;
        while (j < i) {
            const int match = compact ?
                compact[j].bytes == pixels.bytes && texture_matches(entries[j].address,pixels.data,pixels.bytes) :
                same_pixels(&entries[j],&sprite,pixels.data);
            if (match) break;
            ++j;
        }
        uint16_t address;
        if (j < i) {
            address = entries[j].address;
        } else {
            jo_img texture = {.width = sprite.width,.height = sprite.height,.data = NULL};
            if (compact) {
                texture.width = POOL_WIDTH;
                texture.height = (pixels.bytes + POOL_ROW_BYTES - 1u) / POOL_ROW_BYTES;
            }
            if (jo_sprite_free_memory() < 2u * texture.width * texture.height) return HC_CAPACITY;
            int id = jo_sprite_add(&texture);
            if (id < 0) return HC_CAPACITY;
            address = __jo_sprite_def[id].adr;
            jo_dma_copy(pixels.data,(void *)(JO_VDP1_VRAM + 8u*address),pixels.bytes);
        }
        entries[i] = (HcSaturnViewmodelPose){sprite,address,1};
    }
    return HC_OK;
}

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
    layer.first_sprite = jo_sprite_count();
    HcStatus status = hc_saturn_disc_open(&file,"MATCHFP.HCF");
    if (status != HC_OK) return status;
    status = read_index(&file,index,&parsed);
    for (unsigned id = 0; status == HC_OK && id < HC_WEAPONS; ++id)
        if (weapons & (1u << id))
            status = preload_weapon(id == HC_SHOTGUN ? layer.shotgun : layer.weapon[id],&file,&parsed,edition,
                                    views == 1 ? HC_FP_FULL : HC_FP_SPLIT,(HcWeaponId)id,scratch,
                                    id == HC_SHOTGUN ? layer.shotgun_bands : NULL);
    hc_saturn_disc_close(&file);
    layer.end_sprite = jo_sprite_count();
    if (status == HC_OK)
        *out = layer;
    else if (layer.first_sprite != layer.end_sprite)
        jo_sprite_free_from(layer.first_sprite);
    return status;
}

static void free_plasma_pixels(HcSaturnBandedPose *poses)
{
    for (unsigned i = HC_VIEWMODEL_PLASMA_POSES; i-- > 0;) {
        const void *pixels = poses[i].pixels;
        if (!pixels) continue;
        unsigned j = 0;
        while (j < i && poses[j].pixels != pixels) ++j;
        if (j == i) jo_free(pixels);
    }
}

static int reserve_plasma_texture(size_t bytes)
{
    const unsigned rows = (bytes + POOL_ROW_BYTES - 1u) / POOL_ROW_BYTES;
    if (jo_sprite_free_memory() < rows * POOL_ROW_BYTES) return -1;
    jo_img pool = {.width=POOL_WIDTH,.height=rows,.data=NULL};
    return jo_sprite_add(&pool);
}

HcStatus hc_saturn_viewmodels_preload_plasma(HcSaturnViewmodelSet *layer, HcEdition edition,
                                             HcBuffer index, HcBuffer scratch)
{
    HcSaturnDiscFile file = {0};
    HcFpSpriteIndex parsed;
    HcSaturnBandedPose staged[HC_VIEWMODEL_PLASMA_POSES] = {0};
    size_t maximum = 0;
    if (!layer || !layer->views || !layer->weapon[HC_PLASMA_PISTOL][0].present ||
        layer->plasma[0].bands.count || (unsigned)edition > HC_PC)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite) return HC_NOT_READY;
    HcStatus status = hc_saturn_disc_open(&file,"PLASMAFP.HCB");
    if (status != HC_OK) return status;
    status = hc_saturn_disc_read(&file,0,HC_FP_SPRITE_SECTOR,&index);
    if (status == HC_OK) status = hc_fp_banded_index_open(index.data,index.used,file.bytes,&parsed);
#ifdef HC_RENDER_VIEWMODEL_RESERVE
    if (status == HC_OK && hc_map_crc32(index.data,index.used) != HC_PLASMA_INDEX_CRC)
        status = HC_INTEGRITY;
#endif
    const HcFpLayout layout = layer->views == 1 ? HC_FP_FULL : HC_FP_SPLIT;
    for (unsigned i = 0; status == HC_OK && i < HC_VIEWMODEL_PLASMA_POSES; ++i) {
        HcSaturnBandedPose *entry = &staged[i];
        HcBytes pixels;
        status = hc_fp_sprite_find_pose(&parsed,edition,layout,HC_PLASMA_PISTOL,
                                         poses[i+HC_VIEWMODEL_BASE_POSES],&entry->sprite);
        if (status != HC_OK) break;
        const uint32_t padded = (entry->sprite.bytes + HC_FP_SPRITE_SECTOR - 1u) & ~(HC_FP_SPRITE_SECTOR - 1u);
        status = hc_saturn_disc_read(&file,entry->sprite.offset,padded,&scratch);
        if (status == HC_OK)
            status = hc_fp_banded_pixels_open(&entry->sprite,scratch.data,scratch.used,&entry->bands,&pixels);
        if (status != HC_OK) break;
        if (pixels.bytes > maximum) maximum = pixels.bytes;
        unsigned j = 0;
        for (; j < i; ++j) {
            if (staged[j].bands.bytes != pixels.bytes) continue;
            if (staged[j].pixels ? !memcmp(staged[j].pixels,pixels.data,pixels.bytes) :
                texture_matches(staged[j].address,pixels.data,pixels.bytes)) break;
        }
        if (j < i) {
            entry->address = staged[j].address;
            entry->pixels = staged[j].pixels;
            continue;
        }
        if (layout == HC_FP_FULL) {
            void *resident = jo_malloc(pixels.bytes);
            if (!resident) { status = HC_CAPACITY; break; }
            memcpy(resident,pixels.data,pixels.bytes);
            entry->pixels = resident;
        } else {
            int id = reserve_plasma_texture(pixels.bytes);
            if (id < 0) { status = HC_CAPACITY; break; }
            entry->address = __jo_sprite_def[id].adr;
            jo_dma_copy(pixels.data,(void *)(JO_VDP1_VRAM + 8u*entry->address),pixels.bytes);
        }
    }
    hc_saturn_disc_close(&file);
    if (status == HC_OK && layout == HC_FP_FULL) {
        const int id = reserve_plasma_texture(maximum);
        if (id < 0) {
            status = HC_CAPACITY;
        } else {
            layer->plasma_upload_address = __jo_sprite_def[id].adr;
        }
    }
    if (status == HC_OK) {
        memcpy(layer->plasma,staged,sizeof(staged));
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
    if (layer->views != 1 || pose == HC_FP_IDLE || pose == HC_FP_FIRE) return HC_OK;
    for (unsigned i = 0; i < HC_VIEWMODEL_PLASMA_POSES; ++i) {
        if (poses[i+HC_VIEWMODEL_BASE_POSES] != pose) continue;
        const HcSaturnBandedPose *entry = &layer->plasma[i];
        if (!entry->pixels) return HC_MISSING_SOURCE;
        if (entry->pixels != layer->plasma_uploaded) {
            jo_dma_copy(entry->pixels,(void *)(JO_VDP1_VRAM + 8u*layer->plasma_upload_address),entry->bands.bytes);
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
    const HcSaturnViewmodelPose *entries = weapon == HC_SHOTGUN ? layer->shotgun : layer->weapon[weapon];
    const HcFpPose *available = weapon == HC_SHOTGUN ? shotgun_poses : poses;
    const unsigned count = weapon == HC_SHOTGUN ? HC_VIEWMODEL_SHOTGUN_POSES : HC_VIEWMODEL_BASE_POSES;
    if (!entries[0].present) return HC_MISSING_SOURCE;
    for (unsigned i = 0; i < count; ++i) {
        if (available[i] != requested) continue;
        const unsigned use = entries[i].present ? i : 0;
        const HcFpSprite *sprite = &entries[use].sprite;
        HcStatus status = weapon == HC_SHOTGUN ?
            stage_bands(&layer->shotgun_bands[use],sprite->x,sprite->y,entries[use].address,eye,layer->views) :
            stage_sprite(sprite,entries[use].address,eye,layer->views);
        if (status == HC_OK) *drawn = available[use];
        return status;
    }
    if (weapon == HC_PLASMA_PISTOL) {
        for (unsigned i = 0; i < HC_VIEWMODEL_PLASMA_POSES; ++i) {
            if (poses[i+HC_VIEWMODEL_BASE_POSES] != requested) continue;
            const HcFpBandPlan *plan = &layer->plasma[i].bands;
            const HcFpSprite *sprite = &layer->plasma[i].sprite;
            if (!plan->count) return HC_MISSING_SOURCE;
            const HcSaturnBandedPose *entry = &layer->plasma[i];
            if (entry->pixels && entry->pixels != layer->plasma_uploaded) return HC_NOT_READY;
            const uint16_t address = entry->pixels ? layer->plasma_upload_address : entry->address;
            HcStatus status = stage_bands(plan,sprite->x,sprite->y,address,eye,layer->views);
            if (status == HC_OK) *drawn = requested;
            return status;
        }
    }
    return HC_INVALID_ARGUMENT;
}

HcStatus hc_saturn_viewmodels_close(HcSaturnViewmodelSet *layer)
{
    if (!layer || !layer->views) return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite) return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    free_plasma_pixels(layer->plasma);
    memset(layer,0,sizeof(*layer));
    return HC_OK;
}

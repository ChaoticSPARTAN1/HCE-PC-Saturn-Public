#include "ctf_flag_layer.h"
#include "disc_io.h"
#include "hc/map_bank.h"
#include "scene_transaction.h"
#include <string.h>

enum {
    FLAG_HEADER_BYTES = 16, FLAG_ROW_BYTES = 36, BALL_ROW = HC_CTF_TEAMS,
    OBJECTIVES = HC_CTF_TEAMS + 1, EDITION_ROWS = OBJECTIVES * 4,
    GRIPS_OFFSET = 1024, GRIP_BYTES = HC_ACTOR_V4_TILES * 4,
    GRIP_CRC = GRIPS_OFFSET + 2 * GRIP_BYTES
};
_Static_assert(FLAG_HEADER_BYTES + FLAG_ROW_BYTES * EDITION_ROWS * 2 <= GRIPS_OFFSET &&
               GRIP_CRC + 8 <= HC_DISC_SECTOR_BYTES, "Objective index must fit the first sector");

typedef struct {
    HcSaturnCtfFlagSprite sprite;
    uint32_t offset, bytes, crc;
} FlagRow;

typedef struct {
    FlagRow rows[HC_CTF_TEAMS + 1];
    int32_t anchor_x[HC_CTF_TEAMS], anchor_y[HC_CTF_TEAMS];
} ObjectiveIndex;

static uint16_t u16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t u32(const uint8_t *p)
{
    return ((uint32_t)u16(p) << 16) | u16(p+2);
}

static HcStatus read_index(const HcSaturnDiscFile *file, const uint8_t *p, HcEdition edition,
                           bool oddball, bool split, ObjectiveIndex *index, uint8_t *grips)
{
    if (memcmp(p,"HCFL",4) || u32(p+12) != file->bytes) return HC_INTEGRITY;
    if (u32(p+4) != 3) return HC_MISSING_SOURCE;
    if (u32(p+8) != 2u * EDITION_ROWS) return HC_INTEGRITY;
    uint32_t expected_offset = HC_DISC_SECTOR_BYTES;
    for (unsigned i = 0; i < 2u * EDITION_ROWS; ++i) {
        const unsigned slot = i % EDITION_ROWS, kind = slot % OBJECTIVES, group = slot / OBJECTIVES;
        const uint8_t *r = p + FLAG_HEADER_BYTES + i*FLAG_ROW_BYTES;
        uint16_t width = u16(r+4), height = u16(r+6);
        uint32_t w = u32(r+8), h = u32(r+12), x = u32(r+16), y = u32(r+20);
        uint32_t offset = u32(r+24), bytes = u32(r+28);
        if (u16(r) != i/EDITION_ROWS || u16(r+2) != slot ||
            width < 8 || width > 160 || width % 8 || !height || height > 128 || !w || !h ||
            bytes != (uint32_t)width*height*2u || offset != expected_offset ||
            offset > file->bytes || bytes > file->bytes-offset) return HC_INTEGRITY;
        if (group < 2u) {
            if (w > 2*65536u || h > 2*65536u || x > w || y > h || width > 128 || bytes > 9216u)
                return HC_INTEGRITY;
            /* Hand and ground use the same original texture with different pivots. */
            if (group == 1u) {
                const uint8_t *base = r - OBJECTIVES*FLAG_ROW_BYTES;
                if (memcmp(base+4,r+4,12) || u32(base+32) != u32(r+32)) return HC_INTEGRITY;
            }
        } else {
            const uint32_t viewport = group == 2u ? 224u : 112u;
            const bool full_flag = group == 2u && kind != BALL_ROW;
            if (w > 320u || h > viewport || x > 320u-w || y > viewport-h ||
                width > (full_flag ? 160u : 128u) || bytes > (full_flag ? 35840u : 17408u))
                return HC_INTEGRITY;
            /* The original first-person flag pose has no visible team cloth. */
            if (kind == 1u) {
                const uint8_t *red = r - FLAG_ROW_BYTES;
                if (memcmp(red+4,r+4,20) || u32(red+32) != u32(r+32)) return HC_INTEGRITY;
            }
        }
        uint32_t sectors = (bytes+HC_DISC_SECTOR_BYTES-1)/HC_DISC_SECTOR_BYTES;
        if (sectors > (file->bytes-offset)/HC_DISC_SECTOR_BYTES) return HC_INTEGRITY;
        expected_offset += sectors*HC_DISC_SECTOR_BYTES;
        if (i/EDITION_ROWS != (unsigned)edition || (kind == BALL_ROW) != oddball) continue;
        unsigned dest = oddball ? 0 : kind;
        if (group == 1u) {
            index->anchor_x[dest] = (int32_t)x;
            index->anchor_y[dest] = (int32_t)y;
            continue;
        }
        if (group >= 2u) {
            if (group != (split ? 3u : 2u) || kind == 1u) continue;
            dest = oddball ? 1 : HC_CTF_TEAMS;
        }
        index->rows[dest] = (FlagRow){
            .sprite = {.extent = {(int32_t)w,(int32_t)h,(int32_t)x,(int32_t)y},.width = width,.height = height},
            .offset = offset,.bytes = bytes,.crc = u32(r+32)
        };
    }
    if (expected_offset != file->bytes) return HC_INTEGRITY;
    const uint8_t *table = p + GRIPS_OFFSET + GRIP_BYTES * edition;
    if (hc_map_crc32(table,GRIP_BYTES) != u32(p + GRIP_CRC + 4*edition)) return HC_INTEGRITY;
    for (unsigned i = 0; i < GRIP_BYTES; i += 2u) {
        int grip = (int16_t)u16(table+i);
        if (grip < -128 || grip > 384) return HC_INTEGRITY;
    }
    if (grips) memcpy(grips,table,GRIP_BYTES);
    return HC_OK;
}

static HcStatus open_index(HcSaturnDiscFile *file, HcEdition edition, bool oddball, bool split,
                           HcBuffer scratch, ObjectiveIndex *index, uint8_t *grips)
{
    HcStatus status = hc_saturn_disc_open(file,"CTFFLAG.HCF");
    if (status == HC_OK) status = hc_saturn_disc_read(file,0,HC_DISC_SECTOR_BYTES,&scratch);
    if (status == HC_OK) status = read_index(file,scratch.data,edition,oddball,split,index,grips);
    return status;
}

HcStatus hc_saturn_ctf_flags_budget(HcEdition edition, bool oddball, bool split, HcBuffer scratch, size_t *bytes)
{
    if ((unsigned)edition > HC_PC || !bytes) return HC_INVALID_ARGUMENT;
    HcSaturnDiscFile file = {0};
    ObjectiveIndex index;
    HcStatus status = open_index(&file,edition,oddball,split,scratch,&index,NULL);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    *bytes = 0;
    for (unsigned i = 0; i <= (oddball ? 1u : HC_CTF_TEAMS); ++i) *bytes += index.rows[i].bytes;
    return HC_OK;
}

HcStatus hc_saturn_ctf_flags_open(HcSaturnCtfFlagLayer *out, HcEdition edition, bool oddball,
                                  bool split, HcBuffer scratch)
{
    if (!out || out->ready || (unsigned)edition > HC_PC || !scratch.data)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    HcSaturnDiscFile file = {0};
    ObjectiveIndex index;
    HcSaturnCtfFlagLayer layer = {.first_sprite = jo_sprite_count(), .oddball = oddball, .split = split};
    HcStatus status = open_index(&file,edition,oddball,split,scratch,&index,layer.grips);
    const unsigned count = oddball ? 1u : HC_CTF_TEAMS;
    const size_t chunk = scratch.capacity & ~(size_t)(HC_DISC_SECTOR_BYTES-1);
    if (!chunk) status = HC_CAPACITY;
    for (unsigned i = 0; status == HC_OK && i <= count; ++i) {
        const FlagRow *row = &index.rows[i];
        if (jo_sprite_free_memory() < row->bytes) {
            status = HC_CAPACITY;
            break;
        }
        jo_img texture = {.width = row->sprite.width,.height = row->sprite.height,.data = NULL};
        int id = jo_sprite_add(&texture);
        if (id < 0) {
            status = HC_CAPACITY;
            break;
        }
        HcSaturnCtfFlagSprite *sprite = i == count ? &layer.first_person : &layer.sprites[i];
        *sprite = row->sprite;
        sprite->address = __jo_sprite_def[id].adr;
        if (i < count) {
            layer.anchor_x[i] = index.anchor_x[i];
            layer.anchor_y[i] = index.anchor_y[i];
        }
        uint32_t crc = UINT32_MAX;
        for (uint32_t at = 0; at < row->bytes;) {
            uint32_t n = row->bytes-at;
            if (n > chunk) n = (uint32_t)chunk;
            status = hc_saturn_disc_read(&file,row->offset+at,n,&scratch);
            if (status != HC_OK) break;
            crc = hc_map_crc32_update(crc,scratch.data,n);
            jo_dma_copy(scratch.data,(void *)(JO_VDP1_VRAM+8u*sprite->address+at),n);
            at += n;
        }
        if (status == HC_OK && ~crc != row->crc) status = HC_INTEGRITY;
    }
    hc_saturn_disc_close(&file);
    layer.end_sprite = jo_sprite_count();
    if (status == HC_OK) {
        layer.ready = true;
        *out = layer;
    } else if (layer.first_sprite != layer.end_sprite) {
        jo_sprite_free_from(layer.first_sprite);
    }
    return status;
}

HcStatus hc_saturn_ctf_flags_close(HcSaturnCtfFlagLayer *layer)
{
    if (!layer || !layer->ready) return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite) return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    *layer = (HcSaturnCtfFlagLayer){0};
    return HC_OK;
}

static HcStatus draw_sprite(const HcSaturnCtfFlagSprite *sprite, int x, int y, int width, int height,
                            int key, bool flip, unsigned team, uint32_t *staged_mask)
{
    const jo_vdp1_window *window = &__jo_vdp1_windows[__jo_vdp1_current_window];
    const int right = x + width - 1, bottom = y + height - 1;
    if (right < window->left || x > window->right || bottom < window->top || y > window->bottom ||
        x-window->origin_x < -1024 || y-window->origin_y < -1024 ||
        right-window->origin_x > 1023 || bottom-window->origin_y > 1023) return HC_OK;
    const jo_vdp1_command command = {
        .ctrl = JO_VDP1_CMD_SCALED_SPRITE | (flip ? JO_VDP1_H_FLIP : 0),
        .pmod = JO_VDP1_COLOR_MODE_RGB | JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN,
        .srca = sprite->address, .size = (sprite->width/8u)<<8 | sprite->height,
        .xa = x-window->origin_x,.ya = y-window->origin_y,
        .xc = right-window->origin_x,.yc = bottom-window->origin_y
    };
    HcStatus status = hc_saturn_scene_append(&command,
        key < 0 ? 0 : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
    if (status == HC_OK) *staged_mask |= 1u << team;
    return status;
}

/* Called only for a visible, living carrier after the actor's BSP test and
   direction selection. Grip coordinates are relative to its projected tile. */
HcStatus hc_saturn_ctf_flags_stage_actor(HcSaturnCtfFlagLayer *layer, const HcMatch *match,
                                        uint8_t actor, HcEffectRect rect, int32_t body_height,
                                        unsigned pose, unsigned angle, bool flip, uint16_t actor_key)
{
    if (!layer || !layer->ready || !match || actor >= HC_ACTORS || body_height <= 0 ||
        pose >= HC_ACTOR_V4_POSES || angle >= HC_ACTOR_V4_ANGLES || rect.height > 256 ||
        (unsigned)__jo_vdp1_current_window >= HC_VIEWS) return HC_INVALID_ARGUMENT;
    unsigned team = 0;
    if (!layer->oddball && (match->flags[0].state != HC_FLAG_CARRIED || match->flags[0].carrier != actor))
        team = 1;
    if (match->flags[team].state != HC_FLAG_CARRIED || match->flags[team].carrier != actor) return HC_NOT_READY;
    const HcSaturnCtfFlagSprite *sprite = &layer->sprites[team];
    const uint8_t *grip = layer->grips + (pose * HC_ACTOR_V4_ANGLES + angle) * 4u;
    const int gx = (int16_t)u16(grip), gy = (int16_t)u16(grip+2);
    const int hand_x = rect.x + ((rect.width * (flip ? 256-gx : gx) + 128) >> 8);
    const int hand_y = rect.y + ((rect.height * gy + 128) >> 8);
    const int ax = flip ? sprite->extent.width - layer->anchor_x[team] : layer->anchor_x[team];
    const int half = body_height / 2;
    const int x = hand_x - (rect.height * ax + half) / body_height;
    const int y = hand_y - (rect.height * layer->anchor_y[team] + half) / body_height;
    int width = (rect.height * sprite->extent.width + half) / body_height;
    int height = (rect.height * sprite->extent.height + half) / body_height;
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    /* In rear directions the torso occludes the item. Keep both in world
       depth order, independently of the local viewmodel and HUD. */
    const int key = angle >= 3u ? (int)actor_key + 1 : actor_key > 1u ? (int)actor_key - 1 : 1;
    uint32_t mask = 0;
    HcStatus status = draw_sprite(sprite,x,y,width,height,key,flip,team,&mask);
    layer->attached_mask |= (uint8_t)mask;
    return status;
}

HcStatus hc_saturn_ctf_flags_stage(const HcSaturnCtfFlagLayer *layer, const HcMatch *match,
                                  uint8_t viewer, uint32_t *staged_mask)
{
    const unsigned count = layer && layer->oddball ? 1u : HC_CTF_TEAMS;
    if (!layer || !layer->ready || !match || !staged_mask ||
        hc_saturn_objective_count(&match->config) != count ||
        layer->split != (match->config.roster.humans > 1u) || viewer >= HC_VIEWS ||
        viewer >= match->config.roster.humans || __jo_vdp1_current_window != viewer) return HC_INVALID_ARGUMENT;
    *staged_mask = layer->attached_mask;
    const jo_vdp1_window *window = &__jo_vdp1_windows[viewer];
    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];
    for (unsigned team = 0; team < count; ++team) {
        const HcMatchFlag *flag = &match->flags[team];
        if (flag->state == HC_FLAG_CARRIED) {
            if (flag->carrier != viewer || !match->actors[viewer].alive) continue;
            /* The bank stores the actual camera-space crop, including arms.
               Align its 320-wide canvas exactly like the other viewmodels. */
            const HcSaturnCtfFlagSprite *fp = &layer->first_person;
            const int x = window->left - (320 - (window->right-window->left+1))/2 + fp->extent.anchor_x;
            const int y = window->bottom + 1 - (layer->split ? 112 : 224) + fp->extent.anchor_y;
            HcStatus status = draw_sprite(fp,x,y,fp->extent.width,fp->extent.height,0,false,team,staged_mask);
            if (status != HC_OK) return status;
            continue;
        }
        const HcSaturnCtfFlagSprite *sprite = &layer->sprites[team];
        HcEffectRect rect;
        uint16_t depth;
        HcStatus status = hc_grenade_billboard(matrix,__jo_vdp1_projection_distance,__jo_vdp1_near_z,
            window->center_x,window->center_y,flag->position,sprite->extent,&rect,&depth);
        if (status == HC_NOT_READY) continue;
        if (status != HC_OK) return status;
        status = draw_sprite(sprite,rect.x,rect.y,rect.width,rect.height,
                             (int)depth+__jo_vdp1_depth_bias,false,team,staged_mask);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

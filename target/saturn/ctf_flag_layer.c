#include "ctf_flag_layer.h"
#include "disc_io.h"
#include "hc/map_bank.h"
#include "scene_transaction.h"
#include <string.h>

enum { FLAG_HEADER_BYTES = 16, FLAG_ROW_BYTES = 36, FLAG_ROWS = 2*HC_CTF_TEAMS };

typedef struct {
    HcSaturnCtfFlagSprite sprite;
    uint32_t offset, bytes, crc;
} FlagRow;

static uint16_t u16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t u32(const uint8_t *p)
{
    return ((uint32_t)u16(p) << 16) | u16(p+2);
}

static HcStatus read_index(const HcSaturnDiscFile *file, const uint8_t *p,
                           HcEdition edition, FlagRow rows[HC_CTF_TEAMS])
{
    if (memcmp(p,"HCFL",4) || u32(p+4) != 1 || u32(p+8) != FLAG_ROWS || u32(p+12) != file->bytes)
        return HC_INTEGRITY;
    uint32_t expected_offset = HC_DISC_SECTOR_BYTES;
    for (unsigned i = 0; i < FLAG_ROWS; ++i) {
        const uint8_t *r = p + FLAG_HEADER_BYTES + i*FLAG_ROW_BYTES;
        uint16_t width = u16(r+4), height = u16(r+6);
        uint32_t w = u32(r+8), h = u32(r+12), x = u32(r+16), y = u32(r+20);
        uint32_t offset = u32(r+24), bytes = u32(r+28);
        if (u16(r) != i/HC_CTF_TEAMS || u16(r+2) != i%HC_CTF_TEAMS ||
            width < 8 || width > 128 || width % 8 || !height || height > 128 ||
            !w || w > 2*65536u || !h || h > 2*65536u || x > w || y > h ||
            bytes != (uint32_t)width*height*2u || offset != expected_offset ||
            offset > file->bytes || bytes > file->bytes-offset) return HC_INTEGRITY;
        uint32_t sectors = (bytes+HC_DISC_SECTOR_BYTES-1)/HC_DISC_SECTOR_BYTES;
        if (sectors > (file->bytes-offset)/HC_DISC_SECTOR_BYTES) return HC_INTEGRITY;
        expected_offset += sectors*HC_DISC_SECTOR_BYTES;
        if (i/HC_CTF_TEAMS == (unsigned)edition) {
            rows[i%HC_CTF_TEAMS] = (FlagRow){
                .sprite = {.extent = {(int32_t)w,(int32_t)h,(int32_t)x,(int32_t)y},.width = width,.height = height},
                .offset = offset,.bytes = bytes,.crc = u32(r+32)
            };
        }
    }
    return expected_offset == file->bytes ? HC_OK : HC_INTEGRITY;
}

static HcStatus open_index(HcSaturnDiscFile *file, HcEdition edition, HcBuffer scratch,
                           FlagRow rows[HC_CTF_TEAMS])
{
    HcStatus status = hc_saturn_disc_open(file,"CTFFLAG.HCF");
    if (status == HC_OK) status = hc_saturn_disc_read(file,0,HC_DISC_SECTOR_BYTES,&scratch);
    if (status == HC_OK) status = read_index(file,scratch.data,edition,rows);
    return status;
}

HcStatus hc_saturn_ctf_flags_budget(HcEdition edition, HcBuffer scratch, size_t *bytes)
{
    if ((unsigned)edition > HC_PC || !bytes) return HC_INVALID_ARGUMENT;
    HcSaturnDiscFile file = {0};
    FlagRow rows[HC_CTF_TEAMS];
    HcStatus status = open_index(&file,edition,scratch,rows);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    *bytes = 0;
    for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) *bytes += rows[team].bytes;
    return HC_OK;
}

HcStatus hc_saturn_ctf_flags_open(HcSaturnCtfFlagLayer *out, HcEdition edition, HcBuffer scratch)
{
    if (!out || out->ready || (unsigned)edition > HC_PC || !scratch.data)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    HcSaturnDiscFile file = {0};
    FlagRow rows[HC_CTF_TEAMS];
    HcSaturnCtfFlagLayer layer = {.first_sprite = jo_sprite_count()};
    HcStatus status = open_index(&file,edition,scratch,rows);
    for (unsigned team = 0; status == HC_OK && team < HC_CTF_TEAMS; ++team) {
        const FlagRow *row = &rows[team];
        if (jo_sprite_free_memory() < row->bytes) {
            status = HC_CAPACITY;
            break;
        }
        status = hc_saturn_disc_read(&file,row->offset,row->bytes,&scratch);
        if (status != HC_OK) break;
        if (hc_map_crc32(scratch.data,row->bytes) != row->crc) {
            status = HC_INTEGRITY;
            break;
        }
        jo_img texture = {.width = row->sprite.width,.height = row->sprite.height,.data = NULL};
        int id = jo_sprite_add(&texture);
        if (id < 0) {
            status = HC_CAPACITY;
            break;
        }
        layer.sprites[team] = row->sprite;
        layer.sprites[team].address = __jo_sprite_def[id].adr;
        jo_dma_copy(scratch.data,(void *)(JO_VDP1_VRAM+8u*layer.sprites[team].address),row->bytes);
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

HcStatus hc_saturn_ctf_flags_stage(const HcSaturnCtfFlagLayer *layer, const HcMatch *match,
                                  uint8_t viewer, uint32_t *staged_mask)
{
    if (!layer || !layer->ready || !match || match->config.mode != HC_GAME_CTF || !staged_mask ||
        viewer >= match->config.roster.humans || __jo_vdp1_current_window != viewer) return HC_INVALID_ARGUMENT;
    *staged_mask = 0;
    const jo_vdp1_window *window = &__jo_vdp1_windows[viewer];
    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];
    for (unsigned team = 0; team < HC_CTF_TEAMS; ++team) {
        const HcMatchFlag *flag = &match->flags[team];
        const HcSaturnCtfFlagSprite *sprite = &layer->sprites[team];
        /* Carried flags need the carrier's original hand pose and a first-person layer. */
        if (flag->state == HC_FLAG_CARRIED) continue;
        HcEffectRect rect;
        uint16_t depth;
        HcStatus status = hc_grenade_billboard(matrix,__jo_vdp1_projection_distance,__jo_vdp1_near_z,
            window->center_x,window->center_y,flag->position,sprite->extent,&rect,&depth);
        if (status == HC_NOT_READY) continue;
        if (status != HC_OK) return status;
        int right = rect.x+rect.width-1, bottom = rect.y+rect.height-1;
        if (right < window->left || rect.x > window->right ||
            bottom < window->top || rect.y > window->bottom) continue;
        const jo_vdp1_command command = {
            .ctrl = JO_VDP1_CMD_SCALED_SPRITE,
            .pmod = JO_VDP1_COLOR_MODE_RGB | JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN,
            .srca = sprite->address, .size = (sprite->width/8u)<<8 | sprite->height,
            .xa = rect.x-window->origin_x,.ya = rect.y-window->origin_y,
            .xc = right-window->origin_x,.yc = bottom-window->origin_y
        };
        int key = (int)depth+__jo_vdp1_depth_bias;
        status = hc_saturn_scene_append(&command,key < 0 ? 0 : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
        if (status != HC_OK) return status;
        *staged_mask |= 1u << team;
    }
    return HC_OK;
}

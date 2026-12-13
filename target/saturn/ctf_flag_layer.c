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
    uint32_t motion_offset, motion_bytes, header_crc, payload_crc, group;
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
    if (u32(p+4) != 4) return HC_MISSING_SOURCE;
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
    index->group = (unsigned)edition*4u + (oddball ? 2u : 0u) + (split ? 1u : 0u);
    for (unsigned i = 0; i < 8; ++i) {
        const uint8_t *block = p + 1832 + 16*i;
        uint32_t length = u32(block+4);
        if (u32(block) != expected_offset || length < 2*HC_DISC_SECTOR_BYTES ||
            length > 17*HC_DISC_SECTOR_BYTES || length % HC_DISC_SECTOR_BYTES ||
            expected_offset > file->bytes || length > file->bytes-expected_offset)
            return HC_INTEGRITY;
        if (i == index->group) {
            index->motion_offset = expected_offset;
            index->motion_bytes = length-HC_DISC_SECTOR_BYTES;
            index->header_crc = u32(block+8);
            index->payload_crc = u32(block+12);
        }
        expected_offset += length;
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
    *bytes = index.motion_bytes;
    for (unsigned i = 0; i <= (oddball ? 1u : HC_CTF_TEAMS); ++i) *bytes += index.rows[i].bytes;
    return HC_OK;
}

static HcStatus open_motion(HcSaturnCtfFlagLayer *layer, const ObjectiveIndex *index,
                            HcSaturnDiscFile *file, HcBuffer scratch, size_t chunk)
{
    HcStatus status = hc_saturn_disc_read(file, index->motion_offset, HC_DISC_SECTOR_BYTES, &scratch);
    if (status != HC_OK) return status;
    const uint8_t *p = scratch.data;
    if (hc_map_crc32(p, HC_DISC_SECTOR_BYTES) != index->header_crc ||
        memcmp(p, "SWG1", 4) || u16(p+4) != index->group ||
        !u16(p+6) || u16(p+6) > 64 || u16(p+8) >= u16(p+6) || u16(p+10) != 7 ||
        !u16(p+12) || u16(p+12) > 64 || u16(p+14) >= u16(p+12) || u16(p+16) != 5 ||
        u16(p+18) != 24 || u16(p+20) != 32 || u16(p+22) != 5)
        return HC_INTEGRITY;
    unsigned used = 5 * 5 * 24 * 32 / 2;
    for (unsigned i = 0; i < 7; ++i) {
        const uint8_t *r = p + 32 + 16*i;
        const unsigned w = u16(r+4), h = u16(r+6);
        const unsigned x = u16(r+8), y = u16(r+10);
        if (u16(r) >= u16(p+6) || (i && u16(r) <= u16(r-16)) || u16(r+2)*8u != used ||
            !w || w%8 || w > 160 || !h || h%2 || h > 128 ||
            !u16(r+12) || !u16(r+14) || x + u16(r+12) > 320 ||
            y + u16(r+14) > (layer->split ? 112u : 224u)) return HC_INTEGRITY;
        used += 32 + w*h/2;
    }
    if (used != u16(p+24) || used > index->motion_bytes ||
        index->motion_bytes-used >= HC_DISC_SECTOR_BYTES) return HC_INTEGRITY;
    for (unsigned i = 0; i < 5; ++i) {
        const uint8_t *r = p + 160 + i*2;
        if (u16(r) >= u16(p+12) || (i && u16(r) <= u16(r-2))) return HC_INTEGRITY;
    }
    for (unsigned i = 0; i < 150; ++i) {
        const int v = (int16_t)u16(p+176+i*2);
        if (i%6 < 2 ? (v < -512 || v > 768) : (v < -256 || v > 256)) return HC_INTEGRITY;
    }
    memcpy(layer->motion, p, sizeof(layer->motion));
    if (jo_sprite_free_memory() < index->motion_bytes) return HC_CAPACITY;
    jo_img img = {.width=128, .height=index->motion_bytes/256u, .data=NULL};
    int id = jo_sprite_add(&img);
    if (id < 0) return HC_CAPACITY;
    layer->motion_address = __jo_sprite_def[id].adr;
    uint32_t crc = UINT32_MAX;
    for (uint32_t at = 0; at < index->motion_bytes;) {
        uint32_t n = index->motion_bytes-at;
        if (n > chunk) n = (uint32_t)chunk;
        status = hc_saturn_disc_read(file, index->motion_offset + HC_DISC_SECTOR_BYTES + at, n, &scratch);
        if (status != HC_OK) return status;
        crc = hc_map_crc32_update(crc, scratch.data, n);
        jo_dma_copy(scratch.data, (void *)(JO_VDP1_VRAM + 8u*layer->motion_address + at), n);
        jo_dma_wait();
        at += n;
    }
    return ~crc == index->payload_crc ? HC_OK : HC_INTEGRITY;
}

/* The match consumes the first tick on the button edge. It uses the
   first-person hit key and permits a new action before the clip tail. */
int hc_saturn_objective_pose(const HcSaturnCtfFlagLayer *layer, const HcMatch *match,
                             unsigned actor, bool first)
{
    if (!layer || !layer->ready || !match || actor >= HC_ACTORS ||
        !match->actors[actor].alive || !match->actors[actor].melee_wait ||
        !hc_saturn_objective_carrier(match, actor)) return -1;
    const unsigned ticks = match->config.rules->objective_melee[layer->oddball].melee_ticks;
    const unsigned wait = match->actors[actor].melee_wait;
    if (wait >= ticks) return -1;
    const unsigned elapsed = ticks - wait - 1;
    const uint8_t *meta = layer->motion;
    if (first && elapsed < 64 && (meta[151 - (elapsed >> 3)] & (1u << (elapsed & 7))))
        return -2;
    const uint8_t *frames = meta + (first ? 32 : 160);
    const unsigned stride = first ? 16 : 2;
    unsigned sample = 0;
    for (unsigned i = 1; i < (first ? 7u : 5u); ++i) {
        if (elapsed*2u < (unsigned)u16(frames+(i-1)*stride) + u16(frames+i*stride)) break;
        sample = i;
    }
    return (int)sample;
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
    if (status == HC_OK) status = open_motion(&layer, &index, &file, scratch, chunk);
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

#ifdef HC_RENDER_HILL
/* The hill occupies the same sprite allocation position as a held objective.
   Only the active edition is resident. Each CLUT sits before its own pixels. */
HcStatus hc_saturn_hill_open(HcSaturnCtfFlagLayer *out, HcEdition edition, HcBuffer temp)
{
    if (!out || out->ready || (unsigned)edition>HC_PC || !temp.data) return HC_INVALID_ARGUMENT;
    if (temp.capacity<HC_HILL_BYTES || jo_sprite_free_memory()<HC_HILL_BYTES) return HC_CAPACITY;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status()!=HC_OK) return HC_NOT_READY;
    HcSaturnDiscFile file={0};
    HcStatus status=hc_saturn_disc_open(&file,"HILL.HFX");
    if (status==HC_OK && file.bytes!=22528u) status=HC_INTEGRITY;
    if (status==HC_OK) status=hc_saturn_disc_read(&file,0,HC_DISC_SECTOR_BYTES,&temp);
    uint32_t crc=0;
    if (status==HC_OK) {
        const uint8_t *p=temp.data;
        if (memcmp(p,"HHL1",4) || u32(p+4)!=HC_HILL_BYTES) status=HC_INTEGRITY;
        crc=u32(p+8+4*edition);
    }
    if (status==HC_OK)
        status=hc_saturn_disc_read(&file,2048u+10240u*edition,HC_HILL_BYTES,&temp);
    hc_saturn_disc_close(&file);
    if (status!=HC_OK) return status;
    if (hc_map_crc32(temp.data,HC_HILL_BYTES)!=crc) return HC_INTEGRITY;
    jo_img texture={.width=32,.height=156,.data=NULL};
    int first=jo_sprite_count();
    int id=jo_sprite_add(&texture);
    if (id<0) return HC_CAPACITY;
    unsigned addr=__jo_sprite_def[id].adr;
    jo_dma_copy(temp.data,(void *)(JO_VDP1_VRAM+8u*addr),HC_HILL_BYTES);
    jo_dma_wait();
    *out=(HcSaturnCtfFlagLayer){.first_sprite=first,.end_sprite=jo_sprite_count(),.ready=true};
    out->sprites[0].address=(uint16_t)addr;
    return HC_OK;
}

typedef struct { int x,y,z; } HillPoint;

/* Clip both rails to the front plane before division. Endpoints are in
   normalized view space, using the same handedness as map geometry. */
static bool hill_project(jo_pos3D_fixed v, jo_pos3D_fixed opposite,
                         const jo_vdp1_window *win, HillPoint *dst)
{
    int32_t near=__jo_vdp1_near_z;
    if (near<(__jo_vdp1_projection_distance>>14)+1) near=(__jo_vdp1_projection_distance>>14)+1;
    if (v.z<near) {
        if (opposite.z<=near) return false;
        int t=jo_fixed_div(near-v.z,opposite.z-v.z);
        v.x+=((int64_t)(opposite.x-v.x)*t)>>16;
        v.y+=((int64_t)(opposite.y-v.y)*t)>>16;
        v.z=near;
    }
    int inv=jo_fixed_div(__jo_vdp1_projection_distance,v.z);
    int x=win->center_x-win->origin_x+(int)(((int64_t)v.x*inv)>>32);
    int y=win->center_y-win->origin_y+(int)(((int64_t)v.y*inv)>>32);
    if (x < -1024 || x>1023 || y < -1024 || y>1023) return false;
    *dst=(HillPoint){x,y,v.z>>16};
    return true;
}

static void hill_endpoint(HcCollisionPoint p, jo_pos3D_fixed out[2])
{
    /* The reference hilltop mesh runs from ground to one world unit. */
    const int32_t x=p.x*16, y=-p.z*16, z=p.y*16;
    jo_pos3D_fixed local={x,y-16*65536,z};
    jo_3d_transform_point(&local,out);
    local.y=y;
    jo_3d_transform_point(&local,out+1);
}

static HcStatus hill_panel(unsigned addr, const jo_vdp1_window *win,
                           const jo_pos3D_fixed a[2], const jo_pos3D_fixed b[2])
{
    HillPoint p[4];
    if (!hill_project(a[0],b[0],win,p) || !hill_project(b[0],a[0],win,p+1) ||
        !hill_project(b[1],a[1],win,p+2) || !hill_project(a[1],b[1],win,p+3)) return HC_OK;
    int x0=p[0].x,x1=x0,y0=p[0].y,y1=y0;
    for (unsigned i=1;i<4;++i) {
        if (p[i].x<x0) x0=p[i].x;
        if (p[i].x>x1) x1=p[i].x;
        if (p[i].y<y0) y0=p[i].y;
        if (p[i].y>y1) y1=p[i].y;
    }
    if (x1<win->left-win->origin_x || x0>win->right-win->origin_x ||
        y1<win->top-win->origin_y || y0>win->bottom-win->origin_y || x0==x1 || y0==y1)
        return HC_OK;
    int key=((p[0].z+p[1].z+p[2].z+p[3].z)>>2)+__jo_vdp1_depth_bias;
    const jo_vdp1_command cmd={
        .ctrl=JO_VDP1_CMD_DISTORTED_SPRITE,
        .pmod=JO_VDP1_COLOR_MODE_16_LOOKUP | JO_VDP1_END_CODE_DISABLE |
              JO_VDP1_WINDOW_IN | JO_VDP1_COLOR_CALC_HALF_TRANSPARENT,
        .colr=addr, .srca=addr+4u, .size=0x0418,
        .xa=p[0].x,.ya=p[0].y,.xb=p[1].x,.yb=p[1].y,
        .xc=p[2].x,.yc=p[2].y,.xd=p[3].x,.yd=p[3].y
    };
    return hc_saturn_scene_append(&cmd,key<0 ? 0u : key>JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (unsigned)key);
}

HcStatus hc_saturn_hill_stage(const HcSaturnCtfFlagLayer *layer, const HcMatch *match,
                              unsigned view, unsigned limit)
{
    const HcMatchObjectives *hill=match->config.objectives;
    if (!layer->ready || view>=HC_VIEWS || !hill || hill->count<3 ||
        hill->count>HC_MATCH_HILL_LIMIT || match->config.variant!=HC_MODE_KOTH) return HC_INVALID_ARGUMENT;
    const jo_vdp1_window *win=&__jo_vdp1_windows[view];
    /* 24 samples over the three-second common period at 30 ticks per second. */
    unsigned addr=layer->sprites[0].address+((match->tick%90u)*4u/15u)*52u;
    for (unsigned i=0,j=hill->count-1;i<hill->count;j=i++) {
        HcCollisionPoint a=hill->vertices[j],b=hill->vertices[i];
        int dx=b.x-a.x,dy=b.y-a.y,dz=b.z-a.z;
        unsigned u=dx<0 ? -dx : dx, v=dy<0 ? -dy : dy;
        unsigned steps=((u>v?u:v)+32768u)>>16;
        if (!steps) steps=1;
        if (steps>32u) steps=32u;
        jo_pos3D_fixed prev[2],next[2];
        hill_endpoint(a,prev);
        int sx=dx/(int)steps,sy=dy/(int)steps,sz=dz/(int)steps;
        for (unsigned k=1;k<=steps;k++) {
            if (hc_saturn_scene_command_mark()+16u>=limit) return HC_OK;
            HcCollisionPoint c=k==steps ? b : (HcCollisionPoint){a.x+sx*(int)k,a.y+sy*(int)k,a.z+sz*(int)k};
            hill_endpoint(c,next);
            HcStatus status=hill_panel(addr,win,prev,next);
            if (status!=HC_OK) return status;
            prev[0]=next[0];
            prev[1]=next[1];
        }
    }
    return HC_OK;
}
#endif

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
    const int swing = hc_saturn_objective_pose(layer, match, actor, false);
    const uint8_t *grip = swing < 0 ? layer->grips + (pose * HC_ACTOR_V4_ANGLES + angle) * 4u
                           : layer->motion + 176 + (swing*5u + angle)*12u;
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
    if (swing >= 0) {
        /* Attach in projected hand space. Mirror the grip and both axes
           exactly once, using the same direction as the body tile. */
        const jo_vdp1_window *window = &__jo_vdp1_windows[__jo_vdp1_current_window];
        const int dir = flip ? -1 : 1;
        const int rx = dir*(int16_t)u16(grip+4), ry = (int16_t)u16(grip+6);
        const int dx = dir*(int16_t)u16(grip+8), dy = (int16_t)u16(grip+10);
        int px[4], py[4];
        const int ox = (rect.height*layer->anchor_x[team]+half)/body_height;
        const int oy = (rect.height*layer->anchor_y[team]+half)/body_height;
        for (unsigned j=0; j<4; ++j) {
            const int u = (j==1 || j==2 ? width-1 : 0) - ox;
            const int v = (j>=2 ? height-1 : 0) - oy;
            px[j] = hand_x-window->origin_x + ((u*rx + v*dx + 128)>>8);
            py[j] = hand_y-window->origin_y + ((u*ry + v*dy + 128)>>8);
            if (px[j]<-1024 || px[j]>1023 || py[j]<-1024 || py[j]>1023) return HC_OK;
        }
        const jo_vdp1_command cmd = {
            .ctrl = JO_VDP1_CMD_DISTORTED_SPRITE,
            .pmod = JO_VDP1_COLOR_MODE_RGB | JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN,
            .srca = sprite->address, .size = (sprite->width/8u)<<8 | sprite->height,
            .xa=px[0],.ya=py[0],.xb=px[1],.yb=py[1],
            .xc=px[2],.yc=py[2],.xd=px[3],.yd=py[3]
        };
        HcStatus result = hc_saturn_scene_append(&cmd, key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
        if (result == HC_OK) layer->attached_mask |= 1u << team;
        return result;
    }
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
            const int frame = hc_saturn_objective_pose(layer, match, viewer, true);
            if (frame == -2) continue; /* The source hands have left the camera. */
            if (frame >= 0) {
                const uint8_t *r = layer->motion + 32 + frame*16;
                int left = window->left - (320 - (window->right-window->left+1))/2 + u16(r+8);
                int top = window->bottom + 1 - (layer->split ? 112 : 224) + u16(r+10);
                unsigned addr = layer->motion_address + u16(r+2);
                int xa = left - window->origin_x;
                int ya = top - window->origin_y;
                const jo_vdp1_command cmd = {
                    .ctrl = JO_VDP1_CMD_SCALED_SPRITE,
                    .pmod = JO_VDP1_COLOR_MODE_16_LOOKUP | JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN,
                    .colr = addr, .srca = addr+4, .size = (u16(r+4)/8u)<<8 | u16(r+6),
                    .xa = xa, .ya = ya, .xc = xa + u16(r+12)-1, .yc = ya + u16(r+14)-1
                };
                HcStatus result = hc_saturn_scene_append(&cmd, 0);
                if (result != HC_OK) return result;
                *staged_mask |= 1u << team;
                continue;
            }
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

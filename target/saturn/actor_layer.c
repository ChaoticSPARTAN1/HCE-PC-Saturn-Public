#include "actor_layer.h"
#include "disc_io.h"
#include "hc/grenade_vfx.h"
#include "scene_transaction.h"
#include <string.h>

/* Reads only the sectors covering the requested range. */
static HcStatus read_at(HcSaturnDiscFile *file, uint32_t offset, uint32_t bytes,
                        HcBuffer scratch, const uint8_t **data)
{
    uint32_t relative = offset % HC_DISC_SECTOR_BYTES;
    HcStatus status = hc_saturn_disc_read(file,offset-relative,relative+bytes,&scratch);
    if (status == HC_OK) *data = (const uint8_t *)scratch.data+relative;
    return status;
}

typedef struct {
    uint16_t width, height;
    uint32_t frames_at, frame_bytes, teams_at;
} ActorFrames;

static HcStatus read_actor_frames(HcSaturnDiscFile *file, HcEdition edition,
                                  HcBuffer scratch, ActorFrames *out)
{
    const uint8_t *data;
    uint32_t offset = 8;
    ActorFrames frames[2] = {0};
    uint16_t version;
    HcStatus status = read_at(file, 0, 8, scratch, &data);
    if (status == HC_OK) status = hc_actor_color_version(data,&version);
    for (unsigned e = HC_XBOX; status == HC_OK && e <= HC_PC; ++e) {
        uint16_t width, height;
        status = read_at(file,offset,4,scratch,&data);
        if (status == HC_OK) status = hc_actor_color_dimensions(data,&width,&height);
        if (status != HC_OK) break;
        offset += 4;
        const uint32_t bytes = (uint32_t)width*height*2u;
        frames[e] = (ActorFrames){width,height,offset,bytes,0};
        offset += bytes*HC_MENU_COLORS;
        if (offset > file->bytes) status = HC_INTEGRITY;
    }
    if (status != HC_OK) return status;
    if (version == 2) {
        for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
            frames[e].teams_at = offset;
            offset += frames[e].frame_bytes*HC_ACTOR_TEAM_COLORS;
        }
    }
    if (offset != file->bytes) return HC_INTEGRITY;
    *out = frames[edition];
    return HC_OK;
}

HcStatus hc_saturn_actor_texture_budget(HcEdition edition, unsigned count, HcGameMode mode,
                                       HcBuffer scratch, size_t *bytes)
{
    if (!bytes || (unsigned)edition > HC_PC || (unsigned)mode > HC_GAME_CTF || !count || count > HC_ACTORS)
        return HC_INVALID_ARGUMENT;
    HcSaturnDiscFile file = {0};
    ActorFrames frames;
    HcStatus status = hc_saturn_disc_open(&file,"ACTORCOL.HCC");
    if (status == HC_OK) status = read_actor_frames(&file,edition,scratch,&frames);
    hc_saturn_disc_close(&file);
    if (status == HC_OK && mode == HC_GAME_CTF && !frames.teams_at) return HC_MISSING_SOURCE;
    if (status == HC_OK) {
        if (mode == HC_GAME_CTF && count > HC_ACTOR_TEAM_COLORS) count = HC_ACTOR_TEAM_COLORS;
        *bytes = count*((frames.frame_bytes + 31u) & ~31u);
    }
    return status;
}

HcStatus hc_saturn_actors_open(HcSaturnActorLayer *out, HcEdition edition,
                              const HcSession *session, const HcMatch *match, HcBuffer scratch)
{
    HcSaturnDiscFile file = {0};
    HcSaturnActorLayer layer = {0};
    HcRosterLayout layout;
    uint8_t colors[HC_ACTORS];
    const uint8_t *p;
    ActorFrames frames;
    if (!out || out->humans || !session || !match || (unsigned)edition > HC_PC)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    HcRoster roster = session->launch.options.roster;
    if (roster.kind != HC_GAMEPLAY || hc_roster_layout(roster, &layout) != HC_OK)
        return HC_INVALID_ARGUMENT;
    layer.humans = layout.views;
    layer.count = roster.humans + roster.bots;
    const bool teams = match->config.mode == HC_GAME_CTF;
    uint32_t color_mask = 0;
    for (uint8_t actor = 0; actor < layer.count; ++actor) {
        uint8_t color = actor;
        if (teams) {
            color = match->actors[actor].team;
            if (color >= HC_ACTOR_TEAM_COLORS) return HC_INTEGRITY;
        } else if (layout.actors[actor] == HC_HUMAN) {
            HcStatus status = hc_session_actor_color(session, actor, &color);
            if (status != HC_OK) return status;
        } else {
            while (color_mask & (UINT32_C(1) << color))
                color = (uint8_t)((color + 1) % HC_MENU_COLORS);
        }
        colors[actor] = color;
        color_mask |= UINT32_C(1) << color;
    }
    layer.first_sprite = jo_sprite_count();
    HcStatus status = hc_saturn_disc_open(&file,"ACTORCOL.HCC");
    if (status != HC_OK) return status;
    status = read_actor_frames(&file,edition,scratch,&frames);
    if (status == HC_OK && teams && !frames.teams_at) status = HC_MISSING_SOURCE;
    if (status == HC_OK) {
        layer.width = frames.width;
        layer.height = frames.height;
    }
    uint16_t uploaded[HC_MENU_COLORS] = {0};
    for (uint8_t actor = 0; status == HC_OK && actor < layer.count; ++actor) {
        uint8_t color = colors[actor];
        if (uploaded[color]) {
            layer.address[actor] = uploaded[color];
            continue;
        }
        if (jo_sprite_free_memory() < frames.frame_bytes) {
            status = HC_CAPACITY;
            break;
        }
        uint32_t start = teams ? frames.teams_at : frames.frames_at;
        status = read_at(&file,start+frames.frame_bytes*color,frames.frame_bytes,scratch,&p);
        if (status != HC_OK) break;
        jo_img texture = {.width = layer.width,.height = layer.height,.data = NULL};
        int id = jo_sprite_add(&texture);
        if (id < 0) {
            status = HC_CAPACITY;
            break;
        }
        layer.address[actor] = uploaded[color] = __jo_sprite_def[id].adr;
        jo_dma_copy(p,(void *)(JO_VDP1_VRAM + 8u*layer.address[actor]),frames.frame_bytes);
    }
    hc_saturn_disc_close(&file);
    layer.end_sprite = jo_sprite_count();
    if (status == HC_OK)
        *out = layer;
    else if (layer.first_sprite != layer.end_sprite)
        jo_sprite_free_from(layer.first_sprite);
    return status;
}

HcStatus hc_saturn_actors_close(HcSaturnActorLayer *layer)
{
    if (!layer || !layer->humans) return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite) return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    *layer = (HcSaturnActorLayer){0};
    return HC_OK;
}

HcStatus hc_saturn_actors_stage(const HcSaturnActorLayer *layer, const HcMatch *match, uint8_t viewer,
                               uint32_t *staged_mask)
{
    if (!layer || !match || !staged_mask || viewer >= layer->humans ||
        __jo_vdp1_current_window != viewer) return HC_INVALID_ARGUMENT;
    *staged_mask = 0;
    if (layer->count < 2) return HC_OK;
    const jo_vdp1_window *window = &__jo_vdp1_windows[viewer];
    const int32_t height = match->config.rules->biped.height[0];
    const int32_t width = (int32_t)((int64_t)height*layer->width/layer->height);
    const HcBillboardExtent extent = {width,height,width/2,height};
    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];
    for (uint8_t actor = 0; actor < layer->count; ++actor) {
        if (actor == viewer || !match->actors[actor].alive) continue;
        HcEffectRect rect;
        uint16_t depth;
        HcStatus status = hc_grenade_billboard(matrix,__jo_vdp1_projection_distance,__jo_vdp1_near_z,
            window->center_x,window->center_y,match->actors[actor].position,extent,&rect,&depth);
        if (status == HC_NOT_READY) continue;
        if (status != HC_OK) return status;
        const int right = rect.x+rect.width-1, bottom = rect.y+rect.height-1;
        if (right < window->left || rect.x > window->right ||
            bottom < window->top || rect.y > window->bottom) continue;
        const jo_vdp1_command command = {
            .ctrl = JO_VDP1_CMD_SCALED_SPRITE,
            .pmod = JO_VDP1_COLOR_MODE_RGB | JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN,
            .srca = layer->address[actor], .size = (layer->width/8u)<<8 | layer->height,
            .xa = rect.x-window->origin_x,.ya = rect.y-window->origin_y,
            .xc = right-window->origin_x,.yc = bottom-window->origin_y
        };
        int key = (int)depth + __jo_vdp1_depth_bias;
        status = hc_saturn_scene_append(&command,key < 0 ? 0 : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
        if (status != HC_OK) return status;
        *staged_mask |= 1u << actor;
    }
    return HC_OK;
}

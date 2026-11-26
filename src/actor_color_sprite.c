#include "hc/actor_color_sprite.h"
#include <string.h>

static unsigned int be16(const uint8_t *p) {
    return (unsigned int)p[0] << 8 | p[1];
}

HcStatus hc_actor_color_dimensions(const uint8_t p[4], uint16_t *width, uint16_t *height) {
    if (!p || !width || !height) return HC_INVALID_ARGUMENT;
    unsigned int w = be16(p), h = be16(p + 2);
    if (!w || w > 320 || w % 8 || !h || h > 160) return HC_INTEGRITY;
    *width = (uint16_t)w;
    *height = (uint16_t)h;
    return HC_OK;
}

HcStatus hc_actor_color_version(const uint8_t p[8], uint16_t *out) {
    if (!p || !out) return HC_INVALID_ARGUMENT;
    unsigned version = be16(p + 4);
    if (memcmp(p, "HCCS", 4) || (version < 1u || version > 4u) || be16(p + 6) != HC_MENU_COLORS)
        return HC_INTEGRITY;
    *out = (uint16_t)version;
    return HC_OK;
}

HcStatus hc_actor_color_v3_header(const uint8_t p[12], uint16_t *pose_count, uint16_t *flags) {
    if (!p || !pose_count || !flags) return HC_INVALID_ARGUMENT;
    uint16_t version;
    HcStatus status = hc_actor_color_version(p, &version);
    if (status != HC_OK || version != 3u) return HC_INTEGRITY;
    unsigned int poses = be16(p + 8), fl = be16(p + 10);
    if (!poses || poses > HC_ACTOR_MAX_POSES || fl != HC_ACTOR_FLAG_CLUT4) return HC_INTEGRITY;
    *pose_count = (uint16_t)poses;
    *flags = (uint16_t)fl;
    return HC_OK;
}

HcStatus hc_actor_color_v4_header(const uint8_t p[16], uint16_t *pose_count, uint16_t *angle_count,
                                  uint16_t *flags, uint16_t *ref_height) {
    if (!p || !pose_count || !angle_count || !flags || !ref_height) return HC_INVALID_ARGUMENT;
    uint16_t version;
    HcStatus status = hc_actor_color_version(p, &version);
    if (status != HC_OK || version != 4u) return HC_INTEGRITY;
    unsigned int poses = be16(p + 8);
    unsigned int angles = be16(p + 10);
    unsigned int fl = be16(p + 12);
    unsigned int ref_h = be16(p + 14);
    if (!poses || poses > HC_ACTOR_V4_POSES || !angles || angles > HC_ACTOR_V4_ANGLES ||
        fl != HC_ACTOR_FLAG_SHARED_CLUT4 || !ref_h || ref_h > 160u)
        return HC_INTEGRITY;
    *pose_count = (uint16_t)poses;
    *angle_count = (uint16_t)angles;
    *flags = (uint16_t)fl;
    *ref_height = (uint16_t)ref_h;
    return HC_OK;
}

uint32_t hc_actor_pose_frame_bytes(uint16_t width, uint16_t height, uint8_t is_clut4) {
    if (is_clut4)
        return (uint32_t)HC_ACTOR_CLUT4_BYTES + ((uint32_t)width * (uint32_t)height) / 2u;
    return (uint32_t)width * (uint32_t)height * 2u;
}

static HcStatus open_bank_v3(const uint8_t *p, size_t bytes, HcActorColorBank *out, unsigned int editions) {
    uint16_t pose_count, flags;
    if (bytes < 12 || hc_actor_color_v3_header(p, &pose_count, &flags) != HC_OK)
        return HC_INTEGRITY;
    HcActorColorBank bank = {0};
    bank.version = 3u;
    bank.pose_count = (uint8_t)pose_count;
    bank.angle_count = 1u;
    bank.is_clut4 = 1u;
    size_t at = 12;
    if ((size_t)pose_count * 8u > bytes - at) return HC_INTEGRITY;
    for (unsigned int edition = 0; edition < 2u; ++edition) {
        uint32_t stride = 0;
        for (unsigned int pose = 0; pose < pose_count; ++pose) {
            uint16_t w, h;
            HcStatus status = hc_actor_color_dimensions(p + at, &w, &h);
            if (status != HC_OK) return status;
            at += 4;
            bank.pose_width[edition][pose] = w;
            bank.pose_height[edition][pose] = h;
            bank.pose_offset[edition][pose] = stride;
            stride += hc_actor_pose_frame_bytes(w, h, 1u);
        }
        bank.color_stride[edition] = stride;
        bank.width[edition] = bank.pose_width[edition][0];
        bank.height[edition] = bank.pose_height[edition][0];
    }
    bank.ref_height = bank.height[0];
    for (unsigned int edition = 0; edition < editions; ++edition) {
        size_t extent = (size_t)bank.color_stride[edition] * HC_MENU_COLORS;
        if (extent > bytes - at) return HC_INTEGRITY;
        bank.pixels[edition] = p + at;
        at += extent;
    }
    if (editions == 2u) {
        for (unsigned int edition = 0; edition < 2u; ++edition) {
            size_t team_extent = (size_t)bank.color_stride[edition] * HC_ACTOR_TEAM_COLORS;
            if (team_extent > bytes - at) return HC_INTEGRITY;
            bank.team_pixels[edition] = p + at;
            at += team_extent;
        }
    }
    if (at != bytes) return HC_INTEGRITY;
    *out = bank;
    return HC_OK;
}

static HcStatus open_bank_v4(const uint8_t *p, size_t bytes, HcActorColorBank *out, unsigned int editions) {
    uint16_t pose_count, angle_count, flags, ref_height;
    if (bytes < 16 || hc_actor_color_v4_header(p, &pose_count, &angle_count, &flags, &ref_height) != HC_OK)
        return HC_INTEGRITY;
    HcActorColorBank bank = {0};
    bank.version = 4u;
    bank.pose_count = (uint8_t)pose_count;
    bank.angle_count = (uint8_t)angle_count;
    bank.is_clut4 = 1u;
    bank.is_shared_clut4 = 1u;
    bank.ref_height = ref_height;
    size_t at = 16;
    if ((size_t)pose_count * 8u > bytes - at) return HC_INTEGRITY;
    for (unsigned int edition = 0; edition < 2u; ++edition) {
        uint32_t tile_off = 0;
        for (unsigned int pose = 0; pose < pose_count; ++pose) {
            uint16_t w, h;
            HcStatus status = hc_actor_color_dimensions(p + at, &w, &h);
            if (status != HC_OK) return status;
            at += 4;
            const uint32_t tbytes = ((uint32_t)w * (uint32_t)h) / 2u;
            if ((tbytes & 31u) != 0u) return HC_INTEGRITY;
            bank.pose_width[edition][pose] = w;
            bank.pose_height[edition][pose] = h;
            bank.pose_offset[edition][pose] = tile_off;
            tile_off += tbytes * (uint32_t)angle_count;
        }
        bank.v4_tiles_bytes[edition] = tile_off;
        bank.width[edition] = bank.pose_width[edition][0];
        bank.height[edition] = bank.pose_height[edition][0];
    }
    for (unsigned int edition = 0; edition < editions; ++edition) {
        if (bank.v4_tiles_bytes[edition] > bytes - at) return HC_INTEGRITY;
        bank.v4_tiles[edition] = p + at;
        bank.pixels[edition] = p + at;
        at += bank.v4_tiles_bytes[edition];
    }
    const size_t profile_bytes = (size_t)HC_MENU_COLORS * HC_ACTOR_CLUT4_BYTES;
    for (unsigned int edition = 0; edition < editions; ++edition) {
        if (profile_bytes > bytes - at) return HC_INTEGRITY;
        bank.v4_profile_cluts[edition] = p + at;
        at += profile_bytes;
    }
    if (editions == 2u) {
        const size_t team_bytes = (size_t)HC_ACTOR_TEAM_COLORS * HC_ACTOR_CLUT4_BYTES;
        for (unsigned int edition = 0; edition < 2u; ++edition) {
            if (team_bytes > bytes - at) return HC_INTEGRITY;
            bank.v4_team_cluts[edition] = p + at;
            bank.team_pixels[edition] = p + at;
            at += team_bytes;
        }
    }
    if (at != bytes) return HC_INTEGRITY;
    *out = bank;
    return HC_OK;
}

static HcStatus open_bank(const void *data, size_t bytes, HcActorColorBank *out, unsigned int editions) {
    if (!data || !out) return HC_INVALID_ARGUMENT;
    const uint8_t *p = data;
    uint16_t version;
    if (bytes < 8 || hc_actor_color_version(p, &version) != HC_OK)
        return HC_INTEGRITY;
    if (version == 4u)
        return open_bank_v4(p, bytes, out, editions);
    if (version == 3u)
        return open_bank_v3(p, bytes, out, editions);
    HcActorColorBank bank = {0};
    bank.version = version;
    bank.pose_count = 1u;
    bank.angle_count = 1u;
    bank.is_clut4 = 0u;
    size_t at = 8;
    for (unsigned int edition = 0; edition < editions; ++edition) {
        if (bytes - at < 4) return HC_INTEGRITY;
        HcStatus status = hc_actor_color_dimensions(p + at, &bank.width[edition], &bank.height[edition]);
        if (status != HC_OK) return status;
        at += 4;
        uint32_t stride = hc_actor_pose_frame_bytes(bank.width[edition], bank.height[edition], 0u);
        size_t extent = (size_t)stride * HC_MENU_COLORS;
        if (extent > bytes - at) return HC_INTEGRITY;
        bank.pixels[edition] = p + at;
        bank.pose_width[edition][0] = bank.width[edition];
        bank.pose_height[edition][0] = bank.height[edition];
        bank.pose_offset[edition][0] = 0u;
        bank.color_stride[edition] = stride;
        at += extent;
    }
    bank.ref_height = bank.height[0];
    if (version == 2 && editions == 2) {
        for (unsigned edition = 0; edition < editions; ++edition) {
            size_t team_extent = (size_t)bank.color_stride[edition] * HC_ACTOR_TEAM_COLORS;
            if (team_extent > bytes - at) return HC_INTEGRITY;
            bank.team_pixels[edition] = p + at;
            at += team_extent;
        }
    }
    if (at != bytes) return HC_INTEGRITY;
    *out = bank;
    return HC_OK;
}

HcStatus hc_actor_color_bank_open(const void *data, size_t bytes, HcActorColorBank *out) {
    return open_bank(data, bytes, out, 2);
}

HcStatus hc_actor_color_preview_open(const void *data, size_t bytes, HcActorColorBank *out) {
    return open_bank(data, bytes, out, 1);
}

HcStatus hc_actor_color_sprite(const HcActorColorBank *bank, HcEdition edition, uint8_t color,
                               HcActorColorSprite *out) {
    if (!bank || !out || (unsigned int)edition > HC_PC || color >= HC_MENU_COLORS ||
        !bank->pixels[edition] || !bank->pose_count) return HC_INVALID_ARGUMENT;
    if (bank->is_shared_clut4) {
        const size_t tile_bytes = ((size_t)bank->width[edition] * (size_t)bank->height[edition]) / 2u;
        *out = (HcActorColorSprite){
            {bank->v4_tiles[edition], tile_bytes},
            bank->width[edition], bank->height[edition]
        };
        return HC_OK;
    }
    size_t frame_bytes = hc_actor_pose_frame_bytes(bank->width[edition], bank->height[edition], bank->is_clut4);
    size_t stride = bank->color_stride[edition] ? (size_t)bank->color_stride[edition] : frame_bytes;
    *out = (HcActorColorSprite){
        {bank->pixels[edition] + stride * color, frame_bytes},
        bank->width[edition], bank->height[edition]
    };
    return HC_OK;
}

HcStatus hc_actor_profile_sprite(const HcActorColorBank *bank, HcEdition edition, const HcSession *session,
                                 uint8_t actor, HcActorColorSprite *out) {
    uint8_t color;
    HcStatus status = hc_session_actor_color(session, actor, &color);
    return status == HC_OK ? hc_actor_color_sprite(bank, edition, color, out) : status;
}

HcStatus hc_actor_pose_angle_sprite(const HcActorColorBank *bank, HcEdition edition, uint8_t color, bool team,
                                    uint8_t pose, uint8_t angle, HcActorPoseSprite *out) {
    if (!bank || !out || (unsigned int)edition > HC_PC || !bank->pose_count || pose >= bank->pose_count ||
        !bank->angle_count || angle >= bank->angle_count)
        return HC_INVALID_ARGUMENT;
    unsigned int limit = team ? HC_ACTOR_TEAM_COLORS : HC_MENU_COLORS;
    if (color >= limit) return HC_INVALID_ARGUMENT;
    const uint16_t w = bank->pose_width[edition][pose];
    const uint16_t h = bank->pose_height[edition][pose];
    if (bank->is_shared_clut4) {
        const uint8_t *clut_base = team ? bank->v4_team_cluts[edition] : bank->v4_profile_cluts[edition];
        if (!clut_base) return team ? HC_MISSING_SOURCE : HC_INVALID_ARGUMENT;
        if (!bank->v4_tiles[edition]) return HC_INVALID_ARGUMENT;
        const size_t tile_bytes = ((size_t)w * (size_t)h) / 2u;
        const uint8_t *tile = bank->v4_tiles[edition] + bank->pose_offset[edition][pose] +
                              tile_bytes * (size_t)angle;
        *out = (HcActorPoseSprite){
            {clut_base + (size_t)color * HC_ACTOR_CLUT4_BYTES, HC_ACTOR_CLUT4_BYTES},
            {tile, tile_bytes},
            w, h, 1u
        };
        return HC_OK;
    }
    const uint8_t *base = team ? bank->team_pixels[edition] : bank->pixels[edition];
    if (!base) return team ? HC_MISSING_SOURCE : HC_INVALID_ARGUMENT;
    const uint8_t *frame = base + (size_t)bank->color_stride[edition] * color +
                           bank->pose_offset[edition][pose];
    if (bank->is_clut4) {
        *out = (HcActorPoseSprite){
            {frame, HC_ACTOR_CLUT4_BYTES},
            {frame + HC_ACTOR_CLUT4_BYTES, ((size_t)w * (size_t)h) / 2u},
            w, h, 1u
        };
    } else {
        *out = (HcActorPoseSprite){
            {NULL, 0u},
            {frame, (size_t)w * (size_t)h * 2u},
            w, h, 0u
        };
    }
    return HC_OK;
}

HcStatus hc_actor_pose_sprite(const HcActorColorBank *bank, HcEdition edition, uint8_t color, bool team,
                              uint8_t pose, HcActorPoseSprite *out) {
    return hc_actor_pose_angle_sprite(bank, edition, color, team, pose, 0u, out);
}

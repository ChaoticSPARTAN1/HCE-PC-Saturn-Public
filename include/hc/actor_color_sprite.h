#ifndef HC_ACTOR_COLOR_SPRITE_H
#define HC_ACTOR_COLOR_SPRITE_H

#include "hc/session.h"
#include <stdbool.h>

enum {
    HC_ACTOR_TEAM_COLORS = 2,
    HC_ACTOR_MAX_POSES = 8,
    HC_ACTOR_INFANTRY_POSES = 14,
    HC_ACTOR_V4_POSES = 20,
    HC_ACTOR_V4_ANGLES = 5,
    HC_ACTOR_V4_TILES = HC_ACTOR_V4_POSES * HC_ACTOR_V4_ANGLES,
    HC_ACTOR_CLUT4_BYTES = 32,
    HC_ACTOR_FLAG_CLUT4 = 1,
    HC_ACTOR_FLAG_SHARED_CLUT4 = 3
};

typedef enum {
    HC_ACTOR_POSE_IDLE = 0,
    HC_ACTOR_POSE_RUN_0 = 1,
    HC_ACTOR_POSE_RUN_1 = 2,
    HC_ACTOR_POSE_RUN_2 = 3,
    HC_ACTOR_POSE_RUN_3 = 4,
    HC_ACTOR_POSE_CROUCH = 5,
    HC_ACTOR_POSE_AIRBORNE = 6,
    HC_ACTOR_POSE_FIRE = 7,
    HC_ACTOR_POSE_MELEE = 8,
    HC_ACTOR_POSE_GRENADE = 9,
    HC_ACTOR_POSE_FLINCH = 10,
    HC_ACTOR_POSE_DEATH_0 = 11,
    HC_ACTOR_POSE_DEATH_1 = 12,
    HC_ACTOR_POSE_DEATH_2 = 13,
    HC_ACTOR_POSE_HOG_DRIVER = 14,
    HC_ACTOR_POSE_HOG_GUNNER,
    HC_ACTOR_POSE_HOG_PASSENGER,
    HC_ACTOR_POSE_GHOST_DRIVER,
    HC_ACTOR_POSE_SHADE_GUNNER,
    HC_ACTOR_POSE_TANK_PASSENGER
} HcActorPose;

typedef struct {
    const uint8_t *pixels[2];
    const uint8_t *team_pixels[2];
    const uint8_t *v4_tiles[2];
    const uint8_t *v4_profile_cluts[2];
    const uint8_t *v4_team_cluts[2];
    uint16_t width[2], height[2];
    uint16_t pose_width[2][HC_ACTOR_V4_POSES];
    uint16_t pose_height[2][HC_ACTOR_V4_POSES];
    uint32_t pose_offset[2][HC_ACTOR_V4_POSES];
    uint32_t color_stride[2];
    uint32_t v4_tiles_bytes[2];
    uint16_t version, ref_height;
    uint8_t pose_count, angle_count, is_clut4, is_shared_clut4;
} HcActorColorBank;

typedef struct { HcBytes pixels; uint16_t width, height; } HcActorColorSprite;

typedef struct {
    HcBytes clut;
    HcBytes pixels;
    uint16_t width, height;
    uint8_t is_clut4;
} HcActorPoseSprite;

HcStatus hc_actor_color_dimensions(const uint8_t [4], uint16_t *width, uint16_t *height);
HcStatus hc_actor_color_version(const uint8_t [8], uint16_t *version);
HcStatus hc_actor_color_v3_header(const uint8_t [12], uint16_t *pose_count, uint16_t *flags);
HcStatus hc_actor_color_v4_header(const uint8_t [16], uint16_t *pose_count, uint16_t *angle_count,
                                  uint16_t *flags, uint16_t *ref_height);
uint32_t hc_actor_pose_frame_bytes(uint16_t width, uint16_t height, uint8_t is_clut4);
HcStatus hc_actor_color_bank_open(const void *, size_t, HcActorColorBank *);
/* The menu keeps only the Xbox preview prefix resident. */
HcStatus hc_actor_color_preview_open(const void *, size_t, HcActorColorBank *);
HcStatus hc_actor_color_sprite(const HcActorColorBank *, HcEdition, uint8_t color, HcActorColorSprite *);
HcStatus hc_actor_profile_sprite(const HcActorColorBank *, HcEdition, const HcSession *, uint8_t actor,
                                 HcActorColorSprite *);
HcStatus hc_actor_pose_sprite(const HcActorColorBank *, HcEdition, uint8_t color, bool team, uint8_t pose,
                              HcActorPoseSprite *);
HcStatus hc_actor_pose_angle_sprite(const HcActorColorBank *, HcEdition, uint8_t color, bool team,
                                    uint8_t pose, uint8_t angle, HcActorPoseSprite *);
#endif

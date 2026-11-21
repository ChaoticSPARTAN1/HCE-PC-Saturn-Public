#include "hc/actor_color_sprite.h"
#include <string.h>

static unsigned int be16(const uint8_t *p) {
    return (unsigned int)p[0] << 8 | p[1];
}

HcStatus hc_actor_color_dimensions(const uint8_t p[4], uint16_t *width, uint16_t *height) {
    if (!p || !width || !height) return HC_INVALID_ARGUMENT;
    unsigned int w = be16(p), h = be16(p+2);
    if (!w || w > 320 || w % 8 || !h || h > 160) return HC_INTEGRITY;
    *width = (uint16_t)w;
    *height = (uint16_t)h;
    return HC_OK;
}

HcStatus hc_actor_color_version(const uint8_t p[8], uint16_t *out) {
    if (!p || !out) return HC_INVALID_ARGUMENT;
    unsigned version = be16(p+4);
    if (memcmp(p,"HCCS",4) || (version != 1 && version != 2) || be16(p+6) != HC_MENU_COLORS)
        return HC_INTEGRITY;
    *out = (uint16_t)version;
    return HC_OK;
}

static HcStatus open_bank(const void *data, size_t bytes, HcActorColorBank *out, unsigned int editions) {
    if (!data || !out) return HC_INVALID_ARGUMENT;
    const uint8_t *p = data;
    uint16_t version;
    if (bytes < 8 || hc_actor_color_version(p,&version) != HC_OK)
        return HC_INTEGRITY;
    HcActorColorBank bank = {0};
    size_t at = 8;
    for (unsigned int edition = 0; edition < editions; ++edition) {
        if (bytes-at < 4) return HC_INTEGRITY;
        HcStatus status = hc_actor_color_dimensions(p+at,&bank.width[edition],&bank.height[edition]);
        if (status != HC_OK) return status;
        at += 4;
        size_t extent = (size_t)bank.width[edition]*bank.height[edition]*2*HC_MENU_COLORS;
        if (extent > bytes-at) return HC_INTEGRITY;
        bank.pixels[edition] = p+at;
        at += extent;
    }
    if (version == 2 && editions == 2) {
        for (unsigned edition = 0; edition < editions; ++edition) {
            size_t team_extent = (size_t)bank.width[edition]*bank.height[edition]*2*HC_ACTOR_TEAM_COLORS;
            if (team_extent > bytes-at) return HC_INTEGRITY;
            at += team_extent;
        }
    }
    if (at != bytes) return HC_INTEGRITY;
    *out = bank;
    return HC_OK;
}

HcStatus hc_actor_color_bank_open(const void *data, size_t bytes, HcActorColorBank *out) {
    return open_bank(data,bytes,out,2);
}

HcStatus hc_actor_color_preview_open(const void *data, size_t bytes, HcActorColorBank *out) {
    return open_bank(data,bytes,out,1);
}

HcStatus hc_actor_color_sprite(const HcActorColorBank *bank, HcEdition edition, uint8_t color,
                               HcActorColorSprite *out) {
    if (!bank || !out || (unsigned int)edition > HC_PC || color >= HC_MENU_COLORS ||
        !bank->pixels[edition]) return HC_INVALID_ARGUMENT;
    size_t bytes = (size_t)bank->width[edition]*bank->height[edition]*2;
    *out = (HcActorColorSprite){{bank->pixels[edition]+bytes*color,bytes},bank->width[edition],bank->height[edition]};
    return HC_OK;
}

HcStatus hc_actor_profile_sprite(const HcActorColorBank *bank, HcEdition edition, const HcSession *session,
                                 uint8_t actor, HcActorColorSprite *out) {
    uint8_t color;
    HcStatus status = hc_session_actor_color(session,actor,&color);
    return status == HC_OK ? hc_actor_color_sprite(bank,edition,color,out) : status;
}

#ifndef HC_SATURN_WEAPON_ICONS_H
#define HC_SATURN_WEAPON_ICONS_H

#include "hc/effect_blend.h"
#include "hc/fp_sprite.h"

enum { HC_SATURN_WEAPON_ICON_BYTES = 96u << 10 };
typedef struct {
    const uint8_t *data;
    uint16_t count;
} HcSaturnWeaponIcons;

typedef struct {
    HcEffectFrame frame;
    int16_t offset_x, offset_y;
    uint16_t width_offset;
    uint32_t tint_argb;
} HcSaturnWeaponIcon;

/* Pixel pointers remain valid while the supplied bank storage is retained. */
HcStatus hc_saturn_weapon_icons_open(HcSaturnWeaponIcons *, HcBytes);
HcStatus hc_saturn_weapon_icon_find(const HcSaturnWeaponIcons *, HcEdition, HcFpLayout,
                                    HcWeaponId, HcSaturnWeaponIcon *);

#endif

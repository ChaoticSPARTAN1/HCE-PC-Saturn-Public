#include "weapon_icons.h"
#include <string.h>

enum { ICON_HEADER = 12, ICON_ROW = 24, ICON_COUNT = 2 * (8 + HC_WEAPONS) };

static uint16_t read16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t read32(const uint8_t *p) {
    return (uint32_t)read16(p) << 16 | read16(p + 2);
}

static uint32_t icon_key(unsigned edition, unsigned layout, unsigned weapon) {
    return (edition * 2u + layout) * HC_WEAPONS + weapon;
}

HcStatus hc_saturn_weapon_icons_open(HcSaturnWeaponIcons *icons, HcBytes bank) {
    if (!icons || !bank.data) return HC_INVALID_ARGUMENT;
    const uint8_t *data = bank.data;
    const size_t first = ICON_HEADER + ICON_COUNT * ICON_ROW;
    if (bank.bytes < first || bank.bytes > HC_SATURN_WEAPON_ICON_BYTES ||
        memcmp(data,"HCWI",4) || read16(data+4) != 1 || read16(data+6) != ICON_COUNT ||
        read32(data+8) != bank.bytes) return HC_INTEGRITY;
    const uint8_t *row = data + ICON_HEADER;
    for (unsigned edition = HC_XBOX; edition <= HC_PC; ++edition) {
        for (unsigned layout = HC_FP_FULL; layout <= HC_FP_SPLIT; ++layout) {
            for (unsigned weapon = 0; weapon < (edition == HC_XBOX ? HC_FUEL_ROD : HC_WEAPONS);
                 ++weapon, row += ICON_ROW) {
                unsigned width = read16(row+4), height = read16(row+6);
                uint32_t offset = read32(row+16), tint = read32(row+20);
                if (row[0] != edition || row[1] != layout || row[2] != weapon || row[3] ||
                    !width || width > 64 || !height || height > 32 || read16(row+12) > 32 ||
                    read16(row+14) || !(tint >> 24) || offset < first || offset > bank.bytes ||
                    4u * width * height > bank.bytes - offset) return HC_INTEGRITY;
            }
        }
    }
    *icons = (HcSaturnWeaponIcons){data,ICON_COUNT};
    return HC_OK;
}

HcStatus hc_saturn_weapon_icon_find(const HcSaturnWeaponIcons *icons, HcEdition edition,
                                    HcFpLayout layout, HcWeaponId weapon, HcSaturnWeaponIcon *out) {
    if (!icons || !icons->data || icons->count != ICON_COUNT || !out ||
        (unsigned)edition > HC_PC || (unsigned)layout > HC_FP_SPLIT || (unsigned)weapon >= HC_WEAPONS)
        return HC_INVALID_ARGUMENT;
    const HcEdition effective_edition = weapon >= HC_FUEL_ROD ? HC_PC : edition;
    const uint32_t key = icon_key(effective_edition,layout,weapon);
    unsigned low = 0, high = icons->count;
    while (low < high) {
        const unsigned mid = low + (high - low) / 2;
        const uint8_t *row = icons->data + ICON_HEADER + mid * ICON_ROW;
        if (icon_key(row[0],row[1],row[2]) < key) low = mid + 1;
        else high = mid;
    }
    if (low == icons->count) return HC_MISSING_SOURCE;
    const uint8_t *row = icons->data + ICON_HEADER + low * ICON_ROW;
    if (icon_key(row[0],row[1],row[2]) != key) return HC_MISSING_SOURCE;
    const uint16_t width = read16(row+4), height = read16(row+6);
    *out = (HcSaturnWeaponIcon){
        .frame = {icons->data+read32(row+16),4u*width*height,width,height,HC_EFFECT_ALPHA},
        .offset_x = (int16_t)read16(row+8), .offset_y = (int16_t)read16(row+10),
        .width_offset = read16(row+12), .tint_argb = read32(row+20)};
    return HC_OK;
}

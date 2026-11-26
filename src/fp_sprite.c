#include "hc/fp_sprite.h"
#include "hc/map_bank.h"
#include <string.h>

enum {
    HEADER = 16,
    ROW = 32,
    MAX_ROWS_LEGACY = 2 * 2 * (HC_WEAPONS * 4 + 6 + 3),
    MAX_ROWS_V4 = (HC_FP_BANDED_INDEX_MAX - HEADER) / ROW,
    BANDED_V1_COUNT = 24
};

static uint16_t u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t padded(uint32_t bytes) {
    return (bytes + HC_FP_SPRITE_SECTOR - 1u) & ~(uint32_t)(HC_FP_SPRITE_SECTOR - 1u);
}

static int valid_pose(unsigned p) {
    return p == HC_FP_IDLE || p == HC_FP_FIRE || p == HC_FP_RELOAD_EMPTY || p == HC_FP_RELOAD_FULL ||
        p == HC_FP_OVERHEATED || p == HC_FP_OVERCHARGED || p == HC_FP_MELEE ||
        p == HC_FP_SECONDARY_FIRE || p == HC_FP_OVERHEATING ||
        p == HC_FP_OVERHEATED_EXIT || p == HC_FP_OVERHEATED_RECOIL ||
        (p >= HC_FP_RELOAD_ENTER && p <= HC_FP_RELOAD_EXIT_FULL);
}

static int is_overheat_weapon(unsigned weapon) {
    return weapon == HC_PLASMA_PISTOL || weapon == HC_PLASMA_RIFLE ||
        weapon == HC_FUEL_ROD || weapon == HC_FLAMETHROWER;
}

static int pose_allowed(unsigned version, unsigned weapon, unsigned pose, int banded) {
    if (!valid_pose(pose)) return 0;
    if (version >= 4u) {
        if (pose == HC_FP_IDLE || pose == HC_FP_FIRE ||
            pose == HC_FP_RELOAD_EMPTY || pose == HC_FP_RELOAD_FULL || pose == HC_FP_MELEE)
            return 1;
        if (pose == HC_FP_OVERHEATED || pose == HC_FP_OVERHEATING)
            return is_overheat_weapon(weapon);
        if (pose == HC_FP_OVERHEATED_EXIT)
            return is_overheat_weapon(weapon);
        if (pose == HC_FP_OVERCHARGED || pose == HC_FP_SECONDARY_FIRE || pose == HC_FP_OVERHEATED_RECOIL)
            return weapon == HC_PLASMA_PISTOL;
        if (pose >= HC_FP_RELOAD_ENTER && pose <= HC_FP_RELOAD_EXIT_FULL)
            return weapon == HC_SHOTGUN;
        return 0;
    }
    if (banded) {
        return weapon == HC_PLASMA_PISTOL && pose > HC_FP_RELOAD_FULL && pose != HC_FP_MELEE;
    }
    if (pose == HC_FP_MELEE) return 0;
    if (pose >= HC_FP_RELOAD_ENTER && pose <= HC_FP_RELOAD_EXIT_FULL)
        return weapon == HC_SHOTGUN && version >= 3u;
    if (pose > HC_FP_RELOAD_FULL)
        return weapon == HC_PLASMA_PISTOL && version >= 2u;
    return 1;
}

static uint32_t key32(const uint8_t *row) { return u32(row); }

static uint8_t row_subframe(const uint8_t *row) { return row[28]; }

static int row_key_cmp(uint32_t ka, uint8_t sa, uint32_t kb, uint8_t sb) {
    if (ka < kb) return -1;
    if (ka > kb) return 1;
    if (sa < sb) return -1;
    if (sa > sb) return 1;
    return 0;
}

static void decode_scale(uint8_t code, uint8_t *sx, uint8_t *sy) {
    if (code == 1u) { *sx = 2u; *sy = 1u; }
    else if (code == 2u) { *sx = 2u; *sy = 2u; }
    else { *sx = 1u; *sy = 1u; }
}

static HcFpSprite sprite(const uint8_t *row, unsigned version) {
    uint8_t sx = 1u, sy = 1u;
    if (version >= 4u) decode_scale(row[29], &sx, &sy);
    HcFpSprite value = {u32(row + 4), u32(row + 8), u32(row + 12), u16(row + 16),
        u16(row + 18), u16(row + 20), u16(row + 22), u16(row + 24), u16(row + 26),
        version >= 4u ? row[28] : 0u, sx, sy};
    return value;
}

HcStatus hc_fp_sprite_index_size(const void *data, size_t bytes, size_t file_bytes, uint32_t *out) {
    const uint8_t *p = data;
    uint32_t count, size;
    uint16_t version;
    if (!p || !out) return HC_INVALID_ARGUMENT;
    if (bytes < HC_FP_SPRITE_SECTOR || file_bytes > UINT32_MAX ||
        file_bytes < 2 * HC_FP_SPRITE_SECTOR || file_bytes % HC_FP_SPRITE_SECTOR ||
        memcmp(p, "HCFP", 4) || u16(p + 6) != ROW || u32(p + 12) != file_bytes)
        return HC_INTEGRITY;
    version = u16(p + 4);
    if (version < 1u || version > 4u) return HC_UNSUPPORTED_VERSION;
    count = u32(p + 8);
    const uint32_t max_rows = version >= 4u ? MAX_ROWS_V4 : MAX_ROWS_LEGACY;
    const uint32_t max_index = version >= 4u ? HC_FP_BANDED_INDEX_MAX : HC_FP_SPRITE_INDEX_MAX;
    if (!count || count > max_rows) return HC_INTEGRITY;
    size = padded(HEADER + count * ROW);
    if (size > max_index || (version == 1u && size != HC_FP_SPRITE_SECTOR) ||
        size >= file_bytes) return HC_INTEGRITY;
    if (version < 4u && count > (file_bytes - size) / HC_FP_SPRITE_SECTOR) return HC_INTEGRITY;
    *out = size;
    return HC_OK;
}

HcStatus hc_fp_sprite_index_open(const void *data, size_t bytes, size_t file_bytes, HcFpSpriteIndex *out) {
    const uint8_t *p = data;
    uint32_t count, end, prev_k = 0;
    uint8_t prev_s = 0;
    uint16_t version;
    if (!out) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_fp_sprite_index_size(data, bytes, file_bytes, &end);
    if (status != HC_OK) return status;
    if (bytes != end) return HC_INTEGRITY;
    version = u16(p + 4);
    count = u32(p + 8);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *row = p + HEADER + i * ROW;
        HcFpSprite s = sprite(row, version);
        unsigned height = row[1] ? 112u : 224u;
        unsigned pose = row[3];
        uint8_t sf = version >= 4u ? row[28] : 0u;
        uint32_t length;
        if (row[0] > HC_PC || row[1] > HC_FP_SPLIT || row[2] >= HC_WEAPONS ||
            !pose_allowed(version, row[2], pose, 0) ||
            (version >= 4u ? (sf >= HC_FP_SUBFRAME_MAX || row[29] || row[30] || row[31]) : (u32(row + 28) != 0u)) ||
            (i && row_key_cmp(key32(row), sf, prev_k, prev_s) <= 0) ||
            !s.width || s.width % 8u || !s.height || s.x >= 320u || s.y >= height ||
            s.width > 320u - s.x || s.height > height - s.y ||
            s.bytes != (uint32_t)s.width * s.height * 2u || s.source_clip == UINT16_MAX ||
            s.offset != end) return HC_INTEGRITY;
        length = padded(s.bytes);
        if (length > file_bytes - end) return HC_INTEGRITY;
        end += length;
        prev_k = key32(row);
        prev_s = sf;
    }
    if (end != file_bytes) return HC_INTEGRITY;
    for (size_t i = HEADER + count * ROW; i < bytes; ++i)
        if (p[i]) return HC_INTEGRITY;
    *out = (HcFpSpriteIndex){p + HEADER, (uint32_t)file_bytes, count, version, 0u};
    return HC_OK;
}

HcStatus hc_fp_sprite_find_frame(const HcFpSpriteIndex *index, HcEdition edition,
    HcFpLayout layout, HcWeaponId weapon, HcFpPose pose, uint8_t sub_frame, HcFpSprite *out) {
    uint32_t lo = 0, hi, wanted;
    if (!index || !index->rows || !out || (unsigned)edition > HC_PC ||
        (unsigned)layout > HC_FP_SPLIT || (unsigned)weapon >= HC_WEAPONS ||
        !valid_pose((unsigned)pose) || sub_frame >= HC_FP_SUBFRAME_MAX)
        return HC_INVALID_ARGUMENT;
    hi = index->count;
    wanted = (uint32_t)edition << 24 | (uint32_t)layout << 16 | (uint32_t)weapon << 8 | (uint32_t)pose;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const uint8_t *row = index->rows + mid * ROW;
        uint8_t row_sf = index->version >= 4u ? row_subframe(row) : 0u;
        if (row_key_cmp(key32(row), row_sf, wanted, sub_frame) < 0) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == index->count) return HC_MISSING_SOURCE;
    const uint8_t *found = index->rows + lo * ROW;
    uint8_t found_sf = index->version >= 4u ? row_subframe(found) : 0u;
    if (row_key_cmp(key32(found), found_sf, wanted, sub_frame) != 0) return HC_MISSING_SOURCE;
    *out = sprite(found, index->version);
    return HC_OK;
}

HcStatus hc_fp_sprite_find_pose(const HcFpSpriteIndex *index, HcEdition edition,
    HcFpLayout layout, HcWeaponId weapon, HcFpPose pose, HcFpSprite *out) {
    return hc_fp_sprite_find_frame(index, edition, layout, weapon, pose, 0u, out);
}

HcStatus hc_fp_sprite_find(const HcFpSpriteIndex *index, HcEdition edition,
    HcFpLayout layout, HcWeaponId weapon, HcFpSprite *out) {
    return hc_fp_sprite_find_frame(index, edition, layout, weapon, HC_FP_IDLE, 0u, out);
}

HcStatus hc_fp_sprite_weapon_span(const HcFpSpriteIndex *index, HcEdition edition,
    HcFpLayout layout, HcWeaponId weapon, uint32_t *offset_out, uint32_t *bytes_out) {
    if (!index || !index->rows || !offset_out || !bytes_out ||
        (unsigned)edition > HC_PC || (unsigned)layout > HC_FP_SPLIT || (unsigned)weapon >= HC_WEAPONS)
        return HC_INVALID_ARGUMENT;
    uint32_t lo = 0, hi = index->count;
    const uint32_t prefix = (uint32_t)edition << 24 | (uint32_t)layout << 16 | (uint32_t)weapon << 8;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (key32(index->rows + mid * ROW) < prefix) lo = mid + 1u;
        else hi = mid;
    }
    uint32_t min_off = UINT32_MAX, max_end = 0;
    for (uint32_t i = lo; i < index->count; ++i) {
        const uint8_t *row = index->rows + i * ROW;
        if ((key32(row) & UINT32_C(0xFFFFFF00)) != prefix) break;
        const uint32_t off = u32(row + 4);
        const uint32_t len = padded(u32(row + 8));
        if (off < min_off) min_off = off;
        if (off + len > max_end) max_end = off + len;
    }
    if (min_off == UINT32_MAX || max_end <= min_off) return HC_MISSING_SOURCE;
    *offset_out = min_off;
    *bytes_out = max_end - min_off;
    return HC_OK;
}

HcStatus hc_fp_sprite_layout_span(const HcFpSpriteIndex *index, HcEdition edition,
    HcFpLayout layout, uint32_t *offset_out, uint32_t *bytes_out) {
    if (!index || !index->rows || !offset_out || !bytes_out ||
        (unsigned)edition > HC_PC || (unsigned)layout > HC_FP_SPLIT)
        return HC_INVALID_ARGUMENT;
    uint32_t lo = 0, hi = index->count;
    const uint32_t prefix = (uint32_t)edition << 24 | (uint32_t)layout << 16;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (key32(index->rows + mid * ROW) < prefix) lo = mid + 1u;
        else hi = mid;
    }
    uint32_t min_off = UINT32_MAX, max_end = 0;
    for (uint32_t i = lo; i < index->count; ++i) {
        const uint8_t *row = index->rows + i * ROW;
        if ((key32(row) & UINT32_C(0xFFFF0000)) != prefix) break;
        const uint32_t off = u32(row + 4);
        const uint32_t len = padded(u32(row + 8));
        if (off < min_off) min_off = off;
        if (off + len > max_end) max_end = off + len;
    }
    if (min_off == UINT32_MAX || max_end <= min_off) return HC_MISSING_SOURCE;
    *offset_out = min_off;
    *bytes_out = max_end - min_off;
    return HC_OK;
}

HcStatus hc_fp_sprite_band_plan(const HcFpSprite *sprite, HcBytes pixels, HcFpBandPlan *out) {
    HcFpBandPlan plan = {0};
    if (!sprite || !out || !pixels.data || !sprite->width || sprite->width > 320u ||
        sprite->width % 8u || !sprite->height || sprite->height > 224u ||
        pixels.bytes != (size_t)sprite->width * sprite->height * 2u)
        return HC_INVALID_ARGUMENT;
    const uint8_t *source = pixels.data;
    for (unsigned y = 0; y < sprite->height; y += HC_FP_BAND_ROWS) {
        unsigned bottom = y + HC_FP_BAND_ROWS;
        unsigned left = sprite->width, right = 0;
        if (bottom > sprite->height) bottom = sprite->height;
        unsigned top = bottom, end = y;
        for (unsigned row = y; row < bottom; ++row) {
            const uint8_t *line = source + row * sprite->width * 2u;
            unsigned first = 0, last = sprite->width;
            while (first < last && !(line[first*2u] & 0x80u)) ++first;
            if (first == last) continue;
            while (!(line[(last-1u)*2u] & 0x80u)) --last;
            if (first < left) left = first;
            if (last > right) right = last;
            if (row < top) top = row;
            end = row + 1u;
        }
        if (left == sprite->width) continue;
        unsigned width = (right - left + 7u) & ~7u;
        if (left + width > sprite->width) left = sprite->width - width;
        plan.bands[plan.count++] = (HcFpBand){(uint16_t)left, (uint16_t)top, (uint16_t)width, (uint16_t)(end - top)};
        plan.bytes += 2u * width * (end - top);
    }
    if (!plan.count) return HC_INTEGRITY;
    *out = plan;
    return HC_OK;
}

HcStatus hc_fp_sprite_pixels_open(const HcFpSprite *entry, const void *data,
    size_t bytes, HcBytes *out) {
    const uint8_t *p = data;
    if (!entry || !p || !out) return HC_INVALID_ARGUMENT;
    if (!entry->bytes || entry->bytes > 320u * 224u * 2u || entry->bytes % 2u ||
        bytes != padded(entry->bytes) ||
        hc_map_crc32(p, entry->bytes) != entry->crc32) return HC_INTEGRITY;
    for (size_t i = 0; i < entry->bytes; i += 2u)
        if (!(p[i] & 128u) && (p[i] || p[i + 1u])) return HC_INTEGRITY;
    for (size_t i = entry->bytes; i < bytes; ++i)
        if (p[i]) return HC_INTEGRITY;
    *out = (HcBytes){p, entry->bytes};
    return HC_OK;
}

HcStatus hc_fp_banded_index_size(const void *data, size_t bytes, size_t file_bytes, uint32_t *out) {
    const uint8_t *p = data;
    uint16_t version;
    uint32_t count, size;
    if (!p || !out) return HC_INVALID_ARGUMENT;
    if (bytes < HC_FP_SPRITE_SECTOR || file_bytes > UINT32_MAX ||
        file_bytes < 2u * HC_FP_SPRITE_SECTOR || file_bytes % HC_FP_SPRITE_SECTOR ||
        memcmp(p, "HCFB", 4) || u16(p + 6) != ROW || u32(p + 12) != file_bytes)
        return HC_INTEGRITY;
    version = u16(p + 4);
    if (version != 1u && version != 4u) return HC_UNSUPPORTED_VERSION;
    count = u32(p + 8);
    if (version == 1u) {
        if (count != BANDED_V1_COUNT || file_bytes < (BANDED_V1_COUNT + 1u) * HC_FP_SPRITE_SECTOR)
            return HC_INTEGRITY;
        *out = HC_FP_SPRITE_SECTOR;
        return HC_OK;
    }
    if (!count || count > MAX_ROWS_V4) return HC_INTEGRITY;
    size = padded(HEADER + count * ROW);
    if (size > HC_FP_BANDED_INDEX_MAX || size >= file_bytes) return HC_INTEGRITY;
    *out = size;
    return HC_OK;
}

HcStatus hc_fp_banded_index_open(const void *data, size_t bytes, size_t file_bytes, HcFpSpriteIndex *out) {
    const uint8_t *p = data;
    uint32_t index_bytes, count, end, prev_k = 0;
    uint32_t group_prefix = UINT32_MAX, group_first_row = 0;
    uint8_t prev_s = 0;
    uint16_t version;
    if (!p || !out) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_fp_banded_index_size(data, bytes, file_bytes, &index_bytes);
    if (status != HC_OK) return status;
    if (bytes != index_bytes) return HC_INTEGRITY;
    version = u16(p + 4);
    count = u32(p + 8);
    end = index_bytes;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *row = p + HEADER + i * ROW;
        HcFpSprite s = sprite(row, version);
        unsigned height = row[1] ? 112u : 224u;
        uint8_t sf = version >= 4u ? row[28] : 0u;
        uint32_t row_group = key32(row) & UINT32_C(0xFFFFFF00);
        uint32_t length;
        if (row[0] > HC_PC || row[1] > HC_FP_SPLIT || row[2] >= HC_WEAPONS ||
            !pose_allowed(version, row[2], row[3], 1) ||
            (version >= 4u ? (sf >= HC_FP_SUBFRAME_MAX || row[29] > 2u || row[30] || row[31]) : (u32(row + 28) != 0u)) ||
            (i && row_key_cmp(key32(row), sf, prev_k, prev_s) <= 0) ||
            !s.width || s.width % 8u || !s.height || s.x >= 320u || s.y >= height ||
            (uint32_t)s.width * s.scale_x > 320u - s.x ||
            (uint32_t)s.height * s.scale_y > height - s.y || s.source_clip == UINT16_MAX ||
            s.bytes < 32u || s.bytes > 2u * s.width * s.height + 8u + 8u * HC_FP_MAX_BANDS ||
            (s.offset % HC_FP_SPRITE_SECTOR))
            return HC_INTEGRITY;
        length = padded(s.bytes);
        if (version == 1u) {
            if (s.offset != end || length > file_bytes - end) return HC_INTEGRITY;
            end += length;
        } else {
            if (row_group != group_prefix) {
                group_prefix = row_group;
                group_first_row = i;
            }
            if (s.offset == end) {
                if (length > file_bytes - end) return HC_INTEGRITY;
                end += length;
            } else {
                /* Within-weapon-group payload deduplication: must match an earlier row in this group. */
                int matched = 0;
                for (uint32_t j = group_first_row; j < i; ++j) {
                    const uint8_t *prev_row = p + HEADER + j * ROW;
                    if (u32(prev_row + 4) == s.offset &&
                        u32(prev_row + 8) == s.bytes &&
                        u32(prev_row + 12) == s.crc32) {
                        matched = 1;
                        break;
                    }
                }
                if (!matched) return HC_INTEGRITY;
            }
        }
        prev_k = key32(row);
        prev_s = sf;
    }
    if (end != file_bytes) return HC_INTEGRITY;
    for (size_t i = HEADER + count * ROW; i < bytes; ++i)
        if (p[i]) return HC_INTEGRITY;
    *out = (HcFpSpriteIndex){p + HEADER, (uint32_t)file_bytes, count, version, 1u};
    return HC_OK;
}

HcStatus hc_fp_banded_pixels_open(const HcFpSprite *sprite, const void *data, size_t bytes,
                                 HcFpBandPlan *out, HcBytes *pixels) {
    const uint8_t *p = data;
    HcFpBandPlan plan = {0};
    unsigned previous_bottom = 0;
    if (!sprite || !p || !out || !pixels) return HC_INVALID_ARGUMENT;
    if (sprite->bytes < 32u || sprite->bytes > 320u * 224u * 2u + 8u + 8u * HC_FP_MAX_BANDS ||
        bytes != padded(sprite->bytes) || hc_map_crc32(p, sprite->bytes) != sprite->crc32)
        return HC_INTEGRITY;
    uint32_t count = u32(p);
    if (!count || count > HC_FP_MAX_BANDS || u32(p + 4) || 8u + 8u * count > sprite->bytes) return HC_INTEGRITY;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *row = p + 8u + 8u * i;
        HcFpBand b = {u16(row), u16(row + 2), u16(row + 4), u16(row + 6)};
        if (!b.width || b.width % 8u || !b.height || b.height > HC_FP_BAND_ROWS ||
            b.x + b.width > sprite->width || b.y + b.height > sprite->height ||
            b.y < previous_bottom) return HC_INTEGRITY;
        previous_bottom = b.y + b.height;
        plan.bands[i] = b;
        plan.bytes += 2u * b.width * b.height;
    }
    uint32_t offset = 8u + 8u * count;
    if (plan.bytes != sprite->bytes - offset) return HC_INTEGRITY;
    for (size_t i = sprite->bytes; i < bytes; ++i)
        if (p[i]) return HC_INTEGRITY;
    plan.count = (uint8_t)count;
    *pixels = (HcBytes){p + offset, plan.bytes};
    *out = plan;
    return HC_OK;
}

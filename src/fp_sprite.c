#include "hc/fp_sprite.h"
#include "hc/map_bank.h"
#include <string.h>

enum { HEADER = 16, ROW = 32, MAX_ROWS = 2 * 2 * (HC_WEAPONS * 4 + 6 + 3) };

static uint16_t u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t padded(uint32_t bytes) {
    return (bytes + HC_FP_SPRITE_SECTOR - 1) & ~(uint32_t)(HC_FP_SPRITE_SECTOR - 1);
}

static int valid_pose(unsigned p) {
    return p == HC_FP_IDLE || p == HC_FP_FIRE || p == HC_FP_RELOAD_EMPTY || p == HC_FP_RELOAD_FULL ||
        p == HC_FP_OVERHEATED || p == HC_FP_OVERCHARGED || p == HC_FP_SECONDARY_FIRE ||
        p == HC_FP_OVERHEATING || p == HC_FP_OVERHEATED_EXIT || p == HC_FP_OVERHEATED_RECOIL ||
        (p >= HC_FP_RELOAD_ENTER && p <= HC_FP_RELOAD_EXIT_FULL);
}

static uint32_t key(const uint8_t *row) { return u32(row); }

static HcFpSprite sprite(const uint8_t *row) {
    HcFpSprite value = {u32(row + 4), u32(row + 8), u32(row + 12), u16(row + 16),
        u16(row + 18), u16(row + 20), u16(row + 22), u16(row + 24), u16(row + 26)};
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
    if (version < 1 || version > 3) return HC_UNSUPPORTED_VERSION;
    count = u32(p + 8);
    if (!count || count > MAX_ROWS) return HC_INTEGRITY;
    size = padded(HEADER + count * ROW);
    if (size > HC_FP_SPRITE_INDEX_MAX || (version == 1 && size != HC_FP_SPRITE_SECTOR) ||
        size >= file_bytes || count > (file_bytes - size) / HC_FP_SPRITE_SECTOR) return HC_INTEGRITY;
    *out = size;
    return HC_OK;
}

HcStatus hc_fp_sprite_index_open(const void *data, size_t bytes, size_t file_bytes, HcFpSpriteIndex *out) {
    const uint8_t *p = data;
    uint32_t count, end, previous = 0;
    if (!out) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_fp_sprite_index_size(data, bytes, file_bytes, &end);
    if (status != HC_OK) return status;
    if (bytes != end) return HC_INTEGRITY;
    count = u32(p + 8);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *row = p + HEADER + i * ROW;
        HcFpSprite s = sprite(row);
        unsigned height = row[1] ? 112 : 224;
        unsigned pose = row[3], version = u16(p + 4);
        uint32_t length;
        if (row[0] > HC_PC || row[1] > HC_FP_SPLIT || row[2] >= HC_WEAPONS ||
            !valid_pose(pose) ||
            ((pose >= HC_FP_RELOAD_ENTER && pose <= HC_FP_RELOAD_EXIT_FULL) ?
                (row[2] != HC_SHOTGUN || version < 3) :
                (pose > HC_FP_RELOAD_FULL && (row[2] != HC_PLASMA_PISTOL || version < 2))) ||
            (i && key(row) <= previous) ||
            !s.width || s.width % 8 || !s.height || s.x >= 320 || s.y >= height ||
            s.width > 320 - s.x || s.height > height - s.y ||
            s.bytes != (uint32_t)s.width * s.height * 2 || s.source_clip == UINT16_MAX ||
            u32(row + 28) || s.offset != end) return HC_INTEGRITY;
        length = padded(s.bytes);
        if (length > file_bytes - end) return HC_INTEGRITY;
        end += length;
        previous = key(row);
    }
    if (end != file_bytes) return HC_INTEGRITY;
    for (size_t i = HEADER + count * ROW; i < bytes; ++i)
        if (p[i]) return HC_INTEGRITY;
    *out = (HcFpSpriteIndex){p + HEADER, (uint32_t)file_bytes, count};
    return HC_OK;
}

HcStatus hc_fp_sprite_find_pose(const HcFpSpriteIndex *index, HcEdition edition,
    HcFpLayout layout, HcWeaponId weapon, HcFpPose pose, HcFpSprite *out) {
    uint32_t lo = 0, hi, wanted;
    if (!index || !index->rows || !out || (unsigned)edition > HC_PC ||
        (unsigned)layout > HC_FP_SPLIT || (unsigned)weapon >= HC_WEAPONS ||
        !valid_pose((unsigned)pose)) return HC_INVALID_ARGUMENT;
    hi = index->count;
    wanted = (uint32_t)edition << 24 | (uint32_t)layout << 16 | (uint32_t)weapon << 8 | (uint32_t)pose;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (key(index->rows + mid * ROW) < wanted) lo = mid + 1;
        else hi = mid;
    }
    if (lo == index->count || key(index->rows + lo * ROW) != wanted) return HC_MISSING_SOURCE;
    *out = sprite(index->rows + lo * ROW);
    return HC_OK;
}

HcStatus hc_fp_sprite_find(const HcFpSpriteIndex *index, HcEdition edition,
    HcFpLayout layout, HcWeaponId weapon, HcFpSprite *out) {
    return hc_fp_sprite_find_pose(index, edition, layout, weapon, HC_FP_IDLE, out);
}

HcStatus hc_fp_sprite_band_plan(const HcFpSprite *sprite, HcBytes pixels, HcFpBandPlan *out) {
    HcFpBandPlan plan = {0};
    if (!sprite || !out || !pixels.data || !sprite->width || sprite->width > 320 ||
        sprite->width % 8 || !sprite->height || sprite->height > 224 ||
        pixels.bytes != (size_t)sprite->width * sprite->height * 2)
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
            while (first < last && !(line[first*2u] & 0x80)) ++first;
            if (first == last) continue;
            while (!(line[(last-1)*2u] & 0x80)) --last;
            if (first < left) left = first;
            if (last > right) right = last;
            if (row < top) top = row;
            end = row + 1;
        }
        if (left == sprite->width) continue;
        unsigned width = (right - left + 7u) & ~7u;
        if (left + width > sprite->width) left = sprite->width - width;
        plan.bands[plan.count++] = (HcFpBand){left,top,width,end-top};
        plan.bytes += 2u * width * (end-top);
    }
    if (!plan.count) return HC_INTEGRITY;
    *out = plan;
    return HC_OK;
}

HcStatus hc_fp_sprite_pixels_open(const HcFpSprite *entry, const void *data,
    size_t bytes, HcBytes *out) {
    const uint8_t *p = data;
    if (!entry || !p || !out) return HC_INVALID_ARGUMENT;
    if (!entry->bytes || entry->bytes > 320 * 224 * 2 || entry->bytes % 2 ||
        bytes != padded(entry->bytes) ||
        hc_map_crc32(p, entry->bytes) != entry->crc32) return HC_INTEGRITY;
    for (size_t i = 0; i < entry->bytes; i += 2)
        if (!(p[i] & 128) && (p[i] || p[i + 1])) return HC_INTEGRITY;
    for (size_t i = entry->bytes; i < bytes; ++i)
        if (p[i]) return HC_INTEGRITY;
    *out = (HcBytes){p, entry->bytes};
    return HC_OK;
}

HcStatus hc_fp_banded_index_open(const void *data, size_t bytes, size_t file_bytes, HcFpSpriteIndex *out) {
    const uint8_t *p = data;
    enum { COUNT = 24 };
    uint32_t end = HC_FP_SPRITE_SECTOR, previous = 0;
    if (!p || !out) return HC_INVALID_ARGUMENT;
    if (bytes != HC_FP_SPRITE_SECTOR || file_bytes > UINT32_MAX ||
        file_bytes < (COUNT + 1) * HC_FP_SPRITE_SECTOR || file_bytes % HC_FP_SPRITE_SECTOR ||
        memcmp(p,"HCFB",4) || u16(p+4) != 1 || u16(p+6) != ROW ||
        u32(p+8) != COUNT || u32(p+12) != file_bytes) return HC_INTEGRITY;
    for (unsigned i = 0; i < COUNT; ++i) {
        const uint8_t *row = p + HEADER + i * ROW;
        HcFpSprite s = sprite(row);
        unsigned height = row[1] ? 112 : 224;
        if (row[0] > HC_PC || row[1] > HC_FP_SPLIT || row[2] != HC_PLASMA_PISTOL ||
            row[3] <= HC_FP_RELOAD_FULL || !valid_pose(row[3]) || (i && key(row) <= previous) ||
            !s.width || s.width % 8 || !s.height || s.x >= 320 || s.y >= height ||
            s.width > 320 - s.x || s.height > height - s.y || s.source_clip == UINT16_MAX ||
            s.bytes < 32 || s.bytes > 2u*s.width*s.height + 8u + 8u*HC_FP_MAX_BANDS ||
            u32(row+28) || s.offset != end || padded(s.bytes) > file_bytes - end) return HC_INTEGRITY;
        end += padded(s.bytes);
        previous = key(row);
    }
    if (end != file_bytes) return HC_INTEGRITY;
    for (size_t i = HEADER + COUNT * ROW; i < bytes; ++i)
        if (p[i]) return HC_INTEGRITY;
    *out = (HcFpSpriteIndex){p+HEADER,(uint32_t)file_bytes,COUNT};
    return HC_OK;
}

HcStatus hc_fp_banded_pixels_open(const HcFpSprite *sprite, const void *data, size_t bytes,
                                 HcFpBandPlan *out, HcBytes *pixels) {
    const uint8_t *p = data;
    HcFpBandPlan plan = {0};
    unsigned previous_bottom = 0;
    if (!sprite || !p || !out || !pixels) return HC_INVALID_ARGUMENT;
    if (sprite->bytes < 32 || sprite->bytes > 320u*224u*2u + 8u + 8u*HC_FP_MAX_BANDS ||
        bytes != padded(sprite->bytes) || hc_map_crc32(p,sprite->bytes) != sprite->crc32)
        return HC_INTEGRITY;
    uint32_t count = u32(p);
    if (!count || count > HC_FP_MAX_BANDS || u32(p+4) || 8u+8u*count > sprite->bytes) return HC_INTEGRITY;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *row = p + 8u + 8u*i;
        HcFpBand b = {u16(row),u16(row+2),u16(row+4),u16(row+6)};
        if (!b.width || b.width % 8 || !b.height || b.height > HC_FP_BAND_ROWS ||
            b.x + b.width > sprite->width || b.y + b.height > sprite->height ||
            b.y < previous_bottom) return HC_INTEGRITY;
        previous_bottom = b.y + b.height;
        plan.bands[i] = b;
        plan.bytes += 2u * b.width * b.height;
    }
    uint32_t offset = 8u + 8u*count;
    if (plan.bytes != sprite->bytes - offset) return HC_INTEGRITY;
    for (size_t i = sprite->bytes; i < bytes; ++i)
        if (p[i]) return HC_INTEGRITY;
    plan.count = (uint8_t)count;
    *pixels = (HcBytes){p+offset,plan.bytes};
    *out = plan;
    return HC_OK;
}

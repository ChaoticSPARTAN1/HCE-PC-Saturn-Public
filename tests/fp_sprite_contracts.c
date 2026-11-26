#include "hc/fp_sprite.h"
#include "hc/map_bank.h"
#include <assert.h>
#include <string.h>

enum { HEADER = 16, ROW = 32, ROWS = 64 };

static void put16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static void put32(uint8_t *p, uint32_t value) {
    put16(p, (uint16_t)(value >> 16));
    put16(p + 2, (uint16_t)value);
}

static size_t make_index(uint8_t *index, uint16_t version, unsigned rows, uint32_t index_bytes) {
    const HcFpPose poses[] = {HC_FP_IDLE, HC_FP_FIRE, HC_FP_RELOAD_EMPTY, HC_FP_RELOAD_FULL};
    uint32_t total = index_bytes + rows * HC_FP_SPRITE_SECTOR;
    memset(index, 0, index_bytes);
    memcpy(index, "HCFP", 4);
    put16(index + 4, version);
    put16(index + 6, ROW);
    put32(index + 8, rows);
    put32(index + 12, total);
    for (unsigned i = 0; i < rows; ++i) {
        uint8_t *row = index + HEADER + i * ROW;
        row[1] = (uint8_t)(i / (4 * HC_WEAPONS));
        row[2] = (uint8_t)((i / 4) % HC_WEAPONS);
        row[3] = (uint8_t)poses[i % 4];
        put32(row + 4, index_bytes + i * HC_FP_SPRITE_SECTOR);
        put32(row + 8, 16);
        put16(row + 20, 8);
        put16(row + 22, 1);
    }
    return total;
}

static void band_plan_contract(void) {
    uint8_t pixels[16 * 50 * 2] = {0};
    const HcFpSprite sprite = {.width=16,.height=50};
    HcFpBandPlan plan = {0};
    assert(hc_fp_sprite_band_plan(&sprite,(HcBytes){pixels,sizeof(pixels)},&plan) == HC_INTEGRITY);
    assert(!plan.count);
    pixels[2*(16*3+15)] = 0x80;
    pixels[2*(16*4+12)] = 0x80;
    pixels[2*(16*49+2)] = 0x80;
    assert(hc_fp_sprite_band_plan(&sprite,(HcBytes){pixels,sizeof(pixels)},&plan) == HC_OK);
    assert(plan.count == 2 && plan.bytes == 48);
    assert(plan.bands[0].x == 8 && plan.bands[0].y == 3 &&
           plan.bands[0].width == 8 && plan.bands[0].height == 2);
    assert(plan.bands[1].x == 2 && plan.bands[1].y == 49 &&
           plan.bands[1].width == 8 && plan.bands[1].height == 1);
}

static void banded_payload_contract(void) {
    uint8_t raw[HC_FP_SPRITE_SECTOR] = {0};
    HcFpSprite sprite = {.bytes=32,.width=16,.height=24};
    HcFpBandPlan plan = {0};
    HcBytes pixels = {0};
    put32(raw,1);
    put16(raw+8,8);
    put16(raw+10,3);
    put16(raw+12,8);
    put16(raw+14,1);
    raw[16] = 0x80;
    sprite.crc32 = hc_map_crc32(raw,sprite.bytes);
    assert(hc_fp_banded_pixels_open(&sprite,raw,sizeof(raw),&plan,&pixels) == HC_OK);
    assert(plan.count == 1 && plan.bytes == 16 && pixels.data == raw+16 && pixels.bytes == 16);
    assert(plan.bands[0].x == 8 && plan.bands[0].y == 3);
    raw[16] ^= 1;
    assert(hc_fp_banded_pixels_open(&sprite,raw,sizeof(raw),&plan,&pixels) == HC_INTEGRITY);
    put16(raw+8,9);
    sprite.crc32 = hc_map_crc32(raw,sprite.bytes);
    assert(hc_fp_banded_pixels_open(&sprite,raw,sizeof(raw),&plan,&pixels) == HC_INTEGRITY);
}

int main(void) {
    uint8_t index[HC_FP_SPRITE_INDEX_MAX];
    HcFpSpriteIndex opened = {0};
    HcFpSprite sprite;
    uint32_t index_bytes = 0;
    const uint32_t two_sectors = 2 * HC_FP_SPRITE_SECTOR;
    band_plan_contract();
    banded_payload_contract();
    size_t total = make_index(index, 2, ROWS, two_sectors);

    assert(hc_fp_sprite_index_size(index, HC_FP_SPRITE_SECTOR, total, &index_bytes) == HC_OK);
    assert(index_bytes == two_sectors);
    assert(hc_fp_sprite_index_open(index, HC_FP_SPRITE_SECTOR, total, &opened) == HC_INTEGRITY);
    assert(!opened.rows);
    assert(hc_fp_sprite_index_open(index, two_sectors, total, &opened) == HC_OK);
    assert(hc_fp_sprite_find_pose(&opened, HC_XBOX, HC_FP_SPLIT, HC_PLASMA_RIFLE, HC_FP_RELOAD_FULL, &sprite) == HC_OK);
    assert(sprite.offset == total - HC_FP_SPRITE_SECTOR);
    assert(hc_fp_sprite_find_pose(&opened, HC_XBOX, HC_FP_SPLIT, HC_SHOTGUN, HC_FP_IDLE, &sprite) == HC_MISSING_SOURCE);

    index[two_sectors - 1] = 1;
    assert(hc_fp_sprite_index_open(index, two_sectors, total, &opened) == HC_INTEGRITY);
    assert(opened.count == ROWS);
    index[two_sectors - 1] = 0;
    put32(index + HEADER + (ROWS - 1) * ROW + 4, (uint32_t)total);
    assert(hc_fp_sprite_index_open(index, two_sectors, total, &opened) == HC_INTEGRITY);
    put16(index + 4, 1);
    assert(hc_fp_sprite_index_size(index, HC_FP_SPRITE_SECTOR, total, &index_bytes) == HC_INTEGRITY);
    assert(index_bytes == two_sectors);

    total = make_index(index, 1, 1, HC_FP_SPRITE_SECTOR);
    assert(hc_fp_sprite_index_open(index, HC_FP_SPRITE_SECTOR, total, &opened) == HC_OK);
    assert(hc_fp_sprite_find(&opened, HC_XBOX, HC_FP_FULL, HC_PISTOL, &sprite) == HC_OK);
    assert(sprite.offset == HC_FP_SPRITE_SECTOR);
    index[HEADER + 2] = HC_PLASMA_PISTOL;
    index[HEADER + 3] = HC_FP_OVERCHARGED;
    assert(hc_fp_sprite_index_open(index, HC_FP_SPRITE_SECTOR, total, &opened) == HC_INTEGRITY);
    put16(index + 4, 2);
    assert(hc_fp_sprite_index_open(index, HC_FP_SPRITE_SECTOR, total, &opened) == HC_OK);
    assert(hc_fp_sprite_find_pose(&opened, HC_XBOX, HC_FP_FULL, HC_PLASMA_PISTOL,
                                  HC_FP_OVERCHARGED, &sprite) == HC_OK);
    index[HEADER + 2] = HC_PISTOL;
    assert(hc_fp_sprite_index_open(index, HC_FP_SPRITE_SECTOR, total, &opened) == HC_INTEGRITY);

    /* HCFB v4 unified banded bank contract: all 10 weapons, MELEE, PR/FuelRod overheat,
       Needler sub_frame=0..4, scale_code 0..2, within-weapon dedup, weapon/layout spans. */
    {
        uint8_t v4[2 * HC_FP_SPRITE_SECTOR];
        const unsigned v4_rows = 8u;
        const uint32_t v4_idx = HC_FP_SPRITE_SECTOR;
        /* 7 unique payloads (rows 4 & 5 share payload within AR weapon group). */
        const uint32_t v4_total = v4_idx + 7u * HC_FP_SPRITE_SECTOR;
        memset(v4, 0, sizeof(v4));
        memcpy(v4, "HCFB", 4);
        put16(v4 + 4, 4);
        put16(v4 + 6, ROW);
        put32(v4 + 8, v4_rows);
        put32(v4 + 12, v4_total);

        const struct {
            uint8_t ed, lay, wep, pose, sf, sc;
            uint16_t x, y, w, h;
            uint32_t sector_idx;
        } spec[8] = {
            /* 0: AR IDLE sf=0, 1x1 */
            {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_IDLE, 0, 0, 16, 20, 16, 16, 0},
            /* 1: AR RELOAD_EMPTY sf=0, 2x1 */
            {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_RELOAD_EMPTY, 0, 1, 16, 20, 16, 16, 1},
            /* 2: AR RELOAD_FULL sf=0, deduped to sector 1 within same weapon group */
            {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_RELOAD_FULL, 0, 1, 16, 20, 16, 16, 1},
            /* 3: AR MELEE sf=1, 2x2 */
            {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_MELEE, 1, 2, 0, 0, 16, 16, 2},
            /* 4: Needler IDLE sf=0 (20 needles) */
            {HC_XBOX, HC_FP_FULL, HC_NEEDLER, HC_FP_IDLE, 0, 0, 32, 32, 16, 16, 3},
            /* 5: Needler IDLE sf=4 (0 needles) */
            {HC_XBOX, HC_FP_FULL, HC_NEEDLER, HC_FP_IDLE, 4, 0, 32, 32, 16, 16, 4},
            /* 6: Plasma Rifle OVERHEATED sf=0 */
            {HC_XBOX, HC_FP_FULL, HC_PLASMA_RIFLE, HC_FP_OVERHEATED, 0, 0, 24, 24, 16, 16, 5},
            /* 7: Fuel Rod (PC) OVERHEATING sf=1 */
            {HC_PC, HC_FP_FULL, HC_FUEL_ROD, HC_FP_OVERHEATING, 1, 0, 24, 24, 16, 16, 6},
        };
        for (unsigned i = 0; i < v4_rows; ++i) {
            uint8_t *r = v4 + HEADER + i * ROW;
            r[0] = spec[i].ed;
            r[1] = spec[i].lay;
            r[2] = spec[i].wep;
            r[3] = spec[i].pose;
            put32(r + 4, v4_idx + spec[i].sector_idx * HC_FP_SPRITE_SECTOR);
            put32(r + 8, 32);
            put32(r + 12, 0x12345678u + spec[i].sector_idx);
            put16(r + 16, spec[i].x);
            put16(r + 18, spec[i].y);
            put16(r + 20, spec[i].w);
            put16(r + 22, spec[i].h);
            put16(r + 24, 0);
            put16(r + 26, i);
            r[28] = spec[i].sf;
            r[29] = spec[i].sc;
        }
        uint32_t bsize = 0;
        assert(hc_fp_banded_index_size(v4, HC_FP_SPRITE_SECTOR, v4_total, &bsize) == HC_OK);
        assert(bsize == HC_FP_SPRITE_SECTOR);
        assert(hc_fp_banded_index_open(v4, HC_FP_SPRITE_SECTOR, v4_total, &opened) == HC_OK);
        assert(opened.version == 4 && opened.banded == 1 && opened.count == v4_rows);

        assert(hc_fp_sprite_find_frame(&opened, HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE,
                                       HC_FP_MELEE, 1, &sprite) == HC_OK);
        assert(sprite.sub_frame == 1 && sprite.scale_x == 2 && sprite.scale_y == 2);

        assert(hc_fp_sprite_find_frame(&opened, HC_XBOX, HC_FP_FULL, HC_NEEDLER,
                                       HC_FP_IDLE, 4, &sprite) == HC_OK);
        assert(sprite.sub_frame == 4 && sprite.scale_x == 1 && sprite.scale_y == 1);

        assert(hc_fp_sprite_find_frame(&opened, HC_XBOX, HC_FP_FULL, HC_PLASMA_RIFLE,
                                       HC_FP_OVERHEATED, 0, &sprite) == HC_OK);
        assert(hc_fp_sprite_find_frame(&opened, HC_PC, HC_FP_FULL, HC_FUEL_ROD,
                                       HC_FP_OVERHEATING, 1, &sprite) == HC_OK);

        uint32_t span_off = 0, span_bytes = 0;
        assert(hc_fp_sprite_weapon_span(&opened, HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE,
                                        &span_off, &span_bytes) == HC_OK);
        assert(span_off == v4_idx && span_bytes == 3u * HC_FP_SPRITE_SECTOR);
        assert(hc_fp_sprite_layout_span(&opened, HC_XBOX, HC_FP_FULL, &span_off, &span_bytes) == HC_OK);
        assert(span_off == v4_idx && span_bytes == 6u * HC_FP_SPRITE_SECTOR);

        /* Reject Pistol OVERHEATED even in v4. */
        v4[HEADER + 6 * ROW + 2] = HC_PISTOL;
        assert(hc_fp_banded_index_open(v4, HC_FP_SPRITE_SECTOR, v4_total, &opened) == HC_INTEGRITY);
        v4[HEADER + 6 * ROW + 2] = HC_PLASMA_RIFLE;

        /* Reject invalid scale code (>= 3). */
        v4[HEADER + 3 * ROW + 29] = 3;
        assert(hc_fp_banded_index_open(v4, HC_FP_SPRITE_SECTOR, v4_total, &opened) == HC_INTEGRITY);
        v4[HEADER + 3 * ROW + 29] = 2;

        /* Reject scaled width overflow beyond 320. */
        put16(v4 + HEADER + 1 * ROW + 16, 304); /* 304 + 16*2 = 336 > 320 */
        assert(hc_fp_banded_index_open(v4, HC_FP_SPRITE_SECTOR, v4_total, &opened) == HC_INTEGRITY);
    }
    return 0;
}

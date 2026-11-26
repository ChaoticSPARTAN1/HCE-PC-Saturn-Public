/* Host contract tests for unified dynamic single-slot viewmodels (MATCHFP.HCB v4),
   VDP1 hardware translucent Gouraud 1P Active Camo (color_calc = 7), scaled banded
   sprites, 4 MB resident / 2 MB LRU streaming, and Assault Rifle display (RIFLE.HUD). */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jo/jo.h>
#include "disc_io.h"
#include "scene_transaction.h"
#include "hc/core.h"
#include "hc/fp_sprite.h"
#include "hc/map_bank.h"
#include "viewmodel_layer.h"
#include "rifle_display.h"

/* ---- Mock VDP1 / Jo Engine / Disc state ---- */
uint16_t mock_vdp1_fb[256 * 512];
uint8_t mock_vdp1_vram[512 * 1024];
jo_vdp1_window __jo_vdp1_windows[2];
int __jo_vdp1_current_window = 0;
jo_sprite_def __jo_sprite_def[64];

static int mock_sprite_count = 0;
static uint32_t mock_vram_cursor = 0x10000u;
static uint32_t mock_dma_calls = 0u;
static uint32_t mock_dma_bytes = 0u;
static uint32_t mock_disc_reads = 0u;
static uint32_t mock_disc_stream_reads = 0u;
static bool mock_scene_building = false;

enum { MAX_CMDS = 64 };
static jo_vdp1_command recorded_cmds[MAX_CMDS];
static unsigned recorded_cmd_count = 0u;

typedef struct {
    HcSaturnScenePaint fn;
    void *ctx;
} RecordedPaint;
static RecordedPaint recorded_paints[8];
static unsigned recorded_paint_count = 0u;

typedef struct {
    const char *name;
    const uint8_t *data;
    uint32_t bytes;
} MockDiscEntry;

static MockDiscEntry mock_disc[4];
static unsigned mock_disc_count = 0u;

static void mock_disc_register(const char *name, const uint8_t *data, uint32_t bytes)
{
    for (unsigned i = 0; i < mock_disc_count; ++i) {
        if (!strcmp(mock_disc[i].name, name)) {
            mock_disc[i].data = data;
            mock_disc[i].bytes = bytes;
            return;
        }
    }
    assert(mock_disc_count < 4u);
    mock_disc[mock_disc_count++] = (MockDiscEntry){name, data, bytes};
}

int jo_sprite_count(void) { return mock_sprite_count; }

size_t jo_sprite_free_memory(void)
{
    return mock_vram_cursor < sizeof(mock_vdp1_vram) ? sizeof(mock_vdp1_vram) - mock_vram_cursor : 0u;
}

int jo_sprite_add(const jo_img *img)
{
    assert(img != NULL && mock_sprite_count < 64);
    const uint32_t bytes = (uint32_t)img->width * (uint32_t)img->height * 2u;
    const uint32_t aligned = (mock_vram_cursor + 7u) & ~7u;
    if (aligned + bytes > sizeof(mock_vdp1_vram)) return -1;
    const int id = mock_sprite_count++;
    __jo_sprite_def[id].adr = (uint16_t)(aligned / 8u);
    mock_vram_cursor = aligned + bytes;
    return id;
}

void jo_sprite_free_from(int first)
{
    assert(first >= 0 && first <= mock_sprite_count);
    mock_sprite_count = first;
    if (first == 0) mock_vram_cursor = 0x10000u;
    else mock_vram_cursor = (uint32_t)__jo_sprite_def[first - 1].adr * 8u + 16u;
}

void jo_dma_copy(const void *src, void *dst, size_t bytes)
{
    memcpy(dst, src, bytes);
    ++mock_dma_calls;
    mock_dma_bytes += (uint32_t)bytes;
}

void *jo_malloc(size_t bytes) { return malloc(bytes); }
void jo_free(const void *p) { free((void *)p); }

int hc_saturn_scene_is_building(void) { return mock_scene_building ? 1 : 0; }
HcStatus hc_saturn_scene_status(void) { return HC_OK; }

HcStatus hc_saturn_scene_append(const jo_vdp1_command *cmd, uint16_t key)
{
    (void)key;
    assert(recorded_cmd_count < MAX_CMDS);
    recorded_cmds[recorded_cmd_count++] = *cmd;
    return HC_OK;
}

HcStatus hc_saturn_scene_paint(HcSaturnScenePaint fn, void *context, uint16_t key)
{
    (void)key;
    assert(recorded_paint_count < 8u);
    recorded_paints[recorded_paint_count++] = (RecordedPaint){fn, context};
    return HC_OK;
}

HcStatus hc_saturn_disc_open(HcSaturnDiscFile *file, const char *root_name)
{
    for (unsigned i = 0; i < mock_disc_count; ++i) {
        if (!strcmp(mock_disc[i].name, root_name)) {
            file->handle = (void *)&mock_disc[i];
            file->bytes = mock_disc[i].bytes;
            return HC_OK;
        }
    }
    return HC_MISSING_SOURCE;
}

HcStatus hc_saturn_disc_read(void *f, uint32_t offset, uint32_t bytes, HcBuffer *buf)
{
    const HcSaturnDiscFile *file = (const HcSaturnDiscFile *)f;
    const MockDiscEntry *entry = (const MockDiscEntry *)file->handle;
    assert(entry != NULL);
    if (offset > entry->bytes || bytes > entry->bytes - offset || bytes > buf->capacity)
        return HC_CAPACITY;
    memcpy(buf->data, entry->data + offset, bytes);
    buf->used = bytes;
    ++mock_disc_reads;
    return HC_OK;
}

HcStatus hc_saturn_disc_stream_read(void *s, uint32_t offset, uint32_t bytes, HcBuffer *buf)
{
    const HcSaturnDiscStream *stream = (const HcSaturnDiscStream *)s;
    ++mock_disc_stream_reads;
    if (stream->service) {
        HcStatus st = stream->service(stream->service_context);
        if (st != HC_OK) return st;
    }
    return hc_saturn_disc_read(stream->file, offset, bytes, buf);
}

void hc_saturn_disc_close(HcSaturnDiscFile *file)
{
    if (file) {
        file->handle = NULL;
        file->bytes = 0u;
    }
}

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)(v >> 16)); put16(p + 2, (uint16_t)v); }

static void setup_eye(unsigned eye, unsigned views)
{
    const int h = views == 1u ? 184 : 80;
    const int y = views == 1u ? 20 : (32 + 88 * (int)eye);
    __jo_vdp1_current_window = (int)eye;
    __jo_vdp1_windows[eye] = (jo_vdp1_window){
        .left = 8, .top = y, .right = 311, .bottom = y + h - 1,
        .origin_x = 160, .origin_y = y + h / 2 - 1,
        .center_x = 160, .center_y = y + h / 2 - 1
    };
}

/* Build a minimal synthetic HCFB v4 bank containing AR (IDLE, RELOAD sf=0/1, MELEE sf=1 scaled 2x1),
   Needler (IDLE sf=0..4), Plasma Rifle (IDLE, OVERHEATING sf=0, OVERHEATED sf=0), Fuel Rod (PC IDLE). */
static uint32_t build_synthetic_hcfb_v4(uint8_t *buf, size_t cap)
{
    const struct {
        uint8_t ed, lay, wep, pose, sf, sc;
        uint16_t x, y, w, h;
        uint16_t fill_rgb;
    } rows[] = {
        {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_IDLE,         0, 0, 100, 100, 16, 16, 0x8421u},
        {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_FIRE,         0, 0, 100, 100, 16, 16, 0x8842u},
        {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_RELOAD_EMPTY, 0, 0, 100, 100, 16, 16, 0x8C63u},
        {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_RELOAD_EMPTY, 1, 0, 100, 100, 16, 16, 0x9084u},
        {HC_XBOX, HC_FP_FULL, HC_ASSAULT_RIFLE, HC_FP_MELEE,        1, 1,  80,  90, 16, 16, 0x94A5u},
        {HC_XBOX, HC_FP_FULL, HC_NEEDLER,       HC_FP_IDLE,         0, 0, 120, 110, 16, 16, 0xFC1Fu},
        {HC_XBOX, HC_FP_FULL, HC_NEEDLER,       HC_FP_IDLE,         2, 0, 120, 110, 16, 16, 0xDC1Bu},
        {HC_XBOX, HC_FP_FULL, HC_NEEDLER,       HC_FP_IDLE,         4, 0, 120, 110, 16, 16, 0x9810u},
        {HC_XBOX, HC_FP_FULL, HC_PLASMA_RIFLE,  HC_FP_IDLE,         0, 0, 110, 110, 16, 16, 0x83FFu},
        {HC_XBOX, HC_FP_FULL, HC_PLASMA_RIFLE,  HC_FP_OVERHEATED,   0, 2,  90,  80, 16, 16, 0xFFFFu},
        {HC_PC,   HC_FP_FULL, HC_FUEL_ROD,      HC_FP_IDLE,         0, 0, 110, 100, 16, 16, 0x83E0u},
    };
    const unsigned count = (unsigned)(sizeof(rows) / sizeof(rows[0]));
    const uint32_t index_bytes = HC_FP_SPRITE_SECTOR;
    const uint32_t total = index_bytes + count * HC_FP_SPRITE_SECTOR;
    assert(total <= cap);
    memset(buf, 0, total);
    memcpy(buf, "HCFB", 4);
    put16(buf + 4, 4);
    put16(buf + 6, 32);
    put32(buf + 8, count);
    put32(buf + 12, total);

    for (unsigned i = 0; i < count; ++i) {
        const uint32_t off = index_bytes + i * HC_FP_SPRITE_SECTOR;
        uint8_t *pay = buf + off;
        const uint32_t pix_bytes = (uint32_t)rows[i].w * rows[i].h * 2u;
        const uint32_t pay_bytes = 16u + pix_bytes;
        put32(pay, 1u);
        put32(pay + 4, 0u);
        put16(pay + 8, 0u);
        put16(pay + 10, 0u);
        put16(pay + 12, rows[i].w);
        put16(pay + 14, rows[i].h);
        for (uint32_t p = 0; p < pix_bytes; p += 2u)
            put16(pay + 16u + p, rows[i].fill_rgb);
        const uint32_t crc = hc_map_crc32(pay, pay_bytes);

        uint8_t *r = buf + 16u + i * 32u;
        r[0] = rows[i].ed;
        r[1] = rows[i].lay;
        r[2] = rows[i].wep;
        r[3] = rows[i].pose;
        put32(r + 4, off);
        put32(r + 8, pay_bytes);
        put32(r + 12, crc);
        put16(r + 16, rows[i].x);
        put16(r + 18, rows[i].y);
        put16(r + 20, rows[i].w);
        put16(r + 22, rows[i].h);
        put16(r + 24, 0u);
        put16(r + 26, (uint16_t)i);
        r[28] = rows[i].sf;
        r[29] = rows[i].sc;
    }
    return total;
}

static uint32_t build_synthetic_rifle_hud(uint8_t *buf, size_t cap)
{
    /* Minimal valid HCRD v1 bank with HC_FP_IDLE (0) and HC_FP_FIRE (2) digit patches (part 0, frame 0..9). */
    const unsigned poses_list[2] = {HC_FP_IDLE, HC_FP_FIRE};
    const unsigned count = 2u * 10u;
    const uint32_t header_north = 12u + HC_MAPS * 2u + 2u;
    const uint32_t rows_start = header_north;
    const uint32_t pix_start = rows_start + count * 20u;
    const uint32_t patch_bytes = 2u * 2u * 4u; /* 2x2 RGBA */
    const uint32_t total = pix_start + 2u * patch_bytes;
    assert(total <= cap);
    memset(buf, 0, total);
    memcpy(buf, "HCRD", 4);
    put16(buf + 4, 1);
    put16(buf + 6, (uint16_t)count);
    put32(buf + 8, total);

    /* Distinct bright cyan patch for IDLE vs bright green patch for FIRE. */
    for (unsigned p = 0; p < 4u; ++p) {
        buf[pix_start + p * 4u + 0] = 0x20;
        buf[pix_start + p * 4u + 1] = 0xE0;
        buf[pix_start + p * 4u + 2] = 0xFF;
        buf[pix_start + p * 4u + 3] = 0xFF;

        buf[pix_start + patch_bytes + p * 4u + 0] = 0x20;
        buf[pix_start + patch_bytes + p * 4u + 1] = 0xFF;
        buf[pix_start + patch_bytes + p * 4u + 2] = 0x40;
        buf[pix_start + patch_bytes + p * 4u + 3] = 0xFF;
    }

    unsigned idx = 0u;
    for (unsigned pi = 0; pi < 2u; ++pi) {
        for (unsigned frame = 0; frame < 10u; ++frame) {
            uint8_t *r = buf + rows_start + idx * 20u;
            r[0] = HC_XBOX;
            r[1] = 0u; /* solo */
            r[2] = (uint8_t)poses_list[pi];
            r[3] = 0u; /* ones digit */
            r[4] = (uint8_t)frame;
            r[5] = 0u;
            put16(r + 6, (uint16_t)(160u + pi * 10u)); /* x: 160 for IDLE, 170 for FIRE */
            put16(r + 8, 120u);
            put16(r + 10, 2u);
            put16(r + 12, 2u);
            put32(r + 14, pix_start + pi * patch_bytes);
            put16(r + 18, 0u);
            ++idx;
        }
    }
    return total;
}

static unsigned stream_callbacks = 0u;
static HcStatus mock_stream_cb(void *ctx)
{
    (void)ctx;
    ++stream_callbacks;
    return HC_OK;
}

static void test_subframe_mappers(void)
{
    assert(hc_saturn_viewmodel_needler_subframe(20u) == 0u);
    assert(hc_saturn_viewmodel_needler_subframe(16u) == 0u);
    assert(hc_saturn_viewmodel_needler_subframe(15u) == 1u);
    assert(hc_saturn_viewmodel_needler_subframe(10u) == 2u);
    assert(hc_saturn_viewmodel_needler_subframe(5u) == 3u);
    assert(hc_saturn_viewmodel_needler_subframe(1u) == 3u);
    assert(hc_saturn_viewmodel_needler_subframe(0u) == 4u);

    assert(hc_saturn_viewmodel_reload_subframe(60u, 60u) == 0u);
    assert(hc_saturn_viewmodel_reload_subframe(45u, 60u) == 0u);
    assert(hc_saturn_viewmodel_reload_subframe(30u, 60u) == 1u);
    assert(hc_saturn_viewmodel_reload_subframe(10u, 60u) == 2u);

    assert(hc_saturn_viewmodel_melee_subframe(35u, 36u, 6u) == 0u);
    assert(hc_saturn_viewmodel_melee_subframe(30u, 36u, 6u) == 1u);
    assert(hc_saturn_viewmodel_melee_subframe(10u, 36u, 6u) == 2u);

    assert(hc_saturn_viewmodel_overheat_subframe(180u, 0u, false) == 0u);
    assert(hc_saturn_viewmodel_overheat_subframe(240u, 0u, false) == 1u);
    assert(hc_saturn_viewmodel_overheat_subframe(255u, 0u, true) == 0u);
    assert(hc_saturn_viewmodel_overheat_subframe(255u, 8u, true) == 1u);
}

static void test_dynamic_single_slot_and_camo(void)
{
    static uint8_t hcfb_blob[64 * 1024];
    static uint8_t idx_buf[HC_FP_BANDED_INDEX_MAX];
    static uint8_t exp_buf[128 * 1024];
    static uint8_t ram_buf[96 * 1024];

    size_t solo_vram = 0, split_vram = 0;
    unsigned solo_slots = 0, split_slots = 0;
    hc_saturn_viewmodels_vram_budget(1u, &solo_vram, &solo_slots);
    hc_saturn_viewmodels_vram_budget(2u, &split_vram, &split_slots);
    assert(solo_vram <= (57u << 10) && solo_slots == 2u);
    assert(split_vram <= (49u << 10) && split_slots == 3u);

    const uint32_t hcfb_bytes = build_synthetic_hcfb_v4(hcfb_blob, sizeof(hcfb_blob));
    mock_disc_register("MATCHFP.HCB", hcfb_blob, hcfb_bytes);

    /* 1. 4 MB Expansion RAM resident mode: 0 disc reads after open, 0 DMA on repeat idle frame! */
    HcSaturnViewmodelSet set = {0};
    HcBuffer idx = {idx_buf, sizeof(idx_buf), 0};
    HcBuffer ram = {ram_buf, sizeof(ram_buf), 0};
    HcBuffer exp = {exp_buf, sizeof(exp_buf), 0};
    mock_disc_reads = 0u;
    mock_dma_calls = 0u;
    assert(hc_saturn_viewmodels_open_banded(&set, HC_XBOX, 1u, idx, ram, &exp, NULL) == HC_OK);
    assert(set.unified == 1u && set.resident_all == 1u);
    assert(set.banded_file.handle == NULL); /* Closed after loading into Expansion RAM! */
    assert(exp.used > 0u);

    /* Verify cool-silver (23, 25, 28) x 4 static Gouraud table in VDP1 VRAM. */
    assert(set.camo_grda != JO_VDP1_NO_GOURAUD);
    const uint16_t *gtable = (const uint16_t *)(mock_vdp1_vram + 8u * (uint32_t)set.camo_grda);
    const uint16_t expected_g = JO_COLOR_SATURN_RGB(23, 25, 28);
    assert(gtable[0] == expected_g && gtable[1] == expected_g &&
           gtable[2] == expected_g && gtable[3] == expected_g);

    const uint32_t reads_after_open = mock_disc_reads;
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_IDLE, 0u) == HC_OK);
    assert(mock_disc_reads == reads_after_open); /* 0 disc reads! */
    assert(mock_dma_calls == 1u);

    /* Repeat same pose -> 0 ms DMA cost! */
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_IDLE, 0u) == HC_OK);
    assert(mock_dma_calls == 1u);

    /* Stage normal 1x1 without camo -> NORMAL_SPRITE, no MESH, no GOURAUD. */
    setup_eye(0u, 1u);
    recorded_cmd_count = 0u;
    HcFpPose drawn = HC_FP_FIRE;
    assert(hc_saturn_viewmodels_stage_frame(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_IDLE, 0u, 0u, &drawn) == HC_OK);
    assert(drawn == HC_FP_IDLE && recorded_cmd_count == 1u);
    assert(recorded_cmds[0].ctrl == JO_VDP1_CMD_NORMAL_SPRITE);
    assert((recorded_cmds[0].pmod & JO_VDP1_MESH) == 0u);
    assert((recorded_cmds[0].pmod & 7u) == 0u);
    assert(recorded_cmds[0].grda == JO_VDP1_NO_GOURAUD);

    /* Enable 1P Active Camo -> color_calc = 7 (GOURAUD | HALF_TRANSPARENT), ZERO MESH, cool-silver grda! */
    hc_saturn_viewmodels_set_camo(&set, 0u, 1u);
    recorded_cmd_count = 0u;
    assert(hc_saturn_viewmodels_stage_frame(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_IDLE, 0u, 0u, &drawn) == HC_OK);
    assert(recorded_cmd_count == 1u);
    assert((recorded_cmds[0].pmod & JO_VDP1_MESH) == 0u);
    assert((recorded_cmds[0].pmod & 7u) == 7u);
    assert(recorded_cmds[0].grda == set.camo_grda);

    /* Switch to scaled 2x1 AR MELEE sf=1 -> 0 disc reads, 1 DMA, SCALED_SPRITE with 32x16 screen rect! */
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_MELEE, 1u) == HC_OK);
    assert(mock_disc_reads == reads_after_open && mock_dma_calls == 2u);
    recorded_cmd_count = 0u;
    assert(hc_saturn_viewmodels_stage_frame(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_MELEE, 1u, 0u, &drawn) == HC_OK);
    assert(drawn == HC_FP_MELEE && recorded_cmd_count == 1u);
    assert(recorded_cmds[0].ctrl == JO_VDP1_CMD_SCALED_SPRITE);
    assert(recorded_cmds[0].xc - recorded_cmds[0].xa + 1 == 32);
    assert(recorded_cmds[0].yc - recorded_cmds[0].ya + 1 == 16);
    assert((recorded_cmds[0].pmod & 7u) == 7u && recorded_cmds[0].grda == set.camo_grda);

    /* Switch to Needler sf=4 (0 needles) & PC-exclusive Fuel Rod on Xbox map -> still 0 disc reads! */
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_NEEDLER, HC_FP_IDLE, 4u) == HC_OK);
    assert(hc_saturn_viewmodels_get_subframe(0u) == 4u);
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_FUEL_ROD, HC_FP_IDLE, 0u) == HC_OK);
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_PLASMA_RIFLE, HC_FP_OVERHEATED, 0u) == HC_OK);
    assert(mock_disc_reads == reads_after_open);
    recorded_cmd_count = 0u;
    assert(hc_saturn_viewmodels_stage_frame(&set, 0u, HC_PLASMA_RIFLE, HC_FP_OVERHEATED, 0u, 0u, &drawn) == HC_OK);
    assert(drawn == HC_FP_OVERHEATED && recorded_cmds[0].ctrl == JO_VDP1_CMD_SCALED_SPRITE);
    assert(recorded_cmds[0].xc - recorded_cmds[0].xa + 1 == 32);
    assert(recorded_cmds[0].yc - recorded_cmds[0].ya + 1 == 32);

    assert(hc_saturn_viewmodels_close(&set) == HC_OK);

    /* 2. 2 MB Standard Saturn streaming mode (expansion = NULL): contiguous weapon read on switch! */
    HcSaturnDiscStream svc = {.file = NULL, .service = mock_stream_cb, .service_context = NULL, .sectors_per_service = 4};
    mock_disc_reads = 0u;
    mock_disc_stream_reads = 0u;
    stream_callbacks = 0u;
    mock_dma_calls = 0u;
    assert(hc_saturn_viewmodels_open_banded(&set, HC_XBOX, 1u, idx, ram, NULL, &svc) == HC_OK);
    assert(set.unified == 1u && set.resident_all == 0u && set.banded_file.handle != NULL);

    /* First prepare for AR streams AR's entire contiguous span ONCE via disc stream. */
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_IDLE, 0u) == HC_OK);
    assert(mock_disc_stream_reads == 1u && stream_callbacks == 1u);

    /* Subsequent AR FIRE, RELOAD sf=0/1, MELEE sf=1 hit the RAM weapon cache -> 0 more disc reads! */
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_FIRE, 0u) == HC_OK);
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_RELOAD_EMPTY, 1u) == HC_OK);
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_ASSAULT_RIFLE, HC_FP_MELEE, 1u) == HC_OK);
    assert(mock_disc_stream_reads == 1u);

    /* Switch to Needler streams Needler's contiguous span ONCE -> all 5 states hit RAM cache! */
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_NEEDLER, HC_FP_IDLE, 0u) == HC_OK);
    assert(mock_disc_stream_reads == 2u);
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_NEEDLER, HC_FP_IDLE, 2u) == HC_OK);
    assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_NEEDLER, HC_FP_IDLE, 4u) == HC_OK);
    assert(mock_disc_stream_reads == 2u);

    assert(hc_saturn_viewmodels_close(&set) == HC_OK);
}

static void test_rifle_display_fire_offset_and_fallback(void)
{
    static uint8_t hcrd_blob[4096];
    static uint8_t storage_buf[4096];
    static uint8_t scratch_buf[4096];
    const uint32_t hcrd_bytes = build_synthetic_rifle_hud(hcrd_blob, sizeof(hcrd_blob));
    mock_disc_register("RIFLE.HUD", hcrd_blob, hcrd_bytes);

    HcSaturnRifleDisplay disp = {0};
    HcBuffer storage = {storage_buf, sizeof(storage_buf), 0};
    HcBuffer scratch = {scratch_buf, sizeof(scratch_buf), 0};
    assert(hc_saturn_rifle_display_open_compact(&disp, HC_XBOX, 1u, 0u, storage, scratch) == HC_OK);

    setup_eye(0u, 1u);
    hc_saturn_viewmodels_set_offset(0u, 6, 4);

    /* 1. HC_FP_FIRE uses the FIRE patch shifted by (dx=6, dy=4)! */
    memset(mock_vdp1_fb, 0, sizeof(mock_vdp1_fb));
    recorded_paint_count = 0u;
    assert(hc_saturn_rifle_display_stage(&disp, 0u, HC_FP_FIRE, 32u, 0u, 0) == HC_OK);
    assert(recorded_paint_count == 1u);
    assert(disp.eyes[0].dx == 6 && disp.eyes[0].dy == 4);
    assert(recorded_paints[0].fn(recorded_paints[0].ctx, &__jo_vdp1_windows[0]) == HC_OK);
    /* Window: left=8, width=304 -> base_x = 8 - (320-304)/2 + 6 = 6; FIRE patch x=170 -> px=176.
       Window: bottom=203 -> base_y = 204 - 224 + 4 = -16; patch y=120 -> py=104. */
    assert(mock_vdp1_fb[104 * 512 + 176] != 0u);
    assert(mock_vdp1_fb[104 * 512 + 166] == 0u);

    /* 2. Non-obscured pose lacking a patch falls back gracefully to HC_FP_IDLE shifted by (dx, dy)! */
    memset(mock_vdp1_fb, 0, sizeof(mock_vdp1_fb));
    recorded_paint_count = 0u;
    assert(hc_saturn_rifle_display_stage(&disp, 0u, HC_FP_SECONDARY_FIRE, 32u, 0u, 0) == HC_OK);
    assert(recorded_paint_count == 1u);
    assert(recorded_paints[0].fn(recorded_paints[0].ctx, &__jo_vdp1_windows[0]) == HC_OK);
    /* IDLE patch x=160 -> px=166, py=104! */
    assert(mock_vdp1_fb[104 * 512 + 166] != 0u);

    /* 3. HC_FP_MELEE hides display cleanly! */
    recorded_paint_count = 0u;
    assert(hc_saturn_rifle_display_stage(&disp, 0u, HC_FP_MELEE, 32u, 0u, 0) == HC_OK);
    assert(recorded_paint_count == 0u);

    /* 4. Reload without a reload patch hides display cleanly (does NOT fall back to IDLE)! */
    recorded_paint_count = 0u;
    assert(hc_saturn_rifle_display_stage(&disp, 0u, HC_FP_RELOAD_EMPTY, 32u, 0u, 0) == HC_OK);
    assert(recorded_paint_count == 0u);
}

static uint8_t *load_host_file(const char *path, uint32_t *out_bytes)
{
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long len = ftell(fp);
    assert(len > 0);
    assert(fseek(fp, 0, SEEK_SET) == 0);
    uint8_t *buf = (uint8_t *)malloc((size_t)len);
    assert(buf != NULL);
    assert(fread(buf, 1, (size_t)len, fp) == (size_t)len);
    fclose(fp);
    *out_bytes = (uint32_t)len;
    return buf;
}

static void verify_real_cooked_banks(const char *hcb_path, const char *rifle_path)
{
    uint32_t hcb_bytes = 0u, rifle_bytes = 0u;
    uint8_t *hcb = load_host_file(hcb_path, &hcb_bytes);
    uint8_t *rifle = load_host_file(rifle_path, &rifle_bytes);

    /* 1. Validate EVERY SINGLE ONE of the entries in real cooked MATCHFP.HCB through C fp_sprite.c! */
    uint32_t idx_bytes = 0u;
    assert(hc_fp_banded_index_size(hcb, HC_FP_SPRITE_SECTOR, hcb_bytes, &idx_bytes) == HC_OK);
    HcFpSpriteIndex index = {0};
    assert(hc_fp_banded_index_open(hcb, idx_bytes, hcb_bytes, &index) == HC_OK);
    assert(index.version == 4u && index.banded == 1u && index.count >= 400u);

    for (uint32_t i = 0; i < index.count; ++i) {
        const uint8_t *r = index.rows + i * 32u;
        HcFpSprite s;
        assert(hc_fp_sprite_find_frame(&index, (HcEdition)r[0], (HcFpLayout)r[1],
                                       (HcWeaponId)r[2], (HcFpPose)r[3], r[28], &s) == HC_OK);
        HcFpBandPlan plan;
        HcBytes pix;
        const uint32_t padded = (s.bytes + HC_FP_SPRITE_SECTOR - 1u) & ~(uint32_t)(HC_FP_SPRITE_SECTOR - 1u);
        assert(hc_fp_banded_pixels_open(&s, hcb + s.offset, padded, &plan, &pix) == HC_OK);
        assert(plan.bytes <= (r[1] == 0u ? HC_VIEWMODEL_SLOT_SOLO_BYTES : HC_VIEWMODEL_SLOT_SPLIT_BYTES));
    }

    /* 2. Run real cooked MATCHFP.HCB through hc_saturn_viewmodels_open_banded + prepare + stage! */
    mock_disc_register("MATCHFP.HCB", hcb, hcb_bytes);
    uint8_t *idx_buf = (uint8_t *)malloc(HC_FP_BANDED_INDEX_MAX);
    uint8_t *exp_buf = (uint8_t *)malloc(4u << 20);
    uint8_t *ram_buf = (uint8_t *)malloc(256u << 10);
    assert(idx_buf && exp_buf && ram_buf);

    for (unsigned views = 1u; views <= 2u; ++views) {
        HcSaturnViewmodelSet set = {0};
        HcBuffer idx_b = {idx_buf, HC_FP_BANDED_INDEX_MAX, 0};
        HcBuffer ram_b = {ram_buf, 256u << 10, 0};
        HcBuffer exp_b = {exp_buf, 4u << 20, 0};
        assert(hc_saturn_viewmodels_open_banded(&set, HC_XBOX, views, idx_b, ram_b, &exp_b, NULL) == HC_OK);
        assert(set.resident_all == 1u);
        const uint32_t r0 = mock_disc_reads;
        /* Prepare every weapon's IDLE, FIRE, RELOAD, MELEE, plus Needler 0..4 & PR OVERHEATED/OVERHEATING! */
        for (unsigned w = 0; w < HC_WEAPONS; ++w) {
            assert(hc_saturn_viewmodels_prepare(&set, 0u, (HcWeaponId)w, HC_FP_IDLE, 0u) == HC_OK);
            assert(hc_saturn_viewmodels_prepare(&set, 0u, (HcWeaponId)w, HC_FP_MELEE, 1u) == HC_OK);
            setup_eye(0u, views);
            recorded_cmd_count = 0u;
            HcFpPose drawn = HC_FP_IDLE;
            assert(hc_saturn_viewmodels_stage_frame(&set, 0u, (HcWeaponId)w, HC_FP_MELEE, 1u, 0u, &drawn) == HC_OK);
            assert(drawn == HC_FP_MELEE && recorded_cmd_count > 0u);
        }
        for (uint8_t sf = 0u; sf < HC_FP_NEEDLER_STATES; ++sf)
            assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_NEEDLER, HC_FP_IDLE, sf) == HC_OK);
        assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_PLASMA_RIFLE, HC_FP_OVERHEATING, 1u) == HC_OK);
        assert(hc_saturn_viewmodels_prepare(&set, 0u, HC_PLASMA_RIFLE, HC_FP_OVERHEATED, 1u) == HC_OK);
        assert(mock_disc_reads == r0); /* 0 disc reads! */
        assert(hc_saturn_viewmodels_close(&set) == HC_OK);
    }

    /* 3. Validate real cooked RIFLE.HUD (solo & split compact open + HC_FP_FIRE stage)! */
    mock_disc_register("RIFLE.HUD", rifle, rifle_bytes);
    uint8_t *r_store = (uint8_t *)malloc(HC_SATURN_RIFLE_DISPLAY_SOLO_BYTES);
    uint8_t *r_scratch = (uint8_t *)malloc(HC_SATURN_RIFLE_DISPLAY_BYTES);
    assert(r_store && r_scratch);
    for (unsigned ed = 0u; ed <= 1u; ++ed) {
        for (unsigned views = 1u; views <= 2u; ++views) {
            HcSaturnRifleDisplay disp = {0};
            HcBuffer st = {r_store, views == 1u ? HC_SATURN_RIFLE_DISPLAY_SOLO_BYTES : HC_SATURN_RIFLE_DISPLAY_SPLIT_BYTES, 0};
            HcBuffer sc = {r_scratch, HC_SATURN_RIFLE_DISPLAY_BYTES, 0};
            assert(hc_saturn_rifle_display_open_compact(&disp, (HcEdition)ed, views, 0u, st, sc) == HC_OK);
            setup_eye(0u, views);
            recorded_paint_count = 0u;
            assert(hc_saturn_rifle_display_stage(&disp, 0u, HC_FP_FIRE, 58u, 1234u, 0) == HC_OK);
            assert(recorded_paint_count == 1u);
            assert(recorded_paints[0].fn(recorded_paints[0].ctx, &__jo_vdp1_windows[0]) == HC_OK);
        }
    }

    free(r_store);
    free(r_scratch);
    free(idx_buf);
    free(exp_buf);
    free(ram_buf);
    free(hcb);
    free(rifle);
    printf("Real cooked MATCHFP.HCB (%u entries) and RIFLE.HUD validated end-to-end!\n", index.count);
}

int main(int argc, char **argv)
{
    test_subframe_mappers();
    test_dynamic_single_slot_and_camo();
    test_rifle_display_fire_offset_and_fallback();
    if (argc == 3)
        verify_real_cooked_banks(argv[1], argv[2]);
    printf("viewmodel_rifle_contracts PASS\n");
    return 0;
}

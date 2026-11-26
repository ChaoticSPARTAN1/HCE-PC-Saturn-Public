#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "menu_frontend.h"
#include "hc/map_bank.h"
#include "sound_layout.h"

/* Host fake Saturn hardware buffers (VDP2 NBG1 VRAM + SCSP Sound RAM). */
uint16_t hc_test_vdp2_vram[512 * 256];
uint8_t hc_test_sound_ram[512 * 1024];

/* Tracking counters for Jo Engine VDP2 / audio calls. */
static int vdp2_transp_disabled;
static int vdp2_nbg1_move_calls, vdp2_nbg1_x, vdp2_nbg1_y;
static unsigned short vdp2_prio_nbg0, vdp2_prio_nbg1;
static unsigned int vdp2_displayed;
static int vdp2_present_calls;
static uint32_t vblank_counter;

void __jo_vdp2_set_priority(jo_scroll_screen screen, unsigned short priority) {
    if (screen == JO_NBG0_SCREEN) vdp2_prio_nbg0 = priority;
    if (screen == JO_NBG1_SCREEN) vdp2_prio_nbg1 = priority;
}
void jo_set_displayed_screens(unsigned int flags) { vdp2_displayed = flags; }
void jo_disable_all_screens_transparency(void) { ++vdp2_transp_disabled; }
void jo_vdp2_move_nbg1(int x, int y) { ++vdp2_nbg1_move_calls; vdp2_nbg1_x = x; vdp2_nbg1_y = y; }
bool __jo_vdp2_reserve_nbg1_bitmap(void) { return true; }
void jo_vdp2_set_nbg1_image(const jo_img *img, short left, short top) {
    (void)left; (void)top;
    ++vdp2_present_calls;
    for (int y = 0; y < img->height; ++y)
        memcpy(hc_test_vdp2_vram + y * 512, img->data + y * img->width, (size_t)img->width * sizeof(uint16_t));
}
bool jo_audio_is_channel_playing(unsigned char ch) { (void)ch; return false; }
void jo_audio_play_sound_on_channel(const jo_sound *s, unsigned char ch) { (void)s; (void)ch; }
void jo_audio_stop_channel(unsigned char ch) { (void)ch; }
void jo_audio_play_cd_track(int f, int t, bool r) { (void)f; (void)t; (void)r; }
void jo_audio_pause_cd(void) {}
void jo_audio_resume_cd(void) {}
void jo_audio_stop_cd(void) {}
bool jo_audio_is_cd_playing(void) { return false; }
bool jo_audio_is_cd_paused(void) { return false; }
unsigned int jo_core_get_vblank_count(void) { return vblank_counter; }
void jo_dma_copy(const void *src, void *dst, unsigned int size) { memcpy(dst, src, size); }

/* Synthetic disc image holding MENUDATA.BIN, MENUCARD.BIN, MENURING.BIN. */
typedef struct {
    const char *name;
    uint8_t *data;
    size_t size;
} VirtualFile;

static VirtualFile vfiles[3];
typedef struct {
    int used;
    int id;
    int pos_sector;
} VHandle;
static VHandle vhandles[4];

int __jo_fs_get_file_id(const char *name) {
    for (int i = 0; i < 3; ++i)
        if (vfiles[i].name && strcmp(vfiles[i].name, name) == 0) return i;
    return -1;
}
void *__jo_fs_open(int id) {
    if (id < 0 || id >= 3 || !vfiles[id].data) return NULL;
    for (int i = 0; i < 4; ++i) {
        if (!vhandles[i].used) {
            vhandles[i] = (VHandle){1, id, 0};
            return &vhandles[i];
        }
    }
    return NULL;
}
void __jo_fs_close(void *h) { if (h) ((VHandle *)h)->used = 0; }
int __jo_fs_get_file_size(void *h) { return (int)vfiles[((VHandle *)h)->id].size; }
int __jo_fs_get_sector_count(void *h) {
    size_t sz = vfiles[((VHandle *)h)->id].size;
    return (int)((sz + 2047u) / 2048u);
}
bool __jo_fs_seek_sector(void *h, int sector) {
    VHandle *vh = h;
    if (sector < 0 || sector > __jo_fs_get_sector_count(h)) return false;
    vh->pos_sector = sector;
    return true;
}
int __jo_fs_read_sectors(void *h, int sector_count, void *buf, int buf_size) {
    VHandle *vh = h;
    size_t off = (size_t)vh->pos_sector * 2048u;
    size_t sz = vfiles[vh->id].size;
    size_t n = (size_t)sector_count * 2048u;
    if (off >= sz) return 0;
    if (n > sz - off) n = sz - off;
    if (n > (size_t)buf_size) n = (size_t)buf_size;
    memcpy(buf, vfiles[vh->id].data + off, n);
    vh->pos_sector += sector_count;
    return (int)n;
}

static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* Build a valid minimal MENUDATA.BIN (HCMNUI01). */
static uint8_t *build_menudata(size_t *out_size) {
    enum {
        ART_OFFSET = 32, ART_COUNT = 9, ART_RECORD_BYTES = 20,
        GLYPH_COUNT = 95, GLYPH_RECORD_BYTES = 12,
        GLYPH_OFFSET = ART_OFFSET + ART_COUNT * ART_RECORD_BYTES,
        SOUND_OFFSET = GLYPH_OFFSET + GLYPH_COUNT * GLYPH_RECORD_BYTES,
        COVERAGE_OFFSET = SOUND_OFFSET + HC_SATURN_MENU_SOUNDS * 8
    };
    uint8_t *buf = calloc(1, 32768);
    assert(buf != NULL);
    memcpy(buf, "HCMNUI01", 8);
    put_be32(buf + 12, 0); /* leading */
    put_be32(buf + 16, 6); /* baseline */
    /* Give every glyph a 4x6 solid coverage block so text draws visibly. */
    size_t cov_off = 0;
    for (unsigned g = 0; g < GLYPH_COUNT; ++g) {
        uint8_t *rec = buf + GLYPH_OFFSET + g * GLYPH_RECORD_BYTES;
        put_be16(rec + 0, (uint16_t)cov_off);
        put_be16(rec + 2, 5); /* advance */
        put_be16(rec + 4, 4); /* width */
        put_be16(rec + 6, 6); /* height */
        put_be16(rec + 8, 0);
        put_be16(rec + 10, 6);
        memset(buf + COVERAGE_OFFSET + cov_off, (g == 0) ? 0 : 255, 24);
        cov_off += 24;
    }
    put_be32(buf + 20, (uint32_t)cov_off);
    size_t cursor = COVERAGE_OFFSET + cov_off;
    /* 9 minimal 1-span 1-pixel artworks. */
    for (unsigned a = 0; a < ART_COUNT; ++a) {
        uint8_t *rec = buf + ART_OFFSET + a * ART_RECORD_BYTES;
        put_be32(rec + 0, (uint32_t)cursor);
        put_be32(rec + 4, 9u);
        put_be16(rec + 8, 0);
        put_be16(rec + 10, 0);
        put_be16(rec + 12, 1);
        put_be16(rec + 14, 1);
        put_be32(rec + 16, 1u);
        put_be16(buf + cursor + 0, 0);
        put_be16(buf + cursor + 2, 0);
        put_be16(buf + cursor + 4, 1);
        put_be16(buf + cursor + 6, 0x7FFF); /* high bit 0 */
        buf[cursor + 8] = 255;
        cursor += 9u;
    }
    /* 4 minimal valid HC_AUDIO_PCM (HCPCM1) clips with 32-byte aligned sample payload. */
    for (unsigned s = 0; s < HC_SATURN_MENU_SOUNDS; ++s) {
        size_t aligned = (cursor + 31u) & ~(size_t)31u;
        cursor = aligned;
        uint8_t *srec = buf + SOUND_OFFSET + s * 8;
        const uint32_t frames = 16u;
        const uint32_t sample_bytes = frames * 2u; /* 32 bytes */
        const uint32_t pcm_bytes = 32u + sample_bytes;
        put_be32(srec + 0, (uint32_t)cursor);
        put_be32(srec + 4, pcm_bytes);
        uint8_t *p = buf + cursor;
        memcpy(p, "HCSPCM01", 8);
        put_be32(p + 8, 22050u); /* sample rate */
        put_be32(p + 12, frames);
        put_be32(p + 16, 1u); /* mono */
        put_be32(p + 20, 32u); /* header bytes */
        put_be32(p + 24, 16u); /* 16-bit */
        put_be32(p + 28, 0u);
        cursor += pcm_bytes;
    }
    put_be32(buf + 8, (uint32_t)cursor);
    *out_size = cursor;
    return buf;
}

static uint16_t expected_card_pixel(unsigned map, unsigned idx) {
    /* Deterministic distinct RGB555 with MSB=1 for each map. */
    unsigned r = (map + 3u) & 31u;
    unsigned g = ((map * 5u + idx) & 31u);
    unsigned b = ((map * 7u + 11u) & 31u);
    return (uint16_t)(0x8000u | (b << 10) | (g << 5) | r);
}

/* Build a valid 19-map MENUCARD.BIN (HCMCARD2). */
static uint8_t *build_menucards(size_t *out_size) {
    const size_t total = HC_SATURN_CARD_SECTOR + HC_MAPS * HC_SATURN_CARD_READ_BYTES;
    const unsigned card_sectors = HC_SATURN_CARD_READ_BYTES / HC_SATURN_CARD_SECTOR;
    const size_t card_bytes = HC_SATURN_CARD_WIDTH * HC_SATURN_CARD_HEIGHT * 2u;
    uint8_t *buf = calloc(1, total);
    assert(buf != NULL);
    memcpy(buf, "HCMCARD2", 8);
    put_be32(buf + 8, HC_MAPS);
    put_be32(buf + 12, HC_SATURN_CARD_WIDTH);
    put_be32(buf + 16, HC_SATURN_CARD_HEIGHT);
    put_be32(buf + 20, card_sectors);
    put_be32(buf + 24, HC_MAPS);
    put_be32(buf + 28, (uint32_t)total);
    for (unsigned map = 0; map < HC_MAPS; ++map) {
        unsigned sec = 1u + map * card_sectors;
        uint8_t *dst = buf + sec * HC_SATURN_CARD_SECTOR;
        for (unsigned i = 0; i < HC_SATURN_CARD_WIDTH * HC_SATURN_CARD_HEIGHT; ++i)
            put_be16(dst + i * 2u, expected_card_pixel(map, i));
        uint32_t crc = hc_map_crc32(dst, card_bytes);
        put_be32(buf + 32u + map * 8u, sec);
        put_be32(buf + 32u + map * 8u + 4u, crc);
    }
    *out_size = total;
    return buf;
}

/* Build a valid HCRG MENURING.BIN large enough that the last frame spills into SCSP RAM
   and MUST use front->scratch during draw_title_frame (reproducing real hardware!). */
static uint8_t *build_menuring(size_t *out_size, size_t resident_cap_bytes) {
    /* Encode a single 160x112 frame with 64-color palette + RLE repeat runs.
       160*112 = 17920 pixels -> 140 runs of 128 pixels = 280 bytes RLE + 128 bytes palette = 408 bytes/frame.
       Wait: make enough frames so total > resident_cap_bytes (so final frame spills into SCSP!). */
    const unsigned frame_bytes = 128u + 280u; /* 408 bytes */
    const unsigned frames = (unsigned)(resident_cap_bytes / frame_bytes) + 3u;
    assert(frames <= 256u);
    const size_t header_end = 16u + 4u * (frames + 1u);
    const size_t total = header_end + (size_t)frames * frame_bytes;
    uint8_t *buf = calloc(1, total);
    assert(buf != NULL);
    memcpy(buf, "HCRG", 4);
    put_be16(buf + 4, 1u);
    put_be16(buf + 6, 160u);
    put_be16(buf + 8, 112u);
    put_be16(buf + 10, (uint16_t)frames);
    put_be16(buf + 12, 1u); /* fields_per_frame = 1 */
    put_be16(buf + 14, 64u);
    uint32_t off = (uint32_t)header_end;
    put_be32(buf + 16u, off);
    for (unsigned f = 0; f < frames; ++f) {
        uint8_t *fp = buf + off;
        for (unsigned c = 0; c < 64u; ++c)
            put_be16(fp + c * 2u, (uint16_t)(0x8000u | ((f & 31u) << 10) | ((c & 31u) << 5) | 15u));
        uint8_t *rle = fp + 128u;
        for (unsigned run = 0; run < 140u; ++run) {
            rle[run * 2u] = 0x80u | 127u; /* repeat 128 */
            rle[run * 2u + 1u] = (uint8_t)((f + run) & 63u);
        }
        off += frame_bytes;
        put_be32(buf + 16u + 4u * (f + 1u), off);
    }
    *out_size = total;
    return buf;
}

static HcStatus read_mem_card(void *data, uint32_t offset, uint32_t bytes, HcBuffer *out) {
    memcpy(out->data, (const uint8_t *)data + offset, bytes);
    out->used = bytes;
    return HC_OK;
}

static void test_mapcards_integrity(const uint8_t *cards, size_t card_bytes) {
    HcSaturnMenuCardIndex index;
    HcSaturnMenuCard card;
    static uint8_t scratch_raw[HC_SATURN_CARD_READ_BYTES + 64];
    uintptr_t aligned = ((uintptr_t)scratch_raw + 31u) & ~(uintptr_t)31u;
    HcBuffer scratch = {(void *)aligned, HC_SATURN_CARD_READ_BYTES, 0};

    assert(hc_saturn_menu_cards_open(&index, cards, HC_SATURN_CARD_SECTOR, card_bytes) == HC_OK);
    assert(hc_saturn_menu_card_load(&index, 4u, read_mem_card, (void *)cards, scratch, &card) == HC_OK);
    assert(card.map == 4u && card.pixels == (const uint16_t *)scratch.data);

    /* Corrupted pixel triggers CRC HC_INTEGRITY and invalidates card. */
    uint8_t *bad = malloc(card_bytes);
    assert(bad != NULL);
    memcpy(bad, cards, card_bytes);
    bad[index.sectors[4] * HC_SATURN_CARD_SECTOR + 10] ^= 0x01u;
    assert(hc_saturn_menu_card_load(&index, 4u, read_mem_card, bad, scratch, &card) == HC_INTEGRITY);
    assert(card.map == HC_MAPS && card.pixels == NULL);

    /* Non-zero trailing padding triggers HC_INTEGRITY. */
    memcpy(bad, cards, card_bytes);
    bad[index.sectors[4] * HC_SATURN_CARD_SECTOR + HC_SATURN_CARD_READ_BYTES - 1] = 0x01u;
    assert(hc_saturn_menu_card_load(&index, 4u, read_mem_card, bad, scratch, &card) == HC_INTEGRITY);
    assert(card.map == HC_MAPS && card.pixels == NULL);
    free(bad);
}

static unsigned count_gold_pixels_row_band(const uint16_t *pixels, int y0, int y1) {
    unsigned count = 0;
    for (int y = y0; y <= y1; ++y) {
        for (int x = 0; x < HC_SATURN_MENU_WIDTH; ++x) {
            if (pixels[y * HC_SATURN_MENU_WIDTH + x] == UINT16_C(0xab7f)) ++count;
        }
    }
    return count;
}

int main(void) {
    /* Arena sized ~400 KiB so MENURING.BIN spills into SCSP Sound RAM (just like real Saturn!). */
    const size_t arena_bytes = 420u * 1024u;
    uint8_t *arena_raw = calloc(1, arena_bytes + 64u);
    assert(arena_raw != NULL);
    void *arena = (void *)(((uintptr_t)arena_raw + 31u) & ~(uintptr_t)31u);

    size_t data_sz = 0, card_sz = 0, ring_sz = 0;
    uint8_t *menudata = build_menudata(&data_sz);
    uint8_t *menucards = build_menucards(&card_sz);
    /* Resident ring capacity is ~420 KiB - (data_sz + 143 KiB pixels + 157 KiB cards + 32 KiB scratch) ~= 80 KiB. */
    uint8_t *menuring = build_menuring(&ring_sz, 90u * 1024u);

    vfiles[0] = (VirtualFile){"MENUDATA.BIN", menudata, data_sz};
    vfiles[1] = (VirtualFile){"MENUCARD.BIN", menucards, card_sz};
    vfiles[2] = (VirtualFile){"MENURING.BIN", menuring, ring_sz};

    test_mapcards_integrity(menucards, card_sz);

    HcSaturnFrontend front = {0};
    assert(hc_saturn_frontend_open(&front, arena, arena_bytes) == HC_OK);
    /* Confirm clean VDP2 state restoration on frontend open. */
    assert(vdp2_transp_disabled == 1);
    assert(vdp2_nbg1_move_calls == 1 && vdp2_nbg1_x == 0 && vdp2_nbg1_y == 0);
    assert(vdp2_prio_nbg1 == 7 && vdp2_prio_nbg0 == 0 && vdp2_displayed == JO_NBG1_SCREEN);
    /* Confirm ring actually spilled into SCSP RAM so draw_title_frame uses front.scratch! */
    assert(front.scene.resident_bytes < front.scene.bytes);
    assert(front.scene.scratch == front.scratch.data);

    HcSession session;
    HcProfile profiles[HC_HUMANS] = {{.name = "PLAYER ONE", .color = 2}, {.name = "PLAYER TWO", .color = 3}};
    for (unsigned p = 0; p < HC_HUMANS; ++p)
        assert(hc_input_make_profile(HC_PRESET_3D_PRECISION, &profiles[p].controls) == HC_OK);
    assert(hc_session_init(&session, profiles, 0) == HC_OK);

    /* Find Hang 'Em High map index (or use map 4). */
    unsigned hang_em_high = 4u;
    for (unsigned m = 0; m < HC_MAPS; ++m) {
        if (strstr(hc_maps[m].name, "HANG") || strstr(hc_maps[m].name, "Hang")) {
            hang_em_high = m;
            break;
        }
    }

    /* 1. Open Quick Battle with Hang 'Em High selected and draw it. */
    assert(hc_menu_open(&session.menu, HC_QUICK_BATTLE) == HC_OK);
    assert(hc_menu_select_map(&session.menu, (uint8_t)hang_em_high) == HC_OK);
    assert(hc_saturn_frontend_draw(&front, &session, NULL, 0u) == HC_OK);
    assert(front.card.map == hang_em_high && front.card.pixels == (const uint16_t *)front.scratch.data);
    /* Verify Hang 'Em High card pixels on screen (remember big-endian card bytes vs host uint16_t). */
    uint16_t expected_first;
    uint8_t raw_first[2];
    put_be16(raw_first, expected_card_pixel(hang_em_high, 0));
    memcpy(&expected_first, raw_first, 2);
    assert(front.pixels[27 * HC_SATURN_MENU_WIDTH + 240] == expected_first);

    /* 2. Back out to Main Menu and draw the LAST (spilled!) title ring frame,
          which overwrites front.scratch with RLE ring data! */
    assert(hc_menu_open(&session.menu, HC_MAIN) == HC_OK);
    const uint32_t spilled_frame = front.scene.frames - 1u;
    assert(hc_saturn_frontend_draw(&front, &session, NULL, spilled_frame) == HC_OK);
    /* Card cache MUST be invalidated so overwritten scratch can never be reused! */
    assert(front.card.map == HC_MAPS && front.card.pixels == NULL);

    /* 3. Return to Multiplayer -> Quick Battle with the EXACT SAME map selected! */
    assert(hc_menu_open(&session.menu, HC_MULTIPLAYER) == HC_OK);
    assert(hc_saturn_frontend_draw(&front, &session, NULL, 1u) == HC_OK);
    assert(front.card.map == HC_MAPS && front.card.pixels == NULL);

    assert(hc_menu_open(&session.menu, HC_QUICK_BATTLE) == HC_OK);
    assert(session.menu.options.map == hang_em_high);
    assert(hc_saturn_frontend_draw(&front, &session, NULL, 2u) == HC_OK);
    assert(front.card.map == hang_em_high && front.card.pixels == (const uint16_t *)front.scratch.data);
    /* Verify EVERY pixel of the 70x53 map card matches Hang 'Em High cleanly! */
    for (unsigned row = 0; row < HC_SATURN_CARD_HEIGHT; ++row) {
        for (unsigned col = 0; col < HC_SATURN_CARD_WIDTH; ++col) {
            uint8_t raw[2];
            uint16_t want;
            put_be16(raw, expected_card_pixel(hang_em_high, row * HC_SATURN_CARD_WIDTH + col));
            memcpy(&want, raw, 2);
            assert(front.pixels[(27u + row) * HC_SATURN_MENU_WIDTH + 240u + col] == want);
        }
    }

    /* 4. Verify on-screen diagnostic telemetry banner (Sxx Pxx Xxx) on failure note. */
    session.backend_status = HC_INTEGRITY;
    hc_saturn_menu_set_diag(0u, 0u, 0u);
    ++session.menu.revision;
    assert(hc_saturn_frontend_draw(&front, &session, NULL, 3u) == HC_OK);
    unsigned plain_gold = count_gold_pixels_row_band(front.pixels, 204, 220);
    assert(plain_gold > 0u);

    hc_saturn_menu_set_diag(0x01u, 0x00u, 0x82u);
    ++session.menu.revision;
    assert(hc_saturn_frontend_draw(&front, &session, NULL, 4u) == HC_OK);
    unsigned diag_gold = count_gold_pixels_row_band(front.pixels, 204, 220);
    /* "INTEGRITY S01 P00 X82" must render significantly more glyph pixels than "INTEGRITY". */
    assert(diag_gold > plain_gold);

    hc_saturn_menu_set_diag(0u, 0u, 0u);
    hc_saturn_frontend_close(&front);
    free(menudata);
    free(menucards);
    free(menuring);
    free(arena_raw);
    puts("menu_frontend_contracts: PASS");
    return 0;
}

#include <jo/jo.h>
#include <string.h>

#include "disc_io.h"
#include "muzzle_layer.h"
#ifdef HC_RENDER_PROBE_SKYBOX
#include "skybox_layer.h"
#endif
#include "scene_transaction.h"

#if defined(__GNUC__) && !defined(__clang__)
#define HC_MUZZLE_COLD __attribute__((optimize("Os"), noinline))
#define HC_MUZZLE_OS __attribute__((optimize("Os")))
#else
#define HC_MUZZLE_COLD
#define HC_MUZZLE_OS
#endif

enum {
    WEAPFX_HEADER_BYTES = 20u,
    WEAPFX_SPRITE_BYTES = 8u,
    WEAPFX_SLOTS_BYTES = 28u,
    WEAPFX_ANCHOR_BYTES = 24u,
    WEAPFX_CLUT_BYTES = 32u,
    WEAPFX_SLAB_ROW_BYTES = 128u,
    WEAPFX_MAX_SPRITES = 32u,
    WEAPFX_MAX_VRAM_BYTES = 28u * 1024u,
    MUZZLE_DEPTH_OVER_VM = 0u,
    MUZZLE_DEPTH_BEHIND_VM = 1u,
    RECENT_SHOTS = 8u,
    LATCH_MAX_AGE = HC_MUZZLE_LATCH_TICKS,
    FOLLOW_MAX_AGE_LIGHT = 3u,
    FOLLOW_MAX_AGE_HEAVY = 4u,
    FX_COMMAND_BUDGET = 3072u,
    FX_COMMAND_HEADROOM = 64u
};

typedef struct {
    uint16_t srca;
    uint16_t lut;
    uint16_t size;
    uint8_t width;
    uint8_t height;
} WeapFxSpriteSlot;

typedef struct {
    int16_t trigger_x, trigger_y;
    int16_t charge_x, charge_y;
    int16_t vent_open_x[2], vent_open_y[2];
    int16_t vent_idle_x, vent_idle_y;
    uint8_t flash_size_px;
    uint8_t charge_min_px;
    uint8_t charge_max_px;
    uint8_t has_vents;
} WeapFxAnchor;

typedef struct {
    uint32_t tick, generation;
    uint8_t weapon, variant, valid, frames_shown, min_frames;
} ShotLatch;

typedef struct {
    HcBuffer scratch;
    uint32_t sector;
    bool loaded;
} DiscWindow;

static WeapFxSpriteSlot fx_sprites[WEAPFX_MAX_SPRITES];
static WeapFxAnchor fx_anchors[2][HC_WEAPONS]; /* [layout 0=solo, 1=split][weapon] */
static uint8_t flash_first[HC_WEAPONS];
static uint8_t flash_count[HC_WEAPONS];
#ifdef HC_RENDER_PROBE_SKYBOX
/* Full flash and core have opposite horizontal flips. The third slot is charge. */
static HcSkyGlow glow_passes[HC_VIEWS][3];
#endif
static uint8_t charge_first, charge_count;
static uint8_t vent_pp_first, vent_pp_count;
static uint8_t vent_pr_first, vent_pr_count;
static uint16_t sprite_total;
static uint32_t vram_slab_bytes;
static int slab_first_sprite, slab_end_sprite;
static unsigned active_layout;
static HcEdition active_edition;
static bool weapfx_ready;

static ShotLatch shots[HC_VIEWS][RECENT_SHOTS];
static unsigned shot_head[HC_VIEWS];
static unsigned staged_pixels[HC_VIEWS];
static int16_t muzzle_offset_x[HC_VIEWS], muzzle_offset_y[HC_VIEWS];
static uint8_t vent_latch[HC_VIEWS];
static uint8_t vent_latch_wep[HC_VIEWS];

static uint16_t read_be16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static int16_t read_bes16(const uint8_t *p)
{
    return (int16_t)read_be16(p);
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)read_be16(p) << 16) | read_be16(p + 2);
}

static HC_MUZZLE_OS uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    uint32_t c = ~crc;
    for (size_t i = 0u; i < len; ++i) {
        c ^= data[i];
        for (unsigned bit = 0u; bit < 8u; ++bit)
            c = (c >> 1) ^ (UINT32_C(0xedb88320) & (0u - (c & 1u)));
    }
    return ~c;
}

static HC_MUZZLE_OS HcStatus disc_copy(HcSaturnDiscFile *file, DiscWindow *win,
                                       uint32_t byte_offset, uint8_t *dst, uint32_t len)
{
    while (len) {
        const uint32_t sec = byte_offset / HC_DISC_SECTOR_BYTES;
        const uint32_t off = byte_offset % HC_DISC_SECTOR_BYTES;
        uint32_t chunk = HC_DISC_SECTOR_BYTES - off;
        if (chunk > len) chunk = len;
        if (!win->loaded || win->sector != sec) {
            const uint32_t sec_off = sec * HC_DISC_SECTOR_BYTES;
            uint32_t read_len = HC_DISC_SECTOR_BYTES;
            if (sec_off >= file->bytes) return HC_INTEGRITY;
            if (read_len > file->bytes - sec_off) read_len = file->bytes - sec_off;
            HcBuffer view = {win->scratch.data, read_len, 0u};
            HcStatus status = hc_saturn_disc_read(file, sec_off, read_len, &view);
            if (status != HC_OK) return status;
            win->sector = sec;
            win->loaded = true;
        }
        memcpy(dst, (const uint8_t *)win->scratch.data + off, chunk);
        dst += chunk;
        byte_offset += chunk;
        len -= chunk;
    }
    return HC_OK;
}

static bool valid_dims(uint16_t w, uint16_t h)
{
    if (w < 8u || w > 64u || (w & 7u) || h < 8u || h > 64u)
        return false;
    return (((uint32_t)w * (uint32_t)h) / 2u & 31u) == 0u;
}

static HC_MUZZLE_OS HcStatus parse_header(const uint8_t hdr[WEAPFX_HEADER_BYTES], uint32_t file_bytes,
                                          uint16_t *out_sprites, uint32_t *out_slab_bytes, uint32_t *out_crc)
{
    const unsigned version = read_be16(hdr + 4);
    if (memcmp(hdr, "HCWF", 4) != 0 || (version != 1u && version != 2u))
        return HC_INTEGRITY;
    const uint16_t sprites = read_be16(hdr + 6);
    const uint32_t slab_bytes = read_be32(hdr + 8);
    const uint32_t declared_bytes = read_be32(hdr + 12);
    const uint32_t crc = read_be32(hdr + 16);
    if (!sprites || sprites > WEAPFX_MAX_SPRITES) return HC_INTEGRITY;
    if (slab_bytes < WEAPFX_SLAB_ROW_BYTES || slab_bytes > WEAPFX_MAX_VRAM_BYTES ||
        (slab_bytes & (WEAPFX_SLAB_ROW_BYTES - 1u)) != 0u)
        return HC_INTEGRITY;
    const uint32_t anchor_bytes = 2u * 2u * HC_WEAPONS * WEAPFX_ANCHOR_BYTES;
    const uint32_t expected_bytes = WEAPFX_HEADER_BYTES +
                                    (uint32_t)sprites * WEAPFX_SPRITE_BYTES +
                                    WEAPFX_SLOTS_BYTES + anchor_bytes +
                                    2u * slab_bytes + (version == 2u ? 24u : 0u);
    if (declared_bytes != file_bytes || declared_bytes != expected_bytes)
        return HC_INTEGRITY;
    *out_sprites = sprites;
    *out_slab_bytes = slab_bytes;
    *out_crc = crc;
    return HC_OK;
}

HC_MUZZLE_COLD HcStatus hc_saturn_muzzle_budget_disc(HcEdition edition, HcBuffer scratch,
                                                     size_t *bytes, unsigned *sprites)
{
    if ((unsigned)edition > HC_PC || !bytes || !sprites) return HC_INVALID_ARGUMENT;
    if (!scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES) return HC_CAPACITY;
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "WEAPFX.HCS");
    if (status != HC_OK) return status;
    uint8_t hdr[WEAPFX_HEADER_BYTES];
    DiscWindow win = {.scratch = scratch, .sector = 0u, .loaded = false};
    uint16_t spr_count = 0u;
    uint32_t slab_bytes = 0u, crc = 0u;
    if (file.bytes < WEAPFX_HEADER_BYTES) status = HC_INTEGRITY;
    if (status == HC_OK) status = disc_copy(&file, &win, 0u, hdr, sizeof(hdr));
    if (status == HC_OK) status = parse_header(hdr, file.bytes, &spr_count, &slab_bytes, &crc);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    *bytes = slab_bytes;
    *sprites = 1u;
    return HC_OK;
}

static int16_t plasma_offsets[2][3];

const int16_t *hc_saturn_plasma_offset(bool charge)
{
    unsigned i = charge ? 1u : 0u;
    return weapfx_ready && plasma_offsets[i][0] ? plasma_offsets[i] : NULL;
}

HC_MUZZLE_COLD HcStatus hc_saturn_muzzle_open(unsigned views, HcEdition edition,
                                              uint16_t weapons, HcBuffer *expansion)
{
    (void)weapons;
    (void)expansion;
    if (!views || views > HC_VIEWS || (unsigned)edition > HC_PC || weapfx_ready)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "WEAPFX.HCS");
    if (status != HC_OK) return status;

    uint8_t sector_buf[HC_DISC_SECTOR_BYTES] __attribute__((aligned(4)));
    DiscWindow win = {.scratch = {sector_buf, sizeof(sector_buf), 0u}, .sector = 0u, .loaded = false};
    uint8_t hdr[WEAPFX_HEADER_BYTES];
    uint16_t spr_count = 0u;
    uint32_t slab_bytes = 0u, expected_crc = 0u;

    if (file.bytes < WEAPFX_HEADER_BYTES) status = HC_INTEGRITY;
    if (status == HC_OK) status = disc_copy(&file, &win, 0u, hdr, sizeof(hdr));
    if (status == HC_OK) status = parse_header(hdr, file.bytes, &spr_count, &slab_bytes, &expected_crc);

    /* Stream CRC32 over entire payload [20..file_bytes) with zero heap usage. */
    if (status == HC_OK) {
        uint32_t calc_crc = 0u;
        uint32_t pos = WEAPFX_HEADER_BYTES;
        uint8_t chunk[256] __attribute__((aligned(4)));
        while (pos < file.bytes && status == HC_OK) {
            uint32_t n = file.bytes - pos;
            if (n > sizeof(chunk)) n = sizeof(chunk);
            status = disc_copy(&file, &win, pos, chunk, n);
            if (status == HC_OK) calc_crc = crc32_update(calc_crc, chunk, n);
            pos += n;
        }
        if (status == HC_OK && calc_crc != expected_crc)
            status = HC_INTEGRITY;
    }

    uint16_t spr_w[WEAPFX_MAX_SPRITES], spr_h[WEAPFX_MAX_SPRITES];
    uint16_t spr_clut_div8[WEAPFX_MAX_SPRITES], spr_pix_div8[WEAPFX_MAX_SPRITES];
    uint32_t table_pos = WEAPFX_HEADER_BYTES;

    for (unsigned i = 0u; status == HC_OK && i < spr_count; ++i) {
        uint8_t row[WEAPFX_SPRITE_BYTES];
        status = disc_copy(&file, &win, table_pos, row, sizeof(row));
        table_pos += WEAPFX_SPRITE_BYTES;
        if (status != HC_OK) break;
        const uint16_t w = read_be16(row + 0);
        const uint16_t h = read_be16(row + 2);
        const uint16_t c_div8 = read_be16(row + 4);
        const uint16_t p_div8 = read_be16(row + 6);
        const uint32_t c_off = (uint32_t)c_div8 * 8u;
        const uint32_t p_off = (uint32_t)p_div8 * 8u;
        const uint32_t p_len = ((uint32_t)w * (uint32_t)h) / 2u;
        if (!valid_dims(w, h) || (c_off & 31u) || (p_off & 31u) ||
            c_off + WEAPFX_CLUT_BYTES > slab_bytes || p_off + p_len > slab_bytes) {
            status = HC_INTEGRITY;
            break;
        }
        spr_w[i] = w;
        spr_h[i] = h;
        spr_clut_div8[i] = c_div8;
        spr_pix_div8[i] = p_div8;
    }

    uint8_t slots_raw[WEAPFX_SLOTS_BYTES];
    if (status == HC_OK) {
        status = disc_copy(&file, &win, table_pos, slots_raw, sizeof(slots_raw));
        table_pos += WEAPFX_SLOTS_BYTES;
    }
    if (status == HC_OK) {
        if (slots_raw[HC_FLAMETHROWER] != 0xffu || slots_raw[HC_WEAPONS + HC_FLAMETHROWER] != 0u)
            status = HC_INTEGRITY;
        for (unsigned w = 0u; status == HC_OK && w < HC_WEAPONS; ++w) {
            const uint8_t fst = slots_raw[w];
            const uint8_t cnt = slots_raw[HC_WEAPONS + w];
            if (cnt) {
                if ((unsigned)fst + cnt > spr_count) status = HC_INTEGRITY;
            } else if (fst != 0xffu) {
                status = HC_INTEGRITY;
            }
        }
        for (unsigned k = 0u; status == HC_OK && k < 3u; ++k) {
            const uint8_t fst = slots_raw[2u * HC_WEAPONS + k * 2u];
            const uint8_t cnt = slots_raw[2u * HC_WEAPONS + k * 2u + 1u];
            if (!cnt || (unsigned)fst + cnt > spr_count) status = HC_INTEGRITY;
        }
    }

    int16_t parsed_offsets[2][3] = {{0}};
    if (status == HC_OK && read_be16(hdr + 4) == 2u) {
        uint8_t markers[24];
        status = disc_copy(&file, &win, file.bytes - sizeof(markers), markers, sizeof(markers));
        for (unsigned i = 0; status == HC_OK && i < 12u; ++i) {
            int16_t value = read_bes16(markers + i * 2u);
            if (value == INT16_MIN || (!(i % 3u) && value <= 0)) status = HC_INTEGRITY;
            if (i / 6u == (unsigned)edition) parsed_offsets[(i / 3u) % 2u][i % 3u] = value;
        }
    }
    WeapFxAnchor parsed_anchors[2][HC_WEAPONS];
    const uint32_t ed_anchor_bytes = 2u * HC_WEAPONS * WEAPFX_ANCHOR_BYTES;
    const uint32_t anchor_offset = table_pos + (uint32_t)edition * ed_anchor_bytes;
    for (unsigned lay = 0u; status == HC_OK && lay < 2u; ++lay) {
        for (unsigned w = 0u; status == HC_OK && w < HC_WEAPONS; ++w) {
            uint8_t ar[WEAPFX_ANCHOR_BYTES];
            const uint32_t off = anchor_offset + (lay * HC_WEAPONS + w) * WEAPFX_ANCHOR_BYTES;
            status = disc_copy(&file, &win, off, ar, sizeof(ar));
            if (status != HC_OK) break;
            parsed_anchors[lay][w] = (WeapFxAnchor){
                .trigger_x = read_bes16(ar + 0),
                .trigger_y = read_bes16(ar + 2),
                .charge_x = read_bes16(ar + 4),
                .charge_y = read_bes16(ar + 6),
                .vent_open_x = {read_bes16(ar + 8), read_bes16(ar + 12)},
                .vent_open_y = {read_bes16(ar + 10), read_bes16(ar + 14)},
                .vent_idle_x = read_bes16(ar + 16),
                .vent_idle_y = read_bes16(ar + 18),
                .flash_size_px = ar[20],
                .charge_min_px = ar[21],
                .charge_max_px = ar[22],
                .has_vents = ar[23]
            };
        }
    }

    const uint32_t slab_table_start = table_pos + 2u * ed_anchor_bytes;
    const uint32_t slab_disc_off = slab_table_start + (uint32_t)edition * slab_bytes;
    const uint32_t slab_h = slab_bytes / WEAPFX_SLAB_ROW_BYTES;
    int first_id = jo_sprite_count();
    uint16_t base_adr = 0u;

    if (status == HC_OK) {
        if (!slab_h || slab_h > 511u || jo_sprite_free_memory() < slab_bytes) {
            status = HC_CAPACITY;
        } else {
            const jo_img slab = {.width = 64u, .height = (unsigned short)slab_h, .data = NULL};
            int id = jo_sprite_add(&slab);
            if (id < 0) {
                status = HC_CAPACITY;
            } else {
                base_adr = __jo_sprite_def[id].adr;
                const uintptr_t vram_base = JO_VDP1_VRAM + 8u * (uintptr_t)base_adr;
                uint32_t copied = 0u;
                uint8_t dma_buf[512] __attribute__((aligned(4)));
                while (copied < slab_bytes && status == HC_OK) {
                    uint32_t n = slab_bytes - copied;
                    if (n > sizeof(dma_buf)) n = sizeof(dma_buf);
                    status = disc_copy(&file, &win, slab_disc_off + copied, dma_buf, n);
                    if (status == HC_OK)
                        jo_dma_copy(dma_buf, (void *)(vram_base + copied), n);
                    copied += n;
                }
            }
        }
    }
    hc_saturn_disc_close(&file);

    if (status != HC_OK) {
        if (jo_sprite_count() != first_id)
            jo_sprite_free_from(first_id);
        return status;
    }

    for (unsigned i = 0u; i < spr_count; ++i) {
        fx_sprites[i] = (WeapFxSpriteSlot){
            .srca = (uint16_t)(base_adr + spr_pix_div8[i]),
            .lut = (uint16_t)(base_adr + spr_clut_div8[i]),
            .size = (uint16_t)(((unsigned)spr_w[i] / 8u) << 8 | spr_h[i]),
            .width = (uint8_t)spr_w[i],
            .height = (uint8_t)spr_h[i]
        };
    }
    memcpy(flash_first, slots_raw, HC_WEAPONS);
    memcpy(flash_count, slots_raw + HC_WEAPONS, HC_WEAPONS);
    charge_first = slots_raw[2u * HC_WEAPONS + 0u];
    charge_count = slots_raw[2u * HC_WEAPONS + 1u];
    vent_pp_first = slots_raw[2u * HC_WEAPONS + 2u];
    vent_pp_count = slots_raw[2u * HC_WEAPONS + 3u];
    vent_pr_first = slots_raw[2u * HC_WEAPONS + 4u];
    vent_pr_count = slots_raw[2u * HC_WEAPONS + 5u];
    memcpy(plasma_offsets, parsed_offsets, sizeof(plasma_offsets));
    memcpy(fx_anchors, parsed_anchors, sizeof(fx_anchors));
    sprite_total = spr_count;
    vram_slab_bytes = slab_bytes;
    slab_first_sprite = first_id;
    slab_end_sprite = jo_sprite_count();
    active_layout = views - 1u;
    active_edition = edition;
    weapfx_ready = true;
    memset(shots, 0, sizeof(shots));
    memset(shot_head, 0, sizeof(shot_head));
    memset(staged_pixels, 0, sizeof(staged_pixels));
    memset(muzzle_offset_x, 0, sizeof(muzzle_offset_x));
    memset(muzzle_offset_y, 0, sizeof(muzzle_offset_y));
    memset(vent_latch, 0, sizeof(vent_latch));
    memset(vent_latch_wep, 0, sizeof(vent_latch_wep));
    return HC_OK;
}

HC_MUZZLE_COLD void hc_saturn_muzzle_close(void)
{
    if (weapfx_ready && jo_sprite_count() == slab_end_sprite)
        jo_sprite_free_from(slab_first_sprite);
    weapfx_ready = false;
    sprite_total = 0u;
    vram_slab_bytes = 0u;
    slab_first_sprite = slab_end_sprite = 0;
    memset(fx_sprites, 0, sizeof(fx_sprites));
    memset(fx_anchors, 0, sizeof(fx_anchors));
    memset(flash_first, 0xff, sizeof(flash_first));
    memset(flash_count, 0, sizeof(flash_count));
    charge_first = charge_count = 0u;
    vent_pp_first = vent_pp_count = 0u;
    vent_pr_first = vent_pr_count = 0u;
    memset(shots, 0, sizeof(shots));
    memset(shot_head, 0, sizeof(shot_head));
    memset(staged_pixels, 0, sizeof(staged_pixels));
    memset(muzzle_offset_x, 0, sizeof(muzzle_offset_x));
    memset(muzzle_offset_y, 0, sizeof(muzzle_offset_y));
    memset(vent_latch, 0, sizeof(vent_latch));
    memset(vent_latch_wep, 0, sizeof(vent_latch_wep));
}

bool hc_saturn_muzzle_ready(void)
{
    return weapfx_ready;
}

uint16_t hc_saturn_muzzle_weapon_mask(void)
{
    if (!weapfx_ready) return 0u;
    uint16_t mask = 0u;
    for (unsigned w = 0u; w < HC_WEAPONS; ++w)
        if (w != HC_FLAMETHROWER && flash_count[w] > 0u)
            mask |= (uint16_t)(1u << w);
    return mask;
}

void hc_saturn_muzzle_record(unsigned view, unsigned weapon, uint32_t tick, uint32_t generation)
{
    if (view >= HC_VIEWS || !weapfx_ready || weapon >= HC_WEAPONS ||
        weapon == HC_FLAMETHROWER || !flash_count[weapon])
        return;
    /* Retire already-shown flashes for this weapon so rapid fire never queues stale echoes. */
    for (unsigned i = 0u; i < RECENT_SHOTS; ++i) {
        ShotLatch *prev = &shots[view][i];
        if (prev->valid && prev->weapon == weapon && prev->frames_shown > 0u)
            prev->valid = 0u;
    }
    const unsigned serial = shot_head[view]++;
    const uint8_t min_f = (weapon == HC_ROCKET_LAUNCHER || weapon == HC_FUEL_ROD ||
                           weapon == HC_SHOTGUN || weapon == HC_SNIPER_RIFLE) ? 3u : 2u;
    shots[view][serial % RECENT_SHOTS] = (ShotLatch){
        .tick = tick,
        .generation = generation,
        .weapon = (uint8_t)weapon,
        .variant = (uint8_t)(serial % flash_count[weapon]),
        .valid = 1u,
        .frames_shown = 0u,
        .min_frames = min_f
    };
}

void hc_saturn_muzzle_reset(unsigned view)
{
    if (view < HC_VIEWS) {
        memset(shots[view], 0, sizeof(shots[view]));
        vent_latch[view] = 0u;
    }
}

void hc_saturn_muzzle_set_offset(unsigned view, int16_t dx, int16_t dy)
{
    if (view < HC_VIEWS) {
        muzzle_offset_x[view] = dx;
        muzzle_offset_y[view] = dy;
    }
}

static bool shot_active(const ShotLatch *s, unsigned weapon, uint32_t tick, uint32_t generation)
{
    if (!s->valid || s->weapon != weapon || s->generation != generation)
        return false;
    if (tick < s->tick)
        return false;
    const uint32_t age = tick - s->tick;
    if (s->frames_shown == 0u)
        return age < LATCH_MAX_AGE;
    if (s->frames_shown >= s->min_frames)
        return false;
    const uint32_t follow_max = (s->min_frames >= 3u) ? FOLLOW_MAX_AGE_HEAVY : FOLLOW_MAX_AGE_LIGHT;
    return age < follow_max;
}

static bool pose_allows_flash(unsigned pose, bool allow_reload_latch)
{
    if (pose == HC_FP_FIRE || pose == HC_FP_IDLE || pose == HC_FP_SECONDARY_FIRE ||
        pose == HC_FP_OVERCHARGED || pose == HC_FP_OVERHEATING ||
        pose == HC_FP_OVERHEATED || pose == HC_FP_OVERHEATED_RECOIL)
        return true;
    if (allow_reload_latch &&
        (pose == HC_FP_RELOAD_EMPTY || pose == HC_FP_RELOAD_FULL || pose == HC_FP_RELOAD_ENTER))
        return true;
    return false;
}

unsigned hc_saturn_muzzle_firing(unsigned view, unsigned weapon, uint32_t tick, uint32_t generation)
{
    if (view >= HC_VIEWS || !weapfx_ready || weapon >= HC_WEAPONS ||
        weapon == HC_FLAMETHROWER || !flash_count[weapon])
        return 0u;
    for (unsigned i = 0u; i < RECENT_SHOTS; ++i)
        if (shot_active(&shots[view][i], weapon, tick, generation))
            return 1u;
    return 0u;
}

static HC_MUZZLE_OS HcStatus stage_clut4_sprite(
    const jo_vdp1_window *w, unsigned sprite_idx, int cx, int cy,
    int draw_w, int draw_h, bool h_flip, bool v_flip, bool half_transparent, uint16_t sort_key)
{
    if (sprite_idx >= sprite_total || draw_w < 2 || draw_h < 2)
        return HC_OK;
    if (hc_saturn_scene_command_mark() + FX_COMMAND_HEADROOM >= FX_COMMAND_BUDGET)
        return HC_OK;
    const int x0 = cx - (draw_w >> 1);
    const int y0 = cy - (draw_h >> 1);
    const int x1 = x0 + draw_w - 1;
    const int y1 = y0 + draw_h - 1;
    if (x1 < w->left || x0 > w->right || y1 < w->top || y0 > w->bottom)
        return HC_OK;
    const int xa = x0 - w->origin_x, ya = y0 - w->origin_y;
    const int xc = x1 - w->origin_x, yc = y1 - w->origin_y;
    if (xa < -1024 || xc > 1023 || ya < -1024 || yc > 1023)
        return HC_OK;
    const WeapFxSpriteSlot *spr = &fx_sprites[sprite_idx];
#ifdef HC_RENDER_PROBE_SKYBOX
    if (sort_key == MUZZLE_DEPTH_BEHIND_VM && half_transparent &&
        draw_w == draw_h && draw_w <= 255 && hc_saturn_skybox_active()) {
        const unsigned v = (unsigned)__jo_vdp1_current_window;
        if (v >= HC_VIEWS) return HC_INVALID_ARGUMENT;
        const bool charge = sprite_idx >= charge_first && sprite_idx < (unsigned)charge_first + charge_count;
        HcSkyGlow *g = &glow_passes[v][charge ? 2u : (unsigned)h_flip];
        *g = (HcSkyGlow){(int16_t)x0,(int16_t)y0,spr->srca,spr->lut,
                          (uint8_t)draw_w,(uint8_t)draw_h,spr->width,spr->height,h_flip,v_flip};
        return hc_saturn_scene_paint(hc_sky_paint_glow, g, sort_key);
    }
#endif

    uint16_t ctrl = JO_VDP1_CMD_SCALED_SPRITE;
    if (h_flip) ctrl |= JO_VDP1_H_FLIP;
    if (v_flip) ctrl |= 0x0020u; /* VDP1 V-flip bit */
    uint16_t pmod = (uint16_t)(JO_VDP1_COLOR_MODE_16_LOOKUP | JO_VDP1_END_CODE_DISABLE |
                               JO_VDP1_WINDOW_IN);
    if (half_transparent)
        pmod |= JO_VDP1_COLOR_CALC_HALF_TRANSPARENT;
    const jo_vdp1_command cmd = {
        .ctrl = ctrl,
        .pmod = pmod,
        .colr = spr->lut,
        .srca = spr->srca,
        .size = spr->size,
        .xa = (short)xa, .ya = (short)ya,
        .xc = (short)xc, .yc = (short)yc
    };
    return hc_saturn_scene_append(&cmd, sort_key);
}

HC_MUZZLE_OS HcStatus hc_saturn_muzzle_stage(unsigned view, unsigned weapon, HcFpPose pose,
                                             uint32_t tick, uint32_t generation)
{
    if (view >= HC_VIEWS) return HC_INVALID_ARGUMENT;
    staged_pixels[view] = 0u;
    if (!weapfx_ready || weapon >= HC_WEAPONS || weapon == HC_FLAMETHROWER || !flash_count[weapon])
        return HC_OK;
    if (__jo_vdp1_current_window != (int)view)
        return HC_OK;

    bool has_unshown = false;
    for (unsigned i = 0u; i < RECENT_SHOTS; ++i) {
        const ShotLatch *s = &shots[view][i];
        if (s->valid && s->weapon == weapon && s->generation == generation &&
            s->frames_shown == 0u && tick >= s->tick && (tick - s->tick) < LATCH_MAX_AGE) {
            has_unshown = true;
            break;
        }
    }
    if (!pose_allows_flash((unsigned)pose, has_unshown)) {
        for (unsigned i = 0u; i < RECENT_SHOTS; ++i) {
            if (shots[view][i].valid && shots[view][i].frames_shown > 0u)
                shots[view][i].valid = 0u;
        }
        return HC_OK;
    }

    const jo_vdp1_window *w = &__jo_vdp1_windows[view];
    const int baked_h = active_layout ? 112 : 224;
    const int x0 = w->left - (320 - (w->right - w->left + 1)) / 2 + (int)muzzle_offset_x[view];
    const int y0 = w->bottom + 1 - baked_h + (int)muzzle_offset_y[view];
    const WeapFxAnchor *anc = &fx_anchors[active_layout][weapon];
    const int cx = x0 + (int)anc->trigger_x;
    const int cy = y0 + (int)anc->trigger_y;

    const unsigned head = shot_head[view];
    bool staged_one = false;
    for (unsigned step = 0u; step < RECENT_SHOTS; ++step) {
        ShotLatch *s = &shots[view][(head - 1u - step) % RECENT_SHOTS];
        if (!shot_active(s, weapon, tick, generation))
            continue;
        if (!staged_one) {
            int sz = anc->flash_size_px ? (int)anc->flash_size_px : (active_layout ? 28 : 48);
            if (s->frames_shown == 1u) sz = (sz * 3) / 4;
            else if (s->frames_shown >= 2u) sz = (sz * 5) / 9;
            if (sz < 8) sz = 8;
            const unsigned spr_idx = (unsigned)flash_first[weapon] + (s->variant % flash_count[weapon]);
            const bool hf = ((s->variant + s->frames_shown) & 1u) != 0u;
            const bool oriented = (weapon == HC_PISTOL || weapon == HC_SNIPER_RIFLE);
            const bool vf = oriented ? false : (((s->tick + s->frames_shown) & 2u) != 0u);
            /* Sort key = MUZZLE_DEPTH_BEHIND_VM (1u): draws after 3D world/actors/tracers
               and strictly BEHIND the 1P viewmodel (key 0u) so the barrel/prongs naturally
               occlude the rear edge of the flash. Use luminous
               CLUT4 palette; frame 0 adds a smaller inner core pass for incandescent 75% core. */
            HcStatus st = stage_clut4_sprite(w, spr_idx, cx, cy, sz, sz, hf, vf, true,
                                             MUZZLE_DEPTH_BEHIND_VM);
            if (st != HC_OK) return st;
            if (s->frames_shown == 0u) {
                int core_sz = (sz * 56) / 100;
                if (core_sz < 8) core_sz = 8;
                st = stage_clut4_sprite(w, spr_idx, cx, cy, core_sz, core_sz, !hf, vf, true,
                                        MUZZLE_DEPTH_BEHIND_VM);
                if (st != HC_OK) return st;
            }
            staged_pixels[view] = (unsigned)(sz * sz);
            staged_one = true;
        }
        if (s->frames_shown < 255u)
            ++s->frames_shown;
    }
    return HC_OK;
}

static unsigned local_heat_u8(uint32_t heat)
{
    const uint32_t one = UINT32_C(1) << 24;
    if (heat >= one) return 255u;
    return (unsigned)(((uint64_t)heat * 255u + (one >> 1)) >> 24);
}

static unsigned local_charge_u8(const HcMatch *match, const HcMatchWeapon *weapon)
{
    if (!weapon || !weapon->charge_ticks) return 0u;
    if (!match || !match->config.rules || !match->config.rules->plasma_trigger) return 0u;
    const unsigned warmup = match->config.rules->plasma_trigger->charge_ticks;
    if (!warmup) return 255u;
    const unsigned held = weapon->charge_ticks - 1u;
    return held >= warmup ? 255u : (held * 255u + warmup / 2u) / warmup;
}

HC_MUZZLE_OS HcStatus hc_saturn_muzzle_stage_plasma_fx(const HcMatch *match, HcEdition edition,
                                                       unsigned views, unsigned view, HcFpPose pose)
{
    (void)edition;
    if (!match || !views || views > HC_VIEWS || view >= views ||
        __jo_vdp1_current_window != (int)view)
        return HC_INVALID_ARGUMENT;
    if (!weapfx_ready) return HC_OK;

    const HcMatchActor *actor = &match->actors[view];
    if (!actor->alive || actor->zoom_level > 0u || actor->active_weapon >= 2u) {
        vent_latch[view] = 0u;
        return HC_OK;
    }
    const HcMatchWeapon *weapon = &actor->weapons[actor->active_weapon];
    if (vent_latch_wep[view] != weapon->id) {
        vent_latch[view] = 0u;
        vent_latch_wep[view] = weapon->id;
    }
    if (weapon->id != HC_PLASMA_PISTOL && weapon->id != HC_PLASMA_RIFLE && weapon->id != HC_FUEL_ROD)
        return HC_OK;

    const unsigned lay = views - 1u;
    const bool split = lay != 0u;
    const jo_vdp1_window *w = &__jo_vdp1_windows[view];
    const int baked_h = split ? 112 : 224;
    const int x0 = w->left - (320 - (w->right - w->left + 1)) / 2 + (int)muzzle_offset_x[view];
    const int y0 = w->bottom + 1 - baked_h + (int)muzzle_offset_y[view];
    const WeapFxAnchor *anc = &fx_anchors[lay][weapon->id];

    HcStatus st = HC_OK;

    /* 1. Plasma Pistol owned charge c energy glow between front prongs scaling with charge_ticks. */
    const bool charge_pose = (pose == HC_FP_IDLE || pose == HC_FP_OVERCHARGED ||
                              pose == HC_FP_FIRE);
    if (weapon->id == HC_PLASMA_PISTOL && weapon->charge_ticks > 0u && !weapon->overheated &&
        charge_pose && charge_count > 0u) {
        unsigned chg = local_charge_u8(match, weapon);
        if (chg < 24u) chg = 24u;
        const int min_px = anc->charge_min_px ? (int)anc->charge_min_px : (split ? 10 : 14);
        const int max_px = anc->charge_max_px > min_px ? (int)anc->charge_max_px : (split ? 26 : 40);
        const int pulse = (chg >= 210u) ? (int)((match->tick & 3u) * (split ? 1u : 2u)) : (int)((match->tick >> 1) & 1u);
        const int sz = min_px + (int)(((uint32_t)(max_px - min_px) * chg) / 255u) + pulse;
        const int jx = (chg >= 160u) ? ((match->tick & 1u) ? 1 : -1) : 0;
        const int jy = (chg >= 210u) ? (((match->tick >> 1) & 1u) ? -1 : 1) : 0;
        const unsigned c_idx = (unsigned)charge_first + ((match->tick >> 1) % charge_count);
        st = stage_clut4_sprite(w, c_idx, x0 + (int)anc->charge_x + jx, y0 + (int)anc->charge_y + jy,
                                sz, sz, (match->tick & 2u) != 0u, (match->tick & 4u) != 0u, true,
                                MUZZLE_DEPTH_BEHIND_VM);
        if (st != HC_OK) return st;
    }

    /* 2. Owned plasma vent steam sprites anchored to open side vents (Plasma Pistol, Plasma Rifle, Fuel Rod). */
    const unsigned heat_u8 = local_heat_u8(weapon->heat);
    const bool open_cowl = (pose == HC_FP_OVERHEATED || pose == HC_FP_OVERHEATING ||
                            pose == HC_FP_OVERHEATED_EXIT || pose == HC_FP_OVERHEATED_RECOIL);
    if (weapon->overheated)
        vent_latch[view] = 5u;
    else if (weapon->id == HC_PLASMA_RIFLE && heat_u8 >= 160u)
        vent_latch[view] = 4u;
    else if (vent_latch[view] > 0u)
        --vent_latch[view];

    const bool venting = weapon->overheated || vent_latch[view] > 0u ||
                         (weapon->id == HC_PLASMA_RIFLE && heat_u8 >= 96u) ||
                         (weapon->id == HC_PLASMA_PISTOL && !weapon->charge_ticks && heat_u8 >= 84u);
    if (!venting || !anc->has_vents)
        return HC_OK;

    const uint8_t v_first = (weapon->id == HC_PLASMA_RIFLE) ? vent_pr_first : vent_pp_first;
    const uint8_t v_count = (weapon->id == HC_PLASMA_RIFLE) ? vent_pr_count : vent_pp_count;
    if (!v_count) return HC_OK;

    const unsigned puffs = weapon->overheated ? 4u : (vent_latch[view] > 0u ? 3u : 2u);
    const int max_rise = split ? 20 : 38;
    const int base_sz = split ? 10 : 16;
    const int grow_sz = split ? 8 : 14;

    for (unsigned k = 0u; k < puffs && st == HC_OK; ++k) {
        const unsigned phase = (match->tick * 2u + k * 8u) & 31u;
        const int bx = open_cowl ? (int)anc->vent_open_x[k & 1u] : (int)anc->vent_idle_x;
        const int by = open_cowl ? (int)anc->vent_open_y[k & 1u] : (int)anc->vent_idle_y;
        const int rise = (int)((phase * (unsigned)max_rise) >> 5);
        const int drift = ((k & 1u) ? 1 : -1) * (int)((phase * (split ? 5u : 9u)) >> 5);
        const int sz = base_sz + (int)((phase * (unsigned)grow_sz) >> 5);
        const unsigned frame = (phase * (unsigned)v_count) >> 5;
        const unsigned spr_idx = (unsigned)v_first + (frame < v_count ? frame : (v_count - 1u));
        st = stage_clut4_sprite(w, spr_idx, x0 + bx + drift, y0 + by - rise,
                                sz, sz, (k & 1u) != 0u, false, true, MUZZLE_DEPTH_OVER_VM);
    }
    return st;
}

bool hc_saturn_muzzle_get_3p_sprite(unsigned weapon, unsigned variant,
                                    uint16_t *srca, uint16_t *size, uint16_t *colr)
{
    if (!weapfx_ready || weapon >= HC_WEAPONS || weapon == HC_FLAMETHROWER ||
        !flash_count[weapon] || !srca || !size || !colr)
        return false;
    const unsigned idx = (unsigned)flash_first[weapon] + (variant % flash_count[weapon]);
    if (idx >= sprite_total) return false;
    const WeapFxSpriteSlot *spr = &fx_sprites[idx];
    *srca = spr->srca;
    *size = spr->size;
    *colr = spr->lut;
    return true;
}

unsigned hc_saturn_muzzle_pixels(unsigned view)
{
    return view < HC_VIEWS ? staged_pixels[view] : 0u;
}

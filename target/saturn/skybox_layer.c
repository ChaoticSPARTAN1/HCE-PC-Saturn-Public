#include "skybox_layer.h"
#include "disc_io.h"
#include "scene_transaction.h"
#include "hc/map_bank.h"

#include <jo/jo.h>
#include <string.h>

enum {
    SKY_HEADER_BYTES = 28,
    SKY_ENTRY_BYTES = 12,
    SKY_MAX_SKIES = 16,
    SKY_NONE = 0xFF,
    SKY_WIDTH = 512,
    SKY_HEIGHT = 256,
    /* Leave one scanline for NBG0 sampling at the lower bitmap edge. */
    SKY_LAST_ROW = SKY_HEIGHT - 2,
    SKY_PALETTE_COLORS = 256,
    SKY_PALETTE_BYTES = SKY_PALETTE_COLORS * 2,
    SKY_PIXEL_BYTES = SKY_WIDTH * SKY_HEIGHT,
    SKY_ENTRY_TOTAL_BYTES = SKY_PALETTE_BYTES + SKY_PIXEL_BYTES,
    SKY_HORIZON_ROW = 168,
    /* VDP2 NBG0 hardware layout: Bank B0 = 512x256 8-bit bitmap (128 KB),
       Bank B1 + 0x8000 = LSTA0 line scroll table (224 lines * 8 B = 1,792 B),
       CRAM offset +256 (0x25F00200) = 256 RGB555 colors. */
    SKY_VRAM_BITMAP_ADDR = JO_VDP2_VRAM + 0x40000u,
    SKY_VRAM_LSTA_OFFSET = 0x68000u,
    SKY_VRAM_LSTA_ADDR = JO_VDP2_VRAM + SKY_VRAM_LSTA_OFFSET,
    SKY_CRAM_BANK1_ADDR = JO_VDP2_CRAM + 0x200u,
    /* Zoom step in Q16.16: 0.4375 horiz (~98 deg FOV across 320px),
       0.55 vert (~61.5 deg FOV across 224px). */
    SKY_ZMX_Q16 = 0x7000,
    SKY_ZMY_Q16 = 0x8CCC
};

typedef struct {
    int16_t left, top, right, bottom, center_x, center_y;
} SkyWindow;

volatile uint32_t hc_skybox_probe[4];

static volatile bool sky_active;
static uint8_t sky_current_id = SKY_NONE;
static volatile uint8_t sky_views = 1u;
static SkyWindow sky_windows[HC_VIEWS];
static SkyWindow sky_staged_windows[HC_VIEWS];
static uint16_t sky_staged_yaws[HC_VIEWS];
static int16_t sky_staged_pitches[HC_VIEWS];
static volatile uint32_t sky_pending_tag;
static volatile uint8_t sky_staged_views = 1u;
static volatile uint8_t sky_dirty;

static struct { uint16_t yaw; int16_t pitch; } paint_camera[HC_VIEWS];

void hc_sky_paint_camera(unsigned view, uint16_t yaw, int16_t pitch)
{
    if (view < HC_VIEWS) {
        paint_camera[view].yaw = yaw;
        paint_camera[view].pitch = pitch;
    }
}

/* VDP1 sees clear pixels where NBG0 will display the panorama. Read only the
   source texels underneath luminous ink, using the same scroll as write_lsta. */
uint16_t hc_sky_paint_pixel(const jo_vdp1_window *w, int x, int y)
{
    if (!sky_active) return 0;
    const unsigned v = w->top == __jo_vdp1_windows[0].top ? 0u : 1u;
    const unsigned center = (0u - (unsigned)paint_camera[v].yaw) << 9;
    const unsigned col = ((center + (unsigned)((x - w->center_x) * SKY_ZMX_Q16)) >> 16) & 511u;
    /* The line-scroll data for the displayed framebuffer starts one scanline earlier. */
    int row = ((SKY_HORIZON_ROW << 16) - (int)paint_camera[v].pitch * 720 +
               (y - 1 - w->center_y) * SKY_ZMY_Q16) >> 16;
    if (row < 0) row = 0;
    if (row > SKY_LAST_ROW) row = SKY_LAST_ROW;
    const volatile uint16_t *bitmap = (const volatile uint16_t *)SKY_VRAM_BITMAP_ADDR;
    const volatile uint16_t *palette = (const volatile uint16_t *)SKY_CRAM_BANK1_ADDR;
    const unsigned pair = bitmap[(unsigned)row * 256u + (col >> 1)];
    return palette[(col & 1u) ? pair & 255u : pair >> 8] | 0x8000u;
}

/* Match the normal half-transparent pass over VDP1. Where the destination
   is clear, add the luminous CLUT texel to the underlying panorama. */
__attribute__((optimize("Os"))) HcStatus hc_sky_paint_glow(void *context, const jo_vdp1_window *w)
{
    const HcSkyGlow *g = context;
    const volatile uint16_t *image = (const volatile uint16_t *)(JO_VDP1_VRAM + 8u * (uintptr_t)g->srca);
    const volatile uint16_t *lut = (const volatile uint16_t *)(JO_VDP1_VRAM + 8u * (uintptr_t)g->lut);
    volatile uint16_t *fb = (volatile uint16_t *)JO_VDP1_FB;
    const unsigned dx = ((unsigned)g->tex_width << 16) / g->width;
    const unsigned dy = ((unsigned)g->tex_height << 16) / g->height;
    const int x0 = g->left < w->left ? w->left : g->left;
    const int y0 = g->top < w->top ? w->top : g->top;
    int right = g->left + g->width, bottom = g->top + g->height;
    if (right > w->right + 1) right = w->right + 1;
    if (bottom > w->bottom + 1) bottom = w->bottom + 1;
    const unsigned u0 = dx * (unsigned)(x0 - g->left) + (dx >> 1);
    unsigned v = dy * (unsigned)(y0 - g->top) + (dy >> 1);
    for (int y = y0; y < bottom; ++y, v += dy) {
        unsigned sy = v >> 16;
        if (g->flip_y) sy = g->tex_height - 1u - sy;
        const volatile uint16_t *row = image + sy * (g->tex_width >> 2);
        /* Each packed word covers four adjacent texels. */
        unsigned prev = ~0u, packed = 0u;
        unsigned u = u0;
        for (int x = x0; x < right; ++x, u += dx) {
            unsigned sx = u >> 16;
            if (g->flip_x) sx = g->tex_width - 1u - sx;
            if ((sx >> 2) != prev) {
                prev = sx >> 2;
                packed = row[prev];
            }
            const unsigned index = (packed >> (12u - 4u * (sx & 3u))) & 15u;
            if (!index) continue;
            const unsigned ink = lut[index];
            if (!(ink & 0x7fffu)) continue;
            volatile uint16_t *dst = fb + 512u * (unsigned)y + x;
            const unsigned old = *dst;
            if (old) {
                if (old & 0x8000u)
                    *dst = (uint16_t)(0x8000u | (((old & 0x7bdeu) + (ink & 0x7bdeu)) >> 1));
                continue;
            }
            const unsigned sky = hc_sky_paint_pixel(w,x,y);
            unsigned r = (sky & 31u) + (ink & 31u);
            unsigned green = (sky & 992u) + (ink & 992u);
            unsigned b = (sky & 31744u) + (ink & 31744u);
            *dst = (uint16_t)(0x8000u | (r > 31u ? 31u : r) |
                    (green > 992u ? 992u : green) | (b > 31744u ? 31744u : b));
        }
    }
    return HC_OK;
}

static SkyWindow capture_window(const jo_vdp1_window *w)
{
    return (SkyWindow){w->left, w->top, w->right, w->bottom, w->center_x, w->center_y};
}

static __attribute__((noinline)) void write_lsta(unsigned views, const uint16_t yaws[HC_VIEWS],
                       const int16_t pitches[HC_VIEWS], const SkyWindow windows[HC_VIEWS])
{
    volatile uint32_t *lsta = (volatile uint32_t *)SKY_VRAM_LSTA_ADDR;
    for (unsigned v = 0u; v < views; ++v) {
        const SkyWindow *win = &windows[v];
        int top = win->top;
        int bottom = win->bottom;
        if (top < 0) top = 0;
        if (bottom >= JO_TV_HEIGHT) bottom = JO_TV_HEIGHT - 1;
        if (top > bottom) continue;

        /* Map Halo yaw (0..65535 CCW) -> panorama column (0..511 CW) in Q16.16. */
        const uint32_t cw_yaw = (65536u - (uint32_t)yaws[v]) & 0xFFFFu;
        const int32_t center_x_q16 = (int32_t)(cw_yaw << 9);
        const int32_t left_x_q16 = (center_x_q16 - (int32_t)win->center_x * SKY_ZMX_Q16) & 0x01FFFFFF;

        /* Map Halo pitch (-16384..+16384 = -90..+90 deg) -> panorama row (2.0 rows/deg).
           Positive pitch looks upward toward row 0. */
        const int32_t center_y_q16 = (SKY_HORIZON_ROW << 16) - (int32_t)pitches[v] * 720;
        int32_t row_q16 = center_y_q16 + (top - win->center_y) * SKY_ZMY_Q16;

        for (int y = top; y <= bottom; ++y) {
            int32_t clamped = row_q16;
            if (clamped < 0) clamped = 0;
            else if (clamped > (SKY_LAST_ROW << 16)) clamped = (SKY_LAST_ROW << 16);
            lsta[(unsigned)y * 2u + 0u] = (uint32_t)left_x_q16;
            lsta[(unsigned)y * 2u + 1u] = (uint32_t)clamped;
            row_q16 += SKY_ZMY_Q16;
        }
    }
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)be16(p) << 16) | be16(p + 2);
}

static uint32_t crc32_step(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

bool hc_saturn_skybox_active(void)
{
    return sky_active;
}

void hc_saturn_skybox_close(void)
{
    unsigned saved = __jo_core_disable_interrupts();
    const bool was_active = sky_active;
    sky_active = false;
    sky_current_id = SKY_NONE;
    sky_views = 1u;
    sky_staged_views = 1u;
    sky_pending_tag = 0u;
    sky_dirty = 0u;
    hc_skybox_probe[0] = 0u;
    hc_skybox_probe[1] = SKY_NONE;
    if (was_active) {
        /* VDP2 control registers are write-only on Saturn hardware: write exact
           Jo Engine defaults (NBG1 32K bitmap + NBG0 cell mode in Bank B1)
           without RMW, including Bank B cycle pattern registers. */
        JO_VDP2_WCTLA = 0x0000u;
        JO_VDP2_SCRCTL = 0x0000u;
        JO_VDP2_CRAOFA = 0x0000u;
        JO_VDP2_MPOFN = 0x0000u;
        JO_VDP2_CHCTLA = 0x3210u;
        JO_VDP2_CYCB0L = 0xFFFFu;
        JO_VDP2_CYCB0U = 0xEEEEu;
        JO_VDP2_CYCB1L = 0x04FFu;
        JO_VDP2_CYCB1U = 0xEEEEu;
        JO_VDP2_ZMXIN0 = 1u;
        JO_VDP2_ZMXDN0 = 0u;
        JO_VDP2_ZMYIN0 = 1u;
        JO_VDP2_ZMYDN0 = 0u;
    }
    __jo_core_restore_interrupts(saved);
}

HcStatus hc_saturn_skybox_open(unsigned map, HcBuffer scratch)
{
    hc_saturn_skybox_close();
    if (map >= HC_MAPS || !scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES)
        return HC_INVALID_ARGUMENT;

    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "SKYBOX.HCB");
    if (status == HC_MISSING_SOURCE) return HC_OK;
    if (status != HC_OK) return status;

    if (file.bytes < HC_DISC_SECTOR_BYTES) {
        hc_saturn_disc_close(&file);
        return HC_INTEGRITY;
    }
    status = hc_saturn_disc_read(&file, 0u, HC_DISC_SECTOR_BYTES, &scratch);
    if (status != HC_OK) {
        hc_saturn_disc_close(&file);
        return status;
    }
    const uint8_t *hdr = (const uint8_t *)scratch.data;
    if (memcmp(hdr, "HCSK", 4) != 0 || be16(hdr + 4) != 1u) {
        hc_saturn_disc_close(&file);
        return HC_INTEGRITY;
    }
    const unsigned sky_count = be16(hdr + 6);
    if (sky_count > SKY_MAX_SKIES ||
        SKY_HEADER_BYTES + sky_count * SKY_ENTRY_BYTES > HC_DISC_SECTOR_BYTES) {
        hc_saturn_disc_close(&file);
        return HC_INTEGRITY;
    }
    const uint8_t sky_id = hdr[8 + map];
    if (sky_id == SKY_NONE) {
        hc_saturn_disc_close(&file);
        return HC_OK;
    }
    if (sky_id >= sky_count) {
        hc_saturn_disc_close(&file);
        return HC_INTEGRITY;
    }
    const uint8_t *erow = hdr + SKY_HEADER_BYTES + (size_t)sky_id * SKY_ENTRY_BYTES;
    const uint32_t offset = be32(erow + 0);
    const uint32_t total_bytes = be32(erow + 4);
    const uint32_t expected_crc = be32(erow + 8);
    if (total_bytes != SKY_ENTRY_TOTAL_BYTES || (offset % HC_DISC_SECTOR_BYTES) != 0u ||
        offset > file.bytes || total_bytes > file.bytes - offset) {
        hc_saturn_disc_close(&file);
        return HC_INTEGRITY;
    }

    /* Stream palette (512 B) + 512x256 8-bit bitmap (128 KB) in sector-aligned chunks. */
    uint32_t chunk_cap = (uint32_t)(scratch.capacity & ~(size_t)(HC_DISC_SECTOR_BYTES - 1u));
    if (chunk_cap > 32768u) chunk_cap = 32768u;
    if (chunk_cap < HC_DISC_SECTOR_BYTES) {
        hc_saturn_disc_close(&file);
        return HC_CAPACITY;
    }

    volatile uint16_t *cram = (volatile uint16_t *)SKY_CRAM_BANK1_ADDR;
    volatile uint32_t *vram = (volatile uint32_t *)SKY_VRAM_BITMAP_ADDR;
    uint32_t crc = 0u;
    uint32_t pos = 0u;
    uint32_t vram_word = 0u;

    while (pos < total_bytes) {
        uint32_t want = total_bytes - pos;
        if (want > chunk_cap) want = chunk_cap;
        const uint32_t read_len = (want + HC_DISC_SECTOR_BYTES - 1u) & ~(uint32_t)(HC_DISC_SECTOR_BYTES - 1u);
        status = hc_saturn_disc_read(&file, offset + pos, read_len, &scratch);
        if (status != HC_OK) {
            hc_saturn_disc_close(&file);
            return status;
        }
        const uint8_t *buf = (const uint8_t *)scratch.data;
        crc = crc32_step(crc, buf, want);

        uint32_t i = 0u;
        if (pos == 0u) {
            for (unsigned c = 0u; c < SKY_PALETTE_COLORS; ++c)
                cram[c] = be16(buf + c * 2u);
            i = SKY_PALETTE_BYTES;
        }
        for (; i + 4u <= want; i += 4u) {
            vram[vram_word++] = ((uint32_t)buf[i] << 24) | ((uint32_t)buf[i + 1] << 16) |
                                ((uint32_t)buf[i + 2] << 8) | (uint32_t)buf[i + 3];
        }
        pos += want;
    }
    hc_saturn_disc_close(&file);
    if (crc != expected_crc) return HC_INTEGRITY;

    /* Initialize default horizon line-scroll table before enabling NBG0. */
    const uint16_t zero_yaws[HC_VIEWS] = {0, 0};
    const int16_t zero_pitches[HC_VIEWS] = {0, 0};
    const SkyWindow init_windows[HC_VIEWS] = {
        capture_window(&__jo_vdp1_windows[0]),
        capture_window(&__jo_vdp1_windows[1])
    };
    write_lsta(1u, zero_yaws, zero_pitches, init_windows);
    unsigned saved = __jo_core_disable_interrupts();
    sky_current_id = sky_id;
    sky_views = 1u;
    sky_staged_views = 1u;
    sky_windows[0] = init_windows[0];
    sky_windows[1] = init_windows[1];
    sky_staged_windows[0] = init_windows[0];
    sky_staged_windows[1] = init_windows[1];
    sky_staged_yaws[0] = 0u;
    sky_staged_yaws[1] = 0u;
    sky_staged_pitches[0] = 0;
    sky_staged_pitches[1] = 0;
    sky_pending_tag = 0u;
    sky_dirty = 0u;
    sky_active = true;
    hc_skybox_probe[0] = 1u;
    hc_skybox_probe[1] = sky_id;
    ++hc_skybox_probe[2];
    __jo_core_restore_interrupts(saved);
    return HC_OK;
}

void hc_saturn_skybox_angles_from_camera(const jo_camera *cam,
                                         uint16_t *yaw_out, int16_t *pitch_out)
{
    if (!cam || !yaw_out || !pitch_out) return;
    int64_t dx = (int64_t)cam->target[0] - (int64_t)cam->viewpoint[0];
    int64_t dy = (int64_t)cam->target[1] - (int64_t)cam->viewpoint[1];
    int64_t dz = (int64_t)cam->target[2] - (int64_t)cam->viewpoint[2];
    while (dx > 16383 || dx < -16383 || dy > 16383 || dy < -16383 || dz > 16383 || dz < -16383) {
        dx >>= 1;
        dy >>= 1;
        dz >>= 1;
    }
    const int32_t hx = (int32_t)dx;
    const int32_t hy = (int32_t)dy;
    const int32_t hz = (int32_t)dz;
    if (!hx && !hy && !hz) {
        *yaw_out = 0u;
        *pitch_out = 0;
        return;
    }
    *yaw_out = (uint16_t)jo_atan2_fixed(hz, hx);
    const uint32_t horiz_sq = (uint32_t)(hx * hx + hz * hz);
    const int32_t horiz = (int32_t)jo_sqrt(horiz_sq);
    int32_t pitch = (int32_t)jo_atan2_fixed(-hy, horiz);
    if (pitch > 16384) pitch = 16384;
    else if (pitch < -16384) pitch = -16384;
    *pitch_out = (int16_t)pitch;
}

void hc_saturn_skybox_stage(unsigned views, const uint16_t yaws[HC_VIEWS],
                            const int16_t pitches[HC_VIEWS], uint32_t scene_tag)
{
    if (!sky_active || !views || views > HC_VIEWS || !yaws || !pitches) return;
    unsigned saved = __jo_core_disable_interrupts();
    sky_staged_views = (uint8_t)views;
    for (unsigned v = 0u; v < views; ++v) {
        sky_staged_yaws[v] = yaws[v];
        sky_staged_pitches[v] = pitches[v];
        sky_staged_windows[v] = capture_window(&__jo_vdp1_windows[v]);
    }
    sky_pending_tag = scene_tag;
    sky_dirty = 1u;
    __jo_core_restore_interrupts(saved);
}

void hc_saturn_skybox_update(unsigned views, const uint16_t yaws[HC_VIEWS],
                             const int16_t pitches[HC_VIEWS])
{
    hc_saturn_skybox_stage(views, yaws, pitches, 0u);
}

void hc_saturn_skybox_vblank(void)
{
    if (!sky_active) return;
    if (sky_dirty && (!sky_pending_tag || hc_render_published_tag >= sky_pending_tag)) {
        sky_views = sky_staged_views;
        for (unsigned v = 0u; v < sky_views; ++v)
            sky_windows[v] = sky_staged_windows[v];
        write_lsta(sky_views, sky_staged_yaws, sky_staged_pitches, sky_windows);
        sky_dirty = 0u;
        sky_pending_tag = 0u;
        ++hc_skybox_probe[3];
    }
    /* VDP2 control registers are write-only: write exact composite values that
       preserve NBG1 (32,768-color 512x256 HUD bitmap in Bank A0+A1, prio 7)
       alongside NBG0 (256-color 512x256 skybox in Bank B0, CRAM bank 1, prio 1). */
    JO_VDP2_CHCTLA = 0x3212u;
    JO_VDP2_MPOFN = 0x0002u;
    JO_VDP2_BMPNA = 0x0000u;
    JO_VDP2_CRAOFA = 0x0001u;
    JO_VDP2_CYCB0L = 0x44FFu;
    JO_VDP2_CYCB0U = 0xEEEEu;
    JO_VDP2_CYCB1L = 0xFFFFu;
    JO_VDP2_CYCB1U = 0xEEEEu;
    JO_VDP2_ZMCTL = 0x0000u;
    JO_VDP2_ZMXIN0 = 0u;
    JO_VDP2_ZMXDN0 = (uint16_t)SKY_ZMX_Q16;
    JO_VDP2_ZMYIN0 = 1u;
    JO_VDP2_ZMYDN0 = 0u;
    JO_VDP2_SCXIN0 = 0u;
    JO_VDP2_SCXDN0 = 0u;
    JO_VDP2_SCYIN0 = 0u;
    JO_VDP2_SCYDN0 = 0u;
    JO_VDP2_LSTA0U = (uint16_t)((SKY_VRAM_LSTA_OFFSET >> 17) & 0x7u);
    JO_VDP2_LSTA0L = (uint16_t)((SKY_VRAM_LSTA_OFFSET >> 1) & 0xFFFEu);
    JO_VDP2_SCRCTL = 0x0006u;
    /* Hardware Window 0 (and Window 1 in 2P) clips NBG0 cleanly to the active
       3D viewport(s) so letterbox borders and the 2P divider remain pure black. */
    const SkyWindow *w0 = &sky_windows[0];
    JO_VDP2_WPSX0 = (uint16_t)((w0->left > 0 ? w0->left : 0) << 1);
    JO_VDP2_WPSY0 = (uint16_t)(w0->top > 0 ? w0->top : 0);
    JO_VDP2_WPEX0 = (uint16_t)((w0->right > 0 ? w0->right : 0) << 1);
    JO_VDP2_WPEY0 = (uint16_t)(w0->bottom > 0 ? w0->bottom : 0);
    if (sky_views >= 2u) {
        const SkyWindow *w1 = &sky_windows[1];
        JO_VDP2_WPSX1 = (uint16_t)((w1->left > 0 ? w1->left : 0) << 1);
        JO_VDP2_WPSY1 = (uint16_t)(w1->top > 0 ? w1->top : 0);
        JO_VDP2_WPEX1 = (uint16_t)((w1->right > 0 ? w1->right : 0) << 1);
        JO_VDP2_WPEY1 = (uint16_t)(w1->bottom > 0 ? w1->bottom : 0);
        /* Bit 7 (N0LOG = 1) selects OR-logic so both disjoint 2P windows show NBG0. */
        JO_VDP2_WCTLA = 0x008Fu;
    } else {
        JO_VDP2_WCTLA = 0x0003u;
    }
    JO_VDP2_PRINA = 0x0701u;
    JO_VDP2_BGON = (uint16_t)(JO_NBG1_SCREEN | JO_NBG0_SCREEN | (1u << 8));
}

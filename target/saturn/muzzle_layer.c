#include <jo/jo.h>
#include <string.h>

#include "disc_io.h"
#include "hc/map_bank.h"
#include "muzzle_layer.h"
#include "scene_transaction.h"

typedef struct { uint32_t offset, words; } MuzzlePatch;
#include "muzzle_source.h"

enum { RECENT = 8 };
typedef struct { uint32_t tick, generation; uint8_t weapon, variant, valid; } Shot;
typedef struct { const MuzzlePatch *patches[RECENT]; unsigned view,count; } Paint;
static Shot shots[HC_VIEWS][RECENT];
static Paint paints[HC_VIEWS];
static unsigned next[HC_VIEWS], changed[HC_VIEWS];
static uint16_t *muzzle_pixels;
static unsigned layout;

static HcStatus validate(const uint16_t *data, size_t bytes, unsigned current)
{
    if (hc_map_crc32(data,bytes) != muzzle_payload_crcs[current]) return HC_INTEGRITY;
    const size_t total = bytes/sizeof(*data);
    for (unsigned w = 0; w < MUZZLE_WEAPONS; ++w)
        for (unsigned v = 0; v < MUZZLE_VARIANTS; ++v)
            for (unsigned age = 0; age < MUZZLE_AGES; ++age) {
                const MuzzlePatch *p = &muzzle_patches[current][w][v][age];
                if (p->offset > total || p->words > total-p->offset) return HC_INTEGRITY;
                unsigned cursor = p->offset, end = cursor+p->words;
                while (cursor < end) {
                    if (end-cursor < 3) return HC_INTEGRITY;
                    unsigned y = data[cursor], x = data[cursor+1], n = data[cursor+2];
                    cursor += 3;
                    if (y >= muzzle_heights[current] || !n || x+n > 320 || n > end-cursor)
                        return HC_INTEGRITY;
                    for (unsigned i = 0; i < n; ++i)
                        if (!data[cursor+i] || data[cursor+i] > 0x7fffu) return HC_INTEGRITY;
                    cursor += n;
                }
            }
    return HC_OK;
}

HcStatus hc_saturn_muzzle_open(unsigned views)
{
    if (!views || views > HC_VIEWS || muzzle_pixels) return HC_INVALID_ARGUMENT;
    const unsigned current = views - 1;
    const size_t bytes = muzzle_payload_bytes[current];
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file,current ? "MUZZLE1.BIN" : "MUZZLE0.BIN");
    if (status != HC_OK) return status;
    if (file.bytes != bytes) status = HC_INTEGRITY;
    uint8_t *data = status == HC_OK ? jo_malloc(bytes) : NULL;
    if (status == HC_OK && (!data || (uintptr_t)data < JO_WORK_RAM_HIGH)) status = HC_CAPACITY;
    enum { READ_BYTES = 16 * HC_DISC_SECTOR_BYTES };
    for (size_t offset = 0; status == HC_OK && offset < bytes; offset += READ_BYTES) {
        const size_t size = bytes - offset < READ_BYTES ? bytes - offset : READ_BYTES;
        HcBuffer dest = {data + offset,size,0};
        status = hc_saturn_disc_read(&file,offset,size,&dest);
    }
    hc_saturn_disc_close(&file);
    if (status == HC_OK) status = validate((const uint16_t *)data,bytes,current);
    if (status != HC_OK) {
        if (data) jo_free(data);
        return status;
    }
    layout = current;
    muzzle_pixels = (uint16_t *)data;
    return HC_OK;
}

void hc_saturn_muzzle_close(void)
{
    if (muzzle_pixels) jo_free(muzzle_pixels);
    muzzle_pixels = NULL;
    memset(shots,0,sizeof(shots));
    memset(paints,0,sizeof(paints));
    memset(next,0,sizeof(next));
    memset(changed,0,sizeof(changed));
}

void hc_saturn_muzzle_record(unsigned view, unsigned weapon, uint32_t tick, uint32_t generation)
{
    if (view >= HC_VIEWS || weapon >= MUZZLE_WEAPONS) return;
    unsigned serial = next[view]++;
    shots[view][serial%RECENT] = (Shot){tick,generation,(uint8_t)weapon,(uint8_t)(serial%MUZZLE_VARIANTS),1};
}

void hc_saturn_muzzle_reset(unsigned view)
{
    if (view < HC_VIEWS) memset(shots[view],0,sizeof(shots[view]));
}

static const MuzzlePatch *patch_for(const Shot *shot, unsigned weapon, uint32_t tick, uint32_t generation)
{
    const uint32_t age = tick-shot->tick;
    if (!shot->valid || weapon != shot->weapon || generation != shot->generation || age >= MUZZLE_AGES)
        return NULL;
    const MuzzlePatch *patch = &muzzle_patches[layout][weapon][shot->variant][age];
    return patch->words ? patch : NULL;
}

unsigned hc_saturn_muzzle_firing(unsigned view, unsigned weapon, uint32_t tick, uint32_t generation)
{
    if (!muzzle_pixels || view >= HC_VIEWS || weapon >= MUZZLE_WEAPONS || muzzle_poses[layout][weapon] != HC_FP_FIRE)
        return 0;
    for (unsigned i = 0; i < RECENT; ++i)
        if (patch_for(&shots[view][i],weapon,tick,generation)) return 1;
    return 0;
}

#ifndef HC_RENDER_PROBE_MUZZLE_CONTROL
static unsigned add_bgr555(unsigned prior, unsigned contribution)
{
    const unsigned rgb = prior & 0x7fffu;
    /* Red and blue have separate carry bits when green is removed. */
    unsigned red_blue = (rgb & 0x7c1fu) + (contribution & 0x7c1fu);
    unsigned green = (rgb & 0x03e0u) + (contribution & 0x03e0u);
    const unsigned red_blue_carry = red_blue & 0x8020u;
    const unsigned green_carry = green & 0x0400u;
    red_blue |= red_blue_carry - (red_blue_carry >> 5);
    green |= green_carry - (green_carry >> 5);
    return 0x8000u | (red_blue & 0x7c1fu) | (green & 0x03e0u);
}

static HcStatus paint_muzzle(void *context, const jo_vdp1_window *window)
{
    Paint *paint = context;
    const int x_offset = window->left - (320-(window->right-window->left+1))/2;
    const int y_offset = window->bottom+1-muzzle_heights[layout];
    unsigned pixels = 0;
    for (unsigned i = 0; i < paint->count; ++i) {
        const MuzzlePatch *patch = paint->patches[i];
        const uint16_t *data = muzzle_pixels + patch->offset;
        const uint16_t *end = data + patch->words;
        while (data < end) {
            const int y = y_offset+data[0], x = x_offset+data[1], n = data[2];
            data += 3;
            if (y >= window->top && y <= window->bottom) {
                const int first = x >= window->left ? 0 : window->left-x;
                const int last = x+n <= window->right+1 ? n : window->right+1-x;
                volatile uint16_t *row = (volatile uint16_t *)JO_VDP1_FB+y*512;
                for (int j = first; j < last; ++j) {
                    const unsigned prior = row[x+j], add = data[j];
                    if (!(prior & 0x8000u) && prior) continue;
                    const unsigned result = add_bgr555(prior,add);
                    if (result != prior) {
                        row[x+j] = (uint16_t)result;
                        ++pixels;
                    }
                }
            }
            data += n;
        }
    }
    changed[paint->view] = pixels;
    return HC_OK;
}
#endif

HcStatus hc_saturn_muzzle_stage(unsigned view, unsigned weapon, HcFpPose pose, uint32_t tick,
                               uint32_t generation)
{
    if (view >= HC_VIEWS) return HC_INVALID_ARGUMENT;
    changed[view] = 0;
    if (weapon >= MUZZLE_WEAPONS) return HC_OK;
    if (!muzzle_pixels) return HC_NOT_READY;
    if (muzzle_poses[layout][weapon] != (unsigned)pose) return HC_OK;
    Paint *paint = &paints[view];
    paint->view = view;
    paint->count = 0;
    for (unsigned i = 0; i < RECENT; ++i) {
        const MuzzlePatch *patch = patch_for(&shots[view][i],weapon,tick,generation);
        if (patch) paint->patches[paint->count++] = patch;
    }
#ifndef HC_RENDER_PROBE_MUZZLE_CONTROL
    if (paint->count) return hc_saturn_scene_paint(paint_muzzle,paint,0);
#endif
    return HC_OK;
}

unsigned hc_saturn_muzzle_pixels(unsigned view)
{
    return changed[view];
}

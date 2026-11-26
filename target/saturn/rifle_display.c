#include "rifle_display.h"
#include "disc_io.h"
#include "scene_transaction.h"
#include "viewmodel_layer.h"
#include <string.h>

enum { HEADER = 12, NORTH = HC_MAPS*2+2, ROW = 20, COMPASS = 2, MAX_ROWS = 480 };
static const uint8_t frames[HC_RIFLE_DISPLAY_PARTS] = {10,10,8,1,1};

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0]<<8 | p[1]); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p)<<16 | u16(p+2); }

static unsigned key(unsigned edition,unsigned layout,unsigned pose,unsigned part,unsigned frame)
{
    return (((edition*2+layout)*9+pose)*HC_RIFLE_DISPLAY_PARTS+part)*10+frame;
}

static unsigned row_key(const uint8_t *p)
{
    return key(p[0],p[1],p[2],p[3],p[4]);
}

static HcStatus open_bank(const uint8_t *data, size_t bytes, HcEdition edition,
                          unsigned layout, unsigned map, HcSaturnRifleDisplay *out)
{
    if (bytes < HEADER+NORTH || memcmp(data,"HCRD",4) || u16(data+4) != 1 ||
        u32(data+8) != bytes || u16(data+HEADER+HC_MAPS*2)) return HC_INTEGRITY;
    unsigned count = u16(data+6), last = 0;
    const uint8_t *rows = data+HEADER+NORTH;
    size_t payload = HEADER+NORTH+count*ROW;
    if (!count || count > MAX_ROWS || payload > bytes) return HC_INTEGRITY;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *p = rows+i*ROW;
        unsigned x = u16(p+6), y = u16(p+8), w = u16(p+10), h = u16(p+12);
        unsigned height = p[1] ? 112 : 224;
        uint32_t at = u32(p+14);
        unsigned k = row_key(p);
        if (p[0] > HC_PC || p[1] > 1 ||
            (p[2] != HC_FP_IDLE && p[2] != HC_FP_FIRE &&
             p[2] != HC_FP_RELOAD_EMPTY && p[2] != HC_FP_RELOAD_FULL) ||
            p[3] >= HC_RIFLE_DISPLAY_PARTS || p[4] >= frames[p[3]] || p[5] || u16(p+18) ||
            (i && k <= last) || !w || !h || x+w > 320 || y+h > height ||
            at < payload || at > bytes || w*h*4u > bytes-at) return HC_INTEGRITY;
        last = k;
    }
    *out = (HcSaturnRifleDisplay){.data = data,.rows = rows,.count = count,
        .north = u16(data+HEADER+map*2),.edition = (uint8_t)edition,.layout = (uint8_t)layout};
    return HC_OK;
}

HcStatus hc_saturn_rifle_display_open(HcSaturnRifleDisplay *out, HcEdition edition,
                                      unsigned views, unsigned map, HcBuffer storage)
{
    HcSaturnDiscFile file = {0};
    if (!out || (unsigned)edition > HC_PC || !views || views > HC_VIEWS ||
        map >= HC_MAPS || !storage.data) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_saturn_disc_open(&file,"RIFLE.HUD");
    if (status == HC_OK && file.bytes > HC_SATURN_RIFLE_DISPLAY_BYTES) status = HC_CAPACITY;
    if (status == HC_OK) status = hc_saturn_disc_read(&file,0,file.bytes,&storage);
    if (status == HC_OK) status = open_bank(storage.data,storage.used,edition,views-1,map,out);
    hc_saturn_disc_close(&file);
    return status;
}

HcStatus hc_saturn_rifle_display_open_compact(HcSaturnRifleDisplay *out, HcEdition edition,
                                             unsigned views, unsigned map, HcBuffer storage,
                                             HcBuffer scratch)
{
    if (!out || !storage.data || !scratch.data) return HC_INVALID_ARGUMENT;
    const uintptr_t src = (uintptr_t)scratch.data, dst = (uintptr_t)storage.data;
    if ((src <= dst && dst-src < scratch.capacity) ||
        (dst <= src && src-dst < storage.capacity)) return HC_INVALID_ARGUMENT;
    HcSaturnRifleDisplay source;
    HcStatus status = hc_saturn_rifle_display_open(&source, edition, views, map, scratch);
    if (status != HC_OK) return status;
    const uint8_t *rows = NULL;
    unsigned count = 0;
    for (unsigned i = 0; i < source.count; ++i) {
        const uint8_t *row = source.rows + i*ROW;
        if (row[0] != edition || row[1] != views-1) continue;
        if (!rows) rows = row;
        ++count;
    }
    if (!count) return HC_MISSING_SOURCE;
    uint8_t *selected = storage.data;
    size_t used = count*ROW;
    if (used > storage.capacity) return HC_CAPACITY;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *row = rows + i*ROW;
        const uint32_t old = u32(row+14);
        const size_t bytes = u16(row+10)*u16(row+12)*4u;
        uint32_t offset = used;
        unsigned duplicate = 0;
        for (; duplicate < i; ++duplicate) {
            const uint8_t *previous = rows + duplicate*ROW;
            if (u32(previous+14) == old && u16(previous+10)*u16(previous+12)*4u == bytes) {
                offset = u32(selected+duplicate*ROW+14);
                break;
            }
        }
        if (duplicate == i) {
            if (bytes > storage.capacity-used) return HC_CAPACITY;
            memcpy(selected+used, source.data+old, bytes);
            used += bytes;
        }
        uint8_t *dest = selected + i*ROW;
        memcpy(dest, row, ROW);
        dest[14] = offset>>24;
        dest[15] = offset>>16;
        dest[16] = offset>>8;
        dest[17] = offset;
    }
    source.data = source.rows = selected;
    source.count = count;
    *out = source;
    return HC_OK;
}

static const uint8_t *find_patch(const HcSaturnRifleDisplay *display,unsigned pose,unsigned part,unsigned frame)
{
    unsigned lo = 0, hi = display->count;
    unsigned wanted = key(display->edition,display->layout,pose,part,frame);
    while (lo < hi) {
        unsigned mid = lo+(hi-lo)/2;
        if (row_key(display->rows+mid*ROW) < wanted) lo = mid+1;
        else hi = mid;
    }
    const uint8_t *row = display->rows+lo*ROW;
    return lo < display->count && row_key(row) == wanted ? row : NULL;
}

static HcStatus paint_display(void *context, const jo_vdp1_window *window)
{
    const HcSaturnRifleEye *eye = context;
    const HcEffectRect clip = {window->left,window->top,window->right-window->left+1,
                                window->bottom-window->top+1};
    const int x = window->left-(320-clip.width)/2 + (int)eye->dx;
    const int y = window->bottom+1-eye->viewport_height + (int)eye->dy;
    for (unsigned i = 0; i < HC_RIFLE_DISPLAY_PARTS; ++i) {
        const uint8_t *p = eye->patch[i];
        if (!p) continue;
        unsigned w = u16(p+10), h = u16(p+12);
        HcEffectFrame frame = {eye->data+u32(p+14),w*h*4u,w,h,HC_EFFECT_ADD};
        HcEffectRect dest = {x+u16(p+6),y+u16(p+8),w,h};
        HcEffectBlendStats stats;
        HcStatus status = hc_effect_blit_hud((void *)JO_VDP1_FB,512,256,clip,dest,&frame,&stats);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

HcStatus hc_saturn_rifle_display_stage(HcSaturnRifleDisplay *display,unsigned view,HcFpPose pose,
                                       unsigned loaded,uint16_t yaw,int16_t pitch)
{
    if (!display || !display->data || view >= HC_VIEWS ||
        __jo_vdp1_current_window != (int)view || loaded > 60) return HC_INVALID_ARGUMENT;
    HcSaturnRifleEye *eye = &display->eyes[view];
    /* At near-vertical aim the source keeps the last compass direction. */
    if (!eye->initialized || (pitch > -15340 && pitch < 15340)) {
        uint16_t phase = (uint16_t)(yaw-display->north+32768);
        eye->compass = (uint8_t)(((phase+4096u)>>13)&7u);
        eye->initialized = 1;
    }
    /* Hide the display when meleeing or during reload mid-frames where the rifle rotates away. */
    if (pose == HC_FP_MELEE) return HC_OK;
    const bool is_reload = (pose == HC_FP_RELOAD_EMPTY || pose == HC_FP_RELOAD_FULL);
    if (is_reload && hc_saturn_viewmodels_get_subframe(view) > 0u) return HC_OK;
    hc_saturn_viewmodels_get_offset(view, &eye->dx, &eye->dy);
    const unsigned index[HC_RIFLE_DISPLAY_PARTS] = {loaded%10u,loaded/10u,eye->compass,0,0};
    eye->data = display->data;
    eye->viewport_height = display->layout ? 112 : 224;
    unsigned visible = 0;
    for (unsigned i = 0; i < HC_RIFLE_DISPLAY_PARTS; ++i) {
        const uint8_t *patch = find_patch(display,(unsigned)pose,i,index[i]);
        if (!patch && !is_reload && pose != HC_FP_IDLE)
            patch = find_patch(display,(unsigned)HC_FP_IDLE,i,index[i]);
        eye->patch[i] = patch;
        visible += patch != NULL;
    }
    return visible ? hc_saturn_scene_paint(paint_display,eye,0) : HC_OK;
}

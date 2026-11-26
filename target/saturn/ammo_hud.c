#include "ammo_hud.h"
#include "disc_io.h"
#include "hc/effect_blend.h"
#include "scene_transaction.h"
#include <string.h>

enum { HEADER = 12, ROW = 16, GLYPH = 8, GLYPHS = 10, MAX_ROWS = 2*2*HC_WEAPONS*2,
       LEADING_ZEROS = 1, DIVIDE_MAGAZINE = 2 };

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0]<<8 | p[1]); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p)<<16 | u16(p+2); }

static HcStatus open_bank(const uint8_t *data, size_t bytes, HcEdition edition, unsigned views,
                          HcSaturnAmmoHud *out)
{
    HcSaturnAmmoHud staged = {.data = data};
    if (bytes < HEADER || memcmp(data,"HCHA",4) || u16(data+4) != 1 || u32(data+8) != bytes)
        return HC_INTEGRITY;
    unsigned rows = u16(data+6);
    size_t payload = HEADER+rows*ROW;
    if (!rows || rows > MAX_ROWS || payload > bytes) return HC_INTEGRITY;
    uint32_t last = 0;
    for (unsigned i = 0; i < rows; ++i) {
        const uint8_t *p = data+HEADER+i*ROW;
        const uint32_t key = u32(p), table = u32(p+12);
        unsigned x = u16(p+6), y = u16(p+8), step = u16(p+10);
        if (p[0] > HC_PC || p[1] >= 2 || p[2] >= (p[0] == HC_XBOX ? 8u : HC_WEAPONS) ||
            p[3] > 1 || !p[4] || p[4] > 4 || (p[5] & ~3u) || (p[3] && (p[5] & DIVIDE_MAGAZINE)) ||
            (i && key <= last) || x > 128 || y > 64 || !step || step > 32 ||
            table < payload || table > bytes || GLYPH*GLYPHS > bytes-table)
            return HC_INTEGRITY;
        last = key;
        for (unsigned j = 0; j < GLYPHS; ++j) {
            const uint8_t *digit = data+table+j*GLYPH;
            unsigned width = u16(digit), height = u16(digit+2), at = u32(digit+4);
            if (!width || width > 32 || !height || height > 32 ||
                at < payload || at > bytes || width*height*4u > bytes-at) return HC_INTEGRITY;
        }
        if ((p[0] == edition || (edition == HC_XBOX && p[0] == HC_PC && p[2] >= HC_FUEL_ROD)) &&
            p[1] == views-1)
            staged.weapons[p[2]][p[3]] = (HcSaturnAmmoCounter){data+table,x,y,step,p[4],p[5]};
    }
    *out = staged;
    return HC_OK;
}

HcStatus hc_saturn_ammo_hud_open(HcSaturnAmmoHud *out, HcEdition edition, unsigned views, HcBuffer storage)
{
    HcSaturnDiscFile file = {0};
    if (!out || (unsigned)edition > HC_PC || !views || views > HC_VIEWS || !storage.data)
        return HC_INVALID_ARGUMENT;
    HcStatus status = hc_saturn_disc_open(&file,"AMMO.HUD");
    if (status == HC_OK && file.bytes > HC_SATURN_AMMO_HUD_BYTES) status = HC_CAPACITY;
    if (status == HC_OK) status = hc_saturn_disc_read(&file,0,file.bytes,&storage);
    if (status == HC_OK) status = open_bank(storage.data,storage.used,edition,views,out);
    hc_saturn_disc_close(&file);
    return status;
}

static HcStatus paint_counter(const uint8_t *data, const HcSaturnAmmoCounter *counter,
                              HcEffectRect clip, unsigned value)
{
    /* Source walks leftward from x + (digits - 2) * step at the top-left
       anchor. Retain source coordinates until mapping each glyph to Saturn. */
    int x = counter->x+((int)counter->digits-2)*counter->step;
    for (unsigned i = 0; i < counter->digits; ++i,x -= counter->step,value /= 10) {
        if (!value && !(counter->flags & LEADING_ZEROS)) break;
        const uint8_t *digit = counter->glyphs+(value%10)*GLYPH;
        unsigned w = u16(digit), h = u16(digit+2);
        const HcEffectFrame frame = {data+u32(digit+4),w*h*4u,w,h,HC_EFFECT_ADD};
        const HcEffectRect dest = {clip.x+x/2,clip.y+counter->y/2,w,h};
        HcEffectBlendStats stats;
        HcStatus status = hc_effect_blit_hud((void *)JO_VDP1_FB,512,256,clip,dest,&frame,&stats);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

static HcStatus paint_ammo(void *context, const jo_vdp1_window *window)
{
    const HcSaturnAmmoPaint *paint = context;
    const HcEffectRect clip = {window->left,window->top,window->right-window->left+1,
                               window->bottom-window->top+1};
    unsigned value[] = {paint->reserve,paint->loaded};
    for (unsigned i = 0; i < 2; ++i) {
        const HcSaturnAmmoCounter *counter = &paint->counters[i];
        if (!counter->glyphs) continue;
        if (counter->flags & DIVIDE_MAGAZINE) value[i] /= paint->magazine;
        HcStatus status = paint_counter(paint->data,counter,clip,value[i]);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

HcStatus hc_saturn_ammo_hud_stage(HcSaturnAmmoHud *hud, unsigned eye, const HcMatchWeapon *weapon,
                                  uint16_t magazine)
{
    if (!hud || !hud->data || !weapon || !magazine || eye >= HC_VIEWS ||
        __jo_vdp1_current_window != (int)eye || weapon->id >= HC_WEAPONS)
        return HC_INVALID_ARGUMENT;
    const HcSaturnAmmoCounter *counters = hud->weapons[weapon->id];
    if (!counters[0].glyphs && !counters[1].glyphs) return HC_OK;
    hud->eyes[eye] = (HcSaturnAmmoPaint){hud->data,counters,weapon->reserve,weapon->loaded,magazine};
    return hc_saturn_scene_paint(paint_ammo,&hud->eyes[eye],0);
}

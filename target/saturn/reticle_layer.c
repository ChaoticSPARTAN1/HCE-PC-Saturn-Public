#include "reticle_layer.h"
#include "disc_io.h"
#include "scene_transaction.h"
#include <string.h>

enum { HEADER = 12, ROW = 16, ENTRIES = 2*(8+HC_WEAPONS) };

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0]<<8 | p[1]); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p)<<16 | u16(p+2); }

static HcStatus open_bank(const uint8_t *data, size_t bytes, HcEdition edition,
                          unsigned views, HcSaturnReticleLayer *out)
{
    HcSaturnReticleLayer layer = {0};
    const size_t payload = HEADER+ROW*ENTRIES;
    if (bytes < payload || memcmp(data,"HCHR",4) || u16(data+4) != 1 ||
        u16(data+6) != ENTRIES || u32(data+8) != bytes) return HC_INTEGRITY;
    const uint8_t *p = data+HEADER;
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        for (unsigned layout = 0; layout < 2; ++layout) {
            for (unsigned weapon = 0; weapon < (e == HC_XBOX ? 8u : HC_WEAPONS); ++weapon,p += ROW) {
                int16_t x = (int16_t)u16(p+4), y = (int16_t)u16(p+6);
                unsigned w = u16(p+8), h = u16(p+10);
                uint32_t offset = u32(p+12);
                if (p[0] != e || p[1] != layout || p[2] != weapon || p[3] ||
                    x < -160 || x > 160 || y < -112 || y > 112 || !w || w > 96 || !h || h > 96 ||
                    offset < payload || offset > bytes || w*h*4u > bytes-offset) return HC_INTEGRITY;
                if (e == (unsigned)edition && layout == views-1)
                    layer.weapon[weapon] = (HcSaturnReticle){{data+offset,w*h*4u,w,h,HC_EFFECT_ADD},x,y};
            }
        }
    }
    *out = layer;
    return HC_OK;
}

HcStatus hc_saturn_reticles_open(HcSaturnReticleLayer *out, HcEdition edition,
                                 unsigned views, HcBuffer storage)
{
    HcSaturnDiscFile file = {0};
    if (!out || (unsigned)edition > HC_PC || !views || views > HC_VIEWS || !storage.data)
        return HC_INVALID_ARGUMENT;
    HcStatus status = hc_saturn_disc_open(&file,"RETICLE.HUD");
    if (status == HC_OK && file.bytes > HC_SATURN_RETICLE_BYTES) status = HC_CAPACITY;
    if (status == HC_OK) status = hc_saturn_disc_read(&file,0,file.bytes,&storage);
    if (status == HC_OK) status = open_bank(storage.data,storage.used,edition,views,out);
    hc_saturn_disc_close(&file);
    return status;
}

static HcStatus paint_reticle(void *context, const jo_vdp1_window *window)
{
    const HcSaturnReticle *reticle = context;
    const HcEffectRect clip = {window->left,window->top,window->right-window->left+1,
                                window->bottom-window->top+1};
    const HcEffectRect dest = {window->center_x+reticle->x,window->center_y+reticle->y,
                                reticle->frame.width,reticle->frame.height};
    HcEffectBlendStats stats;
    return hc_effect_blit_hud((void *)JO_VDP1_FB,512,256,clip,dest,&reticle->frame,&stats);
}

HcStatus hc_saturn_reticle_stage(HcSaturnReticleLayer *layer, HcWeaponId weapon)
{
    if (!layer || (unsigned)weapon >= HC_WEAPONS) return HC_INVALID_ARGUMENT;
    HcSaturnReticle *reticle = &layer->weapon[weapon];
    if (!reticle->frame.rgba) return HC_MISSING_SOURCE;
    return hc_saturn_scene_paint(paint_reticle,reticle,0);
}

#ifndef HC_SATURN_MUZZLE_LAYER_H
#define HC_SATURN_MUZZLE_LAYER_H

#include <stdbool.h>
#include "hc/fp_sprite.h"
#include "hc/sim.h"

enum { HC_MUZZLE_LATCH_TICKS = 7u };

/* Query exact VDP1 VRAM bytes (~24 KiB) and Jo sprite ID count (1) for WEAPFX.HCS. */
HcStatus hc_saturn_muzzle_budget_disc(HcEdition edition, HcBuffer scratch,
                                      size_t *bytes, unsigned *sprites);

/* Load unified source-owned WEAPFX.HCS CLUT4 atlas directly into VDP1 VRAM
   (0 bytes High WRAM heap; resident on all 19 maps in both 2 MB and 4 MB modes). */
HcStatus hc_saturn_muzzle_open(unsigned views, HcEdition edition,
                               uint16_t weapons, HcBuffer *expansion);
void hc_saturn_muzzle_close(void);
bool hc_saturn_muzzle_ready(void);
const int16_t *hc_saturn_plasma_offset(bool charge);
uint16_t hc_saturn_muzzle_weapon_mask(void);

void hc_saturn_muzzle_record(unsigned view, unsigned weapon, uint32_t tick, uint32_t generation);
void hc_saturn_muzzle_reset(unsigned view);
void hc_saturn_muzzle_set_offset(unsigned view, int16_t dx, int16_t dy);
unsigned hc_saturn_muzzle_firing(unsigned view, unsigned weapon, uint32_t tick, uint32_t generation);

/* Stage owned 1P firing flash CLUT4 sprite at the cooked "primary trigger" anchor
   (latched >= 2 rendered frames; never fires on HC_FLAMETHROWER). */
HcStatus hc_saturn_muzzle_stage(unsigned view, unsigned weapon, HcFpPose pose, uint32_t tick,
                                uint32_t generation);

/* Stage owned 1P Plasma Pistol overcharge glow (charge c energy) and rising/fading
   owned overheat vent steam (plasma vent) for Plasma Pistol, Plasma Rifle, and Fuel Rod. */
HcStatus hc_saturn_muzzle_stage_plasma_fx(const HcMatch *match, HcEdition edition,
                                          unsigned views, unsigned view, HcFpPose pose);

/* Look up an owned WEAPFX.HCS CLUT4 firing flash sprite for 3P opponents in actor_layer.c. */
bool hc_saturn_muzzle_get_3p_sprite(unsigned weapon, unsigned variant,
                                    uint16_t *srca, uint16_t *size, uint16_t *colr);

unsigned hc_saturn_muzzle_pixels(unsigned view);

#endif

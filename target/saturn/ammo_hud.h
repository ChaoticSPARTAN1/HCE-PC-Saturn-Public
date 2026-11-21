#ifndef HC_SATURN_AMMO_HUD_H
#define HC_SATURN_AMMO_HUD_H

#include "hc/sim.h"

enum { HC_SATURN_AMMO_HUD_BYTES = 32*1024 };
typedef struct {
    const uint8_t *glyphs;
    uint16_t x,y,step;
    uint8_t digits,flags;
} HcSaturnAmmoCounter;
typedef struct {
    const uint8_t *data;
    const HcSaturnAmmoCounter *counters;
    uint16_t reserve,loaded,magazine;
} HcSaturnAmmoPaint;
typedef struct {
    const uint8_t *data;
    HcSaturnAmmoCounter weapons[HC_WEAPONS][2];
    HcSaturnAmmoPaint eyes[HC_VIEWS];
} HcSaturnAmmoHud;

HcStatus hc_saturn_ammo_hud_open(HcSaturnAmmoHud *, HcEdition, unsigned views, HcBuffer);
HcStatus hc_saturn_ammo_hud_stage(HcSaturnAmmoHud *, unsigned eye, const HcMatchWeapon *, uint16_t magazine);
#endif

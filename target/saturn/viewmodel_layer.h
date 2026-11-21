#ifndef HC_SATURN_VIEWMODEL_LAYER_H
#define HC_SATURN_VIEWMODEL_LAYER_H

#include "disc_io.h"
#include "hc/fp_sprite.h"

enum { HC_VIEWMODEL_BASE_POSES = 4, HC_VIEWMODEL_POSES = 10, HC_VIEWMODEL_SHOTGUN_POSES = 7,
       HC_VIEWMODEL_PLASMA_POSES = HC_VIEWMODEL_POSES - HC_VIEWMODEL_BASE_POSES };

typedef struct {
    HcFpSprite sprite;
    uint16_t address;
    uint8_t present;
} HcSaturnViewmodelPose;

typedef struct {
    HcSaturnViewmodelPose poses[HC_VIEWMODEL_POSES];
    HcFpBandPlan bands;
    uint16_t band_x, band_y;
    HcFpPose band_pose;
    uint32_t capacity;
    uint16_t address;
} HcSaturnViewmodelEye;

typedef struct {
    HcSaturnDiscFile file;
    HcFpSpriteIndex index;
    HcSaturnViewmodelEye eye[HC_VIEWS];
    int first_sprite, end_sprite;
    unsigned views;
    uint8_t packed;
} HcSaturnViewmodel;

/* Open before world texture allocation. The aligned index buffer remains live
   until close. VRAM is reserved per eye for all selected weapon poses. */
HcStatus hc_saturn_viewmodel_open(HcSaturnViewmodel *, HcBuffer index, unsigned views,
                                 size_t bytes_per_eye);
HcStatus hc_saturn_viewmodel_open_packed(HcSaturnViewmodel *, HcBuffer index, unsigned views,
                                        size_t bytes_per_eye);
/* Call at a safe resource boundary, before starting a scene. A group read or
   validation failure preserves the currently resident weapon. Scratch contains
   all sector-padded rows temporarily and may be released after upload. */
HcStatus hc_saturn_viewmodel_load(HcSaturnViewmodel *, unsigned eye, HcEdition,
                                 HcWeaponId, HcBuffer scratch, HcSaturnDiscStream *service);
/* Load only the requested poses (bit positions are HcFpPose). Every selected
   pose must exist. Scratch covers the span between selected poses on disc. */
HcStatus hc_saturn_viewmodel_load_poses(HcSaturnViewmodel *, unsigned eye, HcEdition,
                                       HcWeaponId, unsigned pose_mask, HcBuffer scratch,
                                       HcSaturnDiscStream *service);
/* Replace the eye with one lossless banded pose. A packed bank uploads
   directly after validation. A rectangular bank compacts in scratch. */
HcStatus hc_saturn_viewmodel_load_bands(HcSaturnViewmodel *, unsigned eye, HcEdition,
                                      HcWeaponId, HcFpPose, HcBuffer scratch);
/* The current Jo window must be the requested 320x224 or 320x112 eye. */
HcStatus hc_saturn_viewmodel_stage(const HcSaturnViewmodel *, unsigned eye, HcFpPose);
/* Close after later Jo sprite allocations have been freed. */
HcStatus hc_saturn_viewmodel_close(HcSaturnViewmodel *);

/* An immutable loadout can be shared by both eyes. The index and one sector-
   padded sprite at a time use caller-owned temporary Work RAM. */
typedef struct {
    HcFpSprite sprite;
    HcFpBandPlan bands;
    const void *pixels;
    uint16_t address;
} HcSaturnBandedPose;

typedef struct {
    HcSaturnViewmodelPose weapon[HC_WEAPONS][HC_VIEWMODEL_BASE_POSES];
    HcSaturnViewmodelPose shotgun[HC_VIEWMODEL_SHOTGUN_POSES];
    HcFpBandPlan shotgun_bands[HC_VIEWMODEL_SHOTGUN_POSES];
    HcSaturnBandedPose plasma[HC_VIEWMODEL_PLASMA_POSES];
    const void *plasma_uploaded;
    uint16_t plasma_upload_address;
    int first_sprite, end_sprite;
    unsigned views;
} HcSaturnViewmodelSet;

HcStatus hc_saturn_viewmodels_open(HcSaturnViewmodelSet *, HcEdition, unsigned views,
                                  uint16_t weapons, HcBuffer index, HcBuffer scratch);
/* Preload before later sprite allocations. Split eyes share resident textures.
   Solo retains the compact pixels in Work RAM and reserves one upload slot. */
HcStatus hc_saturn_viewmodels_preload_plasma(HcSaturnViewmodelSet *, HcEdition,
                                             HcBuffer index, HcBuffer scratch);
/* Run between scenes, after the previous VDP1 draw has finished. */
HcStatus hc_saturn_viewmodels_prepare_plasma(HcSaturnViewmodelSet *, HcFpPose);
HcStatus hc_saturn_viewmodels_stage(const HcSaturnViewmodelSet *, unsigned eye,
                                   HcWeaponId, HcFpPose requested, HcFpPose *drawn);
HcStatus hc_saturn_viewmodels_close(HcSaturnViewmodelSet *);

#endif

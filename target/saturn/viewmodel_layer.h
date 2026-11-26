#ifndef HC_SATURN_VIEWMODEL_LAYER_H
#define HC_SATURN_VIEWMODEL_LAYER_H

#include <stdbool.h>
#include <jo/jo.h>
#include "disc_io.h"
#include "hc/fp_sprite.h"

enum {
    HC_VIEWMODEL_BASE_POSES = 4,
    HC_VIEWMODEL_POSES = 10,
    HC_VIEWMODEL_SHOTGUN_POSES = 7,
    HC_VIEWMODEL_PLASMA_POSES = HC_VIEWMODEL_POSES - HC_VIEWMODEL_BASE_POSES,
    HC_SATURN_FP_ARM_MASK_BYTES = 16u << 10,
    HC_VIEWMODEL_SLOT_SOLO_BYTES = 56u << 10,
    HC_VIEWMODEL_SLOT_SPLIT_BYTES = 24u << 10,
    HC_VIEWMODEL_CACHE_POOLS = 2,
    HC_VIEWMODEL_CACHE_ENTRIES = 12,
    HC_VIEWMODEL_VERIFIED_WORDS = 24
};

typedef enum {
    HC_FP_ARM_FX_NONE = 0,
    HC_FP_ARM_FX_SHIELD_HIT = 1,
    HC_FP_ARM_FX_SHIELD_DEPLETED = 2,
    HC_FP_ARM_FX_SHIELD_RECHARGE = 3,
    HC_FP_ARM_FX_OVERSHIELD = 4
} HcSaturnFpArmFxMode;

typedef struct {
    const uint8_t *data;
    const uint8_t *entries;
    const uint8_t *noise_tile;
    uint32_t bytes;
    uint16_t entry_count;
    HcEdition edition;
    uint8_t ready;
} HcSaturnFpArmMask;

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
    uint16_t camo_grda;
    uint8_t packed;
    uint8_t camo_active[HC_VIEWS];
} HcSaturnViewmodel;

/* Open before world texture allocation. The aligned index buffer remains live
   until close. VRAM is reserved per eye for all selected weapon poses. */
HcStatus hc_saturn_viewmodel_open(HcSaturnViewmodel *, HcBuffer index, unsigned views,
                                 size_t bytes_per_eye);
HcStatus hc_saturn_viewmodel_open_packed(HcSaturnViewmodel *, HcBuffer index, unsigned views,
                                        size_t bytes_per_eye);
void hc_saturn_viewmodel_set_camo(HcSaturnViewmodel *layer, unsigned eye, uint8_t camo_active);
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

/* Per-eye dynamic VDP1 upload slot (<= 56 KiB solo, <= 24 KiB per eye split). */
typedef struct {
    HcFpSprite sprite;
    HcFpBandPlan bands;
    uint32_t vram_capacity;
    uint32_t uploaded_key;
    uint16_t vram_address;
    uint8_t uploaded_weapon;
    uint8_t uploaded_pose;
    uint8_t uploaded_sub_frame;
    uint8_t valid;
} HcSaturnDynamicEye;

/* Compact 2 MB Saturn packed variable-size ring/LRU RAM pose cache. */
typedef struct {
    uint8_t *data;
    uint16_t capacity_sectors;
    uint16_t cursor_sector;
} HcSaturnVmCachePool;

typedef struct {
    uint16_t disc_sector;
    uint16_t sector_count;
    uint16_t pool_sector; /* bit 15 = pool index (0..1), bits 0..14 = sector offset */
    uint16_t lru_stamp;
} HcSaturnVmCacheEntry;

typedef struct {
    HcFpSprite sprite;
    HcFpBandPlan bands;
    const void *pixels;
    uint16_t address;
} HcSaturnBandedPose;

typedef struct {
    /* Universal dynamic single-slot per-eye banded viewmodels (MATCHFP.HCB v4). */
    HcSaturnDiscFile banded_file;
    HcFpSpriteIndex banded_index;
    HcSaturnDynamicEye dyn_eye[HC_VIEWS];
    const uint8_t *slice_data[2];
    uint32_t slice_base[2];
    uint32_t slice_bytes[2];
    HcSaturnVmCachePool cache_pools[HC_VIEWMODEL_CACHE_POOLS];
    HcSaturnVmCacheEntry cache_entries[HC_VIEWMODEL_CACHE_ENTRIES];
    uint32_t cache_clock;
    uint32_t verified_mask[HC_VIEWMODEL_VERIFIED_WORDS];
    HcSaturnDiscStream stream_service;
    HcEdition map_edition;
    uint16_t camo_grda;
    uint8_t unified;
    uint8_t resident_all;
    uint8_t has_stream_service;
    uint8_t active_pool;
#ifndef HC_RENDER_PROBE_VIEWMODEL_BANDED
    /* Legacy fallback residency (used only when opened via legacy MATCHFP.HCF path). */
    HcSaturnViewmodelPose weapon[HC_WEAPONS][HC_VIEWMODEL_BASE_POSES];
    HcSaturnViewmodelPose shotgun[HC_VIEWMODEL_SHOTGUN_POSES];
    HcFpBandPlan shotgun_bands[HC_VIEWMODEL_SHOTGUN_POSES];
    HcSaturnBandedPose plasma[HC_VIEWMODEL_PLASMA_POSES];
    const void *plasma_uploaded;
    uint16_t plasma_upload_address;
#endif
    int first_sprite, end_sprite;
    unsigned views;
    uint8_t camo_active[HC_VIEWS];
} HcSaturnViewmodelSet;

/* Fixed VDP1 VRAM reservation for the universal dynamic single-slot per-eye viewmodel layer:
   <= 56 KiB solo (2 sprite IDs), <= 48 KiB split total (3 sprite IDs). */
void hc_saturn_viewmodels_vram_budget(unsigned views, size_t *bytes_out, unsigned *slots_out);

/* Open unified lossless banded MATCHFP.HCB (HCFB v4) with 1 fixed VDP1 VRAM upload slot
   per eye. If expansion (4 MB Cart RAM) has enough room, loads the active (edition, layout)
   slices completely into expansion RAM (0 disc reads for the entire match). Otherwise keeps
   MATCHFP.HCB open and streams per-weapon contiguous poses into ram_cache on weapon switch. */
HcStatus hc_saturn_viewmodels_open_banded(HcSaturnViewmodelSet *out, HcEdition edition,
                                          unsigned views, HcBuffer index, HcBuffer ram_cache,
                                          HcBuffer *expansion, const HcSaturnDiscStream *service);
/* Attach additional post-load Low WRAM pool to eliminate 2 MB combat CD-ROM cache thrashing. */
void hc_saturn_viewmodels_attach_cache(HcSaturnViewmodelSet *set, HcBuffer extra);

/* Call BEFORE hc_saturn_scene_begin(). Uploads ONLY the active (weapon, pose, sub_frame)
   banded pixels into eye's fixed VDP1 VRAM slot via jo_dma_copy() when the key changes
   (0 ms DMA cost on idle frames). */
HcStatus hc_saturn_viewmodels_prepare(HcSaturnViewmodelSet *set, unsigned eye,
                                      HcWeaponId weapon, HcFpPose pose, uint8_t sub_frame);

/* Stage the prepared dynamic viewmodel frame on eye (hides cleanly when zoomed). */
HcStatus hc_saturn_viewmodels_stage_frame(const HcSaturnViewmodelSet *set, unsigned eye,
                                          HcWeaponId weapon, HcFpPose requested,
                                          uint8_t sub_frame, uint8_t zoom_level, HcFpPose *drawn);

/* Legacy viewmodel set openers & plasma helpers (preserved for compatibility). */
HcStatus hc_saturn_viewmodels_open(HcSaturnViewmodelSet *, HcEdition, unsigned views,
                                  uint16_t weapons, HcBuffer index, HcBuffer scratch);
HcStatus hc_saturn_viewmodels_preload_plasma(HcSaturnViewmodelSet *, HcEdition,
                                             HcBuffer index, HcBuffer scratch);
HcStatus hc_saturn_viewmodels_prepare_plasma(HcSaturnViewmodelSet *, HcFpPose);
HcStatus hc_saturn_viewmodels_stage(const HcSaturnViewmodelSet *, unsigned eye,
                                   HcWeaponId, HcFpPose requested, HcFpPose *drawn);
HcStatus hc_saturn_viewmodels_stage_zoomed(const HcSaturnViewmodelSet *, unsigned eye,
                                           HcWeaponId, HcFpPose requested, uint8_t zoom_level,
                                           HcFpPose *drawn);
HcStatus hc_saturn_viewmodels_close(HcSaturnViewmodelSet *);

/* Enable/disable VDP1 hardware translucent Gouraud (color_calc = 7) 1P Active Camouflage. */
void hc_saturn_viewmodels_set_camo(HcSaturnViewmodelSet *set, unsigned eye, uint8_t camo_active);
/* Set per-eye screen-space offset (recoil, pump-rack, walk bob).
   Applies identically to VDP1 weapon sprites, AR display, plasma meter, and 1P arm Fresnel mask. */
void hc_saturn_viewmodels_set_offset(unsigned eye, int16_t dx, int16_t dy);
void hc_saturn_viewmodels_get_offset(unsigned eye, int16_t *dx, int16_t *dy);
/* Returns the active pose sub_frame last prepared/staged on eye (0 when idle/default). */
uint8_t hc_saturn_viewmodels_get_subframe(unsigned eye);
/* Set reload progress (kept as lightweight state accessor for compatibility). */
void hc_saturn_viewmodels_set_reload_progress(unsigned eye, uint8_t progress_q8, bool active);
/* Returns true when the first-person weapon viewmodel should be suppressed for scope zoom. */
bool hc_saturn_viewmodel_hidden_for_zoom(HcWeaponId weapon, uint8_t zoom_level);

/* Owned pose sub_frame mappers (pure 32-bit integer math, 0 ___divdi3). */
uint8_t hc_saturn_viewmodel_needler_subframe(unsigned loaded);
uint8_t hc_saturn_viewmodel_reload_subframe(unsigned reload_wait, unsigned reload_ticks);
uint8_t hc_saturn_viewmodel_melee_subframe(unsigned melee_wait, unsigned melee_ticks, unsigned melee_key);
uint8_t hc_saturn_viewmodel_overheat_subframe(unsigned heat_u8, uint32_t tick, bool overheated);

/* Load FPARMS.HCM (1P arm-only Fresnel shield masks + owned plasma shield noise tile)
   into caller-owned Low WRAM storage (~10-16 KiB, zero VDP1 VRAM cost). */
HcStatus hc_saturn_fp_arm_mask_open(HcSaturnFpArmMask *mask, HcEdition edition, HcBuffer storage);
void hc_saturn_fp_arm_mask_close(HcSaturnFpArmMask *mask);
bool hc_saturn_fp_arm_mask_bounds_offset(const HcSaturnFpArmMask *mask, unsigned views, unsigned eye,
                                         HcWeaponId weapon, HcFpPose pose,
                                         int16_t dx, int16_t dy, jo_vdp1_window *out_clip);
bool hc_saturn_fp_arm_mask_bounds(const HcSaturnFpArmMask *mask, unsigned views, unsigned eye,
                                  HcWeaponId weapon, HcFpPose pose, jo_vdp1_window *out_clip);
unsigned hc_saturn_fp_arm_mask_paint_offset(const HcSaturnFpArmMask *mask, volatile uint16_t *surface,
                                            unsigned stride, const jo_vdp1_window *window,
                                            unsigned views, HcWeaponId weapon, HcFpPose pose,
                                            int16_t dx, int16_t dy,
                                            HcSaturnFpArmFxMode mode, uint8_t recharge_q8, uint32_t tick);
unsigned hc_saturn_fp_arm_mask_paint(const HcSaturnFpArmMask *mask, volatile uint16_t *surface,
                                     unsigned stride, const jo_vdp1_window *window,
                                     unsigned views, HcWeaponId weapon, HcFpPose pose,
                                     HcSaturnFpArmFxMode mode, uint8_t recharge_q8, uint32_t tick);

#endif

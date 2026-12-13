#ifndef HC_SATURN_VEHICLE_LAYER_H
#define HC_SATURN_VEHICLE_LAYER_H

#include <jo/jo.h>
#include "hc/sim.h"

enum {
    HC_SATURN_VEHICLE_MAX_VERTS = 256,
    HC_SATURN_VEHICLE_MAX_FACES = 256,
    HC_SATURN_VEHICLE_MAX_PARTS = 3,
    HC_SATURN_VEHICLE_MAX_PALETTES = 8,
    HC_SATURN_VEHICLE_WHEELS = 4,
    HC_SATURN_VEHICLE_WHEEL_VIEWS = 16,
    HC_SATURN_VEHICLE_WHEEL_SPINS = 8,
    HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES = 72,
    HC_SATURN_VEHICLE_ENTER_PX = 52,
    HC_SATURN_VEHICLE_LEAVE_PX = 40,
    HC_SATURN_VEHICLE_HYBRID_VRAM_CAP = 164u * 1024u,
    HC_SATURN_VEHICLE_HYBRID_SPRITE_CAP = 100u,
    HC_VEHICLE_FACE_TWO_SIDED = 1u << 0,
    HC_VEHICLE_FACE_IS_TRI = 1u << 1,
    HC_VEHICLE_FACE_EMISSIVE = 1u << 2,
    HC_VEHICLE_PATCH_8X8 = 0u,
    HC_VEHICLE_PATCH_16X8 = 1u,
    HC_VEHICLE_PATCH_SIZE_MASK = 1u,
    HC_VEHICLE_PATCH_HALF_TRANS = 1u << 1
};

typedef enum {
    /* Right-handed +Y up, +Z forward, +X left source hull axes (native scale16 Q16.16). */
    HC_VEHICLE_AXES_Y_UP_Z_FWD = 0,
    /* Native Saturn/Jo world axes: +X forward, -Y up, +Z left (native scale16 Q16.16). */
    HC_VEHICLE_AXES_NATIVE = 1
} HcSaturnVehicleAxes;

/* Compact 12-byte articulated VDP1 CLUT4 face descriptor (native quad or triangle). */
typedef struct {
    uint16_t v[4];          /* Vertex indices (v[3] == v[2] when HC_VEHICLE_FACE_IS_TRI is set) */
    uint16_t tex_off_div8;  /* Patch byte offset / 8 from vehicle atlas VRAM base */
    uint8_t size_code;      /* bit 0: 8x8 (0) or 16x8 (1), bit 1: VDP1 half-transparent glass/plasma */
    uint8_t meta;           /* bits 0..2: flags, bits 3..4: part_id (0..2), bits 5..7: palette_id (0..7) */
} HcSaturnVehicleFace;

/* Source-derived articulated 3D hull (VEHHYBR.HCB v3 CLUT4 atlas) + optional spinning wheel bank.
   Geometry pointers must remain immutable and live while the map is open. */
typedef struct {
    const jo_pos3D_fixed *vertices;
    const HcSaturnVehicleFace *faces;
    const jo_color *palettes;       /* palette_count * 16 RGB555 entries (transient after upload) */
    const uint8_t *atlas_bytes;     /* Contiguous 8-byte-aligned 4-bit patches (transient after upload) */
    uint32_t atlas_size;            /* Bytes in atlas_bytes (multiple of 8) */
    uint16_t vertices_count;
    uint16_t faces_count;
    uint16_t part_vert_end[HC_SATURN_VEHICLE_MAX_PARTS];     /* Cumulative vertex counts for parts 0..2 */
    jo_pos3D_fixed part_pivots[HC_SATURN_VEHICLE_MAX_PARTS]; /* Q16 local pivots for parts 0..2 */
    uint8_t palette_count;          /* 1..HC_SATURN_VEHICLE_MAX_PALETTES */
    uint8_t axes;                   /* HcSaturnVehicleAxes */
    uint8_t has_wheels;             /* 1 for wheeled hulls (Warthog/Rocket Warthog), 0 otherwise */
    uint8_t wheel_cell;             /* Wheel sprite width & height in pixels (multiple of 8, e.g. 24) */
    const jo_pos3D_fixed *wheel_centers; /* HC_SATURN_VEHICLE_WHEELS entries when has_wheels != 0 */
    jo_fixed wheel_radius;          /* Native Q16.16 wheel sprite half-extent */
    const jo_color *wheel_pixels;   /* wheel_frame_count * wheel_cell * wheel_cell RGB555 texels */
    uint16_t wheel_frame_count;
    const uint8_t *wheel_table;     /* [16 * 16] yaw*16 + spin*2 + side -> frame*2 | hflip */
    jo_fixed bounding_radius;       /* Native Q16.16 bounding radius for LOD span and frustum test */
    int32_t ground_offset;          /* Native Q16.16 Jo-Y offset (0 when model origin is on ground) */
} HcSaturnVehicleHybridModel;

typedef struct {
    const HcSaturnVehicleHybridModel *models[HC_VEHICLE_COUNT];
} HcSaturnVehicleHybridBank;

/* Optional live dynamic pose override for any multiplayer vehicle site
   (Warthog, Rocket Warthog, Ghost, Scorpion, Banshee, Gun Turret). */
typedef struct {
    HcCollisionPoint position;
    uint16_t yaw;
    int16_t pitch;
    int16_t roll;
    uint16_t turret_yaw;
    int16_t turret_pitch;
    uint8_t wheel_spin; /* 0..7 phase */
    uint8_t active;
} HcSaturnVehiclePose;

typedef struct {
    uint32_t near_staged[HC_VIEWS];
    uint32_t far_staged[HC_VIEWS];
    uint32_t budget_fallbacks[HC_VIEWS];
    uint32_t hull_vram_bytes;
    uint32_t indexed_faces;
    uint32_t rgb_faces;
} HcSaturnVehicleStats;

void hc_saturn_vehicle_budget(unsigned map, HcGameMode, size_t *bytes, unsigned *sprites);
HcStatus hc_saturn_vehicles_open(unsigned map, HcEdition, HcMatch *, HcBuffer scratch);
HcStatus hc_saturn_vehicles_close(void);
HcStatus hc_saturn_vehicles_stage(const HcMatch *, unsigned view, HcCollisionPoint camera, uint32_t *mask);

/* Register optional owned-source hybrid 3D hull + wheel bank before open.
   Pass NULL to use far whole-vehicle sprites only. */
HcStatus hc_saturn_vehicles_set_hybrid_bank(const HcSaturnVehicleHybridBank *bank);
/* Query VRAM, sprite-ID, and Low Work RAM geometry arena budget for disc-streamed
   VEHHYBR.HCB ("HCVH" v3) hybrid models present on `map`. Returns HC_MISSING_SOURCE
   when VEHHYBR.HCB is absent on disc (0 B on indoor maps with no vehicles). */
HcStatus hc_saturn_vehicles_budget_hybrid_disc(unsigned map, HcGameMode mode, HcBuffer scratch,
                                               size_t *vram_bytes, unsigned *sprites,
                                               size_t *geom_bytes);
/* Stream the active map's verified VEHHYBR.HCB models into VDP1 VRAM and persistent
   4-byte-aligned `geom_arena` (caller Low Work RAM). Call immediately after
   hc_saturn_vehicles_open() so hc_saturn_vehicles_close() frees all sprites LIFO.
   Fails closed / falls back to far sprites cleanly without faulting map open. */
HcStatus hc_saturn_vehicles_open_hybrid_disc(unsigned map, HcGameMode mode,
                                             HcBuffer geom_arena, HcBuffer scratch);
/* Configure per-view VDP1 command ceiling used for hybrid budget fallback checks. */
void hc_saturn_vehicles_set_command_budget(uint32_t command_capacity);
/* Update or clear per-site live dynamic pose overrides (cleared on open/close). */
HcStatus hc_saturn_vehicles_set_pose(uint16_t site_source, const HcSaturnVehiclePose *pose);
void hc_saturn_vehicles_clear_poses(void);
/* Read cumulative hybrid LOD and VRAM statistics for the active map. */
void hc_saturn_vehicles_stats(HcSaturnVehicleStats *out);
#ifdef HC_MATCH_WARTHOGS
int hc_saturn_driver_overflow(const HcMatchWarthog *car, const jo_vdp1_window *window);
#endif

#endif

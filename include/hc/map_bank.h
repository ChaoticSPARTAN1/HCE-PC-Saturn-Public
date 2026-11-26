#ifndef HC_MAP_BANK_H
#define HC_MAP_BANK_H

#include "hc/core.h"

enum {
    HC_MAP_SECTOR_BYTES = 2048, HC_MAP_INDEX_HEADER_BYTES = 96,
    HC_MAP_INDEX_ENTRY_BYTES = 64, HC_MAP_GEOMETRY_HEADER_BYTES = 32,
    HC_MAP_TRIANGLE_BYTES = 24, HC_MAP_TRIANGLE_COMPACT_BYTES = 8,
    HC_MAP_QUAD_COMPACT_BYTES = 12, HC_MAP_SPAWN_BYTES = 32,
    HC_MAP_TEXTURE_HEADER_BYTES = 64, HC_MAP_TEXTURE_ENTRY_BYTES = 40,
    HC_MAP_SPAWN_SLAYER = 1, HC_MAP_MATERIAL_LIGHTMAP_UV = 1,
    HC_MAP_MATERIAL_SIDEDNESS_PRESENT = 2, HC_MAP_MATERIAL_TWO_SIDED = 4,
    HC_MAP_PICKUP_BYTES = 52, HC_MAP_ITEM_BYTES = 20, HC_MAP_FLAG_BYTES = 28,
    HC_MAP_OBJECT_BYTES = 56, HC_MAP_FLAG_CTF = 0, HC_MAP_TELEPORT_FROM = 6, HC_MAP_TELEPORT_TO = 7,
    HC_MAP_SPAWN_TYPE_CTF = 1, HC_MAP_SPAWN_TYPE_ALL_GAMES = 12,
    HC_MAP_PICKUP_SLAYER = 1, HC_MAP_LADDER_BYTES = 28, HC_MAP_LADDER_LIMIT = 256,
    HC_MAP_PORTALS_HEADER_BYTES = 28
};

typedef enum {
    HC_MAP_GEOMETRY = 1, HC_MAP_SPAWNS, HC_MAP_COLLISION, HC_MAP_VISIBILITY,
    HC_MAP_MATERIALS, HC_MAP_SCENARIO, HC_MAP_PICKUPS, HC_MAP_NETGAME_FLAGS, HC_MAP_OBJECTS,
    HC_MAP_CONTACT_MATERIALS, HC_MAP_LADDERS, HC_MAP_PROJECTION, HC_MAP_PORTALS
} HcMapSection;

typedef enum {
    HC_MAP_SCENERY, HC_MAP_BIPED, HC_MAP_VEHICLE, HC_MAP_EQUIPMENT, HC_MAP_WEAPON,
    HC_MAP_MACHINE, HC_MAP_CONTROL, HC_MAP_LIGHT_FIXTURE, HC_MAP_SOUND_SCENERY,
    HC_MAP_OBJECT_KINDS
} HcMapObjectKind;

typedef struct {
    uint32_t kind, bsp, first, count, offset, bytes, crc32;
    int32_t bounds[6];
} HcMapEntry;

typedef struct {
    const uint8_t *index;
    uint32_t index_bytes, file_bytes, entries, map_index, edition, bsps;
    uint32_t vertices, triangles, materials, spawns, geometry_page_bytes;
    HcHash source;
} HcMapBank;

typedef struct {
    size_t index_bytes, bank_bytes;
    uint32_t entries, bsps;
} HcMapBankLimits;

typedef struct {
    const uint8_t *vertices, *triangles;
    uint32_t bsp, first, vertex_count, triangle_count, vertex_stride, triangle_stride;
} HcMapGeometryPage;

typedef struct {
    int32_t position[3];
    uint32_t source_index;
    uint16_t yaw;
    int16_t team, bsp, types[4];
    uint16_t flags;
} HcMapSpawn;

typedef struct {
    uint32_t bsp, material, first_surface, surfaces, shader, shader_class;
    uint32_t base_bitmap, lightmap_bitmap, lightmap_image, flags;
} HcMapMaterial;

typedef struct {
    const uint8_t *records;
    uint32_t count, stride;
} HcMapTable;

typedef struct {
    const uint8_t *records;
    uint32_t id, count, stride;
} HcMapScenarioBlock;

typedef struct {
    const uint8_t *pickups, *items;
    uint32_t count, item_count;
} HcMapPickupTable;

typedef struct {
    int32_t position[3];
    uint32_t source_index, flags, collection, first_item, items;
    uint16_t yaw;
    int16_t team, spawn_time, collection_spawn_time, types[4];
    uint16_t selector_flags;
} HcMapPickup;

typedef struct {
    uint32_t collection, source_index, datum, tag_class, weight_f32;
} HcMapItem;

typedef struct {
    int32_t position[3];
    uint32_t source_index, weapon_group;
    uint16_t yaw;
    int16_t type, usage_id;
} HcMapFlag;

typedef struct {
    int32_t entrance[3], exit[3];
    uint16_t yaw_delta;
} HcMapTeleporter;

typedef struct {
    const uint8_t *data;
    uint32_t bytes;
    uint16_t bsp, cluster_count, portal_count, vertex_count, portal_indices_count;
} HcMapPortals;

typedef struct {
    uint32_t source_surface;
    int32_t x, y;
    int16_t normal_x, normal_y;
    int32_t half_width, bottom, top;
} HcMapLadder;

typedef struct {
    int32_t position[3];
    uint32_t source_index, kind, datum, tag_class, not_placed, spawn_flags, fields_present;
    uint16_t rotation[3];
    int16_t palette, name, desired_permutation, multiplayer_team;
    uint16_t bsp_indices;
} HcMapObject;

typedef struct {
    uint32_t datum, image, face, mip;
} HcMapTextureKey;

typedef struct {
    HcMapTextureKey key;
    uint32_t width, height, offset, bytes, crc32;
} HcMapTexture;

typedef struct {
    const uint8_t *index;
    uint32_t index_bytes, file_bytes, entries;
    HcHash source;
} HcMapTextures;

/* Open reads the sector-aligned index only. File length is the exact source file
   size reported by the storage backend. Source hash binding belongs to the
   caller, and opened input bytes must remain immutable while views are live.
   All outputs remain untouched on failure. */
HcStatus hc_map_index_size(const void *, size_t, const HcMapBankLimits *, uint32_t *);
/* The name includes a terminating NUL. Supply a ten-byte destination. */
HcStatus hc_map_file_name(uint32_t, int, char[10]);
HcStatus hc_map_open(const void *, size_t, size_t, const HcMapBankLimits *, HcMapBank *);
HcStatus hc_map_entry_at(const HcMapBank *, uint32_t, HcMapEntry *);
HcStatus hc_map_find(const HcMapBank *, HcMapSection, uint32_t, uint32_t, HcMapEntry *);
HcStatus hc_map_validate_section(const HcMapEntry *, const void *, size_t);

/* Validate streamed pages once, then decode immutable big-endian records. */
HcStatus hc_map_geometry_open(const HcMapEntry *, const void *, size_t, HcMapGeometryPage *);
HcStatus hc_map_vertex_at(const HcMapGeometryPage *, uint32_t, int32_t[7]);
HcStatus hc_map_position_at(const HcMapGeometryPage *, uint32_t, int32_t[3]);
HcStatus hc_map_triangle_at(const HcMapGeometryPage *, uint32_t, uint32_t[6]);
HcStatus hc_map_quad_at(const HcMapGeometryPage *, uint32_t, uint32_t[6]);
HcStatus hc_map_spawns_open(const HcMapEntry *, const void *, size_t, HcMapTable *);
HcStatus hc_map_spawn_at(const HcMapTable *, uint32_t, HcMapSpawn *);
HcStatus hc_map_materials_open(const HcMapEntry *, const void *, size_t, HcMapTable *);
HcStatus hc_map_material_at(const HcMapTable *, uint32_t, HcMapMaterial *);
HcStatus hc_map_scenario_block(const HcMapEntry *, const void *, size_t, uint32_t, HcMapScenarioBlock *);
HcStatus hc_map_pickups_open(const HcMapEntry *, const void *, size_t, HcMapPickupTable *);
HcStatus hc_map_pickup_at(const HcMapPickupTable *, uint32_t, HcMapPickup *);
HcStatus hc_map_item_at(const HcMapPickupTable *, uint32_t, HcMapItem *);
HcStatus hc_map_flags_open(const HcMapEntry *, const void *, size_t, HcMapTable *);
HcStatus hc_map_flag_at(const HcMapTable *, uint32_t, HcMapFlag *);
HcStatus hc_map_ctf_bases(const HcMapTable *, HcMapFlag out[2]);
/* Preserve entrance order and bind the first target of each source usage ID.
   A null output with zero capacity queries the required count. */
HcStatus hc_map_teleporters(const HcMapTable *, HcMapTeleporter *, size_t capacity, size_t *count);
HcStatus hc_map_ladders_open(const HcMapEntry *, const void *, size_t, HcMapTable *);
HcStatus hc_map_ladder_at(const HcMapTable *, uint32_t, HcMapLadder *);
HcStatus hc_map_portals_open(const HcMapEntry *, const void *, size_t, HcMapPortals *);
HcStatus hc_map_objects_open(const HcMapEntry *, const void *, size_t, HcMapTable *);
HcStatus hc_map_object_at(const HcMapTable *, uint32_t, HcMapObject *);

/* Texture lookup returns the original decoded RGBA plane's CD address and
   dimensions. The caller controls buffer size and reads only required sectors.
   The complete plane can be checked against crc32 when verifying installation. */
HcStatus hc_map_texture_index_size(const void *, size_t, const HcMapBankLimits *, uint32_t *);
HcStatus hc_map_textures_open(const void *, size_t, size_t, const HcMapBankLimits *, HcMapTextures *);
HcStatus hc_map_texture_find(const HcMapTextures *, HcMapTextureKey, HcMapTexture *);
uint32_t hc_map_crc32(const void *, size_t);
/* Accumulate discontiguous buffers from UINT32_MAX, then complement once. */
uint32_t hc_map_crc32_update(uint32_t, const void *, size_t);

#endif

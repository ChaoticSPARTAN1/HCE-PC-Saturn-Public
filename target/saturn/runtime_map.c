#include "runtime_map.h"
#include <string.h>

#ifdef __sh__
#pragma GCC optimize("Os")
#endif

static void *reserve(HcBuffer *arena, size_t bytes) {
    size_t start;

    if (arena->used > SIZE_MAX - 3) return NULL;
    start = (arena->used + 3) & ~(size_t)3;
    if (start > arena->capacity || bytes > arena->capacity - start) return NULL;
    arena->used = start + bytes;
    return (uint8_t *)arena->data + start;
}

static HcStatus read_bytes(HcSaturnDiscFile *file, const HcSaturnDiscStream *service,
                            uint32_t offset, HcBuffer *buffer) {
    if (!service) return hc_saturn_disc_read(file, offset, buffer->capacity, buffer);
    HcSaturnDiscStream stream = *service;
    stream.file = file;
    return hc_saturn_disc_stream_read(&stream, offset, buffer->capacity, buffer);
}

static HcStatus read_index(HcSaturnDiscFile *file, const HcSaturnDiscStream *service,
                            HcBuffer *arena, const HcMapBankLimits *limits,
                          int texture, void **index, uint32_t *index_bytes) {
    uint32_t first[HC_DISC_SECTOR_BYTES / sizeof(uint32_t)];
    HcBuffer header = {first, sizeof(first), 0};
    HcStatus status = read_bytes(file, service, 0, &header);
    if (status != HC_OK) return status;
    if (texture) status = hc_map_texture_index_size(first, sizeof(first), limits, index_bytes);
    else status = hc_map_index_size(first, sizeof(first), limits, index_bytes);
    if (status != HC_OK) return status;
    *index = reserve(arena, *index_bytes);
    if (!*index) return HC_CAPACITY;
    memcpy(*index, first, sizeof(first));
    if (*index_bytes == sizeof(first)) return HC_OK;
    HcBuffer remaining = {(uint8_t *)*index + sizeof(first), *index_bytes - sizeof(first), 0};
    return read_bytes(file, service, sizeof(first), &remaining);
}

static HcStatus read_section(HcSaturnRuntimeMap *map, const HcSaturnDiscStream *service,
                            HcBuffer *arena, HcMapSection kind,
                            uint32_t bsp, HcMapEntry *entry, void **data) {
    HcStatus status = hc_map_find(&map->bank, kind, bsp, 0, entry);
    if (status != HC_OK) return status;
    *data = reserve(arena, entry->bytes);
    if (!*data) return HC_CAPACITY;
    HcBuffer buffer = {*data, entry->bytes, 0};
    return read_bytes(&map->geometry_file, service, entry->offset, &buffer);
}

static HcStatus read_teleporters(HcSaturnRuntimeMap *map, const HcSaturnDiscStream *service,
                                 HcBuffer *arena, HcBuffer scratch) {
    HcMapEntry entry;
    HcMapTable flags;
    HcMapTeleporter *teleporters;
    size_t count;
    HcStatus status = hc_map_find(&map->bank, HC_MAP_NETGAME_FLAGS, UINT32_MAX, 0, &entry);
    if (status == HC_MISSING_SOURCE) return HC_OK;
    if (status != HC_OK) return status;
    if (entry.bytes > scratch.capacity) return HC_CAPACITY;
    scratch.capacity = entry.bytes;
    status = read_bytes(&map->geometry_file, service, entry.offset, &scratch);
    if (status == HC_OK) status = hc_map_flags_open(&entry, scratch.data, scratch.used, &flags);
    if (status == HC_OK) {
        status = hc_map_ctf_bases(&flags,map->ctf_bases);
        if (status == HC_OK) map->ctf_available = 1;
        else if (status == HC_MISSING_SOURCE) status = HC_OK;
    }
    if (status == HC_OK) {
        HcCollisionPoint *hill = reserve(arena, HC_MATCH_HILL_LIMIT * sizeof(*hill));
        if (!hill) return HC_CAPACITY;
        status = hc_match_read_objectives(&flags, hill, &map->objectives);
        if (status != HC_OK) return status;
        arena->used -= (HC_MATCH_HILL_LIMIT - map->objectives.count) * sizeof(*hill);
    }
    if (status == HC_OK) status = hc_map_teleporters(&flags, NULL, 0, &count);
    if (status != HC_OK || !count) return status;
    teleporters = reserve(arena, count * sizeof(*teleporters));
    if (!teleporters) return HC_CAPACITY;
    status = hc_map_teleporters(&flags, teleporters, count, &map->teleporter_count);
    if (status == HC_OK) map->teleporters = teleporters;
    return status;
}

static HcStatus read_world_tables(HcSaturnRuntimeMap *map, const HcSaturnDiscStream *service,
                                  HcBuffer *arena, HcBuffer *contacts, HcBuffer scratch) {
    HcMapEntry entry;
    void *data;
    HcMapTable spawn_table;
    HcMatchSpawn *spawns;
    HcStatus status;

    status = read_section(map, service, arena, HC_MAP_COLLISION, 0, &entry, &data);
    if (status != HC_OK) return status;
    status = hc_map_validate_section(&entry, data, entry.bytes);
    if (status != HC_OK) return status;
    HcCollisionWireLimits collision_limits = {entry.bytes, entry.bytes / 18, entry.count, UINT32_C(0x7fffffff)};
    status = hc_collision_wire_open(data, entry.bytes, &collision_limits, &map->collision);
    if (status != HC_OK) return status;
    if (map->collision.node_count != entry.count) return HC_INTEGRITY;

    status = read_section(map, service, contacts, HC_MAP_CONTACT_MATERIALS, 0, &entry, &data);
    if (status == HC_OK) {
        status = hc_map_validate_section(&entry, data, entry.bytes);
        if (status == HC_OK) status = hc_collision_materials_open(data, entry.bytes, &map->contact_materials);
        if (status != HC_OK) return status;
        if (map->contact_materials.plane_count != map->collision.plane_count ||
            map->contact_materials.leaf_count != map->collision.leaf_count ||
            entry.count != map->collision.leaf_count) return HC_INTEGRITY;
    } else if (status != HC_MISSING_SOURCE) return status;

    status = read_section(map, service, arena, HC_MAP_VISIBILITY, 0, &entry, &data);
    if (status != HC_OK) return status;
    status = hc_map_validate_section(&entry, data, entry.bytes);
    if (status != HC_OK) return status;
    HcVisibilityLimits visibility_limits = {entry.bytes, entry.bytes / 4, map->bank.triangles,
                                             map->collision.leaf_count, entry.bytes / 2};
    status = hc_visibility_open(data, entry.bytes, &visibility_limits, scratch.data, scratch.capacity, &map->visibility);
    if (status != HC_OK) return status;
    if (map->visibility.bsp != 0 || map->visibility.leaves != map->collision.leaf_count ||
        map->visibility.surfaces != map->bank.triangles) return HC_INTEGRITY;

    status = read_section(map, service, arena, HC_MAP_PORTALS, 0, &entry, &data);
    if (status == HC_OK) {
        status = hc_map_portals_open(&entry, data, entry.bytes, &map->portals);
        if (status == HC_OK && (map->portals.bsp != 0 || map->portals.cluster_count != map->visibility.clusters))
            status = HC_INTEGRITY;
    } else if (status == HC_MISSING_SOURCE) {
        status = HC_OK;
    }
    if (status != HC_OK) return status;

    status = read_section(map, service, arena, HC_MAP_MATERIALS, 0, &entry, &data);
    if (status != HC_OK) return status;
    status = hc_map_materials_open(&entry, data, entry.bytes, &map->materials);
    if (status != HC_OK) return status;

    status = read_section(map, service, arena, HC_MAP_SPAWNS, UINT32_MAX, &entry, &data);
    if (status != HC_OK) return status;
    status = hc_map_spawns_open(&entry, data, entry.bytes, &spawn_table);
    if (status != HC_OK) return status;
    map->source_spawns = spawn_table;
    if (spawn_table.count > (arena->capacity - arena->used) / sizeof(*spawns)) return HC_CAPACITY;
    spawns = reserve(arena, spawn_table.count * sizeof(*spawns));
    if (!spawns) return HC_CAPACITY;
    for (uint32_t i = 0; i < spawn_table.count; ++i) {
        HcMapSpawn spawn;
        status = hc_map_spawn_at(&spawn_table, i, &spawn);
        if (status != HC_OK) return status;
        if (!(spawn.flags & HC_MAP_SPAWN_SLAYER)) continue;
        if (spawn.bsp > 0) return HC_INTEGRITY;
        spawns[map->spawn_count++] = (HcMatchSpawn){
            {spawn.position[0], spawn.position[1], spawn.position[2]}, spawn.source_index, spawn.yaw
        };
    }
    map->spawns = spawns;
    arena->used -= (spawn_table.count - map->spawn_count) * sizeof(*spawns);
    if (!map->spawn_count) return HC_MISSING_SOURCE;
    status = read_section(map, service, arena, HC_MAP_PICKUPS, UINT32_MAX, &entry, &data);
    if (status == HC_OK) status = hc_map_pickups_open(&entry, data, entry.bytes, &map->pickups);
    if (status != HC_OK && status != HC_MISSING_SOURCE) return status;
    status = read_section(map, service, arena, HC_MAP_LADDERS, 0, &entry, &data);
    if (status == HC_OK) status = hc_map_ladders_open(&entry, data, entry.bytes, &map->ladders);
    if (status != HC_OK && status != HC_MISSING_SOURCE) return status;
    return read_teleporters(map, service, arena, scratch);
}

static HcStatus open_map(HcSaturnRuntimeMap *out, uint32_t map, const HcHash *source,
                         const HcMapBankLimits *limits, HcBuffer *arena, HcBuffer *contacts, HcBuffer scratch,
                         int source_textures, const HcSaturnDiscStream *service) {
    HcSaturnRuntimeMap next = {0};
    HcBuffer staged, staged_contacts;
    HcStatus status;
    char name[10];
    void *index;
    uint32_t bytes;

    if (!out || out->geometry_file.handle || out->texture_file.handle || !source || !limits ||
        !arena || !arena->data || ((uintptr_t)arena->data & 3u) || arena->used > arena->capacity ||
        !scratch.data || map >= HC_MAPS) return HC_INVALID_ARGUMENT;
    if (contacts && (!contacts->data || ((uintptr_t)contacts->data & 3u) ||
                     contacts->used > contacts->capacity)) return HC_INVALID_ARGUMENT;
    staged = *arena;
    if (contacts) staged_contacts = *contacts;
    status = hc_map_file_name(map, 0, name);
    if (status == HC_OK) status = hc_saturn_disc_open(&next.geometry_file, name);
    if (status == HC_OK) status = read_index(&next.geometry_file, service, &staged, limits, 0, &index, &bytes);
    if (status == HC_OK) status = hc_map_open(index, bytes, next.geometry_file.bytes, limits, &next.bank);
    if (status == HC_OK && (next.bank.map_index != map || next.bank.bsps != 1 ||
        memcmp(next.bank.source.sha256, source->sha256, sizeof(source->sha256)))) status = HC_INTEGRITY;
    if (status == HC_OK && source_textures) {
        status = hc_map_file_name(map, 1, name);
        if (status == HC_OK) status = hc_saturn_disc_open(&next.texture_file, name);
        if (status == HC_OK) status = read_index(&next.texture_file, service, &staged, limits, 1, &index, &bytes);
        if (status == HC_OK) status = hc_map_textures_open(index, bytes, next.texture_file.bytes, limits, &next.textures);
        if (status == HC_OK && memcmp(next.textures.source.sha256, source->sha256, sizeof(source->sha256)))
            status = HC_INTEGRITY;
    }
    if (status == HC_OK)
        status = read_world_tables(&next, service, &staged, contacts ? &staged_contacts : &staged, scratch);
    if (status != HC_OK) {
        hc_saturn_runtime_map_close(&next);
        return status;
    }
    *out = next;
    arena->used = staged.used;
    if (contacts) contacts->used = staged_contacts.used;
    return HC_OK;
}

HcStatus hc_saturn_runtime_map_open(HcSaturnRuntimeMap *out, uint32_t map, const HcHash *source,
                                   const HcMapBankLimits *limits, HcBuffer *arena, HcBuffer scratch) {
    return open_map(out, map, source, limits, arena, NULL, scratch, 1, NULL);
}

HcStatus hc_saturn_runtime_map_open_world(HcSaturnRuntimeMap *out, uint32_t map, const HcHash *source,
                                         const HcMapBankLimits *limits, HcBuffer *arena, HcBuffer scratch,
                                         const HcSaturnDiscStream *service) {
    return open_map(out, map, source, limits, arena, NULL, scratch, 0, service);
}

HcStatus hc_saturn_runtime_map_open_world_split(HcSaturnRuntimeMap *out, uint32_t map, const HcHash *source,
                                               const HcMapBankLimits *limits, HcBuffer *arena, HcBuffer *contacts,
                                               HcBuffer scratch, const HcSaturnDiscStream *service) {
    if (!contacts || contacts == arena) return HC_INVALID_ARGUMENT;
    return open_map(out, map, source, limits, arena, contacts, scratch, 0, service);
}

HcStatus hc_saturn_runtime_map_placements(HcSaturnRuntimeMap *map, HcBuffer *arena,
                                         const HcSaturnDiscStream *service, HcSaturnMapPlacements *out) {
    HcSaturnMapPlacements placements;
    HcMapEntry entry;
    HcBuffer staged;
    void *data;
    HcStatus status;

    if (!map || !map->geometry_file.handle || !arena || !arena->data || ((uintptr_t)arena->data & 3u) ||
        arena->used > arena->capacity || !out) return HC_INVALID_ARGUMENT;
    staged = *arena;
    status = read_section(map, service, &staged, HC_MAP_PICKUPS, UINT32_MAX, &entry, &data);
    if (status == HC_OK) status = hc_map_pickups_open(&entry, data, entry.bytes, &placements.pickups);
    if (status == HC_OK) status = read_section(map, service, &staged, HC_MAP_NETGAME_FLAGS, UINT32_MAX, &entry, &data);
    if (status == HC_OK) status = hc_map_flags_open(&entry, data, entry.bytes, &placements.flags);
    if (status == HC_OK) status = read_section(map, service, &staged, HC_MAP_OBJECTS, UINT32_MAX, &entry, &data);
    if (status == HC_OK) status = hc_map_objects_open(&entry, data, entry.bytes, &placements.objects);
    if (status != HC_OK) return status;
    *out = placements;
    arena->used = staged.used;
    return HC_OK;
}

void hc_saturn_runtime_map_close(HcSaturnRuntimeMap *map) {
    if (!map) return;
    hc_saturn_disc_close(&map->texture_file);
    hc_saturn_disc_close(&map->geometry_file);
    memset(map, 0, sizeof(*map));
}

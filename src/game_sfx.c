#include "hc/game_sfx.h"
#include "hc/map_bank.h"
#include <string.h>

enum { HEADER_BYTES = 32, MAP_BYTES = 16, V1_BINDING_BYTES = 40, V2_BINDING_BYTES = 44, MAX_BINDINGS = 4096 };

static uint32_t be32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

static uint32_t sectors(uint32_t bytes) {
    return (bytes + HC_GAME_SFX_SECTOR - 1) & ~(uint32_t)(HC_GAME_SFX_SECTOR - 1);
}

static HcGameSfxSection section_at(const uint8_t *index, unsigned map) {
    const uint8_t *row = index + HEADER_BYTES + map * MAP_BYTES;
    return (HcGameSfxSection){be32(row), be32(row + 4), be32(row + 8), be32(row + 12)};
}

HcStatus hc_game_sfx_index_open(const void *index, size_t bytes, size_t file_bytes, HcGameSfxIndex *out) {
    const uint8_t *data = index;
    uint32_t next, clips_start, row_bytes, version;
    if (!data || !out) return HC_INVALID_ARGUMENT;
    if (bytes != HC_GAME_SFX_SECTOR || file_bytes > (128u << 20) || file_bytes < bytes ||
        memcmp(data, "HCSF", 4) || be32(data + 8) != bytes ||
        be32(data + 12) != file_bytes || be32(data + 16) != HC_MAPS ||
        be32(data + 24) || be32(data + 28)) return HC_INTEGRITY;
    version = be32(data + 4);
    if (version < 1 || version > 7) return HC_UNSUPPORTED_VERSION;
    row_bytes = version == 1 ? V1_BINDING_BYTES : V2_BINDING_BYTES;
    clips_start = be32(data + 20);
    if (clips_start > file_bytes || clips_start < bytes || clips_start % HC_GAME_SFX_SECTOR ||
        file_bytes % HC_GAME_SFX_SECTOR) return HC_INTEGRITY;
    next = HC_GAME_SFX_SECTOR;
    for (unsigned map = 0; map < HC_MAPS; ++map) {
        HcGameSfxSection section = section_at(data, map);
        if (section.offset != next || section.entries > MAX_BINDINGS ||
            section.bytes != section.entries * row_bytes ||
            sectors(section.bytes) > clips_start - next) return HC_INTEGRITY;
        next += sectors(section.bytes);
    }
    if (next != clips_start) return HC_INTEGRITY;
    for (unsigned i = HEADER_BYTES + HC_MAPS * MAP_BYTES; i < HC_GAME_SFX_SECTOR; ++i) {
        if (data[i]) return HC_INTEGRITY;
    }
    *out = (HcGameSfxIndex){data, (uint32_t)file_bytes, clips_start, row_bytes, version};
    return HC_OK;
}

HcStatus hc_game_sfx_map_section(const HcGameSfxIndex *index, unsigned map, HcGameSfxSection *out) {
    if (!index || !index->index || !out || map >= HC_MAPS) return HC_INVALID_ARGUMENT;
    *out = section_at(index->index, map);
    return HC_OK;
}

static uint32_t row_key(const uint8_t *row) {
    return be32(row) * (HC_SFX_RELOAD_EXIT_FULL + 1) + be32(row + 4);
}

static int valid_event(unsigned subject, unsigned event) {
    if (subject < HC_WEAPONS) return event <= HC_SFX_DETONATE ||
        (subject == HC_PLASMA_PISTOL && event >= HC_SFX_CHARGE_START && event <= HC_SFX_OVERHEAT_RECOIL) ||
        (subject == HC_SHOTGUN && event >= HC_SFX_RELOAD_ENTER && event <= HC_SFX_RELOAD_EXIT_FULL);
    if (subject == HC_SFX_WORLD) return event == HC_SFX_TELEPORT;
    return subject < HC_SFX_GRENADE_BASE + HC_GRENADES &&
           event >= HC_SFX_GRENADE_THROW && event <= HC_SFX_GRENADE_SURFACE_DETONATE;
}

HcStatus hc_game_sfx_page_open(const HcGameSfxIndex *index, const HcGameSfxSection *section,
    const void *page, size_t bytes, HcGameSfxMap *out) {
    const uint8_t *rows = page;
    uint32_t last = 0;
    if (!index || !section || !out) return HC_INVALID_ARGUMENT;
    if ((index->row_bytes != V1_BINDING_BYTES && index->row_bytes != V2_BINDING_BYTES) ||
        section->entries > MAX_BINDINGS || section->bytes != section->entries * index->row_bytes ||
        section->offset < HC_GAME_SFX_SECTOR || section->offset % HC_GAME_SFX_SECTOR ||
        section->offset > index->clips_start || bytes > index->clips_start - section->offset ||
        bytes != sectors(section->bytes) || (!rows && bytes) ||
        hc_map_crc32(rows, section->bytes) != section->crc32) return HC_INTEGRITY;
    for (uint32_t i = 0; i < section->entries; ++i) {
        const uint8_t *row = rows + i * index->row_bytes;
        uint32_t offset = be32(row + 28), clip_bytes = be32(row + 32);
        uint32_t key;
        unsigned subject = be32(row), event = be32(row + 4);
        if (!valid_event(subject, event) || (index->version == 1 && event > HC_SFX_MISFIRE) ||
            (index->version < 5 && event >= HC_SFX_CHARGE_START) ||
            (event >= HC_SFX_RELOAD_ENTER && index->version < 7) ||
            (event >= HC_SFX_OVERHEAT_EXIT && (index->version < 6 || be32(row+8) ||
                be32(row+12) || be32(row+16) || be32(row+40))) ||
            (subject == HC_SFX_WORLD && (index->version < 3 || be32(row + 8) || be32(row + 12) ||
                                        be32(row + 16) || be32(row + 40))) ||
            (subject >= HC_SFX_GRENADE_BASE && (index->version < 4 || be32(row+12) > 1 || be32(row+40) ||
                ((event == HC_SFX_GRENADE_THROW || event == HC_SFX_GRENADE_DETONATE) &&
                 (be32(row+8) || be32(row+12))))) ||
            be32(row + 8) >= (subject >= HC_SFX_GRENADE_BASE ? 33u : 16u) || be32(row + 12) >= 64 ||
            be32(row + 16) >= 65536 || be32(row + 20) >= 64 || be32(row + 24) >= 256 ||
            offset < index->clips_start || offset > index->file_bytes || offset % HC_GAME_SFX_SECTOR ||
            clip_bytes <= 32 || clip_bytes > 32 + 65535 * 4 ||
            sectors(clip_bytes) > index->file_bytes - offset) return HC_INTEGRITY;
        key = row_key(row);
        if (key < last) return HC_INTEGRITY;
        last = key;
    }
    for (uint32_t i = section->bytes; i < bytes; ++i) {
        if (rows[i]) return HC_INTEGRITY;
    }
    *out = (HcGameSfxMap){rows, section->entries, index->file_bytes, index->clips_start, index->row_bytes};
    return HC_OK;
}

HcStatus hc_game_sfx_map_open(const HcGameSfxIndex *index, unsigned map,
    const void *page, size_t bytes, HcGameSfxMap *out) {
    HcGameSfxSection section;
    HcStatus status = hc_game_sfx_map_section(index,map,&section);
    return status == HC_OK ? hc_game_sfx_page_open(index,&section,page,bytes,out) : status;
}

static uint32_t lower_key(const HcGameSfxMap *map, uint32_t key) {
    uint32_t lower = 0, upper = map->count;
    while (lower < upper) {
        uint32_t middle = lower + (upper - lower) / 2;
        if (row_key(map->rows + middle * map->row_bytes) < key) lower = middle + 1;
        else upper = middle;
    }
    return lower;
}

HcStatus hc_game_sfx_range(const HcGameSfxMap *map, unsigned subject, HcGameSfxEvent event,
                          uint32_t *first, uint32_t *count) {
    uint32_t key, begin, end;
    if (!map || !first || !count || first == count || !valid_event(subject, (unsigned)event))
        return HC_INVALID_ARGUMENT;
    key = subject * (HC_SFX_RELOAD_EXIT_FULL + 1) + (uint32_t)event;
    begin = lower_key(map, key);
    end = lower_key(map, key + 1);
    *first = begin;
    *count = end - begin;
    return HC_OK;
}

HcStatus hc_game_sfx_binding_at(const HcGameSfxMap *map, uint32_t index, HcGameSfxBinding *out) {
    const uint8_t *row;
    if (!map || !out || index >= map->count) return HC_INVALID_ARGUMENT;
    row = map->rows + index * map->row_bytes;
    *out = (HcGameSfxBinding){be32(row), be32(row + 4), be32(row + 8), be32(row + 12),
        be32(row + 16), be32(row + 20), be32(row + 24), be32(row + 28), be32(row + 32), be32(row + 36),
        map->row_bytes == V2_BINDING_BYTES ? be32(row + 40) : 0};
    return HC_OK;
}

HcStatus hc_game_sfx_clip_open(const HcGameSfxBinding *binding, const void *data, size_t bytes,
                              HcAudioPcmView *out) {
    const uint8_t *clip = data;
    if (!binding || !clip || !out) return HC_INVALID_ARGUMENT;
    if (binding->bytes <= 32 || binding->bytes > 32 + 65535 * 4 || bytes != sectors(binding->bytes) ||
        hc_map_crc32(clip, binding->bytes) != binding->crc32) return HC_INTEGRITY;
    for (size_t i = binding->bytes; i < bytes; ++i) if (clip[i]) return HC_INTEGRITY;
    return hc_audio_pcm_open(clip, binding->bytes, out);
}

#include "menu_mapcards.h"
#include "hc/map_bank.h"
#include <string.h>

enum {
    CARD_SECTORS = HC_SATURN_CARD_READ_BYTES / HC_SATURN_CARD_SECTOR,
    CARD_BYTES = HC_SATURN_CARD_WIDTH * HC_SATURN_CARD_HEIGHT * 2,
    XBOX_CARDS = 13
};

static uint32_t big32(const uint8_t *data) {
    return (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 | (uint32_t)data[2] << 8 | data[3];
}

HcStatus hc_saturn_menu_cards_open(HcSaturnMenuCardIndex *out, const void *source, size_t bytes, size_t file_bytes) {
    HcSaturnMenuCardIndex index = {0};
    const uint8_t *data = source;
    unsigned map, cursor, sector = 1, cards;
    if (!out || !data) return HC_INVALID_ARGUMENT;
    if (bytes != HC_SATURN_CARD_SECTOR) return HC_INTEGRITY;
    if (!memcmp(data, "HCMCARD2", 8)) cards = HC_MAPS;
    else if (!memcmp(data, "HCMCARD1", 8)) cards = XBOX_CARDS;
    else return HC_INTEGRITY;
    index.file_sectors = 1u + cards*CARD_SECTORS;
    if (file_bytes != index.file_sectors*HC_SATURN_CARD_SECTOR || big32(data+8) != HC_MAPS ||
        big32(data+12) != HC_SATURN_CARD_WIDTH || big32(data+16) != HC_SATURN_CARD_HEIGHT ||
        big32(data+20) != CARD_SECTORS || big32(data+24) != cards ||
        big32(data+28) != file_bytes) return HC_INTEGRITY;
    for (map = 0, cursor = 32; map < HC_MAPS; ++map, cursor += 8) {
        index.sectors[map] = big32(data+cursor);
        index.crc32[map] = big32(data+cursor+4);
        if (cards == HC_MAPS || hc_maps[map].edition == HC_XBOX) {
            if (index.sectors[map] != sector) return HC_INTEGRITY;
            sector += CARD_SECTORS;
        } else if (index.sectors[map] || index.crc32[map]) return HC_INTEGRITY;
    }
    if (sector != index.file_sectors) return HC_INTEGRITY;
    for (; cursor < bytes; ++cursor) if (data[cursor]) return HC_INTEGRITY;
    *out = index;
    return HC_OK;
}

HcStatus hc_saturn_menu_card_load(const HcSaturnMenuCardIndex *index, unsigned map, HcSaturnMenuCardRead read,
                                  void *context, HcBuffer buffer, HcSaturnMenuCard *out) {
    HcStatus status;
    const uint8_t *data;
    unsigned i, sector;
    if (!index || map >= HC_MAPS || !read || !out || !buffer.data || ((uintptr_t)buffer.data & 31u))
        return HC_INVALID_ARGUMENT;
    sector = index->sectors[map];
    if (!sector) return HC_MISSING_SOURCE;
    if (buffer.capacity < HC_SATURN_CARD_READ_BYTES) return HC_CAPACITY;
    if (sector >= index->file_sectors || CARD_SECTORS > index->file_sectors-sector || (sector - 1u) % CARD_SECTORS)
        return HC_INTEGRITY;
    data = buffer.data;
    buffer.used = 0;
    *out = (HcSaturnMenuCard){NULL, HC_MAPS};
    status = read(context, sector * HC_SATURN_CARD_SECTOR, HC_SATURN_CARD_READ_BYTES, &buffer);
    if (status != HC_OK) return status;
    if (buffer.used != HC_SATURN_CARD_READ_BYTES || buffer.data != data ||
        hc_map_crc32(data, CARD_BYTES) != index->crc32[map]) return HC_INTEGRITY;
    for (i = 0; i < CARD_BYTES; i += 2) if (!(data[i] & 0x80u)) return HC_INTEGRITY;
    for (; i < HC_SATURN_CARD_READ_BYTES; ++i) if (data[i]) return HC_INTEGRITY;
    *out = (HcSaturnMenuCard){(const uint16_t *)data, map};
    return HC_OK;
}

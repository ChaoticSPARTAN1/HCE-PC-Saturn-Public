#ifndef HC_SATURN_MENU_MAPCARDS_H
#define HC_SATURN_MENU_MAPCARDS_H

#include "hc/core.h"

enum { HC_SATURN_CARD_WIDTH = 70, HC_SATURN_CARD_HEIGHT = 53,
       HC_SATURN_CARD_SECTOR = 2048, HC_SATURN_CARD_READ_BYTES = 8192 };

typedef struct {
    uint32_t sectors[HC_MAPS], crc32[HC_MAPS], file_sectors;
} HcSaturnMenuCardIndex;

typedef struct {
    const uint16_t *pixels;
    unsigned map;
} HcSaturnMenuCard;

typedef HcStatus (*HcSaturnMenuCardRead)(void *, uint32_t offset, uint32_t bytes, HcBuffer *);

/* Validate the first sector once, then read only the selected map's four
   sectors. Caller owns the read buffer and serializes reads with CDDA.
   A failed read invalidates the card because its backing buffer can change. */
HcStatus hc_saturn_menu_cards_open(HcSaturnMenuCardIndex *, const void *index, size_t index_bytes, size_t file_bytes);
HcStatus hc_saturn_menu_card_load(const HcSaturnMenuCardIndex *, unsigned map, HcSaturnMenuCardRead, void *,
                                  HcBuffer, HcSaturnMenuCard *);

#endif

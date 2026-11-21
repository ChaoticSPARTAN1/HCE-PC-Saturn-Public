#ifndef HC_SATURN_SCENE_ORDER_H
#define HC_SATURN_SCENE_ORDER_H

#include <stdint.h>

typedef struct {
    uint32_t first, end, count;
} HcSaturnViewCommands;

/* Both buffers hold at least range.count indices. The range spans all commands
   of this view and ends before the 16-bit index limit. Equal keys keep their
   original order. The result points into one of the two buffers. */
const uint16_t *hc_saturn_order_view(const uint16_t *keys, const uint8_t *views,
    HcSaturnViewCommands range, unsigned view, uint16_t *order, uint16_t *scratch);

#endif

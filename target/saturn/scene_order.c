#include "scene_order.h"

static inline void prefix_descending(uint16_t buckets[256], unsigned first, unsigned last)
{
    uint16_t next = 0;
    for (unsigned i = last + 1u; i > first;) {
        --i;
        const uint16_t size = buckets[i];
        buckets[i] = next;
        next += size;
    }
}

static inline void scatter(const uint16_t *keys, const uint16_t *input, uint16_t *output,
                           uint16_t buckets[256], uint32_t count, unsigned shift,
                           unsigned first, unsigned last)
{
    prefix_descending(buckets, first, last);
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t index = input[i];
        output[buckets[(keys[index] >> shift) & 255u]++] = index;
    }
}

static inline void scatter_contiguous(const uint16_t *keys, uint32_t begin, uint32_t end,
                                      uint16_t *output, uint16_t buckets[256], unsigned shift,
                                      unsigned first, unsigned last)
{
    prefix_descending(buckets, first, last);
    for (uint32_t i = begin; i < end; ++i)
        output[buckets[(keys[i] >> shift) & 255u]++] = (uint16_t)i;
}

const uint16_t *hc_saturn_order_view(const uint16_t *keys, const uint8_t *views,
    HcSaturnViewCommands range, unsigned view, uint16_t *order, uint16_t *scratch)
{
    if (!range.count) return order;
    if (range.count == 1) {
        order[0] = (uint16_t)range.first;
        return order;
    }

    if (range.count <= 16) {
        uint32_t count = 0;
        for (uint32_t i = range.first; i < range.end; ++i) {
            if (views[i] != view) continue;
            uint32_t pos = count++;
            while (pos && keys[order[pos-1]] < keys[i]) {
                order[pos] = order[pos-1];
                --pos;
            }
            order[pos] = (uint16_t)i;
        }
        return order;
    }

    uint16_t low[256] = {0}, high[256] = {0};
    const uint16_t first_key = keys[range.first];
    uint16_t varying = 0;
    const int contiguous = range.end - range.first == range.count;
    if (contiguous) {
        for (uint32_t i = range.first; i < range.end; ++i) {
            const uint16_t key = keys[i];
            ++low[key & 255u];
            ++high[key >> 8];
            varying |= key ^ first_key;
        }
        const uint16_t minimum = first_key & (uint16_t)~varying;
        const uint16_t maximum = first_key | varying;
        if (varying & 255u) {
            scatter_contiguous(keys, range.first, range.end, scratch, low, 0,
                               minimum & 255u, maximum & 255u);
            if (varying >> 8) {
                scatter(keys, scratch, order, high, range.count, 8,
                        minimum >> 8, maximum >> 8);
                return order;
            }
            return scratch;
        }
        if (varying >> 8) {
            scatter_contiguous(keys, range.first, range.end, order, high, 8,
                               minimum >> 8, maximum >> 8);
            return order;
        }
        for (uint32_t i = 0; i < range.count; ++i)
            order[i] = (uint16_t)(range.first + i);
        return order;
    }

    uint32_t count = 0;
    for (uint32_t i = range.first; i < range.end; ++i) {
        if (views[i] != view) continue;
        const uint16_t key = keys[i];
        order[count++] = (uint16_t)i;
        ++low[key & 255u];
        ++high[key >> 8];
        varying |= key ^ first_key;
    }

    const uint16_t minimum = first_key & (uint16_t)~varying;
    const uint16_t maximum = first_key | varying;
    uint16_t *input = order, *output = scratch;
    if (varying & 255u) {
        scatter(keys, input, output, low, count, 0, minimum & 255u, maximum & 255u);
        input = scratch;
        output = order;
    }
    if (varying >> 8) {
        scatter(keys, input, output, high, count, 8, minimum >> 8, maximum >> 8);
        return output;
    }
    return input;
}

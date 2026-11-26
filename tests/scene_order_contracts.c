#include <assert.h>
#include <stdlib.h>
#include "scene_order.h"

enum { COMMANDS = 16384 };
static uint16_t keys[COMMANDS], order[COMMANDS], scratch[COMMANDS], reference[COMMANDS];
static uint8_t views[COMMANDS];

static int descending(const void *left, const void *right)
{
    const uint16_t a = *(const uint16_t *)left, b = *(const uint16_t *)right;
    if (keys[a] != keys[b]) return keys[a] > keys[b] ? -1 : 1;
    return (a > b)-(a < b);
}

static void compare(unsigned size, unsigned view)
{
    HcSaturnViewCommands range = {0};
    for (unsigned i = 0; i < size; ++i) {
        if (views[i] != view) continue;
        if (!range.count) range.first = i;
        range.end = i+1;
        reference[range.count++] = (uint16_t)i;
    }
    qsort(reference,range.count,sizeof(*reference),descending);
    const uint16_t *result = hc_saturn_order_view(keys,views,range,view,order,scratch);
    assert(result == order || result == scratch);
    for (unsigned i = 0; i < range.count; ++i) assert(result[i] == reference[i]);
}

int main(void)
{
    compare(0,0);
    compare(1,0);
    compare(1,1);
    uint32_t random = 1;
    for (unsigned i = 0; i < COMMANDS; ++i) {
        random = random*UINT32_C(1664525)+UINT32_C(1013904223);
        keys[i] = (uint16_t)(random>>16);
        views[i] = (i % 3) == 0;
    }
    keys[0] = keys[3] = UINT16_MAX;
    keys[5] = keys[7] = 0;
    for (unsigned size = 2; size <= 34; ++size) {
        compare(size,0);
        compare(size,1);
    }
    compare(COMMANDS,0);
    compare(COMMANDS,1);
    for (unsigned i = 0; i < COMMANDS; ++i) {
        views[i] = i >= COMMANDS/2;
        keys[i] = (uint16_t)(keys[i] & 255u);
    }
    compare(COMMANDS,0);
    compare(COMMANDS,1);
    for (unsigned i = 0; i < COMMANDS; ++i) keys[i] = (uint16_t)((keys[i]<<8)|255u);
    compare(COMMANDS,0);
    compare(COMMANDS,1);
    for (unsigned i = 0; i < COMMANDS; ++i) keys[i] = UINT16_MAX;
    compare(COMMANDS,0);
    compare(COMMANDS,1);
    return 0;
}

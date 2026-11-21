#include <jo/jo.h>
#include <string.h>

#include "render_profile.h"

enum { FRAME_HISTORY = 4 };

volatile uint32_t hc_render_profile_frames[FRAME_HISTORY][1+HC_PROFILE_COUNT];
/* samples, largest VBlank interval, missed fields, timer control */
volatile uint32_t hc_render_profile_clock[4];
static volatile uint32_t sequence, ticks, field;
static volatile uint16_t last_counter;
static uint32_t costs[HC_PROFILE_COUNT];

static uint16_t read_counter(void)
{
    uint8_t high, low, check;

    do {
        high = jo_time_peek_byte(RegisterHighFRC);
        low = jo_time_peek_byte(RegisterLowFRC);
        check = jo_time_peek_byte(RegisterHighFRC);
    } while (high != check);
    return (uint16_t)((uint16_t)high << 8 | low);
}

static void sample_clock(void)
{
    const uint16_t now = read_counter();
    const uint16_t delta = now-last_counter;
    const uint32_t current_field = __jo_core_vblank_count;

    ++sequence;
    if (current_field-field != 1) ++hc_render_profile_clock[2];
    ticks += delta;
    field = current_field;
    last_counter = now;
    ++hc_render_profile_clock[0];
    if (delta > hc_render_profile_clock[1]) hc_render_profile_clock[1] = delta;
    ++sequence;
}

HcStatus hc_render_profile_open(void)
{
    last_counter = read_counter();
    field = __jo_core_vblank_count;
    hc_render_profile_clock[3] = jo_time_peek_byte(RegisterTCR);
    return jo_core_add_vblank_callback(sample_clock) ? HC_OK : HC_CAPACITY;
}

uint32_t hc_render_profile_time(void)
{
    uint32_t before, base, after;
    uint16_t last, now;
    do {
        before = sequence;
        base = ticks;
        last = last_counter;
        now = read_counter();
        after = sequence;
    } while ((before&1u) || before != after);
    return base+(uint16_t)(now-last);
}

void hc_render_profile_add(unsigned phase, uint32_t start)
{
    costs[phase] += hc_render_profile_time()-start;
}

void hc_render_profile_publish(uint32_t tag)
{
    volatile uint32_t *frame = hc_render_profile_frames[tag%FRAME_HISTORY];
    for (unsigned i = 0; i < HC_PROFILE_COUNT; ++i)
        frame[i+1] = costs[i];
    frame[0] = tag;
    memset(costs,0,sizeof(costs));
}

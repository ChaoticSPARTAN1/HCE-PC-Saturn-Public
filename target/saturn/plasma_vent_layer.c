#include <jo/jo.h>

#include "plasma_vent_layer.h"
#include "scene_transaction.h"

typedef struct { uint32_t offset, words; } VentPatch;
#include "plasma_vent_source.h"

enum { VENT_HISTORY = (VENT_AGES+2)/3+1 };
typedef struct { uint32_t half_tick, generation; uint8_t variant, slot; } Birth;
typedef struct { uint32_t ages[2], pixels; } VentPaint;
static Birth history[HC_VIEWS][VENT_HISTORY];
static unsigned next_birth[HC_VIEWS];
static VentPaint paint[HC_VIEWS];
static const uint16_t *resident;

HcStatus hc_saturn_plasma_vent_bind(const void *pixels, size_t bytes)
{
    if (!pixels || ((uintptr_t)pixels&1u) || bytes != VENT_PAYLOAD_BYTES)
        return HC_INTEGRITY;
    const uint16_t *words = pixels;
    for (unsigned variant = 0; variant < 2; ++variant) {
        for (unsigned age = 0; age < VENT_AGES; ++age) {
            const VentPatch *p = &vent_patches[variant][age];
            if (p->offset > bytes/2 || p->words > bytes/2-p->offset)
                return HC_INTEGRITY;
            const uint16_t *at = words+p->offset, *end = at+p->words;
            unsigned prior_y = 0;
            while (at < end) {
                if (end-at < 2) return HC_INTEGRITY;
                const unsigned position = *at++;
                const unsigned y = position>>9;
                unsigned length = *at++;
                const unsigned x = position&511u;
                if (y < prior_y || y >= VENT_ROWS || !length || x < VENT_LEFT || x+length > VENT_RIGHT)
                    return HC_INTEGRITY;
                prior_y = y;
                while (length) {
                    if (at == end || !*at) return HC_INTEGRITY;
                    const unsigned word = *at++;
                    if (word&0x8000u) {
                        const unsigned run = ((word>>8)&127u)+1;
                        if ((word&255u) >= VENT_PALETTE_COLORS || run > length)
                            return HC_INTEGRITY;
                        length -= run;
                    } else {
                        --length;
                    }
                }
            }
        }
    }
    resident = words;
    return HC_OK;
}

void hc_saturn_plasma_vent_record(const HcMatch *match, const HcVentPulse *pulse)
{
    if (pulse->actor >= HC_VIEWS || pulse->weapon != HC_PLASMA_PISTOL) return;
    const HcMatchActor *actor = &match->actors[pulse->actor];
    if (!actor->alive || actor->active_weapon != pulse->slot) return;
    const unsigned n = next_birth[pulse->actor]++;
    history[pulse->actor][n%VENT_HISTORY] = (Birth){match->tick*2+pulse->half_tick,
                                                  actor->generation,n&1u,pulse->slot};
}

static unsigned clamp(unsigned value)
{
    return value > 31 ? 31 : value;
}

typedef struct { const uint16_t *next, *end; } VentCursor;

static HcStatus paint_vent(void *context, const jo_vdp1_window *window)
{
    VentPaint *frame = context;
    if (window->left != VENT_LEFT || window->right+1 != VENT_RIGHT ||
        window->bottom-window->top+1 != VENT_ROWS) return HC_INVALID_ARGUMENT;
    VentCursor cursors[VENT_HISTORY];
    unsigned active = 0;
    for (unsigned variant = 0; variant < 2; ++variant) {
        uint32_t ages = frame->ages[variant];
        for (unsigned age = 0; ages; ++age, ages >>= 1) {
            if (!(ages&1u)) continue;
            const VentPatch *p = &vent_patches[variant][age];
            const uint16_t *begin = resident+p->offset;
            cursors[active++] = (VentCursor){begin,begin+p->words};
        }
    }

    uint32_t delta[321] = {0};
    for (int y = window->top; y <= window->bottom; ++y) {
        int left = window->right+1, right = window->left;
        const int sprite_y = y-window->top;
        for (unsigned i = 0; i < active; ++i) {
            VentCursor *cursor = &cursors[i];
            const uint16_t *at = cursor->next;
            while (at < cursor->end && (at[0]>>9) == sprite_y) {
                const int x = *at++&511u, end = x+*at++;
                for (int begin = x; begin < end;) {
                    const unsigned word = *at++;
                    const bool repeated = (word&0x8000u) != 0;
                    const int end_x = begin + (repeated ? ((word>>8)&127u)+1 : 1);
                    if (begin < left) left = begin;
                    if (end_x > right) right = end_x;
                    const uint32_t add = repeated ? vent_palette[word&255u]
                        : (word&31u) | ((word>>5)&31u)<<10 | (word>>10)<<20;
                    delta[begin] += add;
                    delta[end_x] -= add;
                    begin = end_x;
                }
            }
            cursor->next = at;
        }
        volatile uint16_t *row = (volatile uint16_t *)JO_VDP1_FB+y*512;
        uint32_t add = 0;
        for (int x = left; x < right; ++x) {
            /* Combine overlapping bursts before touching the drawing framebuffer. */
            add += delta[x];
            delta[x] = 0;
            if (!add) continue;
            const unsigned old = row[x];
            if (!(old&0x8000u) && old) continue;
            const unsigned red = clamp((old&31u)+(add&1023u));
            const unsigned green = clamp(((old>>5)&31u)+((add>>10)&1023u));
            const unsigned blue = clamp(((old>>10)&31u)+(add>>20));
            const unsigned pixel = 0x8000u|red|green<<5|blue<<10;
            if (pixel != old) {
                row[x] = (uint16_t)pixel;
                ++frame->pixels;
            }
        }
        if (left < right) delta[right] = 0;
    }
    return HC_OK;
}

HcStatus hc_saturn_plasma_vent_stage(const HcMatch *match, unsigned view)
{
    if (view >= HC_VIEWS || !resident) return HC_INVALID_ARGUMENT;
    VentPaint *frame = &paint[view];
    *frame = (VentPaint){0};
    const HcMatchActor *actor = &match->actors[view];
    if (!actor->alive || actor->weapons[actor->active_weapon].id != HC_PLASMA_PISTOL)
        return HC_OK;
    const unsigned count = next_birth[view] < VENT_HISTORY ? next_birth[view] : VENT_HISTORY;
    for (unsigned i = 0; i < count; ++i) {
        const Birth *b = &history[view][i];
        const uint32_t age = match->tick*2-b->half_tick;
        if (age < VENT_AGES && b->generation == actor->generation && b->slot == actor->active_weapon &&
            vent_patches[b->variant][age].words)
            frame->ages[b->variant] |= UINT32_C(1)<<age;
    }
    if (!frame->ages[0] && !frame->ages[1]) return HC_OK;
    return hc_saturn_scene_paint(paint_vent, frame, 0);
}

void hc_saturn_plasma_vent_stats(unsigned view, uint32_t out[3])
{
    out[0] = paint[view].ages[0];
    out[1] = paint[view].ages[1];
    out[2] = paint[view].pixels;
}

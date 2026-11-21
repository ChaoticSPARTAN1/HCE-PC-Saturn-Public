#ifndef HC_SATURN_RENDER_PROFILE_H
#define HC_SATURN_RENDER_PROFILE_H

#include "hc/core.h"

enum {
    HC_PROFILE_FRAME, HC_PROFILE_INPUT, HC_PROFILE_VIEW0, HC_PROFILE_VIEW1,
    HC_PROFILE_MAP0, HC_PROFILE_MAP1, HC_PROFILE_MESH0, HC_PROFILE_MESH1,
    HC_PROFILE_SUBMIT, HC_PROFILE_SORT, HC_PROFILE_DMA, HC_PROFILE_VDP1,
    HC_PROFILE_PAINT, HC_PROFILE_FLIP, HC_PROFILE_COUNT
};

#ifdef HC_RENDER_PROFILE
HcStatus hc_render_profile_open(void);
uint32_t hc_render_profile_time(void);
void hc_render_profile_add(unsigned phase, uint32_t start);
void hc_render_profile_publish(uint32_t tag);
#else
static inline uint32_t hc_render_profile_time(void) { return 0; }
static inline void hc_render_profile_add(unsigned phase, uint32_t start) { (void)phase; (void)start; }
static inline void hc_render_profile_publish(uint32_t tag) { (void)tag; }
#endif

#endif

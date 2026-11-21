#include "hc/core.h"
#include <string.h>

HcStatus hc_roster_layout(HcRoster r, HcRosterLayout *out) {
    HcRosterLayout result = {{HC_EMPTY, HC_EMPTY, HC_EMPTY, HC_EMPTY}, 0};
    unsigned i;
    if (!out || r.humans > HC_HUMANS || r.bots > HC_ACTORS ||
        (unsigned)r.humans + r.bots > HC_ACTORS ||
        (r.kind != HC_GAMEPLAY && r.kind != HC_DIAGNOSTIC) ||
        (r.kind == HC_GAMEPLAY && r.humans == 0) ||
        (r.kind == HC_DIAGNOSTIC && r.humans != 0)) return HC_INVALID_ARGUMENT;
    for (i = 0; i < r.humans; ++i) result.actors[i] = HC_HUMAN;
    for (; i < (unsigned)r.humans + r.bots; ++i) result.actors[i] = HC_BOT;
    result.views = r.humans;
    *out = result;
    return HC_OK;
}
HcStatus hc_runtime_configure(HcRuntime *r, const HcRuntimeConfig *c) {
    HcRosterLayout layout;
    HcRuntimeConfig accepted;
    static const size_t raw_limits[HC_MEMORY_POOLS] = {
        1024u*1024u, 1024u*1024u, 512u*1024u, 512u*1024u, 512u*1024u
    };
    unsigned i, j;
    if (!r || !c || !c->simulation_tick_us) return HC_INVALID_ARGUMENT;
    if (hc_roster_layout(c->roster, &layout) != HC_OK) return HC_INVALID_ARGUMENT;
    for (i = 0; i < HC_MEMORY_POOLS; ++i) {
        uintptr_t start = (uintptr_t)c->pools[i].data;
        if ((!c->pools[i].data && c->pools[i].capacity) ||
            c->pools[i].used > c->pools[i].capacity) return HC_INVALID_ARGUMENT;
        if (c->pools[i].capacity > raw_limits[i]) return HC_CAPACITY;
        if (c->pools[i].capacity > UINTPTR_MAX - start) return HC_INVALID_ARGUMENT;
        for (j = 0; j < i; ++j) {
            uintptr_t other = (uintptr_t)c->pools[j].data;
            if (c->pools[i].capacity && c->pools[j].capacity &&
                start < other + c->pools[j].capacity &&
                other < start + c->pools[i].capacity) return HC_INVALID_ARGUMENT;
        }
    }
    accepted = *c;
    memset(r, 0, sizeof(*r));
    r->config = accepted;
    r->layout = layout;
    r->configured = 1;
    return HC_OK;
}
const char *hc_status_name(HcStatus s) {
    static const char *const names[] = {"OK", "INVALID_ARGUMENT", "NOT_IMPLEMENTED",
        "MISSING_SOURCE", "UNSUPPORTED_VERSION", "CAPACITY", "NOT_READY", "IO_ERROR",
        "INTEGRITY", "SCOPE_UNRESOLVED"};
    return (unsigned)s < sizeof(names)/sizeof(names[0]) ? names[s] : "UNKNOWN_STATUS";
}

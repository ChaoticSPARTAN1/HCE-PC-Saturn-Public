#include "hc/core.h"
#include "hc/render.h"
#include "hc/sim.h"
#include "hc/profiling.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

int main(void) {
    unsigned h,b,i,j,valid=0;
    HcRosterLayout layout;
    HcRuntime runtime, before;
    HcRuntimeConfig config = {0};
    HcSimRequest simulation = {0};
    HcRenderRequest render = {0};
    HcBudget budget = {64,0,0};
    HcProfiler profiler = {0};
    HcFrameSample frame = {0};
    uint8_t arena[16];
    for (h=0; h<=5; ++h) for (b=0; b<=5; ++b) {
        HcRoster roster = {(uint8_t)h,(uint8_t)b,HC_GAMEPLAY};
        HcStatus status = hc_roster_layout(roster,&layout);
        if (h>=1 && h<=2 && h+b<=4) {
            assert(status==HC_OK); ++valid;
            assert(layout.views==h);
            for(i=0;i<4;++i) assert(layout.actors[i] ==
                (i<h ? HC_HUMAN : i<h+b ? HC_BOT : HC_EMPTY));
        } else assert(status==HC_INVALID_ARGUMENT);
    }
    assert(valid==7);
    for (b=0;b<=4;++b) {
        HcRoster roster={0,(uint8_t)b,HC_DIAGNOSTIC};
        assert(hc_roster_layout(roster,&layout)==HC_OK && layout.views==0);
    }
    for(i=0;i<HC_MAPS;++i) {
        assert(hc_maps[i].edition==(i<13 ? HC_XBOX : HC_PC));
        for(j=i+1;j<HC_MAPS;++j) assert(strcmp(hc_maps[i].cache_id,hc_maps[j].cache_id));
    }
    assert(!strcmp(hc_maps[9].cache_id,"carousel"));
    assert(!strcmp(hc_maps[11].cache_id,"putput"));
    assert(hc_vehicles[HC_WRAITH].source_status==HC_SCOPE_UNRESOLVED);
    assert(hc_budget_reserve(&budget,64)==HC_OK);
    assert(hc_budget_reserve(&budget,SIZE_MAX)==HC_CAPACITY && budget.used==64);
    assert(hc_budget_release(&budget,65)==HC_INVALID_ARGUMENT && budget.used==64);
    assert(hc_budget_release(&budget,64)==HC_OK && budget.high_water==64);
    frame.views=2;
    for(i=0;i<HC_PROFILE_SAMPLES+3;++i) assert(hc_profile_record(&profiler,&frame)==HC_OK);
    assert(profiler.count==HC_PROFILE_SAMPLES && profiler.overwritten==3);
    config.roster=(HcRoster){2,2,HC_GAMEPLAY};
    assert(hc_runtime_configure(&runtime,&config)==HC_INVALID_ARGUMENT);
    config.simulation_tick_us=1; /* Contract input only; not a gameplay tick choice. */
    config.pools[HC_WORK_LOW]=(HcBuffer){arena,1024u*1024u+1u,0};
    assert(hc_runtime_configure(&runtime,&config)==HC_CAPACITY);
    config.pools[HC_WORK_LOW]=(HcBuffer){arena,sizeof arena,0};
    config.pools[HC_WORK_HIGH]=(HcBuffer){arena,sizeof arena,0};
    assert(hc_runtime_configure(&runtime,&config)==HC_INVALID_ARGUMENT);
    config.pools[HC_WORK_HIGH]=(HcBuffer){0};
    assert(hc_runtime_configure(&runtime,&config)==HC_OK);
    assert(hc_runtime_configure(&runtime,&runtime.config)==HC_OK);
    assert(runtime.config.simulation_tick_us==1 && runtime.layout.views==2);
    before=runtime;
    assert(hc_sim_fixed_tick(&runtime,&simulation)==HC_NOT_IMPLEMENTED);
    assert(hc_render_present(&runtime,&render)==HC_NOT_IMPLEMENTED);
    assert(memcmp(&before,&runtime,sizeof runtime)==0 && runtime.resources_ready==0);
    assert(hc_sim_fixed_tick(0,&simulation)==HC_INVALID_ARGUMENT);
    return 0;
}

#include "hc/timing.h"
#include <assert.h>
#include <string.h>

int main(void) {
    HcTickClock first,second,before; HcTickBatch batch,untouched; uint64_t now; unsigned i;
    assert(hc_tick_clock_init(&first,30,1,0)==HC_OK);
    for(i=1;i<=1000;++i) {
        assert(hc_tick_clock_advance(&first,i*1000,4,&batch)==HC_OK);
        assert(batch.count<=1 && batch.backlog==0);
    }
    assert(first.tick==30 && first.phase==0);
    assert(hc_tick_clock_init(&second,30,1,0)==HC_OK);
    assert(hc_tick_clock_advance(&second,1000000,7,&batch)==HC_OK);
    assert(batch.first_tick==1 && batch.count==7 && batch.backlog==23);
    while(second.pending) assert(hc_tick_clock_advance(&second,1000000,7,&batch)==HC_OK);
    assert(second.tick==first.tick && second.phase==first.phase);
    assert(hc_tick_clock_init(&first,30000,1001,0)==HC_OK);
    now=0;
    for(i=0;i<10000;++i) { now+=16683; assert(hc_tick_clock_advance(&first,now,4,&batch)==HC_OK); }
    assert(first.tick==now*30000/UINT64_C(1001000000));
    assert(hc_tick_clock_init(&first,30,1,0)==HC_OK);
    assert(hc_tick_clock_pause(&first,100000,1)==HC_OK && first.pending==3);
    assert(hc_tick_clock_advance(&first,10000000,100,&batch)==HC_OK && batch.count==0 && batch.backlog==3);
    assert(hc_tick_clock_pause(&first,20000000,0)==HC_OK);
    assert(hc_tick_clock_advance(&first,20000000,2,&batch)==HC_OK && batch.first_tick==1 && batch.backlog==1);
    assert(hc_tick_clock_advance(&first,20100000,0,&batch)==HC_OK && batch.count==0 && batch.backlog==4);
    before=first; memset(&batch,0x5a,sizeof(batch)); untouched=batch;
    assert(hc_tick_clock_advance(&first,0,1,&batch)==HC_INVALID_ARGUMENT);
    assert(memcmp(&first,&before,sizeof(first))==0 && memcmp(&batch,&untouched,sizeof(batch))==0);
    assert(hc_tick_clock_advance(&first,UINT64_MAX,1,&batch)==HC_CAPACITY);
    assert(memcmp(&first,&before,sizeof(first))==0 && memcmp(&batch,&untouched,sizeof(batch))==0);
    first.tick=UINT64_MAX; before=first;
    assert(hc_tick_clock_advance(&first,20100000,1,&batch)==HC_CAPACITY);
    assert(memcmp(&first,&before,sizeof(first))==0);
    assert(hc_tick_clock_init(&first,0,1,0)==HC_INVALID_ARGUMENT);
    return 0;
}

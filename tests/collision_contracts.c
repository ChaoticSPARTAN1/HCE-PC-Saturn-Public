#include "hc/collision.h"
#include <assert.h>
#include <limits.h>
#include <string.h>

int main(void) {
    HcCollisionPlane planes[2]={{{1073741824,0,0},0,0},{{0,1073741824,0},65536,0}};
    HcCollisionNode nodes[2]={{0,UINT32_MAX,1},{1,UINT32_C(0x80000000),UINT32_C(0x80000001)}};
    HcCollisionView view={planes,nodes,2,2,2};
    HcCollisionLocation result,unchanged;
    memset(&result,0x5a,sizeof(result)); unchanged=result;
    assert(hc_collision_locate(&view,(HcCollisionPoint){-65536,0,0},&result)==HC_OK);
    assert(result.kind==HC_COLLISION_SOLID && result.visits==1);
    assert(hc_collision_locate(&view,(HcCollisionPoint){65536,0,0},&result)==HC_OK);
    assert(result.kind==HC_COLLISION_LEAF && result.index==0 && result.visits==2);
    assert(hc_collision_locate(&view,(HcCollisionPoint){INT32_MAX,INT32_MAX,INT32_MIN},&result)==HC_OK);
    assert(result.kind==HC_COLLISION_LEAF && result.index==1);
    assert(hc_collision_locate(&view,(HcCollisionPoint){0,65536,0},&result)==HC_OK);
    assert(result.kind==HC_COLLISION_BOUNDARY && result.index==0);
    planes[0].error_q46=UINT64_C(1073741824);
    assert(hc_collision_locate(&view,(HcCollisionPoint){1,0,0},&result)==HC_OK);
    assert(result.kind==HC_COLLISION_BOUNDARY);
    planes[0].error_q46=0;
    nodes[0].front=0; result=unchanged;
    assert(hc_collision_locate(&view,(HcCollisionPoint){65536,0,0},&result)==HC_INTEGRITY);
    assert(memcmp(&result,&unchanged,sizeof(result))==0);
    nodes[0].front=2;
    assert(hc_collision_locate(&view,(HcCollisionPoint){65536,0,0},&result)==HC_INTEGRITY);
    nodes[0].front=UINT32_C(0x80000002);
    assert(hc_collision_locate(&view,(HcCollisionPoint){65536,0,0},&result)==HC_INTEGRITY);
    nodes[0].front=1; nodes[0].plane=2;
    assert(hc_collision_locate(&view,(HcCollisionPoint){65536,0,0},&result)==HC_INTEGRITY);
    nodes[0].plane=0; planes[0].normal[0]=INT32_MIN;
    assert(hc_collision_locate(&view,(HcCollisionPoint){INT32_MIN,0,0},&result)==HC_INTEGRITY);
    planes[0]=(HcCollisionPlane){{1073741824,1073741824,1073741824},0,0};
    assert(hc_collision_locate(&view,(HcCollisionPoint){INT32_MIN,INT32_MIN,INT32_MIN},&result)==HC_INTEGRITY);
    planes[0]=(HcCollisionPlane){{1073741824,1073741824,0},INT32_MIN,0};
    assert(hc_collision_locate(&view,(HcCollisionPoint){INT32_MAX,INT32_MAX,0},&result)==HC_OK);
    assert(hc_collision_locate(0,(HcCollisionPoint){0,0,0},&result)==HC_INVALID_ARGUMENT);
    return 0;
}

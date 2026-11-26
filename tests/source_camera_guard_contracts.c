#include "source_camera_guard.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void put32(uint8_t *p,uint32_t value) {
    p[0]=(uint8_t)(value>>24);p[1]=(uint8_t)(value>>16);p[2]=(uint8_t)(value>>8);p[3]=(uint8_t)value;
}
int main(void) {
    int32_t matrix[12]={65536,0,0,0,65536,0,0,0,65536,-1234,5678,-9012};
    int32_t eye[3]={1234,-5678,9012};
    int32_t bounds[6]={-10000,10000,-10000,10000,-10000,10000};
    uint32_t radius=99;
    uint64_t residual=99;
    uint8_t wire[68]={0};
    HcCollisionWireView view;
    HcCollisionWireLimits limits={68,1,1,2};
    HcCollisionLocation result={HC_COLLISION_SOLID,999,999};
    HcCollisionPoint point={2,0,0};
    assert(source_camera_radius(matrix,eye,&radius,&residual)==HC_OK&&radius==1&&residual==0);
    assert(source_projection_domain(matrix,bounds,100*65536,25600)==HC_OK);
    assert(source_projection_domain(matrix,bounds,100*65536,0)==HC_NOT_READY);
    matrix[9]=INT32_MAX;
    assert(source_projection_domain(matrix,bounds,100*65536,25600)==HC_NOT_READY);
    matrix[9]=-1234;
    {
        const int32_t edges[4]={152,151,39,40};
        const int32_t camera[12]={65536,0,0,0,65536,0,0,0,65536,0,0,0};
        const int32_t side[6]={4*65536,5*65536,-65536,65536,65536,2*65536};
        const int32_t edge[6]={3*65536,4*65536,-65536,65536,65536,2*65536};
        const int32_t near[6]={4*65536,5*65536,-65536,65536,25600,2*65536};
        assert(source_projection_outside(camera,bounds,100*65536,25600,edges));
        assert(source_projection_outside(camera,side,100*65536,25600,edges));
        assert(!source_projection_outside(camera,edge,100*65536,25600,edges));
        assert(!source_projection_outside(camera,near,100*65536,25600,edges));
        const int32_t above[6]={-65536,65536,-2*65536,-65536,65536,2*65536};
        const int32_t no_top[4]={152,151,-1,40};
        assert(source_projection_outside(camera,above,100*65536,25600,edges));
        assert(!source_projection_outside(camera,above,100*65536,25600,no_top));

        const int32_t fractional[12]={65536,0,0,0,65536,0,0,0,1,0,0,25600};
        const int32_t behind[6]={0,0,0,0,-1,-1};
        const int32_t touching[6]={0,0,0,0,-1,0};
        assert(source_projection_outside(fractional,behind,100*65536,25600,edges));
        assert(!source_projection_outside(fractional,touching,100*65536,25600,edges));
    }
    matrix[0]=16384;radius=99;residual=99;
    assert(source_camera_radius(matrix,eye,&radius,&residual)==HC_NOT_READY&&radius==99&&residual==99);
    matrix[0]=196608;
    assert(source_camera_radius(matrix,eye,&radius,&residual)==HC_NOT_READY&&radius==99);
    assert(source_camera_radius(NULL,eye,&radius,&residual)==HC_INVALID_ARGUMENT);
    memcpy(wire,"HCCL",4);put32(wire+4,1);put32(wire+8,1);put32(wire+12,1);put32(wire+16,2);
    put32(wire+20,32);put32(wire+24,56);put32(wire+28,68);put32(wire+32,UINT32_C(1073741824));
    put32(wire+60,UINT32_C(0x80000001));put32(wire+64,UINT32_C(0x80000000));
    assert(hc_collision_wire_open(wire,sizeof(wire),&limits,&view)==HC_OK);
    assert(source_camera_locate_box(&view,point,1,&result)==HC_OK&&result.kind==HC_COLLISION_LEAF&&result.index==0);
    assert(source_camera_locate_box(&view,point,2,&result)==HC_OK&&result.kind==HC_COLLISION_BOUNDARY&&result.index==0);
    point.x=-2;
    assert(source_camera_locate_box(&view,point,1,&result)==HC_OK&&result.kind==HC_COLLISION_LEAF&&result.index==1);
    point.x=INT32_MAX;result.index=999;
    assert(source_camera_locate_box(&view,point,1,&result)==HC_CAPACITY&&result.index==999);
    puts("Camera inverse/residual and conservative source box contracts passed.");
    return 0;
}

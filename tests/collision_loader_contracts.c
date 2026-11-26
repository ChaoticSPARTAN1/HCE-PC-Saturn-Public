#include "hc/collision_loader.h"
#include <assert.h>
#include <string.h>
static void put(uint8_t *p,uint32_t n) { p[0]=(uint8_t)(n>>24); p[1]=(uint8_t)(n>>16); p[2]=(uint8_t)(n>>8); p[3]=(uint8_t)n; }
static void put_half(uint8_t *p, uint16_t n) { p[0] = (uint8_t)(n >> 8); p[1] = (uint8_t)n; }
static void fixture(uint8_t *p) {
    const uint32_t header[]={1,1,3,2,32,56,92};
    unsigned i;
    memset(p,0,92); memcpy(p,"HCCL",4);
    for(i=0;i<7;++i) put(p+4+i*4,header[i]);
    put(p+32,0x40000000); put(p+44,0xffff0000);
    put(p+60,1); put(p+64,0x80000001);
    put(p+72,0xffffffff); put(p+76,0x80000000);
    put(p+84,0xffffffff); put(p+88,1); /* Valid unreachable DAG node. */
}
int main(void) {
    uint8_t data[92],copy[92],colors[3];
    HcCollisionPlane planes[1],saved_planes[1];
    HcCollisionNode nodes[3],saved_nodes[3];
    HcCollisionLoadFrame stack[3];
    HcCollisionView view,saved_view;
    HcCollisionLocation location;
    size_t i;
    const struct { size_t offset; uint32_t value; } invalid[]={
        {4,2},{8,0},{12,0},{16,0},{20,33},{24,57},{28,91},
        {32,0},{32,0x40000001},{48,0x80000000},{56,1},
        {60,3},{60,0x80000002},{60,0},{72,0},{88,2}
    };
    fixture(data);
    assert(hc_collision_locator_load(data,92,planes,1,nodes,3,colors,3,stack,3,&view)==HC_OK);
    assert(planes[0].distance==-65536 && nodes[2].front==1 && view.leaf_count==2);
    assert(hc_collision_locate(&view,(HcCollisionPoint){0,0,0},&location)==HC_OK && location.kind==HC_COLLISION_LEAF && location.index==1);
    memcpy(saved_planes,planes,sizeof(planes)); memcpy(saved_nodes,nodes,sizeof(nodes)); saved_view=view;
    for(i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        memcpy(copy,data,92); put(copy+invalid[i].offset,invalid[i].value);
        assert(hc_collision_locator_load(copy,92,planes,1,nodes,3,colors,3,stack,3,&view)==HC_INTEGRITY);
        assert(!memcmp(planes,saved_planes,sizeof(planes)) && !memcmp(nodes,saved_nodes,sizeof(nodes)) && !memcmp(&view,&saved_view,sizeof(view)));
    }
    assert(hc_collision_locator_load(data,92,planes,1,nodes,3,colors,3,stack,2,&view)==HC_CAPACITY);
    assert(hc_collision_locator_load(data,92,planes,1,nodes,3,(uint8_t *)nodes,3,stack,3,&view)==HC_INVALID_ARGUMENT);
    assert(!memcmp(planes,saved_planes,sizeof(planes)) && !memcmp(nodes,saved_nodes,sizeof(nodes)));
    /* Rejected before any typed load/store, including on strict-alignment SH2. */
    assert(hc_collision_locator_load(data,92,(HcCollisionPlane *)((uint8_t *)planes+1),1,nodes,3,colors,3,stack,3,&view)==HC_INVALID_ARGUMENT);
    assert(hc_collision_locator_load(data,92,planes,1,(HcCollisionNode *)((uint8_t *)nodes+1),3,colors,3,stack,3,&view)==HC_INVALID_ARGUMENT);
    assert(hc_collision_locator_load(data,92,planes,1,nodes,3,colors,3,(HcCollisionLoadFrame *)((uint8_t *)stack+1),3,&view)==HC_INVALID_ARGUMENT);
    assert(hc_collision_locator_load(data,92,planes,1,nodes,3,colors,3,stack,3,(HcCollisionView *)((uint8_t *)&view+1))==HC_INVALID_ARGUMENT);
    assert(!memcmp(planes,saved_planes,sizeof(planes)) && !memcmp(nodes,saved_nodes,sizeof(nodes)) && !memcmp(&view,&saved_view,sizeof(view)));
    {
        HcCollisionWireView wire,unchanged;
        HcCollisionWireLimits limits={92,1,3,2};
        HcCollisionPoint points[]={{0,0,0},{-65536,0,0},{-65537,0,0},{INT32_MIN,INT32_MAX,0},{INT32_MAX,INT32_MIN,0}};
        HcCollisionLocation decoded,zero_copy;
        uint8_t unaligned[93];
        memset(&unchanged,0x55,sizeof(unchanged)); wire=unchanged;
        /* General loader accepted node2->node1; restricted wire loader does not. */
        assert(hc_collision_wire_open(data,92,&limits,&wire)==HC_UNSUPPORTED_VERSION);
        assert(!memcmp(&wire,&unchanged,sizeof(wire)));
        put(data+88,0x80000000);
        assert(hc_collision_wire_open(data,92,&limits,&wire)==HC_OK);
        assert(hc_collision_locator_load(data,92,planes,1,nodes,3,colors,3,stack,3,&view)==HC_OK);
        for(i=0;i<sizeof(points)/sizeof(points[0]);++i) {
            assert(hc_collision_locate(&view,points[i],&decoded)==HC_OK);
            assert(hc_collision_wire_locate(&wire,points[i],&zero_copy)==HC_OK);
            assert(decoded.kind==zero_copy.kind && decoded.index==zero_copy.index && decoded.visits==zero_copy.visits);
        }
        for(i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
            memcpy(copy,data,92); put(copy+invalid[i].offset,invalid[i].value); wire=unchanged;
            assert(hc_collision_wire_open(copy,92,&limits,&wire)!=HC_OK);
            assert(!memcmp(&wire,&unchanged,sizeof(wire)));
        }
        memcpy(unaligned+1,data,92);
        assert(hc_collision_wire_open(unaligned+1,92,&limits,&wire)==HC_OK);
        assert(hc_collision_wire_locate(&wire,points[0],&zero_copy)==HC_OK);
        --limits.bytes;
        assert(hc_collision_wire_open(data,92,&limits,&wire)==HC_CAPACITY);
        ++limits.bytes; --limits.nodes;
        assert(hc_collision_wire_open(data,92,&limits,&wire)==HC_CAPACITY);
        ++limits.nodes;
        assert(hc_collision_wire_open(data,92,&limits,(HcCollisionWireView *)((uint8_t *)&wire+1))==HC_INVALID_ARGUMENT);
        assert(hc_collision_wire_open(data,92,(HcCollisionWireLimits *)((uint8_t *)&limits+1),&wire)==HC_INVALID_ARGUMENT);
        assert(hc_collision_wire_locate(&wire,points[0],(HcCollisionLocation *)((uint8_t *)&zero_copy+1))==HC_INVALID_ARGUMENT);
        assert(hc_collision_wire_locate((HcCollisionWireView *)((uint8_t *)&wire+1),points[0],&zero_copy)==HC_INVALID_ARGUMENT);
    }
    {
        uint8_t compact[70] = {0};
        const uint32_t header[] = {2,1,3,2,32,52,70};
        const uint16_t records[] = {0,1,4,0,65535,3,0,65535,3};
        HcCollisionWireView wire;
        HcCollisionWireLimits limits = {70,1,3,2};
        memcpy(compact,"HCCL",4);
        for(i=0;i<7;++i) put(compact+4+i*4,header[i]);
        memcpy(compact+32,data+32,16);
        for(i=0;i<9;++i) {
            compact[52+i*2]=(uint8_t)(records[i]>>8);
            compact[53+i*2]=(uint8_t)records[i];
        }
        assert(hc_collision_wire_open(compact,sizeof(compact),&limits,&wire)==HC_OK);
        assert(hc_collision_locator_load(compact,sizeof(compact),planes,1,nodes,3,colors,3,stack,3,&view)==HC_OK);
        assert(nodes[0].front==UINT32_C(0x80000001) && nodes[1].back==UINT32_MAX);
        assert(hc_collision_wire_locate(&wire,(HcCollisionPoint){0,0,0},&location)==HC_OK);
        assert(location.kind==HC_COLLISION_LEAF && location.index==1);
        compact[57]=5;
        assert(hc_collision_wire_open(compact,sizeof(compact),&limits,&wire)==HC_INTEGRITY);
    }
    {
        uint8_t packed[82] = {0};
        const uint32_t header[] = {3,1,4,2,40,62,82,1,1};
        const uint16_t records[] = {0,5,0x4000,65535,0x8000,4,0xc000,0,4,5};
        HcCollisionWireView wire, verified;
        HcCollisionWireLimits limits = {sizeof(packed),1,4,2};
        HcCollisionNode node;
        HcCollisionPlane plane;
        memcpy(packed,"HCCL",4);
        for(i=0;i<sizeof(header)/sizeof(*header);++i) put(packed+4+i*4,header[i]);
        memcpy(packed+40,data+32,16);
        put(packed+58, UINT32_C(0xdecafbad));
        for(i=0;i<sizeof(records)/sizeof(*records);++i) put_half(packed+62+i*2,records[i]);
        assert(hc_collision_wire_open(packed,sizeof(packed),&limits,&wire)==HC_OK);
        assert(hc_collision_wire_plane_at(&wire,0,&plane)==HC_OK && plane.error_q46==UINT32_C(0xdecafbad));
        assert(hc_collision_wire_node_at(&wire,0,&node)==HC_OK && node.back==1 && node.front==UINT32_C(0x80000001));
        assert(hc_collision_wire_node_at(&wire,1,&node)==HC_OK && node.back==UINT32_MAX && node.front==2);
        assert(hc_collision_wire_node_at(&wire,2,&node)==HC_OK && node.back==UINT32_MAX && node.front==UINT32_C(0x80000000));
        assert(hc_collision_wire_node_at(&wire,3,&node)==HC_OK && node.back==UINT32_C(0x80000000) && node.front==UINT32_C(0x80000001));
        verified=wire;
        put_half(packed+56,1); /* Error dictionary index outside its one entry. */
        assert(hc_collision_wire_open(packed,sizeof(packed),&limits,&wire)==HC_INTEGRITY);
        put_half(packed+56,0);
        put_half(packed+76,1); /* Missing/out-of-range explicit child pair. */
        assert(hc_collision_wire_open(packed,sizeof(packed),&limits,&wire)==HC_INTEGRITY);
        put_half(packed+74,0); /* A final node cannot have an implicit successor. */
        assert(hc_collision_wire_open(packed,sizeof(packed),&limits,&wire)==HC_INTEGRITY);
        assert(!memcmp(&wire,&verified,sizeof(wire)));
    }
    return 0;
}

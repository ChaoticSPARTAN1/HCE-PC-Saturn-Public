#include "collision_wire_impl.h"
#include <string.h>
/* C99-compatible natural alignment, including target ABI padding. */
#define HC_ALIGNMENT(type) offsetof(struct { char prefix; type value; },value)
#define HC_ALIGNED(pointer,type) ((uintptr_t)(pointer)%HC_ALIGNMENT(type)==0)
static HcStatus wire_header(const void *data, size_t bytes, HcCollisionWireView *out) {
    const uint8_t *p = data;
    HcCollisionWireView view;
    uint32_t version, plane_stride, node_stride, header, errors = 0, pairs = 0;
    if (bytes < HC_WIRE_HEADER || bytes > UINT32_MAX || memcmp(p,"HCCL",4) ||
        hc_wire_u32(p+28) != bytes) return HC_INTEGRITY;
    version = hc_wire_u32(p+4);
    if (version < 1 || version > 3) return HC_INTEGRITY;
    header = version == 3 ? HC_WIRE_PACKED_HEADER : HC_WIRE_HEADER;
    if (bytes < header || hc_wire_u32(p+20) != header) return HC_INTEGRITY;
    if (version == 3) {
        errors = hc_wire_u32(p+32);
        pairs = hc_wire_u32(p+36);
        if (!errors || errors > 65536 || pairs > 65536) return HC_INTEGRITY;
    }
    plane_stride = hc_wire_plane_stride(version);
    node_stride = hc_wire_node_stride(version);
    view = (HcCollisionWireView){p, bytes, hc_wire_u32(p+8), hc_wire_u32(p+12),
                                 hc_wire_u32(p+16), hc_wire_u32(p+24)};
    if (!view.plane_count || !view.node_count || view.node_count >= HC_WIRE_LEAF ||
        view.leaf_count >= HC_WIRE_LEAF ||
        (version != 1 && (view.plane_count > 65536 || view.node_count+view.leaf_count > 65535)) ||
        (version == 3 && (view.plane_count > HC_WIRE_PLANE_MASK+1 || errors > view.plane_count ||
                          pairs > view.node_count)) ||
        header+(uint64_t)view.plane_count*plane_stride+(uint64_t)errors*4u != view.node_offset ||
        view.node_offset+(uint64_t)view.node_count*node_stride+(uint64_t)pairs*HC_WIRE_CHILD_PAIR != bytes)
        return HC_INTEGRITY;
    if (version == 3) {
        for (uint32_t i = 0; i < view.plane_count; ++i) {
            const uint8_t *plane = p+header+i*HC_WIRE_PACKED_PLANE;
            if (hc_wire_u16(plane+16) >= errors) return HC_INTEGRITY;
        }
        uint32_t next_pair = 0;
        for (uint32_t i = 0; i < view.node_count; ++i) {
            const uint8_t *node = p+view.node_offset+i*HC_WIRE_PACKED_NODE;
            uint32_t mode = hc_wire_u16(node) >> 14;
            if (mode < 2 && i+1 == view.node_count) return HC_INTEGRITY;
            if (mode == 3) {
                if (hc_wire_u16(node+2) != next_pair) return HC_INTEGRITY;
                ++next_pair;
            }
        }
        if (next_pair != pairs) return HC_INTEGRITY;
    }
    *out = view;
    return HC_OK;
}

static HcStatus validate_topology(const HcCollisionWireView *view, int forward_only) {
    for (uint32_t i = 0; i < view->plane_count; ++i) {
        HcCollisionPlane plane = hc_wire_plane(view, i);
        if (hc_collision_plane_validate(&plane) != HC_OK) return HC_INTEGRITY;
    }
    for (uint32_t i = 0; i < view->node_count; ++i) {
        HcCollisionNode node = hc_wire_node(view, i);
        uint32_t children[] = {node.back, node.front};
        if (node.plane >= view->plane_count) return HC_INTEGRITY;
        for (unsigned j = 0; j < 2; ++j) {
            uint32_t child = children[j];
            if (child == UINT32_MAX) continue;
            if (child & HC_WIRE_LEAF) {
                if ((child & ~HC_WIRE_LEAF) >= view->leaf_count) return HC_INTEGRITY;
            } else {
                if (child >= view->node_count) return HC_INTEGRITY;
                if (forward_only && child <= i) return HC_UNSUPPORTED_VERSION;
            }
        }
    }
    return HC_OK;
}

static int overlap(const void *a,size_t an,const void *b,size_t bn) {
    uintptr_t x=(uintptr_t)a,y=(uintptr_t)b;
    if(!an || !bn) return 0;
    if(an>UINTPTR_MAX-x || bn>UINTPTR_MAX-y) return 1;
    return x<y+bn && y<x+an;
}
HcStatus hc_collision_locator_load(const void *data,size_t bytes,
    HcCollisionPlane *planes,size_t plane_capacity,HcCollisionNode *nodes,size_t node_capacity,
    uint8_t *colors,size_t color_capacity,HcCollisionLoadFrame *stack,size_t stack_capacity,HcCollisionView *out) {
    HcCollisionWireView wire;
    HcStatus status;
    uint32_t pc,nc,lc,i,j;
    size_t sizes[6],depth;
    const void *buffers[6];
    HcCollisionView result;
    if(!data || !out || !HC_ALIGNED(out,HcCollisionView)) return HC_INVALID_ARGUMENT;
    status=wire_header(data,bytes,&wire);
    if(status!=HC_OK) return status;
    pc=wire.plane_count; nc=wire.node_count; lc=wire.leaf_count;
    if(plane_capacity<pc || node_capacity<nc || color_capacity<nc || stack_capacity<nc ||
       (uint64_t)pc*sizeof(*planes)>SIZE_MAX || (uint64_t)nc*sizeof(*nodes)>SIZE_MAX ||
       (uint64_t)nc*sizeof(*stack)>SIZE_MAX) return HC_CAPACITY;
    if(!planes || !nodes || !colors || !stack || !HC_ALIGNED(planes,HcCollisionPlane) ||
        !HC_ALIGNED(nodes,HcCollisionNode) || !HC_ALIGNED(stack,HcCollisionLoadFrame)) return HC_INVALID_ARGUMENT;
    buffers[0]=data; sizes[0]=bytes;
    buffers[1]=planes; sizes[1]=(size_t)pc*sizeof(*planes);
    buffers[2]=nodes; sizes[2]=(size_t)nc*sizeof(*nodes);
    buffers[3]=colors; sizes[3]=nc;
    buffers[4]=stack; sizes[4]=(size_t)nc*sizeof(*stack);
    buffers[5]=out; sizes[5]=sizeof(*out);
    for(i=0;i<6;++i) for(j=i+1;j<6;++j)
        if(overlap(buffers[i],sizes[i],buffers[j],sizes[j])) return HC_INVALID_ARGUMENT;
    status=validate_topology(&wire,0);
    if(status!=HC_OK) return status;
    memset(colors,0,nc);
    for(i=0;i<nc;++i) {
        if(colors[i]) continue;
        depth=1; stack[0].node=i; stack[0].edge=0; colors[i]=1;
        while(depth) {
            HcCollisionLoadFrame *frame=&stack[depth-1];
            uint32_t child;
            if(frame->edge==2) { colors[frame->node]=2; --depth; continue; }
            HcCollisionNode node=hc_wire_node(&wire,frame->node);
            child=frame->edge?node.front:node.back;
            ++frame->edge;
            if(child&HC_WIRE_LEAF) continue;
            if(colors[child]==1) return HC_INTEGRITY;
            if(colors[child]==2) continue;
            if(depth>=nc) return HC_INTEGRITY;
            colors[child]=1; stack[depth].node=child; stack[depth].edge=0; ++depth;
        }
    }
    for(i=0;i<pc;++i) planes[i]=hc_wire_plane(&wire,i);
    for(i=0;i<nc;++i) nodes[i]=hc_wire_node(&wire,i);
    result.planes=planes; result.nodes=nodes; result.plane_count=pc; result.node_count=nc; result.leaf_count=lc;
    *out=result; return HC_OK;
}
HcStatus hc_collision_wire_open(const void *data,size_t bytes,const HcCollisionWireLimits *limits,HcCollisionWireView *out) {
    HcCollisionWireView result;
    HcStatus status;
    if(!data || !limits || !out || !HC_ALIGNED(limits,HcCollisionWireLimits) ||
        !HC_ALIGNED(out,HcCollisionWireView)) return HC_INVALID_ARGUMENT;
    if(bytes>limits->bytes) return HC_CAPACITY;
    status=wire_header(data,bytes,&result);
    if(status!=HC_OK) return status;
    if(result.plane_count>limits->planes || result.node_count>limits->nodes ||
        result.leaf_count>limits->leaves) return HC_CAPACITY;
    if(overlap(data,bytes,out,sizeof(*out)) || overlap(limits,sizeof(*limits),out,sizeof(*out))) return HC_INVALID_ARGUMENT;
    status=validate_topology(&result,1);
    if(status!=HC_OK) return status;
    *out=result; return HC_OK;
}
HcStatus hc_collision_wire_locate(const HcCollisionWireView *view,HcCollisionPoint point,HcCollisionLocation *out) {
    uint32_t next=0,visits=0;
    HcCollisionLocation result;
    if(!view || !out || !HC_ALIGNED(view,HcCollisionWireView) ||
       !HC_ALIGNED(out,HcCollisionLocation)) return HC_INVALID_ARGUMENT;
    if(!view->data || !view->plane_count || !view->node_count ||
       overlap(out,sizeof(*out),view,sizeof(*view)) || overlap(out,sizeof(*out),view->data,view->bytes)) return HC_INVALID_ARGUMENT;
    for(;;) {
        HcCollisionNode node;
        uint32_t plane_id;
        HcCollisionPlane plane;
        HcCollisionSide side;
        HcStatus status;
        if(next==UINT32_MAX) { result.kind=HC_COLLISION_SOLID; result.index=UINT32_MAX; break; }
        if(next&HC_WIRE_LEAF) {
            uint32_t leaf=next&~HC_WIRE_LEAF;
            if(leaf>=view->leaf_count) return HC_INTEGRITY;
            result.kind=HC_COLLISION_LEAF; result.index=leaf; break;
        }
        if(next>=view->node_count || visits>=view->node_count) return HC_INTEGRITY;
        ++visits; node=hc_wire_node(view,next);
        plane_id=node.plane;
        if(plane_id>=view->plane_count) return HC_INTEGRITY;
        plane=hc_wire_plane(view,plane_id);
        status=hc_collision_plane_classify(&plane,point,&side);
        if(status!=HC_OK) return status;
        if(side==HC_COLLISION_ON_PLANE) { result.kind=HC_COLLISION_BOUNDARY; result.index=plane_id; break; }
        next=side==HC_COLLISION_FRONT?node.front:node.back;
    }
    result.visits=visits; *out=result; return HC_OK;
}


HcStatus hc_collision_wire_node_at(const HcCollisionWireView *view, uint32_t index, HcCollisionNode *out) {
    uint32_t stride;
    if (!view || !view->data || !out || index >= view->node_count) return HC_INVALID_ARGUMENT;
    if (view->bytes < 32 || view->node_offset > view->bytes) return HC_INTEGRITY;
    stride = hc_wire_node_stride(view->data[7]);
    if (index >= (view->bytes-view->node_offset)/stride) return HC_INTEGRITY;
    *out = hc_wire_node(view,index);
    return HC_OK;
}

HcStatus hc_collision_wire_plane_at(const HcCollisionWireView *view, uint32_t index, HcCollisionPlane *out) {
    uint32_t stride;
    if (!view || !view->data || !out || index >= view->plane_count) return HC_INVALID_ARGUMENT;
    uint32_t header = view->data[7] == 3 ? HC_WIRE_PACKED_HEADER : HC_WIRE_HEADER;
    if (view->bytes < header) return HC_INTEGRITY;
    stride = hc_wire_plane_stride(view->data[7]);
    if (index >= (view->bytes-header)/stride) return HC_INTEGRITY;
    *out = hc_wire_plane(view,index);
    return HC_OK;
}

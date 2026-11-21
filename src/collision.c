#include "hc/collision.h"

static uint64_t magnitude(int64_t value) {
    return value<0?(uint64_t)(-(value+1))+1u:(uint64_t)value;
}
HcStatus hc_collision_plane_validate(const HcCollisionPlane *plane) {
    uint64_t total=0;
    unsigned axis;
    if(!plane) return HC_INVALID_ARGUMENT;
    for(axis=0;axis<3;++axis) {
        uint64_t component=magnitude(plane->normal[axis]);
        if(component>UINT64_C(1073741824)) return HC_INTEGRITY;
        total+=component;
    }
    /* Proves every product, accumulation and subtraction fits signed64 over
       the complete signed Q16.16 point/distance domain. */
    if(!total || total>UINT64_C(2147483648) || plane->error_q46>INT64_MAX) return HC_INTEGRITY;
    return HC_OK;
}
HcStatus hc_collision_plane_classify(const HcCollisionPlane *plane,HcCollisionPoint point,HcCollisionSide *out) {
    const int64_t one=INT64_C(1073741824);
    int64_t distance;
    HcStatus status;
    if(!out) return HC_INVALID_ARGUMENT;
    status=hc_collision_plane_validate(plane);
    if(status!=HC_OK) return status;
    distance=(int64_t)plane->normal[0]*point.x+(int64_t)plane->normal[1]*point.y+
        (int64_t)plane->normal[2]*point.z-(int64_t)plane->distance*one;
    *out=magnitude(distance)<=plane->error_q46?HC_COLLISION_ON_PLANE:
        distance>0?HC_COLLISION_FRONT:HC_COLLISION_BACK;
    return HC_OK;
}
HcStatus hc_collision_locate(const HcCollisionView *view,HcCollisionPoint point,HcCollisionLocation *out) {
    uint32_t next=0,visits=0;
    HcCollisionLocation result;
    if(!view || !out || !view->planes || !view->nodes || !view->plane_count || !view->node_count ||
        view->node_count>=UINT32_C(0x80000000) || view->leaf_count>=UINT32_C(0x80000000)) return HC_INVALID_ARGUMENT;
    for(;;) {
        const HcCollisionNode *node;
        const HcCollisionPlane *plane;
        HcCollisionSide side;
        HcStatus status;
        if(next==UINT32_MAX) {
            result.kind=HC_COLLISION_SOLID; result.index=UINT32_MAX; break;
        }
        if(next&UINT32_C(0x80000000)) {
            uint32_t leaf=next&UINT32_C(0x7fffffff);
            if(leaf>=view->leaf_count) return HC_INTEGRITY;
            result.kind=HC_COLLISION_LEAF; result.index=leaf; break;
        }
        if(next>=view->node_count || visits>=view->node_count) return HC_INTEGRITY;
        ++visits; node=&view->nodes[next];
        if(node->plane>=view->plane_count) return HC_INTEGRITY;
        plane=&view->planes[node->plane];
        status=hc_collision_plane_classify(plane,point,&side);
        if(status!=HC_OK) return status;
        if(side==HC_COLLISION_ON_PLANE) {
            result.kind=HC_COLLISION_BOUNDARY; result.index=node->plane; break;
        }
        next=side==HC_COLLISION_FRONT?node->front:node->back;
    }
    result.visits=visits; *out=result; return HC_OK;
}

#include "source_camera_guard.h"
#include <limits.h>

static uint64_t magnitude(int64_t value) {
    return value<0?(uint64_t)(-(value+1))+1u:(uint64_t)value;
}
HcStatus source_camera_radius(const int32_t matrix[12],const int32_t eye[3],
    uint32_t *radius_source_q16,uint64_t *maximum_residual_q32) {
    int64_t a[3][3],cofactor[3][3],determinant;
    uint64_t residual=0,det;
    uint32_t radius;
    unsigned i,j;
    if(!matrix||!eye||!radius_source_q16||!maximum_residual_q32) return HC_INVALID_ARGUMENT;
    for(i=0;i<3;++i) for(j=0;j<3;++j) {
        if(matrix[j*3+i]<-131072||matrix[j*3+i]>131072) return HC_NOT_READY;
        a[i][j]=matrix[j*3+i];
    }
    for(i=0;i<3;++i) for(j=0;j<3;++j) {
        unsigned r0=(i+1)%3,r1=(i+2)%3,c0=(j+1)%3,c1=(j+2)%3;
        cofactor[i][j]=a[r0][c0]*a[r1][c1]-a[r0][c1]*a[r1][c0];
    }
    determinant=a[0][0]*cofactor[0][0]+a[0][1]*cofactor[0][1]+a[0][2]*cofactor[0][2];
    det=magnitude(determinant);
    if(!det) return HC_NOT_READY;
    for(i=0;i<3;++i) {
        uint64_t sum=0;
        int64_t value=(int64_t)matrix[9+i]*65536;
        for(j=0;j<3;++j) {
            sum+=magnitude(cofactor[j][i]);
            value+=a[i][j]*eye[j];
        }
        if(sum*65536u>det*2u) return HC_NOT_READY;
        if(magnitude(value)>residual) residual=magnitude(value);
    }
    /* ceil(2*residual/(65536*16) + 1/2 + 1/32).
       Terms cover inverse bound, source point rounding and eye rounding. */
    {
        uint64_t numerator=residual*4u+UINT64_C(1114112);
        uint64_t result=(numerator+UINT64_C(2097151))/UINT64_C(2097152);
        if(result>INT32_MAX) return HC_CAPACITY;
        radius=(uint32_t)result;
    }
    *radius_source_q16=radius;*maximum_residual_q32=residual;return HC_OK;
}

static HcStatus axis_bounds(const int32_t matrix[12], const int32_t bounds[6],
                            unsigned axis, int32_t view[2])
{
    int64_t low = 0, high = 0;
    for (unsigned j = 0; j < 3; ++j) {
        const int32_t c = matrix[j*3+axis];
        if (c < -131072 || c > 131072) return HC_NOT_READY;
        const unsigned negative = c < 0;
        low += (int64_t)c * bounds[j*2+negative];
        high += (int64_t)c * bounds[j*2+1-negative];
    }
    /* Floor the signed Q32 MAC to match the SH-2, including negative fractions. */
    low = low < 0 ? -1 - (int64_t)((uint64_t)(-1-low) >> 16) : (int64_t)((uint64_t)low >> 16);
    high = high < 0 ? -1 - (int64_t)((uint64_t)(-1-high) >> 16) : (int64_t)((uint64_t)high >> 16);
    if (low < INT32_MIN || high > INT32_MAX) return HC_NOT_READY;
    low += matrix[9+axis];
    high += matrix[9+axis];
    if (low < INT32_MIN || high > INT32_MAX) return HC_NOT_READY;
    view[0] = (int32_t)low;
    view[1] = (int32_t)high;
    return HC_OK;
}

HcStatus source_projection_domain(const int32_t matrix[12],const int32_t bounds[6],
    int32_t pd,int32_t near_z) {
    int32_t range[2];
    if(!matrix||!bounds||pd<=0||near_z<0) return HC_INVALID_ARGUMENT;
    if((int64_t)pd*65536>=((int64_t)near_z+1)*INT64_C(2147483648)) return HC_NOT_READY;
    for (unsigned axis = 0; axis < 3; ++axis)
        if (bounds[axis*2] > bounds[axis*2+1]) return HC_INVALID_ARGUMENT;
    for (unsigned axis = 0; axis < 3; ++axis) {
        const HcStatus status = axis_bounds(matrix,bounds,axis,range);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

int source_projection_outside(const int32_t matrix[12],const int32_t bounds[6],
    int32_t pd,int32_t near_z,const int32_t edge_distance[4]) {
    int32_t depth[2];
    /* The containing page has already passed the projection-domain check. */
    if (axis_bounds(matrix,bounds,2,depth) != HC_OK) return 0;
    const int32_t farthest = depth[1];
    if (farthest < near_z) return 1;
    /* Keep boxes crossing near. For boxes in front, lower the focal
       distance enough to cover the hardware division's truncation at any
       depth up to farthest, then leave one pixel for projection rounding. */
    if (depth[0] <= near_z) return 0;
    const int32_t focal = pd - (int32_t)(((uint32_t)farthest+65535u)>>16);
    if (focal <= 0) return 0;
    for (unsigned axis = 0; axis < 2; ++axis) {
        int32_t range[2];
        if (axis_bounds(matrix,bounds,axis,range) != HC_OK) return 0;
        const uint32_t lower_edge = (uint32_t)edge_distance[axis*2];
        const uint32_t upper_edge = (uint32_t)edge_distance[axis*2+1];
        if ((lower_edge <= 1023 && -(int64_t)range[1]*focal > (int64_t)farthest*((lower_edge+1u)*65536u)) ||
            (upper_edge <= 1023 && (int64_t)range[0]*focal > (int64_t)farthest*((upper_edge+1u)*65536u)))
            return 1;
    }
    return 0;
}

HcStatus source_camera_locate_box(const HcCollisionWireView *view,HcCollisionPoint point,
    uint32_t radius,HcCollisionLocation *out) {
    uint32_t next=0,visits=0;
    int32_t positions[3];
    unsigned i;
    HcCollisionLocation result;
    if(!view||!view->data||!out||!view->node_count||!view->plane_count||radius>INT32_MAX) return HC_INVALID_ARGUMENT;
    positions[0]=point.x;positions[1]=point.y;positions[2]=point.z;
    for(i=0;i<3;++i) if((int64_t)positions[i]-(int64_t)radius<INT32_MIN||
        (int64_t)positions[i]+(int64_t)radius>INT32_MAX) return HC_CAPACITY;
    while(1) {
        HcCollisionNode node;
        HcCollisionPlane plane;
        int64_t value;
        uint64_t error,sum=0,extra;
        if(next==UINT32_MAX) { result.kind=HC_COLLISION_SOLID;result.index=UINT32_MAX;break; }
        if(next&UINT32_C(0x80000000)) {
            result.index=next&UINT32_C(0x7fffffff);
            if(result.index>=view->leaf_count) return HC_INTEGRITY;
            result.kind=HC_COLLISION_LEAF;break;
        }
        if(next>=view->node_count||visits>=view->node_count) return HC_INTEGRITY;
        ++visits;
        if(hc_collision_wire_node_at(view,next,&node)!=HC_OK ||
            hc_collision_wire_plane_at(view,node.plane,&plane)!=HC_OK) return HC_INTEGRITY;
        for(i=0;i<3;++i) sum+=magnitude(plane.normal[i]);
        if(!sum||sum>UINT64_C(2147483648)) return HC_INTEGRITY;
        extra=sum*radius;
        if(plane.error_q46>INT64_MAX||extra>(uint64_t)INT64_MAX-plane.error_q46) return HC_CAPACITY;
        error=plane.error_q46+extra;
        value=(int64_t)plane.normal[0]*point.x+(int64_t)plane.normal[1]*point.y+
            (int64_t)plane.normal[2]*point.z-(int64_t)plane.distance*INT64_C(1073741824);
        if(magnitude(value)<=error) { result.kind=HC_COLLISION_BOUNDARY;result.index=node.plane;break; }
        next=value>0?node.front:node.back;
    }
    result.visits=visits;*out=result;return HC_OK;
}

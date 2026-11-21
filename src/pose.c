#include "hc/pose.h"

#define POSE_LIMIT INT32_C(134217728)
static int bounded(int32_t v) { return v >= -POSE_LIMIT && v <= POSE_LIMIT; }
static int transform_valid(const HcPoseTransform *t) {
    unsigned i,j;
    for(i=0;i<3;++i) for(j=0;j<4;++j) if(!bounded(t->m[i][j])) return 0;
    return 1;
}
static int64_t nearest(int64_t value,unsigned shift) {
    int64_t half=INT64_C(1)<<(shift-1);
    return value<0 ? -((-value+half)/(INT64_C(1)<<shift)) : (value+half)/(INT64_C(1)<<shift);
}
HcStatus hc_pose_compose(const HcPoseTransform *parent,const HcPoseTransform *local,HcPoseTransform *out) {
    HcPoseTransform result;
    unsigned i,j,k;
    if(!parent || !local || !out) return HC_INVALID_ARGUMENT;
    if(!transform_valid(parent) || !transform_valid(local)) return HC_CAPACITY;
    for(i=0;i<3;++i) for(j=0;j<4;++j) {
        int64_t total=j==3 ? (int64_t)parent->m[i][3]*65536 : 0;
        for(k=0;k<3;++k) total+=(int64_t)parent->m[i][k]*local->m[k][j];
        total=nearest(total,16);
        if(total < -POSE_LIMIT || total > POSE_LIMIT) return HC_CAPACITY;
        result.m[i][j]=(int32_t)total;
    }
    *out=result;
    return HC_OK;
}
HcStatus hc_pose_skin(const HcPoseTransform *transforms,size_t count,const HcPosePoint *position,
                      const uint16_t bones[2],const uint32_t weights[2],HcPosePoint *out) {
    HcPosePoint result;
    int64_t blended[3]={0,0,0};
    uint64_t sum;
    unsigned i,j,b;
    if(!transforms || !position || !bones || !weights || !out || !count || count>64) return HC_INVALID_ARGUMENT;
    sum=(uint64_t)weights[0]+weights[1];
    if(weights[0]>UINT32_C(1073741824) || weights[1]>UINT32_C(1073741824) ||
       sum<UINT64_C(1073740799) || sum>UINT64_C(1073742849)) return HC_INTEGRITY;
    for(i=0;i<3;++i) if(!bounded(position->v[i])) return HC_CAPACITY;
    for(b=0;b<2;++b) {
        const HcPoseTransform *t;
        if(!weights[b]) continue;
        if(bones[b]>=count) return HC_INTEGRITY;
        t=transforms+bones[b];
        if(!transform_valid(t)) return HC_CAPACITY;
        for(i=0;i<3;++i) {
            int64_t total=(int64_t)t->m[i][3]*65536;
            for(j=0;j<3;++j) total+=(int64_t)t->m[i][j]*position->v[j];
            total=nearest(total,16);
            if(total < -POSE_LIMIT || total > POSE_LIMIT) return HC_CAPACITY;
            blended[i]+=total*weights[b];
        }
    }
    for(i=0;i<3;++i) {
        int64_t value=nearest(blended[i],30);
        if(value < -POSE_LIMIT || value > POSE_LIMIT) return HC_CAPACITY;
        result.v[i]=(int32_t)value;
    }
    *out=result;
    return HC_OK;
}

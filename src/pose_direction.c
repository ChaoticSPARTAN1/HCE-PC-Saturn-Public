#include "hc/pose_direction.h"

HcStatus hc_pose_direction(const HcPoseTransform *transforms,size_t count,
                           const HcPosePoint *direction,const uint16_t bones[2],
                           const uint32_t weights[2],HcPosePoint *out) {
    HcPoseTransform local[2];
    uint16_t mapped[2]={0,1};
    unsigned b,i,j;
    if(!transforms || !direction || !bones || !weights || !out || !count || count>64) return HC_INVALID_ARGUMENT;
    for(b=0;b<2;++b) {
        for(i=0;i<3;++i) for(j=0;j<4;++j) local[b].m[i][j]=0;
        if(!weights[b]) continue;
        if(bones[b]>=count) return HC_INTEGRITY;
        for(i=0;i<3;++i) for(j=0;j<3;++j) local[b].m[i][j]=transforms[bones[b]].m[i][j];
    }
    return hc_pose_skin(local,2,direction,mapped,weights,out);
}

static uint64_t root_floor(uint64_t value) {
    uint64_t result=0,bit=UINT64_C(1)<<62;
    while(bit>value) bit>>=2;
    while(bit) {
        if(value>=result+bit) { value-=result+bit;result=(result>>1)+bit; }
        else result>>=1;
        bit>>=2;
    }
    return result;
}

HcStatus hc_pose_direction_normalize(const HcPosePoint *direction,HcPosePoint *out) {
    HcPosePoint result;
    uint64_t sum=0,denominator;
    unsigned i;
    if(!direction || !out) return HC_INVALID_ARGUMENT;
    for(i=0;i<3;++i) {
        int64_t value=direction->v[i];
        if(value < -INT64_C(134217728) || value > INT64_C(134217728)) return HC_CAPACITY;
        sum+=(uint64_t)(value*value);
    }
    if(sum<UINT64_C(65536)) return HC_NOT_READY;
    denominator=root_floor(sum<<6);
    for(i=0;i<3;++i) {
        int64_t numerator=(int64_t)direction->v[i]*524288;
        int64_t magnitude=numerator<0 ? -numerator : numerator;
        int64_t rounded=(magnitude+(int64_t)(denominator/2))/(int64_t)denominator;
        result.v[i]=(int32_t)(numerator<0 ? -rounded : rounded);
    }
    *out=result;
    return HC_OK;
}

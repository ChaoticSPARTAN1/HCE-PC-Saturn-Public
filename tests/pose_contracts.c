#include "hc/pose.h"
#include <assert.h>
#include <string.h>

int main(void) {
    HcPoseTransform a={{{65536,0,0,131072},{0,65536,0,0},{0,0,65536,0}}};
    HcPoseTransform b={{{0,-65536,0,0},{65536,0,0,65536},{0,0,65536,0}}};
    HcPoseTransform out=a,before,ts[2];
    HcPosePoint p={{65536,0,0}},v={{7,8,9}},vb;
    uint16_t bones[2]={0,1}; uint32_t weights[2]={536870912,536870912};
    assert(hc_pose_compose(&a,&b,&out)==HC_OK);
    assert(out.m[0][3]==131072 && out.m[1][3]==65536 && out.m[1][0]==65536);
    assert(hc_pose_compose(&a,&b,&a)==HC_OK && memcmp(&a,&out,sizeof(a))==0);
    ts[0]=out;ts[1]=b;
    assert(hc_pose_skin(ts,2,&p,bones,weights,&v)==HC_OK);
    assert(v.v[0]==65536 && v.v[1]==131072 && v.v[2]==0);
    vb=v; bones[1]=65535;
    assert(hc_pose_skin(ts,2,&p,bones,weights,&v)==HC_INTEGRITY && memcmp(&v,&vb,sizeof(v))==0);
    weights[0]=1073741824;weights[1]=0;
    assert(hc_pose_skin(ts,2,&p,bones,weights,&v)==HC_OK);
    weights[0]=0;
    assert(hc_pose_skin(ts,2,&p,bones,weights,&v)==HC_INTEGRITY);
    before=out;a.m[0][0]=134217728;b.m[0][0]=134217728;
    assert(hc_pose_compose(&a,&b,&out)==HC_CAPACITY && memcmp(&out,&before,sizeof(out))==0);
    a.m[0][0]=INT32_MIN;
    assert(hc_pose_compose(&a,&b,&out)==HC_CAPACITY && memcmp(&out,&before,sizeof(out))==0);
    assert(hc_pose_compose(0,&b,&out)==HC_INVALID_ARGUMENT);
    assert(hc_pose_skin(ts,65,&p,bones,weights,&v)==HC_INVALID_ARGUMENT);
    return 0;
}

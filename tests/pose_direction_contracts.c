#include "hc/pose_direction.h"
#include <assert.h>
#include <string.h>
int main(void) {
    HcPoseTransform t[2]={{{{65536,0,0,2147483647},{0,65536,0,-2147483647},{0,0,65536,0}}},
                          {{{-65536,0,0,0},{0,-65536,0,0},{0,0,65536,0}}}};
    HcPosePoint d={{65536,0,0}},out={{7,8,9}},before;
    uint16_t bones[2]={0,1};uint32_t weights[2]={805306368,268435456};
    assert(hc_pose_direction(t,2,&d,bones,weights,&out)==HC_OK);
    assert(out.v[0]==32768 && out.v[1]==0 && out.v[2]==0);
    assert(hc_pose_direction_normalize(&out,&out)==HC_OK && out.v[0]==65536);
    d.v[0]=d.v[1]=d.v[2]=0;before=out;
    assert(hc_pose_direction_normalize(&d,&out)==HC_NOT_READY && memcmp(&out,&before,sizeof(out))==0);
    d.v[0]=255;
    assert(hc_pose_direction_normalize(&d,&out)==HC_NOT_READY);
    d.v[0]=-256;
    assert(hc_pose_direction_normalize(&d,&out)==HC_OK && out.v[0]==-65536);
    d.v[0]=INT32_MIN;before=out;
    assert(hc_pose_direction_normalize(&d,&out)==HC_CAPACITY && memcmp(&out,&before,sizeof(out))==0);
    bones[0]=65535;
    assert(hc_pose_direction(t,2,&d,bones,weights,&out)==HC_INTEGRITY);
    return 0;
}

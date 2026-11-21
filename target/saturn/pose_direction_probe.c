#include <jo/jo.h>
#include "hc/pose_direction.h"
#include "pose_inputs.h"

typedef struct { uint32_t status; HcPoseTransform transform; HcPosePoint point; } PoseResult;
typedef struct {
    uint32_t magic,version,count,points,stride,checksum,done,error;
    PoseResult results[POSE_CASES];
} PoseExport;
volatile PoseExport pose_export;
_Static_assert(sizeof(PoseResult)==64,"Pose export ABI");

static void draw(void) {
    jo_printf(1,2,"COMPILED SH2 DIRECTION PROBE");
    jo_printf(1,4,"CASES %u DONE %u ERR %u",POSE_CASES,pose_export.done,pose_export.error);
    jo_printf(1,6,"NORMAL / TANGENT PATHS / RAM");
    jo_printf(1,8,"NO ACTOR VISUAL OR GAMEPLAY PASS");
}

void jo_main(void) {
    unsigned i,j,k;
    uint32_t hash=2166136261u;
    jo_core_init(JO_COLOR_Black);
    pose_export.magic=0x48504f53u;
    pose_export.version=1;
    pose_export.count=POSE_CASES;
    pose_export.points=1;
    pose_export.stride=sizeof(PoseResult);
    for(i=0;i<POSE_CASES;++i) {
        const PoseInput *input=pose_inputs+i;
        PoseResult result;
        for(j=0;j<3;++j) {
            for(k=0;k<4;++k) result.transform.m[j][k]=0x13579bdf;
            result.point.v[j]=0x13579bdf;
        }
        if(input->kind==0)
            result.status=(uint32_t)hc_pose_compose(input->transforms,input->transforms+1,&result.transform);
        else if(input->kind==1)
            result.status=(uint32_t)hc_pose_skin(input->transforms,2,&input->position,input->bones,input->weights,&result.point);
        else if(input->kind==2)
            result.status=(uint32_t)hc_pose_direction(input->transforms,2,&input->position,input->bones,input->weights,&result.point);
        else if(input->kind==3)
            result.status=(uint32_t)hc_pose_direction_normalize(&input->position,&result.point);
        else { result.status=HC_INVALID_ARGUMENT; pose_export.error=1; }
        pose_export.results[i]=result;
    }
    for(i=0;i<(sizeof(PoseExport)-32u)/4u;++i)
        hash=(hash^((volatile uint32_t *)pose_export.results)[i])*16777619u;
    pose_export.checksum=hash;
    pose_export.done=1;
    jo_core_add_callback(draw);
    jo_core_run();
}

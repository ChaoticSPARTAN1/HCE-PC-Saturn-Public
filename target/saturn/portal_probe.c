#include <jo/jo.h>
#include <jo/vdp1_command_pipeline.h>
#include "portal_visibility.h"
#include "portal_inputs.h"
#include <stddef.h>

typedef struct { int x,y; } ProbeStored;
typedef struct {
    jo_fixed tx,ty,tz,near_z,pd_high,pd_low;
    int cx,cy,right,bottom,guard;
    const jo_pos3D_fixed *end;
    int far,right_guard,bottom_guard,view_delta;
    jo_fixed pd;
} ProbeParameters;
extern void __jo_3d_transform_loop(const jo_fixed *,const jo_pos3D_fixed *,PvProjected *,const ProbeParameters *);
static struct { PvProjected projected[PORTAL_POINTS];ProbeStored stored[PORTAL_POINTS]; } projection_work;
static uint8_t masks[4][PORTAL_MASK_BYTES],cluster_bits[2][(PORTAL_CLUSTERS+7)/8];
static uint8_t portal_bits[(PORTAL_PORTALS+7)/8+1],union_work[PORTAL_MASK_BYTES+(PORTAL_CLUSTERS+7)/8];
static uint32_t ids[PORTAL_SURFACES],queue[PORTAL_CLUSTERS];
static PvRect windows[PORTAL_CLUSTERS],portal_rectangles[PORTAL_PORTALS+1];
static PvScratch scratch;
typedef struct {
    uint32_t case_index,status,project_ticks,admit_ticks;
    PvStats stats;
    int32_t matrix[12],pd,near_z;
    uint8_t mask[PORTAL_MASK_BYTES];
    uint32_t stage_ticks[5];
} NativeAdmission;
volatile struct {
    uint32_t magic,version,count,surfaces,mask_bytes,stride,checksum,done,error;
    NativeAdmission rows[PORTAL_CASES];
    uint32_t timer_samples,timer_max_delta,timer_missed_fields,timer_control,timer_sequence;
} portal_export;
static volatile uint32_t clock_sequence,clock_ticks,clock_field,clock_enabled;
static volatile unsigned int clock_last;
static void sample_clock(void) {
    if(!clock_enabled) return;
    unsigned int now=(unsigned int)jo_time_get_frc();
    uint32_t delta=(unsigned short)(now-clock_last),field=__jo_core_vblank_count;
    ++clock_sequence;
    if(field-clock_field!=1) ++portal_export.timer_missed_fields;
    clock_ticks+=delta;clock_last=now;clock_field=field;
    ++portal_export.timer_samples;
    if(delta>portal_export.timer_max_delta) portal_export.timer_max_delta=delta;
    ++clock_sequence;
}
static uint32_t elapsed_clock(void) {
    uint32_t before,base,after;unsigned int last,now;
    do { before=clock_sequence;base=clock_ticks;last=clock_last;now=(unsigned int)jo_time_get_frc();after=clock_sequence; }
    while((before&1)||before!=after);
    return base+(unsigned short)(now-last);
}
static unsigned int active_row;
static uint32_t stage_clock;
void pv_profile_stage(unsigned int stage) {
    uint32_t now=elapsed_clock();
    if(stage<5) portal_export.rows[active_row].stage_ticks[stage]=now-stage_clock;
    stage_clock=now;
}

static void draw(void) {
    jo_printf(1,2,"COMPILED PORTAL ADMISSION PROBE");
    jo_printf(1,4,"FULL %u CASES %u",PORTAL_SURFACES,PORTAL_CASES);
    jo_printf(1,6,"DONE %u ERR %u",portal_export.done,portal_export.error);
    jo_printf(1,8,"DIRECT + RETAINED CLIP EXCEPTIONS");
    jo_printf(1,10,"RAM EXPORT / NO GAME OR FPS PASS");
}
void jo_main(void) {
    unsigned int i,j,k,hash=2166136261u;
    HcStatus status;HcVisibilityLimits vl;HcCollisionWireLimits cl;
    jo_core_init(JO_COLOR_Black);
    clock_last=(unsigned int)jo_time_get_frc();clock_field=__jo_core_vblank_count;clock_enabled=1;
    if(!jo_core_add_vblank_callback(sample_clock)) portal_export.error=HC_CAPACITY;
    vl.bytes=sizeof(portal_hcv);vl.clusters=PORTAL_CLUSTERS;vl.surfaces=PORTAL_SURFACES;vl.leaves=100000;vl.memberships=1000000;
    cl.bytes=sizeof(portal_hccl);cl.planes=100000;cl.nodes=100000;cl.leaves=100000;
    status=hc_visibility_open(portal_hcv,sizeof(portal_hcv),&vl,masks[0],PORTAL_MASK_BYTES,&portal_visibility_view);
    if(status==HC_OK) status=hc_collision_wire_open(portal_hccl,sizeof(portal_hccl),&cl,&portal_collision_view);
    if(status==HC_OK) status=pv_world_validate(&portal_world,masks[0],PORTAL_MASK_BYTES);
    if(status!=HC_OK) portal_export.error=(uint32_t)status;
    scratch.pvs=masks[0];scratch.direct=masks[1];scratch.exceptions=masks[2];scratch.candidate=masks[3];
    scratch.queued=cluster_bits[0];scratch.window_valid=cluster_bits[1];scratch.portal_valid=portal_bits;scratch.union_scratch=union_work;
    scratch.surface_bytes=PORTAL_MASK_BYTES;scratch.cluster_bytes=sizeof(cluster_bits[0]);scratch.portal_bytes=sizeof(portal_bits);scratch.union_bytes=sizeof(union_work);
    scratch.source_ids=ids;scratch.queue=queue;scratch.source_capacity=PORTAL_SURFACES;scratch.queue_capacity=PORTAL_CLUSTERS;
    scratch.windows=windows;scratch.portal_rectangles=portal_rectangles;scratch.window_capacity=PORTAL_CLUSTERS;scratch.portal_capacity=PORTAL_PORTALS;
    portal_export.magic=0x50565042;portal_export.version=2;portal_export.count=PORTAL_CASES;portal_export.surfaces=PORTAL_SURFACES;
    portal_export.mask_bytes=PORTAL_MASK_BYTES;portal_export.stride=sizeof(NativeAdmission);
    for(i=0;i<PORTAL_CASES&&!portal_export.error;++i) {
        const PortalCamera *input=&portal_cameras[i];jo_camera camera;jo_fixed matrix[12],columns[9];PvFrame frame;PvStats stats;ProbeParameters p;uint8_t result[PORTAL_MASK_BYTES];unsigned int start;
        for(j=0;j<3;++j) { camera.viewpoint[j]=input->eye[j];camera.target[j]=input->target[j];frame.eye[j]=input->eye[j]; }
        if(input->mode==1) { camera.target[0]=camera.viewpoint[0]+jo_cos_angle(input->yaw)*16;camera.target[1]=camera.viewpoint[1];camera.target[2]=camera.viewpoint[2]+jo_sin_angle(input->yaw)*16; }
        camera.z_angle=input->roll;jo_3d_push_matrix();jo_3d_camera_look_at(&camera);jo_3d_get_matrix(matrix);
        jo_3d_perspective_angle(input->fov);jo_3d_display_level(input->display_level);
        for(j=0;j<12;++j) { frame.matrix[j]=matrix[j];portal_export.rows[i].matrix[j]=matrix[j]; }
        for(j=0;j<3;++j) for(k=0;k<3;++k) columns[j*3+k]=matrix[k*3+j];
        frame.pd=__jo_vdp1_projection_distance;frame.near_z=__jo_vdp1_near_z;frame.cx=152;frame.cy=input->split?39:83;frame.right=303;frame.bottom=input->split?79:167;
        frame.projected=projection_work.projected;frame.special_texture_path=0;
        p.tx=matrix[9];p.ty=matrix[10];p.tz=matrix[11];p.near_z=frame.near_z;p.pd=frame.pd;p.pd_high=frame.pd>>16;p.pd_low=(jo_fixed)((unsigned int)frame.pd<<16);
        p.cx=frame.cx;p.cy=frame.cy;p.right=frame.right;p.bottom=frame.bottom;p.guard=512;p.end=portal_points+PORTAL_POINTS;p.far=16384;p.right_guard=p.right+512;p.bottom_guard=p.bottom+512;p.view_delta=offsetof(__typeof__(projection_work),stored);
        start=elapsed_clock();__jo_3d_transform_loop(columns,portal_points,projection_work.projected,&p);
        portal_export.rows[i].project_ticks=elapsed_clock()-start;
        active_row=i;start=elapsed_clock();stage_clock=start;status=pv_admit(&portal_world,&frame,&scratch,100000,2000000,result,sizeof(result),&stats);
        portal_export.rows[i].admit_ticks=elapsed_clock()-start;
        portal_export.rows[i].case_index=input->case_index;portal_export.rows[i].status=status;portal_export.rows[i].pd=frame.pd;portal_export.rows[i].near_z=frame.near_z;
        if(status==HC_OK) { portal_export.rows[i].stats=stats;for(j=0;j<PORTAL_MASK_BYTES;++j) portal_export.rows[i].mask[j]=result[j]; }
        else portal_export.error=status;
        jo_3d_pop_matrix();
    }
    clock_enabled=0;
    portal_export.timer_control=jo_time_peek_byte(RegisterTCR);portal_export.timer_sequence=clock_sequence;
    for(i=0;i<(PORTAL_CASES*sizeof(NativeAdmission)+20)/4u;++i) hash=(hash^((volatile uint32_t *)portal_export.rows)[i])*16777619u;
    portal_export.checksum=hash;portal_export.done=1;
    jo_core_add_callback(draw);jo_core_run();
}

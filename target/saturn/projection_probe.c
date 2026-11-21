#include <jo/jo.h>
#include <jo/vdp1_command_pipeline.h>
#include <stddef.h>
#include "projection_inputs.h"
#include "source_camera_guard.h"

/* Probe the pinned transform ABI itself; no copied renderer implementation. */
typedef struct { unsigned int xy, zc; } ProbeVertex;
typedef struct { jo_fixed x, y; } ProbeStored;
typedef struct {
    jo_fixed tx,ty,tz,near_z,pd_high,pd_low;
    int cx,cy,right,bottom,guard;
    const jo_pos3D_fixed *end;
    int far,right_guard,bottom_guard,view_delta;
    jo_fixed pd;
} ProbeParameters;
extern void __jo_3d_transform_loop(const jo_fixed *,const jo_pos3D_fixed *,ProbeVertex *,const ProbeParameters *);
typedef struct {
    jo_fixed matrix[12],pd,near_z,trig[2];
    jo_pos3D_fixed transformed[PROBE_POINTS];
    ProbeVertex screen[PROBE_POINTS];
    ProbeStored stored[PROBE_POINTS];
} ProbeResult;
typedef struct {
    unsigned int magic,version,count,points,stride,checksum,done,error;
    ProbeResult results[PROBE_CASES];
    jo_fixed sine_cosine[4096][2];
    unsigned int timings[PROBE_CASES][4];
    unsigned int timer_control;
    unsigned int guard[PROBE_CASES][4];
} ProbeExport;
volatile ProbeExport projection_export;
_Static_assert(sizeof(ProbeParameters)==68,"Pinned transform parameter ABI");
_Static_assert(offsetof(ProbeParameters,view_delta)==60,"Pinned transform field ABI");
_Static_assert(sizeof(ProbeResult)==512,"Probe result ABI");

static void draw(void)
{
    jo_printf(1,2,"COMPILED SH2 PROJECTION PROBE");
    jo_printf(1,4,"CASES %u POINTS %u",PROBE_CASES,PROBE_POINTS);
    jo_printf(1,6,"DONE %u ERR %u",projection_export.done,projection_export.error);
    jo_printf(1,8,"MATRIX / MAC / DIV / NEAR / TRIG");
    jo_printf(1,10,"RAM EXPORT / NO GAME OR FPS PASS");
}

void jo_main(void)
{
    unsigned int i,j,k,hash=2166136261u;
    jo_core_init(JO_COLOR_Black);
    projection_export.magic=0x48505242u;
    projection_export.version=3;
    projection_export.count=PROBE_CASES;
    projection_export.points=PROBE_POINTS;
    projection_export.stride=sizeof(ProbeResult);
    for(i=0;i<4096;++i)
    {
        projection_export.sine_cosine[i][0]=jo_sin_angle((jo_angle)(i<<4));
        projection_export.sine_cosine[i][1]=jo_cos_angle((jo_angle)(i<<4));
    }
    for(i=0;i<PROBE_CASES;++i)
    {
        const ProbeInput *input=&projection_inputs[i];
        ProbeResult output;
        ProbeParameters parameters;
        jo_camera camera;
        jo_fixed columns[9];
        unsigned int start=(unsigned int)jo_time_get_frc();
        for(j=0;j<3;++j)
        {
            camera.viewpoint[j]=input->eye[j];
            camera.target[j]=input->target[j];
        }
        output.trig[0]=jo_sin_angle(input->yaw);
        output.trig[1]=jo_cos_angle(input->yaw);
        if(input->mode==1)
        {
            camera.target[0]=camera.viewpoint[0]+output.trig[1]*16;
            camera.target[1]=camera.viewpoint[1];
            camera.target[2]=camera.viewpoint[2]+output.trig[0]*16;
        }
        camera.z_angle=input->roll;
        jo_3d_push_matrix();
        jo_3d_camera_look_at(&camera);
        jo_3d_get_matrix(output.matrix);
        jo_3d_perspective_angle(input->fov);
        jo_3d_display_level(input->display_level);
        output.pd=__jo_vdp1_projection_distance;
        output.near_z=__jo_vdp1_near_z;
        projection_export.timings[i][0]=(unsigned short)((unsigned int)jo_time_get_frc()-start);
        {
            uint32_t radius=0;
            uint64_t residual=0;
            int32_t guard_matrix[12],guard_eye[3],guard_bounds[6];
            HcStatus status;
            for(j=0;j<12;++j) guard_matrix[j]=output.matrix[j];
            for(j=0;j<3;++j) guard_eye[j]=input->eye[j];
            for(j=0;j<6;++j) guard_bounds[j]=input->bounds[j];
            start=(unsigned int)jo_time_get_frc();
            status=source_camera_radius(guard_matrix,guard_eye,&radius,&residual);
            if(status==HC_OK) status=source_projection_domain(guard_matrix,guard_bounds,output.pd,output.near_z);
            projection_export.timings[i][3]=(unsigned short)((unsigned int)jo_time_get_frc()-start);
            projection_export.guard[i][0]=(unsigned int)status;
            projection_export.guard[i][1]=radius;
            projection_export.guard[i][2]=(unsigned int)(residual>>32);
            projection_export.guard[i][3]=(unsigned int)residual;
        }
        for(j=0;j<3;++j)
            for(k=0;k<3;++k)
                columns[j*3+k]=output.matrix[k*3+j];
        parameters.tx=output.matrix[9];
        parameters.ty=output.matrix[10];
        parameters.tz=output.matrix[11];
        parameters.near_z=output.near_z;
        parameters.pd=output.pd;
        parameters.pd_high=output.pd>>16;
        parameters.pd_low=(jo_fixed)((unsigned int)output.pd<<16);
        parameters.cx=152;
        parameters.cy=input->split?39:83;
        parameters.right=303;
        parameters.bottom=input->split?79:167;
        parameters.guard=512;
        parameters.end=input->points+PROBE_POINTS;
        parameters.far=16384;
        parameters.right_guard=815;
        parameters.bottom_guard=parameters.bottom+512;
        parameters.view_delta=(int)((char *)output.stored-(char *)output.screen);
        start=(unsigned int)jo_time_get_frc();
        for(j=0;j<PROBE_POINTS;++j)
        {
            jo_3d_transform_point(input->points+j,output.transformed+j);
            output.screen[j].xy=output.screen[j].zc=0;
            output.stored[j].x=output.stored[j].y=0x6f6f6f6f;
        }
        projection_export.timings[i][1]=(unsigned short)((unsigned int)jo_time_get_frc()-start);
        start=(unsigned int)jo_time_get_frc();
        __jo_3d_transform_loop(columns,input->points,output.screen,&parameters);
        projection_export.timings[i][2]=(unsigned short)((unsigned int)jo_time_get_frc()-start);
        projection_export.results[i]=output;
        jo_3d_pop_matrix();
    }
    projection_export.timer_control=*(volatile unsigned char *)0xFFFFFE16;
    for(i=0;i<(sizeof(ProbeExport)-32u)/4u;++i)
        hash=(hash^((volatile unsigned int *)projection_export.results)[i])*16777619u;
    projection_export.checksum=hash;
    projection_export.done=1;
    jo_core_add_callback(draw);
    jo_core_run();
}

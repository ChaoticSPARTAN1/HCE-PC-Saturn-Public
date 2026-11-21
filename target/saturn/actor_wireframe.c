#include <jo/jo.h>
#include <jo/vdp1_command_pipeline.h>
#include "hc/pose.h"
#include "actor_inputs.h"

typedef struct { uint32_t seen,clip,frame,vertices,triangles,skin_hash,error,commands; } ActorResult;
typedef struct { uint32_t magic,version,cases,frames,active,error,high_commands,reserved; ActorResult results[ACTOR_CASES]; } ActorExport;
volatile ActorExport actor_export;
static jo_pos3D_fixed points[ACTOR_VERTICES];
static short screen[ACTOR_VERTICES][2];
static unsigned active=ACTOR_CASES,frames;

static void activate(unsigned selected) {
    const ActorCase *c=actor_cases+selected;
    uint32_t hash=2166136261u;
    unsigned p,i,j;
    ActorResult result={1,c->clip,c->frame,c->vertices,c->triangles,0,0,0};
    for(p=0;p<c->part_count;++p) {
        const ActorCasePart *cp=c->parts+p;
        const ActorPart *part=actor_parts+cp->part;
        for(i=0;i<part->vertices;++i) {
            unsigned index=part->first_vertex+i;
            const ActorVertex *v=actor_vertices+index;
            HcPosePoint out;
            int64_t mapped[3];
            HcStatus status=hc_pose_skin(c->transforms+cp->bone_base,cp->bones,&v->point,v->bones,v->weights,&out);
            if(status!=HC_OK) {result.error=1;break;}
            for(j=0;j<3;++j)hash=(hash^(uint32_t)out.v[j])*16777619u;
            mapped[0]=(int64_t)out.v[0]*16;
            mapped[1]=-(int64_t)out.v[2]*16;
            mapped[2]=(int64_t)out.v[1]*16;
            for(j=0;j<3;++j)if(mapped[j]<-134217728 || mapped[j]>134217728)result.error=2;
            if(result.error)break;
            points[index].x=(jo_fixed)mapped[0];points[index].y=(jo_fixed)mapped[1];points[index].z=(jo_fixed)mapped[2];
        }
        if(result.error)break;
    }
    result.skin_hash=hash;
    if(hash!=c->expected_hash)result.error=3;
    actor_export.results[selected]=result;
    if(result.error)actor_export.error=result.error;
    active=selected;
}

static void render_bitmap(unsigned selected) {
    const ActorCase *c=actor_cases+selected;
    unsigned p,i;
    jo_camera camera;
    for(p=0;p<3;++p) {camera.viewpoint[p]=c->eye[p];camera.target[p]=c->target[p];}
    camera.z_angle=0;
    jo_3d_push_matrix();jo_3d_camera_look_at(&camera);
    for(p=0;p<c->part_count;++p) {
        const ActorPart *part=actor_parts+c->parts[p].part;
        for(i=0;i<part->vertices;++i) {
            unsigned index=part->first_vertex+i;
            jo_pos3D_fixed view;
            int64_t x,y;
            jo_3d_transform_point(points+index,&view);
            if(view.z<=8*65536) {actor_export.error=4;break;}
            x=160+((int64_t)view.x*__jo_vdp1_projection_distance/view.z)/65536;
            y=124+((int64_t)view.y*__jo_vdp1_projection_distance/view.z)/65536;
            if(x<8 || x>311 || y<40 || y>207) {actor_export.error=5;break;}
            screen[index][0]=(short)x;screen[index][1]=(short)y;
        }
        if(actor_export.error)break;
    }
    jo_3d_pop_matrix();
    if(actor_export.error)return;
    jo_vdp2_clear_bitmap_nbg1(JO_COLOR_Black);
    for(p=0;p<c->part_count;++p) {
        const ActorPart *part=actor_parts+c->parts[p].part;
        for(i=0;i<part->polygons;++i) {
            const jo_3d_polygon *poly=actor_polygons+part->first_polygon+i;
            unsigned edge;
            for(edge=0;edge<3;++edge) {
                unsigned a=part->first_vertex+poly->vertices[edge];
                unsigned b=part->first_vertex+poly->vertices[(edge+1)%3];
                jo_vdp2_draw_bitmap_nbg1_line(screen[a][0],screen[a][1],screen[b][0],screen[b][1],JO_COLOR_White);
            }
        }
    }
}

static void draw(void) {
    unsigned selected=(frames/120)%ACTOR_CASES,commands;
    const ActorCase *c=actor_cases+selected;
    if(active!=selected) {
        jo_clear_screen();
        activate(selected);
        if(!actor_export.error)render_bitmap(selected);
    }
    commands=(unsigned)jo_vdp1_command_count();
    if(commands>actor_export.high_commands)actor_export.high_commands=commands;
    if(commands>actor_export.results[selected].commands)actor_export.results[selected].commands=commands;
    if((frames&7)==0 || actor_export.error) {
        jo_printf(1,0,"SOURCE GEOMETRY WIREFRAME ONLY");
        jo_printf(1,1,"NO SHADING / ACTOR FIDELITY PASS");
        jo_printf(1,2,"%s",c->label);
        jo_printf(1,3,"CLIP %u SOURCE FRAME %u",c->clip,c->frame);
        jo_printf(1,26,"V%u TRI%u CMD%u ERR%u",c->vertices,c->triangles,actor_export.high_commands,actor_export.error);
        jo_printf(1,27,"VDP2 LINES / NO GAME RENDERER PASS");
    }
    actor_export.frames=++frames;actor_export.active=selected;
}

void jo_main(void) {
    jo_core_init(JO_COLOR_Black);
    actor_export.magic=0x48414354u;actor_export.version=1;actor_export.cases=ACTOR_CASES;
    if(!__jo_vdp2_reserve_nbg1_bitmap())actor_export.error=6;
    jo_3d_perspective_angle(60);jo_3d_display_level(8);
    jo_core_add_callback(draw);jo_core_run();
}

#include <jo/jo.h>
#include <jo/vdp1_command_pipeline.h>
#include <stdint.h>
#include "world_clut_assets.h"
#include "audio_clip.h"
#include "navigation_geometry.h"
#include "hc/audio_pcm.h"
#include "pad_capture.h"
#include "input_action_bridge.h"
#include "source_camera_guard.h"

/* Complete supported source geometry; no static PVS ranges for moving cameras.
   Integer diagnostic noclip steps are not original player physics or collision. */
static jo_3d_polygon_attribute attributes[WORLD_TRIANGLES];
static jo_3d_mesh meshes[WORLD_MATERIALS];
static HcDiagnosticInput input;
static HcDiagnosticInputFrame input_frame;
static HcCaptureStats capture_stats;
static jo_sound fire_sound;
static unsigned int pose,frames,pose_changes,fire_requests,fire_plays,fire_busy;
static unsigned int high_commands,commands_by_pose[2],observations;
static HcStatus fault;
static jo_fixed eye[3];
static int yaw,pitch;
static unsigned int navigation_updates;
static void reset_camera(void) { unsigned int k;for(k=0;k<3;++k) eye[k]=world_cameras[0].position[k];yaw=NAV_INITIAL_YAW;pitch=NAV_INITIAL_PITCH; }
volatile uint32_t navigation_export[32];

/* No return to the engine's submission step after an incomplete CPU command
   list. Previously submitted complete scenes may finish; this list is never
   sent to VRAM. Keep interrupts active so the diagnostic remains visible. */
static void __attribute__((noreturn)) stop_scene(HcStatus status) {
    fault=status;
    navigation_export[12]=status;
    navigation_export[4]=(unsigned int)__jo_vdp1_frame_command_count();
    navigation_export[31]=__jo_vdp1_frame_tag();
    JO_VDP1_PTMR=0;
    jo_audio_stop_channel(0);
    jo_printf(1,0,"SCENE STOPPED / NO PARTIAL SUBMISSION");
    jo_printf(1,1,"FAULT %u / RESET TO RETRY",(unsigned int)status);
    jo_dma_wait();
    for(;;) __asm__ volatile("nop");
}

static void navigate(const HcActions *a) {
    int64_t dx,dz,next;int sy=jo_sin_angle((jo_angle)yaw),cy=jo_cos_angle((jo_angle)yaw);int changed=0;
    int32_t dy=((a->held&HC_ACTION_BIT(HC_MELEE))?16384:0)-((a->held&HC_ACTION_BIT(HC_JUMP))?16384:0);
    dx=((int64_t)sy*a->move_y+(int64_t)cy*a->move_x)*16384/INT64_C(2147418112);
    dz=((int64_t)cy*a->move_y-(int64_t)sy*a->move_x)*16384/INT64_C(2147418112);
    if(dx||dy||dz) {
        next=(int64_t)eye[0]+dx;if(next<-134217728||next>134217728) stop_scene(HC_CAPACITY);eye[0]=(jo_fixed)next;
        next=(int64_t)eye[1]+dy;if(next<-134217728||next>134217728) stop_scene(HC_CAPACITY);eye[1]=(jo_fixed)next;
        next=(int64_t)eye[2]+dz;if(next<-134217728||next>134217728) stop_scene(HC_CAPACITY);eye[2]=(jo_fixed)next;changed=1;
    }
    if(a->look_x||a->look_y) { yaw=(yaw+(int32_t)a->look_x*64/32767)&65535;pitch+=(int32_t)a->look_y*64/32767;if(pitch>14564) pitch=14564;if(pitch<-14564) pitch=-14564;changed=1; }
    if(changed) ++navigation_updates;
}

static void consume_input(void) {
    HcCapturedPads captured;HcStatus producer,status;unsigned int drained=0,p,j;
    status=hc_saturn_pad_capture_status(&capture_stats,&producer);
    if(status!=HC_OK) stop_scene(status);
    if(capture_stats.loss_latched||producer!=HC_OK) stop_scene(producer==HC_OK?HC_INTEGRITY:producer);
    while(drained<HC_CAPTURE_FRAMES) {
        status=hc_saturn_pad_capture_take(&captured);
        if(status==HC_NOT_READY) break;
        if(status!=HC_OK) stop_scene(status);
        status=hc_diag_input_apply(&input,&captured,&input_frame);
        if(status!=HC_OK) stop_scene(status);
        ++observations;++drained;
        for(p=0;p<HC_HUMANS;++p) {
            if(input_frame.reset[p]) { reset_camera();++pose_changes; }
            navigate(&input_frame.actions[p]);
            for(j=0;j<input_frame.transition_count[p];++j) {
                if(input_frame.transitions[p][j].pressed&HC_ACTION_BIT(HC_FIRE)) {
                    ++fire_requests;
                    /* Preserve the complete source tail. Busy requests remain
                       counted; this is not an invented weapon firing rate. */
                    if(!jo_audio_is_channel_playing(0)) { jo_audio_play_sound_on_channel(&fire_sound,0);++fire_plays; }
                    else ++fire_busy;
                }
            }
        }
    }
    status=hc_saturn_pad_capture_status(&capture_stats,&producer);
    if(status!=HC_OK) stop_scene(status);
    if(capture_stats.loss_latched||producer!=HC_OK) stop_scene(producer==HC_OK?HC_INTEGRITY:producer);
}

static void source_view(void) {
    unsigned int i;jo_camera camera;jo_fixed native_matrix[12];int32_t checked_matrix[12];int cp=jo_cos_angle((jo_angle)pitch);HcStatus status;
    jo_3d_select_window(0);jo_3d_window(8,32,311,111,32000,160,71);jo_3d_window_clip(true);
    for(i=0;i<3;++i) camera.viewpoint[i]=eye[i];
    camera.target[0]=eye[0]+(jo_fixed)(((int64_t)jo_sin_angle((jo_angle)yaw)*cp)>>16)*16;
    camera.target[1]=eye[1]-jo_sin_angle((jo_angle)pitch)*16;
    camera.target[2]=eye[2]+(jo_fixed)(((int64_t)jo_cos_angle((jo_angle)yaw)*cp)>>16)*16;
    camera.z_angle=0;jo_3d_push_matrix();jo_3d_camera_look_at(&camera);
    jo_3d_get_matrix(native_matrix);for(i=0;i<12;++i) checked_matrix[i]=native_matrix[i];
    status=source_projection_domain(checked_matrix,navigation_bounds,__jo_vdp1_projection_distance,__jo_vdp1_near_z);if(status!=HC_OK) stop_scene(status);
    for(i=0;i<NAV_BATCHES;++i) {
        const WorldBatch *batch=navigation_batches+i;jo_3d_mesh *mesh=meshes+batch->material;
        if(!jo_3d_mesh_draw_ranges(mesh,mesh->data.point_count,navigation_ranges+batch->first,batch->count)) stop_scene(HC_CAPACITY);
#ifdef HC_INTERACTION_FORCE_FAILURE
        if(frames==8u&&__jo_vdp1_frame_command_count()>0) stop_scene(HC_INTEGRITY);
#endif
    }
    jo_3d_pop_matrix();
}

#define LINE(row,...) do { char text[96];jo_sprintf(text,__VA_ARGS__);jo_printf(1,row,"%-38s",text); } while(0)
static void draw(void) {
    unsigned int p,commands;
    consume_input();source_view();commands=(unsigned int)__jo_vdp1_frame_command_count();
    if(commands>(unsigned int)jo_vdp1_command_max()) stop_scene(HC_CAPACITY);
    commands_by_pose[pose]=commands;if(commands>high_commands) high_commands=commands;++frames;
    navigation_export[2]=frames;navigation_export[3]=navigation_updates;navigation_export[4]=commands;navigation_export[5]=(unsigned int)jo_vdp1_command_max();navigation_export[6]=high_commands;
    navigation_export[7]=fire_requests;navigation_export[8]=fire_plays;navigation_export[9]=fire_busy;navigation_export[10]=pose_changes;navigation_export[11]=observations;
    navigation_export[12]=fault;navigation_export[13]=capture_stats.loss_latched;navigation_export[14]=capture_stats.high_water;
    for(p=0;p<HC_HUMANS;++p) { navigation_export[15+p]=input.latest.pads[p].buttons;navigation_export[17+p]=input.contexts[p];navigation_export[19+p]=input.latest.pads[p].family;navigation_export[21+p]=input.latest.pads[p].mode;navigation_export[23+p]=input.players[p].awaiting_neutral;navigation_export[27+p]=input.calibrations[p].phase;navigation_export[29+p]=input.players[p].profile.preset; }
    navigation_export[25]=(uint32_t)eye[0];navigation_export[26]=(uint32_t)eye[1];navigation_export[27]=(uint32_t)eye[2];navigation_export[28]=(uint32_t)yaw;navigation_export[29]=(uint32_t)pitch;navigation_export[30]=NAV_SUPPORTED;navigation_export[31]=jo_audio_is_channel_playing(0);
    if((frames&7u)==1u) {
        LINE(0,"FIRST-PERSON NOCLIP NAVIGATION");
        LINE(1,"NO BODY COLLISION / DAMAGE / GAME RATE");
        LINE(2,"CMD %u/%u FIRE %u MOVE %u",commands,(unsigned int)jo_vdp1_command_max(),fire_requests,navigation_updates);
        LINE(14,"UNCAL: DPAD MOVE / FACE BUTTONS LOOK");
        for(p=0;p<HC_HUMANS;++p) {
            unsigned int row=16+p*4;
            LINE(row,"P%u PAD%u MODE%u CTX%u PRESET%u",p+1,(unsigned int)input.latest.pads[p].family,(unsigned int)input.latest.pads[p].mode,(unsigned int)input.contexts[p],(unsigned int)input.players[p].profile.preset);
            LINE(row+1,"%s",hc_diag_calibration_prompt(&input,p));
            LINE(row+2,"A PRESET B/START RESUME; R FIRE");
            LINE(row+3,"MENU DOWN CAL; A CONFIRM B CANCEL");
        }
        LINE(24,"XYZ %d %d %d YAW %u",eye[0]/65536,eye[1]/65536,eye[2]/65536,(unsigned int)yaw);
        LINE(25,"BASE*LM CLUT16X8; SHADER PASSES OPEN");
        LINE(26,"ALL %u OMIT %u A UP C DOWN",WORLD_TRIANGLES,WORLD_UNSUPPORTED);
        LINE(27,"F%u HI%u ERR%u / NO FPS GAME PASS",frames,high_commands,(unsigned int)fault);
    }
}

void jo_main(void) {
    unsigned int i,p;HcAudioPcmView audio;jo_color patch[48] __attribute__((aligned(4)));
    jo_core_init(JO_COLOR_Black);
    navigation_export[0]=0x48434e56;navigation_export[1]=1;
    fault=hc_audio_pcm_open(audio_clip,sizeof(audio_clip),&audio);
    if(fault!=HC_OK) stop_scene(fault);
    if(audio.frames>65535u||audio.channels!=1u||((audio.frames*audio.channels*2u)&31u)) stop_scene(HC_CAPACITY);
    fire_sound.data=(char *)audio.samples;fire_sound.data_length=audio.frames*audio.channels*2u;
    fire_sound.mode=JoSoundMono16Bit;fire_sound.sample_rate=(unsigned short)audio.sample_rate;fire_sound.volume=JO_MAX_AUDIO_VOLUME;fire_sound.pan=0;
    for(i=0;i<WORLD_TEXTURES;++i) {
        if(jo_lz_size(world_texture_lz+world_texture_offsets[i])!=sizeof(patch)||jo_lz_decompress(world_texture_lz+world_texture_offsets[i],(unsigned char *)patch)!=sizeof(patch)||jo_sprite_add_4bits_lut(((unsigned char *)patch)+32,16,8,patch)!=(int)i) stop_scene(HC_CAPACITY);
    }
    for(i=0;i<WORLD_MATERIALS;++i) {
        const WorldMaterial *material=world_materials+i;
        meshes[i].data.points=world_points+material->first_vertex;meshes[i].data.point_count=material->vertices;
        meshes[i].data.polygons=world_polygons+material->first_polygon;meshes[i].data.polygon_count=material->polygons;
        meshes[i].data.attributes=attributes+material->first_polygon;
        for(p=0;p<material->polygons;++p) {
            unsigned int global=material->first_polygon+p;attributes[global].plane=JO_3D_SINGLE_PLANE;
            if(world_texture_ids[global]!=65535) jo_3d_set_mesh_polygon_texture(meshes+i,world_texture_ids[global],p);
        }
    }
    jo_3d_set_windows_apart(true);jo_3d_perspective_angle(WORLD_FOV_DEGREES);jo_3d_display_level(8);
    reset_camera();fault=hc_diag_input_init(&input);if(fault!=HC_OK) stop_scene(fault);
    fault=hc_saturn_pad_capture_start();if(fault!=HC_OK) stop_scene(fault);
    jo_core_add_callback(draw);jo_core_run();
}

#include <jo/jo.h>
#include <jo/vdp1_command_pipeline.h>
#include "world_clut_assets.h"
#include "audio_clip.h"
#include "hc/audio_pcm.h"
#include "pad_capture.h"
#include "input_action_bridge.h"

/* Two authored poses only. Every pose keeps its own original source PVS ranges.
   This does not implement free movement, collision, weapon cadence or damage. */
static jo_3d_polygon_attribute attributes[WORLD_TRIANGLES];
static jo_3d_mesh meshes[WORLD_MATERIALS];
static HcDiagnosticInput input;
static HcDiagnosticInputFrame input_frame;
static HcCaptureStats capture_stats;
static jo_sound fire_sound;
static unsigned int pose,frames,pose_changes,fire_requests,fire_plays,fire_busy;
static unsigned int high_commands,commands_by_pose[2],observations;
static HcStatus fault;
volatile uint32_t interaction_export[32];

/* No return to the engine's submission step after an incomplete CPU command
   list. Previously submitted complete scenes may finish; this list is never
   sent to VRAM. Keep interrupts active so the diagnostic remains visible. */
static void __attribute__((noreturn)) stop_scene(HcStatus status) {
    fault=status;
    interaction_export[12]=status;
    interaction_export[4]=(unsigned int)__jo_vdp1_frame_command_count();
    interaction_export[31]=__jo_vdp1_frame_tag();
    JO_VDP1_PTMR=0;
    jo_audio_stop_channel(0);
    jo_printf(1,0,"SCENE STOPPED / NO PARTIAL SUBMISSION");
    jo_printf(1,1,"FAULT %u / RESET TO RETRY",(unsigned int)status);
    jo_dma_wait();
    for(;;) __asm__ volatile("nop");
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
            if(input_frame.reset[p]) { if(pose) ++pose_changes;pose=0; }
            if(input_frame.pose_step[p]) { pose^=1u;++pose_changes; }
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
    unsigned int i;jo_camera camera;const WorldCamera *source=&world_cameras[pose];
    /* Same local 304x80 projection as the qualified split-height source views.
       Full-height and arbitrary camera states are deliberately unavailable. */
    jo_3d_select_window(0);jo_3d_window(8,32,311,111,32000,160,71);jo_3d_window_clip(true);
    for(i=0;i<3;++i) { camera.viewpoint[i]=source->position[i];camera.target[i]=source->target[i]; }
    camera.z_angle=0;jo_3d_push_matrix();jo_3d_camera_look_at(&camera);
    for(i=0;i<source->batch_count;++i) {
        const WorldBatch *batch=source->batches+i;jo_3d_mesh *mesh=meshes+batch->material;
        if(!jo_3d_mesh_draw_ranges(mesh,mesh->data.point_count,source->ranges+batch->first,batch->count)) stop_scene(HC_CAPACITY);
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
    interaction_export[2]=frames;interaction_export[3]=pose;interaction_export[4]=commands;interaction_export[5]=(unsigned int)jo_vdp1_command_max();interaction_export[6]=high_commands;
    interaction_export[7]=fire_requests;interaction_export[8]=fire_plays;interaction_export[9]=fire_busy;interaction_export[10]=pose_changes;interaction_export[11]=observations;
    interaction_export[12]=fault;interaction_export[13]=capture_stats.loss_latched;interaction_export[14]=capture_stats.high_water;
    for(p=0;p<HC_HUMANS;++p) { interaction_export[15+p]=input.latest.pads[p].buttons;interaction_export[17+p]=input.contexts[p];interaction_export[19+p]=input.latest.pads[p].family;interaction_export[21+p]=input.latest.pads[p].mode;interaction_export[23+p]=input.players[p].awaiting_neutral;interaction_export[27+p]=input.calibrations[p].phase;interaction_export[29+p]=input.players[p].profile.preset; }
    interaction_export[25]=commands_by_pose[0];interaction_export[26]=commands_by_pose[1];interaction_export[31]=jo_audio_is_channel_playing(0);
    if((frames&7u)==1u) {
        LINE(0,"SOURCE-POSE / FIRE-INPUT TEST");
        LINE(1,"NO MOVEMENT / COLLISION / DAMAGE");
        LINE(2,"POSE %u  CMD %u/%u  FIRE %u",pose+1,commands,(unsigned int)jo_vdp1_command_max(),fire_requests);
        LINE(14,"START MENU; LEFT/RIGHT SOURCE POSE");
        for(p=0;p<HC_HUMANS;++p) {
            unsigned int row=16+p*4;
            LINE(row,"P%u PAD%u MODE%u CTX%u PRESET%u",p+1,(unsigned int)input.latest.pads[p].family,(unsigned int)input.latest.pads[p].mode,(unsigned int)input.contexts[p],(unsigned int)input.players[p].profile.preset);
            LINE(row+1,"%s",hc_diag_calibration_prompt(&input,p));
            LINE(row+2,"A PRESET B/START RESUME; R FIRE");
            LINE(row+3,"MENU DOWN CAL; A CONFIRM B CANCEL");
        }
        LINE(24,"PLAYS %u BUSY %u POSE CHANGES %u",fire_plays,fire_busy,pose_changes);
        LINE(25,"BASE*LM CLUT16X8; SHADER PASSES OPEN");
        LINE(26,"FULL %u OMIT %u OBS %u",WORLD_TRIANGLES,WORLD_UNSUPPORTED,observations);
        LINE(27,"F%u HI%u ERR%u / NO FPS GAME PASS",frames,high_commands,(unsigned int)fault);
    }
}

void jo_main(void) {
    unsigned int i,p;HcAudioPcmView audio;jo_color patch[48] __attribute__((aligned(4)));
    jo_core_init(JO_COLOR_Black);
    interaction_export[0]=0x48434954;interaction_export[1]=1;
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
    fault=hc_diag_input_init(&input);if(fault!=HC_OK) stop_scene(fault);
    fault=hc_saturn_pad_capture_start();if(fault!=HC_OK) stop_scene(fault);
    jo_core_add_callback(draw);jo_core_run();
}

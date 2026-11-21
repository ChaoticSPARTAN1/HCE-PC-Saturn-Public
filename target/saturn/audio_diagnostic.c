#include <jo/jo.h>
#include "hc/audio_pcm.h"
#include "audio_clip.h"

/* Complete source clip only. Automatic repetition is a diagnostic pattern,
   independent of original weapon cadence or game simulation. */
static jo_sound sound;
static HcStatus status;
static unsigned int renders,plays,last_auto;
static bool previous_a;

static void draw_frame(void) {
    unsigned int now=jo_core_get_vblank_count();
    bool a=jo_is_input_key_pressed(JO_INPUT_PORT1_FIRST_DEVICE,JO_KEY_A);
    if(status==HC_OK && now>=60 && (!plays || now-last_auto>=240 || (a && !previous_a))) {
        if(!jo_audio_is_channel_playing(0)) {
            jo_audio_play_sound_on_channel(&sound,0);
            ++plays;last_auto=now;
        }
    }
    previous_a=a;
    ++renders;
    jo_printf(2,2,"HCE+PC-SATURN AUDIO DIAGNOSTIC");
    jo_printf(2,4,"COMPLETE ORIGINAL SOURCE CLIP");
    jo_printf(2,6,"STATUS %u  PLAYS %u",(unsigned int)status,plays);
    jo_printf(2,8,"FRAMES %u RATE %u CH %u",HC_AUDIO_CLIP_FRAMES,HC_AUDIO_CLIP_RATE,HC_AUDIO_CLIP_CHANNELS);
    jo_printf(2,10,"RENDER %u VBL %u",renders,now);
    jo_printf(2,12,"ACTIVE %u",(unsigned int)jo_audio_is_channel_playing(0));
    jo_printf(2,16,"A REPLAY / AUTO 240 VBL");
    jo_printf(2,20,"NO MIXER OR STREAMING PASS");
    jo_printf(2,22,"NO CONSOLE FPS CLAIM");
}

void jo_main(void) {
    HcAudioPcmView view;
    jo_core_init(JO_COLOR_Black);
    status=hc_audio_pcm_open(audio_clip,sizeof(audio_clip),&view);
    if(status==HC_OK && ((view.frames*view.channels*2)&31u)) status=HC_CAPACITY;
    if(status==HC_OK) {
        sound.data=(char *)view.samples;
        sound.data_length=view.frames*view.channels*2;
        sound.mode=view.channels==1?JoSoundMono16Bit:JoSoundStereo16Bit;
        sound.sample_rate=(unsigned short)view.sample_rate;
        sound.volume=JO_MAX_AUDIO_VOLUME;
        sound.pan=0;
    }
    jo_core_add_callback(draw_frame);
    jo_core_run();
}

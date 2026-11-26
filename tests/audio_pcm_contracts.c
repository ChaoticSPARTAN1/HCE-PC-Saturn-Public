#include "hc/audio_pcm.h"
#include <assert.h>
#include <string.h>

int main(void) {
    uint8_t data[40]={'H','C','S','P','C','M','0','1',0,0,86,34,0,0,0,2,
        0,0,0,2,0,0,0,32,0,0,0,16,0,0,0,0,0x80,0,0,1,0x7f,0xff,0xff,0xff};
    HcAudioPcmView out={0},before;
    HcAudioPcmView metadata = {0};
    assert(hc_audio_pcm_header_open(data,32,sizeof(data),&metadata)==HC_OK);
    assert(metadata.frames==2 && metadata.channels==2 && metadata.sample_rate==22050 && !metadata.samples);
    assert(hc_audio_pcm_header_open(data,31,sizeof(data),&metadata)==HC_INTEGRITY);
    assert(hc_audio_pcm_header_open(data,32,sizeof(data)-1,&metadata)==HC_INTEGRITY);
    assert(hc_audio_pcm_open(data,sizeof(data),&out)==HC_OK);
    assert(out.sample_rate==22050 && out.frames==2 && out.channels==2 && out.samples==data+32);
    assert(out.samples[0]==0x80 && out.samples[4]==0x7f);
    before=out;
    assert(hc_audio_pcm_open(data,sizeof(data)-1,&out)==HC_INTEGRITY);
    assert(memcmp(&out,&before,sizeof(out))==0);
    data[12]=1;
    assert(hc_audio_pcm_open(data,sizeof(data),&out)==HC_CAPACITY);
    assert(memcmp(&out,&before,sizeof(out))==0);
    data[12]=0;data[31]=1;
    assert(hc_audio_pcm_open(data,sizeof(data),&out)==HC_INTEGRITY);
    assert(hc_audio_pcm_open(NULL,0,&out)==HC_INVALID_ARGUMENT);
    assert(hc_audio_pcm_open(data,sizeof(data),NULL)==HC_INVALID_ARGUMENT);
    return 0;
}

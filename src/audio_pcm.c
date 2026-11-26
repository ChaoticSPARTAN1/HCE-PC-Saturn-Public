#include "hc/audio_pcm.h"

static uint32_t read_be32(const uint8_t *p) {
    return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3];
}

HcStatus hc_audio_pcm_header_open(const void *data,size_t header_bytes,size_t bytes,HcAudioPcmView *out) {
    const uint8_t *p=(const uint8_t *)data;
    static const uint8_t magic[8]={'H','C','S','P','C','M','0','1'};
    HcAudioPcmView view;
    unsigned i;
    if(!data || !out) return HC_INVALID_ARGUMENT;
    if(header_bytes<32 || bytes<32) return HC_INTEGRITY;
    for(i=0;i<8;++i) if(p[i]!=magic[i]) return HC_INTEGRITY;
    view.sample_rate=read_be32(p+8);
    view.frames=read_be32(p+12);
    view.channels=read_be32(p+16);
    if((view.sample_rate!=11025 && view.sample_rate!=22050 && view.sample_rate!=44100) ||
       (view.channels!=1 && view.channels!=2) || !view.frames ||
       read_be32(p+20)!=32 || read_be32(p+24)!=16 || read_be32(p+28)) return HC_INTEGRITY;
    if(view.frames>65535) return HC_CAPACITY;
    if(bytes-32!=(size_t)view.frames*view.channels*2) return HC_INTEGRITY;
    view.samples=NULL;
    *out=view;
    return HC_OK;
}

HcStatus hc_audio_pcm_open(const void *data,size_t bytes,HcAudioPcmView *out) {
    HcAudioPcmView view;
    if (!out) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_audio_pcm_header_open(data,bytes,bytes,&view);
    if (status != HC_OK) return status;
    view.samples = (const uint8_t *)data+32;
    *out = view;
    return HC_OK;
}

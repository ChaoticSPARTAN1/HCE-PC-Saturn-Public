"""Lossless SCSP sample layout for complete clips admitted by the target."""
import struct

from .cache_reader import SourceError


def encode_scsp_pcm(pcm_s16le, *, rate, channels):
    if not isinstance(pcm_s16le,bytes) or not isinstance(rate,int) or isinstance(rate,bool) or rate not in (11025,22050,44100) or not isinstance(channels,int) or isinstance(channels,bool) or channels not in (1,2):
        raise SourceError("INVALID_ARGUMENT", "Invalid original PCM data or shape")
    if not pcm_s16le or len(pcm_s16le)%(2*channels):
        raise SourceError("INTEGRITY", "Incomplete original PCM frame")
    frames=len(pcm_s16le)//(2*channels)
    if frames>65535:
        raise SourceError("CAPACITY", "Complete clip exceeds one SCSP slot; streaming is required")
    planar=bytearray(len(pcm_s16le))
    for channel in range(channels):
        for frame in range(frames):
            source=(frame*channels+channel)*2
            target=(channel*frames+frame)*2
            planar[target]=pcm_s16le[source+1]
            planar[target+1]=pcm_s16le[source]
    return struct.pack(">8s6I",b"HCSPCM01",rate,frames,channels,32,16,0)+planar

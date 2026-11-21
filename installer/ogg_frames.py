"""Validate single-stream Ogg framing and original Vorbis end granules."""
import struct
from .cache_reader import Cancelled, SourceError


def ogg_crc(data):
    value=0
    for byte in data:
        value^=byte<<24
        for _ in range(8):
            value=((value<<1)^ (0x04c11db7 if value&0x80000000 else 0))&0xffffffff
    return value


def vorbis_frames(data, *, rate, channels, cancel=None):
    at=pages=0
    serial=None
    continued=False
    last_granule=0
    ended=False
    while at<len(data):
        if cancel and cancel():raise Cancelled()
        if ended or pages>=4096 or len(data)-at<27 or data[at:at+5]!=b"OggS\0":
            raise SourceError("INTEGRITY","Invalid or chained Ogg page structure")
        flags=data[at+5]
        granule,current_serial,sequence,checksum=struct.unpack_from("<QIII",data,at+6)
        count=data[at+26]
        end=at+27+count
        if not count or end>len(data):
            raise SourceError("INTEGRITY","Invalid Ogg segment table")
        lacing=data[at+27:end]
        body_start=end
        end+=sum(lacing)
        if end>len(data) or sequence!=pages or flags&~7 or bool(flags&1)!=continued:
            raise SourceError("INTEGRITY","Missing or discontinuous Ogg page")
        page=bytearray(data[at:end])
        page[22:26]=bytes(4)
        if ogg_crc(page)!=checksum:
            raise SourceError("INTEGRITY","Original Ogg page checksum differs")
        if pages==0:
            serial=current_serial
            identification=data[body_start:end]
            if flags!=2 or granule or lacing!=bytes((30,)) or len(identification)!=30 or identification[:7]!=b"\x01vorbis":
                raise SourceError("UNSUPPORTED_FORMAT","Unsupported Vorbis identification page")
            version=struct.unpack_from("<I",identification,7)[0]
            original_rate=struct.unpack_from("<I",identification,12)[0]
            small,large=identification[28]&15,identification[28]>>4
            if version or identification[11]!=channels or original_rate!=rate or not 6<=small<=large<=13 or identification[29]!=1:
                raise SourceError("INTEGRITY","Vorbis identification differs from original sound shape")
        elif current_serial!=serial or flags&2:
            raise SourceError("UNSUPPORTED_FORMAT","Multiple Ogg logical streams are not qualified")
        if granule!=0xffffffffffffffff:
            if granule<last_granule or granule>0x7fffffffffffffff:
                raise SourceError("INTEGRITY","Invalid Vorbis sample granule order")
            last_granule=granule
        continued=lacing[-1]==255
        if flags&4:
            if continued or granule==0xffffffffffffffff or not granule:
                raise SourceError("INTEGRITY","Invalid Vorbis final sample granule")
            ended=True
        pages+=1
        at=end
    if not ended:
        raise SourceError("INTEGRITY","Original Vorbis stream has no completed end page")
    return last_granule

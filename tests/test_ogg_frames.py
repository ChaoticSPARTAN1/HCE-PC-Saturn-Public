import struct
import unittest
from installer.cache_reader import SourceError
from installer.ogg_frames import ogg_crc,vorbis_frames


def page(body,sequence,flags,granule):
    assert len(body)<255
    header=b'OggS\0'+bytes((flags,))+struct.pack('<QIII',granule,77,sequence,0)+bytes((1,len(body)))
    raw=bytearray(header+body)
    struct.pack_into('<I',raw,22,ogg_crc(raw))
    return bytes(raw)


def stream(frames=8190):
    identification=b'\x01vorbis'+struct.pack('<IBIiiiBB',0,1,22050,0,0,0,0xb8,1)
    return page(identification,0,2,0)+page(b'encoded-packet-fixture',1,4,frames)


class OggFrameTests(unittest.TestCase):
    def test_crc_and_final_granule_are_independent_of_decoder_block_size(self):
        self.assertEqual(ogg_crc(b'123456789'),0x89a1897f)
        self.assertEqual(vorbis_frames(stream(),rate=22050,channels=1),8190)

    def test_corrupt_missing_or_foreign_pages_and_wrong_shape_fail(self):
        data=stream()
        changed=bytearray(data);changed[-1]^=1
        for bad in (bytes(changed),data[:-1],data[:58],data+data,page(data[28:58],1,2,0),data[:58]+page(b'end',2,4,8190)):
            with self.assertRaises(SourceError):vorbis_frames(bad,rate=22050,channels=1)
        with self.assertRaises(SourceError):vorbis_frames(data,rate=44100,channels=1)
        with self.assertRaises(SourceError):vorbis_frames(data,rate=22050,channels=2)


if __name__=='__main__':unittest.main()

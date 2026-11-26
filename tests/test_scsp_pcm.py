import struct
import unittest
from installer.cache_reader import SourceError
from installer.scsp_pcm import encode_scsp_pcm


class ScspPcmTests(unittest.TestCase):
    def test_all_original_samples_roundtrip_mono_and_stereo(self):
        for channels in (1,2):
            values=(-32768,-1,0,1,32767,-1234)
            original=struct.pack('<6h',*values)
            encoded=encode_scsp_pcm(original,rate=22050,channels=channels)
            magic,rate,frames,count,offset,bits,reserved=struct.unpack_from('>8s6I',encoded)
            self.assertEqual((magic,rate,count,offset,bits,reserved),(b'HCSPCM01',22050,channels,32,16,0))
            planar=struct.unpack('>6h',encoded[32:])
            reconstructed=tuple(planar[channel*frames+frame] for frame in range(frames) for channel in range(channels))
            self.assertEqual(reconstructed,values)

    def test_incomplete_and_long_clips_fail_instead_of_truncating(self):
        for pcm,rate,channels in ((b'\0',22050,1),(b'',22050,1),(b'\0\0',48000,1),(b'\0\0',22050,True),(bytes(65536*2),22050,1)):
            with self.assertRaises(SourceError):encode_scsp_pcm(pcm,rate=rate,channels=channels)
        self.assertEqual(len(encode_scsp_pcm(bytes(65535*2),rate=44100,channels=1)),32+65535*2)


if __name__=='__main__':unittest.main()

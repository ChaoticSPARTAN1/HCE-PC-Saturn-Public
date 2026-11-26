import hashlib
from pathlib import Path
import struct
import tempfile
import unittest

from installer.audio_decode import AudioDecoder, DecodeLimits, xbox_wave
from installer.cache_reader import Cancelled, SourceError


class AudioDecodeTests(unittest.TestCase):
    def setUp(self):
        self.work=Path(__file__).resolve().parents[1]/".private/build"
        self.work.mkdir(parents=True,exist_ok=True)
        self.temp=tempfile.TemporaryDirectory(prefix="audio-decode-test-",dir=self.work)
        self.root=Path(self.temp.name).resolve(strict=True)
        self.root.relative_to(self.work.resolve(strict=True))
        self.tool=self.root/"tool.bin"
        self.tool.write_bytes(b"tool pin fixture; not an executable")
        self.tools={name:{"path":str(self.tool),"sha256":hashlib.sha256(self.tool.read_bytes()).hexdigest()} for name in ("ffmpeg","ffprobe")}

    def tearDown(self):
        self.root.resolve(strict=True).relative_to(self.work.resolve(strict=True))
        self.temp.cleanup()

    def test_wave_wrapper_retains_every_block_and_declares_original_shape(self):
        samples=bytes(range(72))
        wrapped,frames=xbox_wave(samples,44100,2)
        self.assertEqual(frames,64)
        self.assertEqual(wrapped[-72:],samples)
        self.assertEqual(wrapped[:4],b"RIFF")
        self.assertEqual(struct.unpack_from("<I",wrapped,4)[0],len(wrapped)-8)
        self.assertEqual(struct.unpack_from("<HHI",wrapped,20),(0x69,2,44100))
        for data,rate,channels in ((b"",22050,1),(samples[:-1],44100,2),(samples,48000,2),(samples,22050,True)):
            with self.assertRaises(SourceError):xbox_wave(data,rate,channels)

    def test_original_pcm_bytes_are_unchanged_and_tool_pins_are_required(self):
        decoder=AudioDecoder(self.tools,work_root=self.root/"work")
        data=struct.pack("<4h",-32768,-1,0,32767)
        with self.assertRaises(SourceError):decoder.decode(data,format=0,rate=22050,channels=1)
        with decoder:
            result=decoder.decode(data,format=0,rate=22050,channels=1,expected_pcm_bytes=8)
            self.assertEqual(result["pcm_s16le"],data)
            self.assertEqual(result["frames"],4)
            self.assertFalse(result["target_ready"])
            self.assertFalse(decoder.verified_complete)
        self.assertTrue(decoder.verified_complete)
        self.tools['ffmpeg']['sha256']='0'*64
        with self.assertRaises(SourceError):
            with AudioDecoder(self.tools,work_root=self.root/"other"):pass

    def test_changed_tool_and_invalid_sizes_fail_without_qualified_batch(self):
        decoder=AudioDecoder(self.tools,work_root=self.root/"work")
        with self.assertRaises(SourceError):
            with decoder:
                self.tool.write_bytes(b"changed")
        self.assertFalse(decoder.verified_complete)
        self.tools={name:{"path":str(self.tool),"sha256":hashlib.sha256(self.tool.read_bytes()).hexdigest()} for name in ("ffmpeg","ffprobe")}
        with AudioDecoder(self.tools,work_root=self.root/"work2") as decoder:
            for args in ({"expected_pcm_bytes":4},{"channels":2},{"format":True},{"format":2},{"limits":DecodeLimits(pcm_bytes=1)}):
                options={"format":0,"rate":22050,"channels":1}|args
                with self.assertRaises(SourceError):decoder.decode(b"\0\0",**options)
            with self.assertRaises(Cancelled):decoder.decode(b"\0\0",format=0,rate=22050,channels=1,cancel=lambda:True)
            with self.assertRaises(SourceError):decoder.decode(b"OggS",format=3,rate=22050,channels=1)


if __name__=="__main__":unittest.main()

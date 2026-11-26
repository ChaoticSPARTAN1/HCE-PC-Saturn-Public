import hashlib
from pathlib import Path
import struct
import tempfile
import types
import unittest

from installer.cache_reader import CacheReader, Cancelled, ReadLimits, SourceError, Tag
from installer.pc_cache_reader import PcCacheReader
from installer.source_audio import AudioLimits, SoundResources, prepare_audio_pack, validate_chains
from installer.source_pack import encode_pack, inspect_pack


def audio_fixture(external=False):
    base = 0x90000000
    reader = object.__new__(PcCacheReader if external else CacheReader)
    reader.data = bytearray(8192)
    reader.regions = [(base, 2048, 2048)]
    reader.limits = ReadLimits()
    reader.sha256 = "0"*64
    reader.header = {"tag_offset": 2048, "tag_bytes": 2048, "name": "fixture", "version": 7 if external else 5}
    reader.tags = (Tag(0, 0x10000, int.from_bytes(b"snd!", "big"), (), "sound_fixture", base, 0),)
    struct.pack_into("<HH", reader.data, 2054, 0, 0)
    struct.pack_into("<iI", reader.data, 2200, 1, base+256)
    struct.pack_into("<H", reader.data, 2348, 1)
    struct.pack_into("<iI", reader.data, 2364, 1, base+512)
    struct.pack_into("<HH", reader.data, 2600, 1, 65535)
    struct.pack_into("<5I", reader.data, 2624, 36, int(external), 16 if external else 4096, 0, 0)
    reader.data[4096:4132] = bytes(range(36))

    def field(name, kind, size, target=None):
        return types.SimpleNamespace(name=name, type=kind, size=size,
                                     kind=kind if kind=="TagReflexive" else "prim", struct=target, raw={}, count=1)
    layout = {
        "Sound": (164, [(6,field("sample rate","uint16",2)), (108,field("channel count","uint16",2)),
                        (152,field("pitch ranges","TagReflexive",12,"SoundPitchRange"))]),
        "SoundPitchRange": (72, [(44,field("actual permutation count","uint16",2)),
                                (60,field("permutations","TagReflexive",12,"SoundPermutation"))]),
        "SoundPermutation": (124, [(40,field("format","uint16",2)), (42,field("next permutation index","Index",2)),
                                  (64,field("samples","TagDataOffset",20)), (84,field("mouth data","TagDataOffset",20)),
                                  (104,field("subtitle data","TagDataOffset",20))])}
    definitions = types.SimpleNamespace(size=lambda k:layout[k][0], fields=lambda k:layout[k][1],
                                        fourcc_struct=lambda _:"Sound", enums={}, bitfields={},
                                        reader_sha256="1"*64,source_manifest_sha256="2"*64)
    return reader, definitions


class SourceAudioTests(unittest.TestCase):
    def test_exact_payload_and_structure_retention_is_deterministic(self):
        reader, definitions = audio_fixture()
        pack = prepare_audio_pack(reader,definitions)
        self.assertEqual(pack.chunks[0][1], bytes(range(36)))
        self.assertEqual(pack.metadata["tags"][0]["data"]["raw"], reader.read(0x90000000,164).hex())
        result = encode_pack(pack,limit=1<<20)
        metadata = inspect_pack(result,limit=1<<20)
        self.assertFalse(metadata["target_ready"])
        self.assertFalse(metadata["runtime_ready"])
        self.assertEqual(metadata["counts"]["permutations"],1)
        self.assertEqual(result,encode_pack(prepare_audio_pack(reader,definitions),limit=1<<20))

    def test_continuation_graph_cycles_and_invalid_roots_fail(self):
        self.assertEqual(validate_chains([1,65535,65535],1)["actual_count"],1)
        for links,actual in (([0],1),([1,0],1),([4],1),([65535],2),([-1],1)):
            with self.assertRaises(SourceError): validate_chains(links,actual)

    def test_capacity_cancellation_and_descriptor_bounds_fail(self):
        for limits in (AudioLimits(payload_bytes=1),AudioLimits(metadata_bytes=1),AudioLimits(encoded_metadata_bytes=1)):
            reader, definitions = audio_fixture()
            with self.assertRaises(SourceError): prepare_audio_pack(reader,definitions,limits=limits)
        reader,definitions=audio_fixture()
        with self.assertRaises(Cancelled):prepare_audio_pack(reader,definitions,cancel=lambda:True)
        for offset,value in ((2602,0),(2628,2),(2632,2048),(2632,8190),(2054,3)):
            reader,definitions=audio_fixture()
            struct.pack_into("<H" if offset in (2602,2054) else "<I",reader.data,offset,value)
            with self.assertRaises(SourceError):prepare_audio_pack(reader,definitions)

    def test_external_samples_bind_name_extent_and_whole_input_hash(self):
        work=Path(__file__).resolve().parents[1]/".private/build"
        work.mkdir(parents=True,exist_ok=True)
        temporary=tempfile.TemporaryDirectory(prefix="sound-resource-",dir=work)
        try:
            root=Path(temporary.name).resolve(strict=True)
            root.relative_to(work.resolve(strict=True))
            path=root/"sounds.map"
            name=b"sound_fixture__0__0\0"
            raw=struct.pack("<4I",2,52,52+len(name),1)+bytes(range(36))+name+struct.pack("<3I",0,36,16)
            path.write_bytes(raw)
            resources=SoundResources(path,expected_sha256=hashlib.sha256(raw).hexdigest())
            reader,definitions=audio_fixture(True)
            pack=prepare_audio_pack(reader,definitions,resources=resources)
            self.assertEqual(pack.chunks[0][1],bytes(range(36)))
            self.assertEqual(pack.metadata["sound_resource_sha256"],resources.sha256)
            with self.assertRaises(SourceError):resources.sample("wrong",16,36)
            with self.assertRaises(SourceError):resources.sample("sound_fixture__0__0",17,36)
            with self.assertRaises(SourceError):SoundResources(path,expected_sha256="0"*64)
            path.write_bytes(raw[:-1])
            with self.assertRaises(SourceError):SoundResources(path)
        finally:
            Path(temporary.name).resolve(strict=True).relative_to(work.resolve(strict=True))
            temporary.cleanup()


if __name__ == "__main__": unittest.main()

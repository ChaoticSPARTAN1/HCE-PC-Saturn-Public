import hashlib
import struct
import unittest
import zlib

from installer.cache_reader import SourceError
from installer.multiplayer_audio import (
    DEATH_RESIDENT_SOURCES,
    MANDATORY_RESIDENT_COUNT,
    RESIDENT_CUES,
    STREAM_CUES,
    SECTOR,
    _resident_pack,
)
from installer.source_catalog import MAPS


class AnnouncerTests(unittest.TestCase):
    def test_stream_table_and_obsolete_calls(self):
        from pathlib import Path
        import os
        import shutil
        import subprocess
        import tempfile

        cc = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("No host C compiler available")
        root = Path(__file__).resolve().parents[1]
        source = (root / "target/saturn/match_voice_audio.c").read_text()
        header = (root / "target/saturn/match_voice_audio.h").read_text()
        self.assertIn(f"HC_MATCH_ANNOUNCER_COUNT = {len(STREAM_CUES)},", header)
        code = """
#include <assert.h>
#include "hc/match_voice.h"
enum { HC_MATCH_ANNOUNCER_QUEUE = 8 };
typedef struct {
    struct { uint8_t cue; } announcer[HC_MATCH_ANNOUNCER_COUNT];
    uint8_t stream_count, stream_active, stream_preempt, stream_priority, busy;
    uint8_t stream_queue[8], stream_queue_prio[8];
} HcSaturnMatchVoice;
"""
        code += source[source.index("static const uint8_t valid_stream_cues"):source.index("static HcSaturnMatchVoice *clock_owner")]
        code += source[source.index("static void enqueue_stream_cue("):source.index("void hc_saturn_match_voice_emit(")]
        code += "static const unsigned expected[] = {" + ",".join(map(str, STREAM_CUES)) + "};"
        code += """
int main(void) {
    for (unsigned i = 0; i < HC_MATCH_ANNOUNCER_COUNT; ++i)
        assert(expected[i] == valid_stream_cues[i]);
    HcSaturnMatchVoice a = {.announcer = {
        {HC_VOICE_HILL_CONTROLLED}, {HC_VOICE_HILL_CONTESTED},
        {HC_VOICE_BLUE_FLAG_TAKEN}, {HC_VOICE_RED_FLAG_RETURNED},
        {HC_VOICE_RED_FLAG_CAPTURED}, {HC_VOICE_GAME_OVER}
    }};
    enqueue_stream_cue(&a, 0, HC_VOICE_PRIO_AMBIENT);
    enqueue_stream_cue(&a, 1, HC_VOICE_PRIO_AMBIENT);
    assert(a.stream_count == 1 && a.stream_queue[0] == 1);
    enqueue_stream_cue(&a, 2, HC_VOICE_PRIO_OBJECTIVE);
    enqueue_stream_cue(&a, 3, HC_VOICE_PRIO_STATUS);
    assert(a.stream_count == 2 && a.stream_queue[0] == 3 && a.stream_queue[1] == 1);
    enqueue_stream_cue(&a, 4, HC_VOICE_PRIO_CRITICAL);
    enqueue_stream_cue(&a, 5, HC_VOICE_PRIO_CRITICAL);
    enqueue_stream_cue(&a, 2, HC_VOICE_PRIO_OBJECTIVE);
    assert(a.stream_count == 2 && a.stream_queue[0] == 4 && a.stream_queue[1] == 5);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            src, exe = Path(temp) / "queue.c", Path(temp) / "queue.exe"
            src.write_text(code, encoding="utf-8")
            subprocess.run([cc, "-std=c11", "-I", str(root / "include"),
                            f"-DHC_MATCH_ANNOUNCER_COUNT={len(STREAM_CUES)}",
                            str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


class ChargeLayoutTests(unittest.TestCase):
    def test_charge_precision_preserves_largest_fitting_layout(self):
        from pathlib import Path
        import os
        import shutil
        import subprocess
        import tempfile

        cc = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("No host C compiler available")
        source = (Path(__file__).resolve().parents[1]/"target/saturn/charge_audio.c").read_text()
        code = "#include <stdint.h>\n#include <assert.h>\n"
        code += source[source.index("static unsigned charge_precision("):source.index("static HcStatus upload_direct_clip(")]
        code += """
int main(void) {
    for (unsigned clips=1;clips<=4;++clips) {
        uint32_t wide[4]={0}, narrow[4]={0}, total=0;
        for (unsigned i=0;i<clips;++i) {
            wide[i] = 32u*(3u+8u*i);
            narrow[i] = (wide[i]/2u+31u)&~31u;
            total += wide[i];
        }
        for (unsigned limit=0;limit<=total+32;++limit) {
            unsigned mask=charge_precision(wide,narrow,limit);
            unsigned got=0;
            if (limit>=total) assert(mask==0);
            if (mask<16u) {
                for (unsigned j=0;j<clips;++j)
                    got += (mask&(1u<<j)) ? narrow[j] : wide[j];
                assert(got<=limit);
            }
            for (unsigned alt=0;alt<(1u<<clips);++alt) {
                unsigned bytes=total;
                for (unsigned j=0;j<clips;++j)
                    if (alt&(1u<<j)) bytes-=wide[j]-narrow[j];
                if (bytes<=limit) assert(mask<16u && bytes<=got);
            }
        }
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            source_file = Path(temp)/"layout.c"
            binary = Path(temp)/"layout.exe"
            source_file.write_text(code, encoding="utf-8")
            subprocess.run([cc,"-std=c11","-O2",str(source_file),"-o",str(binary)],check=True)
            subprocess.run([str(binary)],check=True)


def _synthetic_pack_inputs(omit=None):
    clips = {}
    chunks = {}

    def make_clip(tag, frames, channels=1, rate=22050):
        pcm = (tag.encode("ascii") * ((frames * channels * 2 // len(tag)) + 1))[: frames * channels * 2]
        key = hashlib.sha256(pcm).hexdigest()
        chunk = f"pcm/{key}.pcm"
        chunks[chunk] = pcm
        clips[key] = {
            "frames": frames,
            "channels": channels,
            "sample_rate_hz": rate,
            "pcm_sha256": key,
            "chunk": chunk,
        }
        return key

    slayer_key = make_clip("SLAY", 21952, channels=2)
    countdown_key = make_clip("CNTD", 1920, channels=1)
    respawn_key = make_clip("RESP", 5120, channels=1)
    death_frames = {
        ("quiet", 0): 8192,
        ("quiet", 1): 9920,
        ("quiet", 2): 9088,
        ("violent", 8): 12288,
        ("violent", 6): 14272,
    }
    death_keys = {k: make_clip(f"D{k[0][0]}{k[1]}", f, channels=1) for k, f in death_frames.items()}

    maps = []
    for map_name, edition in MAPS:
        announcer = [{"datum": 0x1000 + i} for i in range(44)]
        quiet_datum = 0x2000
        violent_datum = 0x2001
        refs = [
            {"datum": announcer[21]["datum"], "pitch_range": 0, "permutation": 0,
             "actual_count": 1, "next_index": 65535, "decoded": slayer_key},
            {"datum": announcer[29]["datum"], "pitch_range": 0, "permutation": 0,
             "actual_count": 1, "next_index": 65535, "decoded": countdown_key},
            {"datum": announcer[31]["datum"], "pitch_range": 0, "permutation": 0,
             "actual_count": 1, "next_index": 65535, "decoded": respawn_key},
        ]
        for (kind, perm), key in death_keys.items():
            if omit == (kind, perm):
                continue
            datum = quiet_datum if kind == "quiet" else violent_datum
            refs.append({
                "datum": datum, "pitch_range": 0, "permutation": perm,
                "actual_count": 1, "next_index": 65535, "decoded": key,
            })
        maps.append({
            "map": map_name,
            "edition": edition,
            "bindings": {
                "announcer": announcer,
                "deaths": [{"sounds": {"quiet": {"datum": quiet_datum}, "violent": {"datum": violent_datum}}}],
            },
            "references": refs,
        })
    return maps, clips, chunks


class MultiplayerAudioTests(unittest.TestCase):
    def test_resident_pack_layout_fits_single_sector_with_five_death_variants(self):
        self.assertEqual(len(RESIDENT_CUES), 8)
        self.assertEqual(MANDATORY_RESIDENT_COUNT, 4)
        self.assertEqual(len(DEATH_RESIDENT_SOURCES), 5)
        self.assertEqual(len(set(DEATH_RESIDENT_SOURCES)), 5)

        maps, clips, chunks = _synthetic_pack_inputs()
        blob, evidence = _resident_pack(maps, clips, chunks)

        magic, version, map_count, row_count = struct.unpack(">4sIII", blob[:16])
        self.assertEqual((magic, version, map_count, row_count), (b"HCV1", 1, len(MAPS), 8))
        header_bytes = 16 + map_count * row_count * 12
        self.assertEqual(header_bytes, 1840)
        self.assertLessEqual(header_bytes, SECTOR)
        self.assertEqual(len(evidence), len(MAPS))

        first_map = evidence[0]
        death_cues = first_map["cues"][3:]
        self.assertEqual(len(death_cues), 5)
        self.assertEqual(len({c["decoded"] for c in death_cues}), 5)

        # Verify every row CRC and sector alignment inside the packed HCV1 payload.
        for row_idx in range(row_count):
            offset, length, crc = struct.unpack(">III", blob[16 + row_idx * 12 : 28 + row_idx * 12])
            self.assertEqual(offset % SECTOR, 0)
            self.assertGreaterEqual(offset, SECTOR)
            self.assertEqual(zlib.crc32(blob[offset : offset + length]), crc)

        # Verify packed streamed voice SCSP footprint (countdown + respawn + 5 half-rate deaths <= 68,608 B).
        countdown_respawn_bytes = 3840 + 10240
        deaths_half_bytes = sum((((c["frames"] + 1) // 2) * 2 + 31) & ~31 for c in death_cues)
        self.assertEqual(countdown_respawn_bytes + deaths_half_bytes, 67840)
        self.assertLessEqual(countdown_respawn_bytes + deaths_half_bytes, 0x78000 - 0x67400)

    def test_missing_death_variant_fails_closed(self):
        maps, clips, chunks = _synthetic_pack_inputs(omit=("violent", 8))
        with self.assertRaises(SourceError) as ctx:
            _resident_pack(maps, clips, chunks)
        self.assertEqual(ctx.exception.code, "MISSING_SOURCE")


if __name__ == "__main__":
    unittest.main()

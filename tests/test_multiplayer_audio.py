import hashlib
import struct
import unittest
import zlib

from installer.cache_reader import SourceError
from installer.multiplayer_audio import (
    DEATH_RESIDENT_SOURCES,
    MANDATORY_RESIDENT_COUNT,
    RESIDENT_CUES,
    SECTOR,
    _resident_pack,
)
from installer.source_catalog import MAPS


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

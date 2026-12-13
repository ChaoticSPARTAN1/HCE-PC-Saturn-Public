import json
import struct
import unittest
from types import SimpleNamespace

from installer.cache_reader import SourceError
from installer.gameplay_effects import _Effects, _overheat_clock_header, _verify_weapon_imports
from installer.gameplay_plasma_vent import _xbox_tint
from installer.weapon_impact_runtime import _flame_routes


class WeaponEffectsTests(unittest.TestCase):
    def test_flame_contact_import_timing_and_surface_filter(self):
        field = lambda offset, count: (offset, SimpleNamespace(size=4, count=count))
        layout = {
            "Particle": {"sprite size": field(0, 1), "fade end size": field(4, 1),
                         "fade start size": field(8, 1), "fade out time": field(12, 1)},
            "EffectParticle": {"count": (40, SimpleNamespace(size=2, count=2)),
                               "radius": field(0, 2), "tint lower bound": field(8, 4),
                               "tint upper bound": field(24, 4)},
        }
        particle = {
            "blend": 3, "animation_rate": [15, 15], "lifespan": [1, 1],
            "secondary_bitmap": None, "sequences": ["fire"], "bitmap_datum": 1,
            "raw": struct.pack("<4f", .01, 4, 5, 1).hex(),
            "emitter": {"raw": struct.pack("<10f2h", .125, .25, 1, .5, .25, 0, 1, .5, .25, 0, 2, 3).hex()},
        }
        frames = [{"rect": [0, 0, 8, 6], "uv": [0, 0, 1, 1], "registration": [.5, .5],
                   "chunk": str(i)} for i in range(9)]
        origin = {
            "weapons": [{"weapon": 9, "triggers": [{"impacts": [
                {"material": i, "effects": {"default effect": key}}
                for i, key in enumerate(("char", "steam", None, "char"))]}]}],
            "surface_effects": {
                "char": {"source": {"path": r"weapons\flamethrower\effects\flame char"},
                         "events": [{"particles": [particle]}]},
                "steam": {"source": {"path": "other"}},
            },
            "sequences": {"fire": {"tag": r"effects\particles\flash\bitmaps\burning flame",
                                   "datum": 1, "frames": frames}},
        }
        page = {"map": "test", "edition": "pc", "source_sha256": "bound", "chunk": "page"}
        importer = {"imported_weapons": [{"weapon": 9, "map": "test", "source_sha256": "bound"}]}
        programs, sprites, routes = [], [], {}

        def read(name):
            if name == "page":
                return json.dumps(origin).encode()
            return bytes([100+int(name)*2, 100, 100, 255])*48

        def cook():
            _flame_routes(importer, [page], read, layout, programs, sprites, routes)

        cook()
        cook()
        self.assertEqual(routes, {(9, 0): 1, (9, 3): 1})
        self.assertEqual(programs, [(tuple(i % 9 for i in range(15)), (8192, 16384))])
        self.assertEqual(len(sprites), 9)
        self.assertEqual(sprites[0].rgba[:4], bytes([100, 50, 0, 255]))
        particle["animation_rate"] = [30, 30]
        with self.assertRaises(SourceError):
            cook()
        particle["animation_rate"] = [15, 15]
        page["source_sha256"] = "stale"
        with self.assertRaises(SourceError):
            cook()

    def test_xbox_vent_tint_combiner_endpoints_and_mixture(self):
        self.assertEqual(_xbox_tint(.5, 0), .0625)
        self.assertEqual(_xbox_tint(.5, 1), .5)
        self.assertEqual(_xbox_tint(.5, .25), .171875)
        self.assertEqual(_xbox_tint(0, .25), 0)
        self.assertEqual(_xbox_tint(1, .25), 1)

    def test_surface_particle_retains_unresolved_source_indices(self):
        cook = _Effects(None, None, None, None, None, None)
        cook._tag = lambda ref, group: SimpleNamespace(address=0)
        cook._bitmap = lambda address, kind, field: SimpleNamespace(address=0)
        cook._rows = lambda *args, **kwargs: [(0, "BitmapSequence")]
        cook._raw = lambda *args: "source"
        cook._sequence = lambda bitmap, index: f"sequence-{index}"
        fields = {"first sequence index": 3, "initial sequence count": 1,
                  "looping sequence count": 0, "final sequence count": 0}
        cook._value = lambda address, kind, name, fmt: fields[name]
        emitter = {"particle": {"datum": 1}}
        row = cook._particle(emitter, retain_unresolved=True)
        self.assertEqual(row["unresolved_sequence_indices"], [3])
        self.assertEqual(row["sequences"], [])
        self.assertEqual(row["available_sequences"], ["sequence-0"])

    def test_fractional_sprite_preserves_atlas_and_uv(self):
        pixels = bytes(range(32))
        stored = []

        def store_frame(data):
            stored.append(data)
            return "frame"

        cook = _Effects(None, None, None, None, store_frame, None)
        cook._image = lambda tag, index: SimpleNamespace(width=4, height=2, rgba=pixels)
        uv = (0.125, 0, 0.75, 1)
        registration = (0.375, 0.5)
        frame = cook._frame(None, 0, uv, registration)
        self.assertEqual(frame["rect"], [0, 0, 4, 2])
        self.assertEqual(frame["uv"], uv)
        self.assertEqual(frame["registration"], registration)
        self.assertEqual(stored, [pixels])

    def test_zero_contrail_sequence_count_selects_first_sequence(self):
        cook = _Effects(None, None, None, None, None, None)
        cook._tag = lambda ref, group: SimpleNamespace(address=0)
        values = {"first sequence index": 2, "sequence count": 0}
        cook._value = lambda address, kind, field, fmt: values.get(field, 0)
        cook._rows = lambda *args, **kwargs: []
        cook._bitmap_state = lambda address, kind, bitmap_field, sequences: {"sequences": list(sequences)}
        self.assertEqual(cook.contrail({"class": "cont"})["sequences"], [2])
        values["sequence count"] = 3
        self.assertEqual(cook.contrail({"class": "cont"})["sequences"], [2, 3, 4])

    def test_overheat_clock_preserves_half_tick_period_and_import(self):
        event = {"duration bounds": (.05, .05), "delay bounds": (0, 0), "skip fraction": 0, "emitters": []}
        program = {"loop_start": 0, "loop_stop": 0, "events": [event]}
        pages = [
            {"map": "timberland", "weapons": [{"weapon": 9, "overheated": "vent"}], "imported_weapons": [],
             "surface_effects": {"vent": {"overheat_playback": program}}},
            {"map": "beavercreek", "weapons": [], "imported_weapons": [{"weapon": 9, "map": "timberland"}],
             "surface_effects": {}},
        ]
        self.assertEqual(_overheat_clock_header(pages).count(b"{[9] = 3}"), 2)
        event["duration bounds"] = (.05, .055)
        with self.assertRaises(SourceError):
            _overheat_clock_header(pages)

    def test_import_requires_matching_weapon_and_cache_hash(self):
        target = {"map": "dangercanyon", "source_sha256": "original",
                  "weapons": [{"weapon": 8}], "imported_weapons": []}
        imported = {"weapon": 8, "map": "dangercanyon", "source_sha256": "original"}
        origin = {"map": "beavercreek", "source_sha256": "other",
                  "weapons": [], "imported_weapons": [imported]}
        _verify_weapon_imports([origin, target])
        imported["source_sha256"] = "stale"
        with self.assertRaises(SourceError):
            _verify_weapon_imports([origin, target])


if __name__ == "__main__":
    unittest.main()

import unittest
from types import SimpleNamespace

from installer.cache_reader import SourceError
from installer.gameplay_effects import _Effects, _overheat_clock_header, _verify_weapon_imports
from installer.gameplay_plasma_vent import _xbox_tint


class WeaponEffectsTests(unittest.TestCase):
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

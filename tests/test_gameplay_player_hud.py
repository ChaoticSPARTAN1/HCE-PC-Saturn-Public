"""Check source waypoint sharing and viewport limits without retail assets."""

from types import SimpleNamespace
import unittest
from unittest.mock import patch

from PIL import Image

from installer import gameplay_player_hud as hud
from installer.cache_reader import SourceError


class WaypointTests(unittest.TestCase):
    def setUp(self):
        self.definitions = {}
        for (blue, red), sequence in zip(hud.WAYPOINTS, (1, 2, 4, 5)):
            for name, color in ((blue, 1), (red, 2)):
                self.definitions[name] = {
                    "name": name.encode("ascii") + b"\x00padding",
                    "color": color, "opacity": 0.5, "flags": 0,
                    "on screen sequence index": sequence,
                    "off screen sequence index": 0, "occluded sequence index": 6,
                }
        self.source = SimpleNamespace(
            dependency=lambda *args: object(),
            rows=lambda *args: [(key, "arrow") for key in self.definitions],
            value=lambda at, kind, field, fmt: self.definitions[at][field],
        )

    def cook(self, split=False, size=32):
        def image(source, tag, sequence):
            return Image.new("RGBA", (size, size)), {"sequence": sequence}

        with patch.object(hud, "_image", side_effect=image):
            return list(hud._waypoints(self.source, SimpleNamespace(address=0, name="hud"), split, 0.5))

    def test_six_slots_preserve_both_tints_and_states(self):
        for split, side in ((False, 16), (True, 8)):
            rows = self.cook(split)
            self.assertEqual([row[-1]["source"]["sequence"] for row in rows], [1, 2, 4, 5, 0, 6])
            for row in rows:
                self.assertEqual(row[3:5], (side, side))
                self.assertEqual(row[5][:2], (0x80000001, 0x80000002))
                self.assertEqual(len(row[6]), side * side * 2)

    def test_missing_ball_source_is_rejected(self):
        del self.definitions["ball_blue"]
        with self.assertRaises(SourceError):
            self.cook()

    def test_unshared_offscreen_state_is_rejected(self):
        for name in ("crown_blue", "crown_red"):
            self.definitions[name]["off screen sequence index"] = 9
        with self.assertRaises(SourceError):
            self.cook()

    def test_mismatched_red_mask_is_rejected(self):
        self.definitions["flag_red"]["on screen sequence index"] = 9
        with self.assertRaises(SourceError):
            self.cook()

    def test_oversize_waypoint_is_rejected(self):
        with self.assertRaises(SourceError):
            self.cook(size=36)


if __name__ == "__main__":
    unittest.main()

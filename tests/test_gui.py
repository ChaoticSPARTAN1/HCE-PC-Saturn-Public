"""Unit tests for installer GUI branding, setup fields, and build progress handling."""

import hashlib
import json
from pathlib import Path
import queue
import tempfile
import threading
import unittest
from unittest.mock import Mock, patch

from installer.dependencies import SETUP_PATHS
from installer.gui import BUILD_STAGE_DETAILS, SETUP_FIELDS, STAGE_MESSAGES, InstallerWindow
from installer.space_theme import INSTALLER_NAME

ROOT = Path(__file__).resolve().parents[1]


class _Var:
    def __init__(self, value=""):
        self.value = value

    def get(self):
        return self.value

    def set(self, value):
        self.value = value


class InstallerGuiTests(unittest.TestCase):
    def _headless_window(self):
        window = object.__new__(InstallerWindow)
        window.project_root = ROOT
        window.events = queue.Queue(maxsize=64)
        window.cancel_requested = threading.Event()
        window.worker = None
        window.closing = False
        window.result = None
        window.checked_selection = None
        window.prepared = None
        window.operation = "build"
        window.message = _Var()
        window.detail = _Var()
        window.progress = {"maximum": 1, "value": 0}
        window.after = lambda *args, **kwargs: None
        window.finish = lambda: None
        return window

    def test_strict_installer_branding_and_setup_fields(self):
        self.assertEqual(INSTALLER_NAME, "HCE+PC-Saturn")
        for rel in ("installer/gui.py", "installer/space_theme.py"):
            text = (ROOT / rel).read_text(encoding="utf-8").lower()
            self.assertNotIn("halo", text, f"Unexpected franchise branding in {rel}")
        field_keys = [key for key, _, _ in SETUP_FIELDS]
        for key in SETUP_PATHS:
            self.assertIn(key, field_keys)
        self.assertIn("blender", field_keys)
        self.assertNotIn("blender", SETUP_PATHS)
        for stage in ("build-verify", "build-vehicles", "build-effects", "build-compile", "build-package"):
            self.assertIn(stage, STAGE_MESSAGES)
            self.assertIn(stage, BUILD_STAGE_DETAILS)

    def test_build_worker_uses_auto_enabled_defaults_and_reports_progress(self):
        window = self._headless_window()
        captured = {}

        def fake_build(**kwargs):
            captured.update(kwargs)
            kwargs["progress"]({"stage": "build-compile", "build_done": 3, "build_total": 5})
            return {
                "output": ROOT / ".private/installer/discs/test",
                "map_count": 19,
                "manifest": {"files": []},
                "features": {
                    "relief": True,
                    "plasma": True,
                    "weapon_effects": True,
                    "impact_effects": True,
                    "vehicles": True,
                    "vehicle_drive": True,
                },
            }

        with patch("installer.build_disc.build_combined_playtest", side_effect=fake_build):
            window.build_worker(ROOT / ".private/installer/game-builds/test", "a" * 64)

        self.assertNotIn("plasma_enabled", captured)
        self.assertNotIn("vehicle_preview", captured)
        self.assertNotIn("vehicle_drive", captured)
        self.assertTrue(callable(captured["progress"]))

        window.drain()
        self.assertEqual(window.progress["maximum"], 5)
        self.assertEqual(window.progress["value"], 5)
        self.assertIn("19 maps", window.message.get())
        self.assertIn("experimental lighting", window.detail.get())
        self.assertIn("plasma weapons", window.detail.get())
        self.assertIn("drivable vehicles", window.detail.get())

    def test_lighting_selection_and_prepared_receipt(self):
        work = ROOT / ".private/build"
        work.mkdir(parents=True, exist_ok=True)
        for relief, saved_relief, altered in (
            (True, True, False), (False, False, False),
            (True, False, False), (False, True, False), (True, True, True),
        ):
            with self.subTest(relief=relief, saved=saved_relief, altered=altered), tempfile.TemporaryDirectory(dir=work) as tmp:
                window = self._headless_window()
                window.project_root = Path(tmp)
                window.build_button = Mock()
                catalogue = {"extraction_manifest_sha256": "b" * 64, "sources": [
                    {"key": "xbox:beavercreek", "path": str(Path(tmp) / "beavercreek.map")}]}
                reports = {"relief/MANIFEST.json": "c" * 64} if saved_relief else {}
                result = {"map_count": 19, "ladder_map_count": 12, "reports": reports}
                data = json.dumps({**result, "map_count": 1} if altered else result).encode()

                def prepare(**kwargs):
                    output = kwargs["output"]
                    output.mkdir(parents=True)
                    (output / "GAME_DATA.json").write_bytes(data)
                    return result

                with (patch("installer.gui.world_dependencies", return_value={}),
                      patch("installer.gui.decoder_tools", return_value={}),
                      patch("installer.game_data.prepare_game_data", side_effect=prepare) as cook):
                    window.convert_worker(catalogue, "backup.iso", relief)
                self.assertIs(cook.call_args.kwargs["relief"], relief)
                self.assertEqual(cook.call_args.kwargs["extraction_manifest"], Path(tmp) / "EXTRACTION.json")
                window.drain()
                if relief != saved_relief or altered:
                    self.assertIsNone(window.prepared)
                    self.assertIn("INTEGRITY", window.message.get())
                    continue
                self.assertEqual(window.prepared, (cook.call_args.kwargs["output"], hashlib.sha256(data).hexdigest()))
                self.assertIn("experimental lighting" if relief else "standard lighting", window.message.get())
                window.relief_changed()
                self.assertIsNone(window.prepared)
                window.build_button.configure.assert_called_once_with(state="disabled")

    def test_drain_updates_build_stage_progress_and_cancellation(self):
        window = self._headless_window()
        window.events.put(("progress", {"stage": "build-vehicles", "build_done": 1, "build_total": 5}))
        window.drain()
        self.assertEqual(window.message.get(), STAGE_MESSAGES["build-vehicles"])
        self.assertEqual(window.detail.get(), BUILD_STAGE_DETAILS["build-vehicles"])
        self.assertEqual(window.progress["value"], 1)
        self.assertEqual(window.progress["maximum"], 5)

        window.events.put(("cancelled", None))
        window.drain()
        self.assertEqual(window.message.get(), "Build cancelled.")


if __name__ == "__main__":
    unittest.main()

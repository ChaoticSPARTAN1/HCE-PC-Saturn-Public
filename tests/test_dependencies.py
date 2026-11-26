"""Unit tests for dependency verification and optional Blender auto-detection."""

import json
import os
from pathlib import Path
import stat
import tempfile
import unittest
from unittest.mock import patch

from installer.cache_reader import SourceError
from installer.dependencies import (
    SETUP_PATHS,
    _verify_blender,
    blender_executable,
    find_blender,
    save_dependencies,
    world_dependencies,
)


def _make_executable(path):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"MZ" if os.name == "nt" else b"#!/bin/sh\n")
    if os.name != "nt":
        path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


class DependencyTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="hce-saturn-deps-")
        self.root = Path(self.temporary.name)

    def tearDown(self):
        self.temporary.cleanup()

    def _base_selection(self):
        defs = self.root / "defs"
        defs.mkdir()
        manifest = self.root / "layout.json"
        manifest.write_text("{}", encoding="utf-8")
        palette = self.root / "palette"
        palette.write_bytes(b"\x00" * 1024)
        decoder = self.root / "decoder.json"
        decoder.write_text("{}", encoding="utf-8")
        toolchain = self.root / "toolchain"
        toolchain.mkdir()
        return {
            "definitions_root": str(defs),
            "layout_manifest": str(manifest),
            "palette": str(palette),
            "decoder_receipt": str(decoder),
            "saturn_toolchain": str(toolchain),
            "layout_reader": "",
            "blender": "",
        }

    def test_find_blender_prefers_path_executable(self):
        exe_name = "blender.exe" if os.name == "nt" else "blender"
        on_path = _make_executable(self.root / "bin" / exe_name)
        pf_root = self.root / "ProgramFiles"
        _make_executable(pf_root / "Blender Foundation" / "Blender 4.2" / "blender.exe")
        with (
            patch("installer.dependencies.shutil.which", return_value=str(on_path)),
            patch.dict(os.environ, {"ProgramFiles": str(pf_root), "ProgramW6432": ""}, clear=False),
        ):
            self.assertEqual(find_blender(), str(on_path))

    def test_find_blender_picks_highest_program_files_version(self):
        pf_root = self.root / "ProgramFiles"
        _make_executable(pf_root / "Blender Foundation" / "Blender 3.6" / "blender.exe")
        _make_executable(pf_root / "Blender Foundation" / "Blender 4.2" / "blender.exe")
        newest = _make_executable(pf_root / "Blender Foundation" / "Blender 4.10" / "blender.exe")
        with (
            patch("installer.dependencies.shutil.which", return_value=None),
            patch.dict(os.environ, {"ProgramFiles": str(pf_root), "ProgramW6432": ""}, clear=False),
        ):
            self.assertEqual(find_blender(), str(newest))

    def test_find_blender_returns_none_when_absent_or_invalid(self):
        pf_root = self.root / "EmptyProgramFiles"
        pf_root.mkdir()
        not_exec = self.root / "notes.txt"
        not_exec.write_text("not blender", encoding="utf-8")
        with (
            patch("installer.dependencies.shutil.which", return_value=str(not_exec)),
            patch.dict(os.environ, {"ProgramFiles": str(pf_root), "ProgramW6432": ""}, clear=False),
        ):
            self.assertIsNone(find_blender())

    def test_verify_blender_rejects_missing_directory_and_non_executable(self):
        with self.assertRaises(SourceError) as missing:
            _verify_blender(self.root / "missing" / "blender.exe")
        self.assertEqual(missing.exception.code, "MISSING_DEPENDENCY")

        folder = self.root / "blender_dir"
        folder.mkdir()
        with self.assertRaises(SourceError) as is_dir:
            _verify_blender(folder)
        self.assertEqual(is_dir.exception.code, "MISSING_DEPENDENCY")

        plain = self.root / "README.txt"
        plain.write_text("plain text", encoding="utf-8")
        with self.assertRaises(SourceError) as bad_ext:
            _verify_blender(plain)
        self.assertEqual(bad_ext.exception.code, "MISSING_DEPENDENCY")

        with patch("installer.dependencies.checked_path", side_effect=SourceError("UNSAFE_PATH", "reparse")):
            with self.assertRaises(SourceError) as unsafe:
                _verify_blender(self.root / "link.exe")
            self.assertEqual(unsafe.exception.code, "UNSAFE_PATH")

    def test_world_dependencies_defaults_blender_and_rejects_bad_type(self):
        cfg_path = self.root / ".private/installer/dependencies.json"
        cfg_path.parent.mkdir(parents=True)
        payload = {
            "schema": 1,
            "definitions_root": "defs",
            "layout_manifest": "layout.json",
            "palette": "palette",
        }
        cfg_path.write_text(json.dumps(payload), encoding="utf-8")
        loaded = world_dependencies(self.root)
        self.assertIsNone(loaded["blender"])

        payload["blender"] = 12345
        cfg_path.write_text(json.dumps(payload), encoding="utf-8")
        with self.assertRaises(SourceError) as bad:
            world_dependencies(self.root)
        self.assertEqual(bad.exception.code, "INTEGRITY")

    def test_save_dependencies_allows_optional_blender_and_validates_when_supplied(self):
        self.assertNotIn("blender", SETUP_PATHS)
        selection = self._base_selection()

        class DummyDecoder:
            def __init__(self, *args, **kwargs):
                pass

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

        with (
            patch("installer.source_world.load_layouts"),
            patch("installer.source_bitmaps.load_palette"),
            patch("installer.audio_decode.AudioDecoder", DummyDecoder),
            patch("installer.dependencies._verify_saturn_toolchain"),
        ):
            save_dependencies(self.root, selection)
            saved = json.loads((self.root / ".private/installer/dependencies.json").read_text(encoding="utf-8"))
            self.assertIsNone(saved["blender"])

            exe_name = "blender.exe" if os.name == "nt" else "blender"
            valid_blender = _make_executable(self.root / "tools" / exe_name)
            selection["blender"] = str(valid_blender)
            save_dependencies(self.root, selection)
            saved = json.loads((self.root / ".private/installer/dependencies.json").read_text(encoding="utf-8"))
            self.assertEqual(saved["blender"], str(valid_blender))

            selection["blender"] = str(self.root / "does-not-exist.exe")
            with self.assertRaises(SourceError) as err:
                save_dependencies(self.root, selection)
            self.assertEqual(err.exception.code, "MISSING_DEPENDENCY")
            # Previous valid saved config remains untouched on validation failure.
            saved_after = json.loads((self.root / ".private/installer/dependencies.json").read_text(encoding="utf-8"))
            self.assertEqual(saved_after["blender"], str(valid_blender))

    def test_blender_executable_resolves_configured_or_detected_or_fails_closed(self):
        exe_name = "blender.exe" if os.name == "nt" else "blender"
        detected = _make_executable(self.root / "detected" / exe_name)
        with patch("installer.dependencies.find_blender", return_value=str(detected)):
            self.assertEqual(blender_executable(self.root), detected)

        cfg_path = self.root / ".private/installer/dependencies.json"
        cfg_path.parent.mkdir(parents=True)
        configured = _make_executable(self.root / "configured" / exe_name)
        cfg = {
            "schema": 1,
            "definitions_root": "defs",
            "layout_manifest": "layout.json",
            "palette": "palette",
            "blender": str(configured),
        }
        cfg_path.write_text(json.dumps(cfg), encoding="utf-8")
        with patch("installer.dependencies.find_blender", return_value=str(detected)):
            self.assertEqual(blender_executable(self.root), configured)

        configured.unlink()
        with self.assertRaises(SourceError) as missing:
            blender_executable(self.root)
        self.assertEqual(missing.exception.code, "MISSING_DEPENDENCY")


if __name__ == "__main__":
    unittest.main()

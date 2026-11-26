"""Unit tests for build-time Saturn 3D renderer stability patches."""

from pathlib import Path
import tempfile
import unittest

from installer.saturn_winding import winding_fix

ROOT = Path(__file__).resolve().parents[1]
ENGINE_3D = ROOT / ".private/deps/joengine/jo_engine/3d.c"


class SaturnWindingPatchTests(unittest.TestCase):
    def setUp(self):
        self.work = ROOT / ".private/build"
        self.work.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="saturn-winding-test-", dir=self.work)
        self.base = Path(self.temporary.name)

    def tearDown(self):
        self.temporary.cleanup()

    @unittest.skipUnless(ENGINE_3D.is_file(), "Pinned engine source not present")
    def test_patches_pinned_renderer_cleanly(self):
        out = self.base / "jo_3d_patched.c"
        result = winding_fix(ENGINE_3D, out)
        self.assertEqual(result, out)
        patched = out.read_bytes()

        # Verify all expected fixes are present and old hazards are gone.
        self.assertIn(b"if (tri > 0 || cross > tri)", patched)
        self.assertNotIn(b"if (tri >= 0 || cross >= tri)", patched)
        self.assertIn(b"__jo_3d_guard_band = 192;", patched)
        self.assertNotIn(b"__jo_3d_guard_band = JO_3D_DEFAULT_GUARD_BAND;", patched)
        self.assertIn(b"long long den64 = da64 - (long long)db;", patched)
        self.assertIn(b"if (codes & (JO_3D_CODE_NEAR | JO_3D_CODE_VIEW))", patched)
        self.assertIn(b"if (out[i].x < -1020) out[i].x = -1020;", patched)
        self.assertIn(b"JO_3D_CODE_NEAR | JO_3D_CODE_VIEW | JO_3D_CODE_GUARD", patched)
        self.assertIn(b"else if (a->sort & JO_3D_USE_TEXTURE)", patched)

        # Applying twice must fail closed (exact match verification).
        with self.assertRaises(ValueError):
            winding_fix(out, self.base / "jo_3d_double.c")

    @unittest.skipUnless(ENGINE_3D.is_file(), "Pinned engine source not present")
    def test_patches_lf_and_crlf_equivalently(self):
        raw = ENGINE_3D.read_bytes()
        lf_src = self.base / "3d_lf.c"
        crlf_src = self.base / "3d_crlf.c"
        lf_src.write_bytes(raw.replace(b"\r\n", b"\n"))
        crlf_src.write_bytes(raw.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))

        lf_out = winding_fix(lf_src, self.base / "out_lf.c")
        crlf_out = winding_fix(crlf_src, self.base / "out_crlf.c")
        self.assertEqual(lf_out.read_bytes(), crlf_out.read_bytes().replace(b"\r\n", b"\n"))


if __name__ == "__main__":
    unittest.main()

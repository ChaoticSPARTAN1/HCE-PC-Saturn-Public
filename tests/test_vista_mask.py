"""Regression checks for alpha-tested PC Timberland BSP patches."""
from types import SimpleNamespace
import struct
import unittest

from installer.cache_reader import Budget, SourceError
from installer.source_surface_cache import decode_clut4, encode_clut4
from installer.vista_mask import _SHADERS, apply_vista_mask


class VistaMaskTests(unittest.TestCase):
    def setUp(self):
        fields = {"shader environment flags": 0, "shader environment type": 2,
                  "bump map scale xy": 4, "base map": 12, "bump map": 28}
        self.defs = SimpleNamespace(fields=lambda name: [(v, SimpleNamespace(name=k)) for k, v in fields.items()])
        tags = {}
        self.memory = bytearray()
        self.reader = SimpleNamespace(tag=tags.get, read=lambda pos, n: self.memory[pos:pos + n])
        self.planes = {}
        materials = []
        for i, (name, bitmap) in enumerate(_SHADERS.items()):
            tags[i] = SimpleNamespace(name=name, group_name="senv", address=len(self.memory), datum=i)
            tags[i + 2] = SimpleNamespace(name=bitmap, group_name="bitm")
            tags[i + 4] = SimpleNamespace(name=bitmap + "_bump", group_name="bitm")
            self.memory.extend(struct.pack("<HH2f12xI12xI", 1, 0, 1, 1, i + 2, i + 4))
            self.planes[i + 2, 0] = (512, 256, memoryview(bytes([255]) * (512 * 256 * 4)))
            # Test both sides of the binary coverage threshold in the quad's U direction.
            row = b"".join(bytes([0, 0, 0, alpha]) * 128 for alpha in (0, 127, 128, 255))
            self.planes[i + 4, 0] = (512, 256, memoryview(row * 256))
            materials.append(dict(shader_datum=i, first_surface=i, surface_count=1,
                                  vertices=[dict(uv=p) for p in ((0, 0), (1, 0), (1, 1), (0, 1))]))
        self.world = dict(bsps=[dict(materials=materials)])
        self.plans = [SimpleNamespace(by_surface={0: SimpleNamespace(vertices=(0, 1, 2, 3)),
                                                  1: SimpleNamespace(vertices=(0, 1, 2))})]
        self.refs = [0, 1]
        self.patch = encode_clut4([0x8001, 0x8002, 0, 0x8004] * 32, width=16, height=8)[0]
        self.patches = [self.patch, self.patch]

    def cook(self, name="timberland"):
        return apply_vista_mask(name, self.reader, self.defs, self.world, self.planes, self.plans,
                                [0, 2], self.refs, self.patches, Budget(10, None, None))

    def test_coverage_and_reserved_indices_survive_reapplication(self):
        stats, masks = self.cook()
        self.assertEqual(masks["0"], "00ff" * 8)
        self.assertNotEqual(masks["1"], masks["0"])
        self.assertEqual(stats["vista_patches"], 2)
        self.assertEqual(self.patches[0][:32], self.patch[:32])
        original = decode_clut4(self.patch, width=16, height=8)
        for i, patch in enumerate(self.patches):
            mask = int(masks[str(i)], 16)
            expected = tuple(c if mask & (1 << (127 - j)) else 0 for j, c in enumerate(original))
            self.assertEqual(decode_clut4(patch, width=16, height=8), expected)
        result = self.patches.copy()
        self.assertEqual(self.cook(), (stats, masks))
        self.assertEqual(self.patches, result)

    def test_missing_alpha_plane_fails_closed(self):
        del self.planes[5, 0]
        with self.assertRaises(SourceError):
            self.cook()
        self.assertEqual(self.patches, [self.patch] * 2)

    def test_specular_mask_is_not_a_cutout(self):
        self.memory[0] = 3
        with self.assertRaises(SourceError):
            self.cook()

    def test_conflicting_aliases_fail_before_mutation(self):
        self.refs = [0, 0]
        with self.assertRaises(SourceError):
            self.cook()
        self.assertEqual(self.patches, [self.patch] * 2)

    def test_unrelated_shared_patch_rejected(self):
        self.refs.append(1)
        with self.assertRaises(SourceError):
            self.cook()

    def test_other_maps_unchanged(self):
        self.assertEqual(self.cook("bloodgulch"), ({}, {}))
        self.assertEqual(self.patches, [self.patch] * 2)

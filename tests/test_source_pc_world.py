import struct
import types
import unittest

from installer.cache_reader import Cancelled, SourceError
from installer.pc_cache_reader import PcCacheReader
from installer.source_pc_world import extract_pc_world
from installer.source_world import WorldLimits
from test_cache_reader import world_fixture


def pc_world_fixture():
    reader, definitions = world_fixture()
    reader.__class__ = PcCacheReader
    reader.header = {"name": "fixture", "version": 7}
    original_fields = definitions.fields
    material_fields = [(offset, field) for offset, field in original_fields("ScenarioStructureBSPMaterial")
                       if field.name != "compressed vertices"]
    for offset, name, size in ((32, "uncompressed vertices", 20),
                               (52, "rendered vertices type", 2), (54, "lightmap vertices type", 2)):
        field = types.SimpleNamespace(name=name, kind="prim", size=size, struct=None,
                                      raw={}, count=1, type="prim")
        material_fields.append((offset, field))
    definitions.fields = lambda kind: material_fields if kind == "ScenarioStructureBSPMaterial" else original_fields(kind)
    base = reader.regions[0][0]
    struct.pack_into("<5I", reader.data, 608, 228, 0, 768, base + 768, 0)
    struct.pack_into("<HH", reader.data, 628, 0, 2)
    for index in range(3):
        struct.pack_into("<14f", reader.data, 768 + index * 56,
                         index - 1.25, index + 0.5, -index - 0.125,
                         0, 0, 1, 0, 1, 0, 1, 0, 0, -0.25, 1.5)
        struct.pack_into("<5f", reader.data, 936 + index * 20, 0, 0, 1, -0.5, 1.25)
    return reader, definitions


class PcWorldTests(unittest.TestCase):
    def test_complete_geometry_exact_byte_roundtrip(self):
        reader, definitions = pc_world_fixture()
        result = extract_pc_world(reader, definitions, limits=WorldLimits())
        self.assertEqual(result["schema"], "source-world-pc-v1")
        self.assertEqual(result["counts"], {"bsps": 1, "triangles": 1, "vertices": 3})
        material = result["bsps"][0]["materials"][0]
        packed = b"".join(struct.pack("<14f", *vertex["position"], *vertex["normal"],
                                      *vertex["binormal"], *vertex["tangent"], *vertex["uv"])
                          for vertex in material["vertices"])
        packed += b"".join(struct.pack("<5f", *vertex["normal"], *vertex["uv"])
                           for vertex in material["lightmap_vertices"])
        self.assertEqual(packed.hex(), material["uncompressed_vertices"])
        self.assertEqual(result["bsps"][0]["surface_material"], [0])
        self.assertFalse(result["target_ready"])
        self.assertFalse(result["tag_graph"]["semantic_graph_complete"])

    def test_nonfinite_vertices_bad_sizes_and_indices_rejected(self):
        for at, data in ((768, struct.pack("<f", float("nan"))),
                         (608, struct.pack("<I", 227)), (512, struct.pack("<H", 3)),
                         (628, struct.pack("<H", 1)), (604, struct.pack("<I", 2))):
            reader, definitions = pc_world_fixture()
            reader.data[at:at + len(data)] = data
            with self.assertRaises(SourceError):
                extract_pc_world(reader, definitions, limits=WorldLimits())

    def test_bounds_cancellation_and_repeatability(self):
        reader, definitions = pc_world_fixture()
        with self.assertRaises(SourceError):
            extract_pc_world(reader, definitions, limits=WorldLimits(vertices=2))
        with self.assertRaises(Cancelled):
            extract_pc_world(reader, definitions, limits=WorldLimits(), cancel=lambda: True)
        first = extract_pc_world(reader, definitions, limits=WorldLimits())
        second = extract_pc_world(reader, definitions, limits=WorldLimits())
        self.assertEqual(first, second)


if __name__ == "__main__":
    unittest.main()

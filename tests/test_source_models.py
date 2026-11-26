import copy
import struct
import types
import unittest

from installer.cache_reader import CacheReader, Cancelled, ReadLimits, SourceError, Tag
from installer.source_models import ModelLimits, decode_vertices, extract_models, validate_nodes, validate_strip


def fixture(pc=False):
    base = 0x90000000
    offset = 4096 if pc else 0
    reader = object.__new__(CacheReader)
    reader.data = bytearray(8192 if pc else 1024)
    reader.regions = [(base, offset, 1024)]
    reader.limits = ReadLimits()
    reader.header = {"version": 7 if pc else 5, "name": "fixture", "tag_offset": offset, "tag_bytes": 1024}
    reader.sha256 = "0" * 64
    group = "mod2" if pc else "mode"
    reader.tags = tuple(Tag(i, 0x10000 + i, int.from_bytes(kind.encode(), "big"),
                            (int.from_bytes(b"shdr", "big"),) if kind == "soso" else (),
                            kind, base + address, 0)
                        for i, (kind, address) in enumerate((("matg", 64), ("bipd", 128), (group, 192), ("soso", 700))))

    def write(at, fmt, *values):
        struct.pack_into(fmt, reader.data, offset + at, *values)

    def dep(at, tag):
        write(at, "<4I", tag.group, 0, 0, tag.datum)

    write(64, "<3I", 1, base + 96, 0)
    dep(96, reader.tags[1]); dep(128, reader.tags[2]); dep(400, reader.tags[3])
    write(192, "<I5H", 0, 1, 1, 1, 1, 1)
    for at, count, pointer in ((208, 1, 288), (220, 0, 0), (232, 0, 0), (244, 1, 304), (256, 1, 400)):
        write(at, "<3I", count, base + pointer if count else 0, 0)
    write(288, "<3H2xf", 65535, 65535, 65535, 1.0)
    write(304, "<3I", 1, base + 320, 0)
    write(320, "<H2B2H2f2H5I", 0, 255, 255, 0, 0, 1.0, 0.0, 1, 4 if pc else 5, 1, 3,
          0 if pc else base + 432, 0 if pc else base + 552, 0)
    vertices = b"".join(struct.pack("<14f2H2f", x, y, 0, 0, 0, 1, 0, 1, 0, 1, 0, 0, .25, .75, 0, 0, 1, 0)
                        if pc else struct.pack("<3f3I2h2bH", x, y, 0, 1, 2, 3, 0, 32767, 0, 0, 32767)
                        for x, y in ((0, 0), (1, 0), (0, 1)))
    if pc:
        write(16, "<5I", 1, 2048, 1, len(vertices), len(vertices) + 6)
        reader.data[2048:2048 + len(vertices)] = vertices
        struct.pack_into("<3H", reader.data, 2048 + len(vertices), 0, 1, 2)
    else:
        write(16, "<4I", 1, base + 432, 1, base + 564)
        write(432, "<3I", 123, base + 448, 456)
        write(356, "<I", base + 564)
        write(564, "<3I", 123, base + 552, 456)
        reader.data[448:448 + len(vertices)] = vertices
        write(552, "<3H", 0, 1, 2)

    def f(name, type_name, size, kind="prim", target=None, count=1, **raw):
        return types.SimpleNamespace(name=name, type=type_name, size=size, kind=kind, struct=target, count=count, raw=raw)
    def block(at, name, target):
        return at, f(name, "TagReflexive", 12, "TagReflexive", target)
    model_fields = [(0, f("flags", "uint32", 4))] + [(4 + i * 2, f(name + " detail node count", "uint16", 2)) for i, name in enumerate(("super low", "low", "medium", "high", "super high"))]
    model_fields += [block(16, "nodes", "Node"), block(28, "markers", "Empty"), block(40, "regions", "Empty"), block(52, "geometries", "Geo"), block(64, "shaders", "Shader")]
    part_fields = [(at, f(name, kind, size)) for at, name, kind, size in (
        (0, "shader index", "Index", 2), (2, "prev filthy part index", "uint8", 1), (3, "next filthy part index", "uint8", 1),
        (4, "centroid primary node", "Index", 2), (6, "centroid secondary node", "Index", 2),
        (8, "centroid primary weight", "float", 4), (12, "centroid secondary weight", "float", 4),
        (16, "triangle buffer type", "uint16", 2), (18, "vertex type", "uint16", 2),
        (20, "triangle count", "uint32", 4), (24, "vertex count", "uint32", 4),
        (28, "vertex offset", "uint32", 4), (32, "triangle offset", "uint32", 4), (36, "triangle offset 2", "uint32", 4),
        (40, "local node count", "uint8", 1))] + [(41, f("local node indices", "uint8", 1, count=22))]
    layouts = {"Globals": (12, [block(0, "multiplayer information", "MP")]),
               "MP": (16, [(0, f("unit", "TagDependency", 16, "TagDependency"))]),
               "Biped": (16, [(0, f("model", "TagDependency", 16, "TagDependency"))]),
               "Model": (80, model_fields), "Empty": (4, []),
               "Node": (12, [(0, f("parent node index", "Index", 2)), (2, f("first child node index", "Index", 2)),
                             (4, f("next sibling node index", "Index", 2)), (8, f("scale", "float", 4))]),
               "Geo": (12, [block(0, "parts", "Part")]), "Part": (64, part_fields),
               "Shader": (16, [(0, f("shader", "TagDependency", 16, "TagDependency"))])}
    definitions = types.SimpleNamespace(size=lambda kind: layouts[kind][0], fields=lambda kind: layouts[kind][1],
                                       fourcc_struct=lambda _: "Model", enums={}, bitfields={},
                                       source_manifest_sha256="1" * 64, reader_sha256="2" * 64)
    return reader, definitions, write, layouts


class ModelSourceTests(unittest.TestCase):
    def test_both_source_origins_complete_raw_payloads_and_repeat(self):
        for pc in (False, True):
            reader, definitions, _, _ = fixture(pc)
            result = extract_models(reader, definitions)
            self.assertEqual(result, extract_models(reader, definitions))
            self.assertEqual((result["model_count"], result["vertex_count"], result["index_count"]), (1, 3, 3))
            self.assertFalse(result["runtime_ready"])
            part = result["models"][0]["data"]["values"]["geometries"][0]["values"]["parts"][0]
            self.assertEqual(part["payload"]["indices"], (0, 1, 2))
            self.assertEqual(len(bytes.fromhex(part["payload"]["vertex_raw"])), 204 if pc else 96)
            self.assertEqual(part["payload"]["vertices"][0]["weights"], (1, 0))
            self.assertEqual(result["multiplayer_roots"][0]["model"]["datum"], 0x10002)

    def test_bad_hierarchy_dependency_shader_transform_and_geometry_fail(self):
        mutations = [(108, "<I", 0x20001), (140, "<I", 0xffffffff), (288, "<H", 0),
                     (296, "<f", float("nan")), (320, "<H", 1), (324, "<H", 1),
                     (328, "<f", 2.0), (336, "<H", 0), (338, "<H", 4),
                     (340, "<I", 0xffffffff), (344, "<I", 0), (348, "<I", 0x900003ff),
                     (436, "<I", 0x900003ff), (552, "<H", 65535), (476, "<b", 1),
                     (356, "<I", 0x90000235), (568, "<I", 0x90000229), (24, "<I", 2)]
        for at, fmt, value in mutations:
            reader, definitions, write, _ = fixture()
            write(at, fmt, value)
            with self.subTest(at=at), self.assertRaises(SourceError):
                extract_models(reader, definitions)

    def test_pc_external_ranges_and_local_bones(self):
        for at, value in ((20, 4096), (28, 10000), (32, 1), (348, 200), (352, 5)):
            reader, definitions, write, _ = fixture(True)
            write(at, "<I", value)
            with self.subTest(at=at), self.assertRaises(SourceError):
                extract_models(reader, definitions)
        reader, definitions, write, _ = fixture(True)
        write(192, "<I", 2); write(360, "<B", 1); write(361, "<B", 0)
        self.assertEqual(extract_models(reader, definitions)["vertex_count"], 3)
        write(361, "<B", 1)
        with self.assertRaises(SourceError):
            extract_models(reader, definitions)

    def test_limits_cancel_and_reflexive_cycle(self):
        reader, definitions, write, layouts = fixture()
        for limits in (ModelLimits(structures=1), ModelLimits(vertices=2), ModelLimits(indices=2), ModelLimits(retained_bytes=10)):
            with self.assertRaises(SourceError):
                extract_models(reader, definitions, limits=limits)
        with self.assertRaises(Cancelled):
            extract_models(reader, definitions, cancel=lambda: True)
        layouts["Empty"] = (80, layouts["Model"][1])
        write(220, "<3I", 1, 0x900000c0, 0)
        with self.assertRaises(SourceError):
            extract_models(reader, definitions)

    def test_complete_model_set_must_cover_declared_buffer_tables(self):
        reader, definitions, write, _ = fixture()
        write(16, "<I", 2); write(24, "<I", 2)
        with self.assertRaises(SourceError):
            extract_models(reader, definitions)

    def test_strip_degenerates_preserve_windows_and_no_restart(self):
        result = validate_strip((0, 1, 2, 2, 2, 3, 4), 5)
        self.assertEqual((result["strip_windows"], result["degenerate_windows"], result["nondegenerate_windows"]), (5, 3, 2))
        with self.assertRaises(SourceError):
            validate_strip((0, 1, 65535, 0, 1, 2), 3)

    def test_parent_cycle_missing_child_and_root_sibling_cycle(self):
        nodes = [{"values": {"parent node index": 65535, "first child node index": 1, "next sibling node index": 65535}},
                 {"values": {"parent node index": 0, "first child node index": 65535, "next sibling node index": 65535}}]
        validate_nodes(nodes)
        for index, key, value in ((0, "parent node index", 1), (0, "first child node index", 65535), (1, "next sibling node index", 0)):
            bad = copy.deepcopy(nodes); bad[index]["values"][key] = value
            with self.assertRaises(SourceError):
                validate_nodes(bad)

    def test_vertex_weights_missing_bones_and_native_frame(self):
        values = [0.0] * 14 + [0, 0, 1.0, 0.0]
        raw = struct.pack("<14f2H2f", *values)
        self.assertEqual(decode_vertices(raw, compressed=False, node_count=1)[0]["normal"], (0, 0, 0))
        for index, value in ((0, float("inf")), (16, -1.0), (17, 1.0), (14, 65535)):
            changed = values[:]; changed[index] = value
            with self.assertRaises(SourceError):
                decode_vertices(struct.pack("<14f2H2f", *changed), compressed=False, node_count=1)


if __name__ == "__main__":
    unittest.main()

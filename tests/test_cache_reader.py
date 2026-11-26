import hashlib
from pathlib import Path
import struct
import tempfile
import types
import unittest
import zlib

from installer.cache_reader import CacheReader, Cancelled, ReadLimits, SourceError, Tag, inspect_source
from installer.source_world import WorldLimits, extract_world, transitive_graph

BASE = CacheReader.TAG_BASE


def cache_bytes(name="fixture", version=5, kind=1, mutate=None, padding=0):
    data = bytearray(4096)
    data[:4] = b"daeh"
    struct.pack_into("<5I", data, 4, version, len(data), padding, 2048, 2048)
    data[32:32 + len(name)] = name.encode()
    build = b"01.10.12.2276" if version == 5 else b"01.00.00.0564"
    data[64:64 + len(build)] = build
    struct.pack_into("<H", data, 96, kind)
    data[2044:2048] = b"toof"
    struct.pack_into("<4I", data, 2048, BASE + 36, 0x10000, 0, 2)
    data[2080:2084] = b"sgat"
    for index, (group, datum, name_at, address) in enumerate([
        (0x73636e72, 0x10000, 100, BASE + 256), (0x6269746d, 0x20001, 128, BASE + 1800)]):
        struct.pack_into("<8I", data, 2084 + index * 32, group, 0xffffffff, 0xffffffff, datum, BASE + name_at, address, 0, 0)
    data[2148:2168] = b"levels\\test\\fixture\0"
    data[2176:2192] = b"bitmaps\\fixture\0"
    if mutate:
        mutate(data)
    return bytes(data[:2048]) + zlib.compress(data[2048:]) + bytes(padding) if version == 5 else bytes(data)


def resource_bytes(kind=1):
    data = bytearray(16) + b"payload!" + b"resource\0"
    index = len(data)
    data += struct.pack("<3I", 0, 8, 16)
    struct.pack_into("<4I", data, 0, kind, 24, index, 1)
    return bytes(data)


def world_fixture():
    base = 0x90000000
    reader = object.__new__(CacheReader)
    reader.data = bytearray(4096)
    reader.regions = [(base, 0, 4096)]
    reader.limits = ReadLimits()
    reader.sha256 = "0" * 64
    reader.header = {"name": "fixture"}
    reader.tags = (Tag(0, 0x10000, 0x73636e72, (), "fixture", base + 64, 0),
                   Tag(1, 0x20001, 0x73627370, (), "fixture", base + 64, 0))
    reader.scenario = reader.tags[0]
    reader._bsps = ({"index": 0, "tag": reader.tags[1], "address": base + 64, "base": base,
                     "file_offset": 0, "bytes": 4096, "sha256": "0" * 64},)
    def block(at, count, pointer):
        struct.pack_into("<iI", reader.data, at, count, base + pointer)
    block(64, 1, 512)
    block(76, 1, 544)
    block(88, 0, 0)
    struct.pack_into("<4I", reader.data, 100, 0xffffffff, 0, 0, 0xffffffff)
    struct.pack_into("<3H", reader.data, 512, 0, 1, 2)
    struct.pack_into("<h", reader.data, 544, 0)
    block(548, 1, 576)
    struct.pack_into("<4I", reader.data, 576, 0xffffffff, 0, 0, 0xffffffff)
    struct.pack_into("<4I", reader.data, 592, 0, 1, 3, 3)
    struct.pack_into("<5I", reader.data, 608, 120, 0, 0, base + 768, 0)
    for index in range(3):
        struct.pack_into("<3fIII2f", reader.data, 768 + index * 32,
                         index - 1.25, index + 0.5, -index - 0.125, 0x81234567, 0x12345678, 0xffffffff, -0.25, 1.5)
        struct.pack_into("<Ihh", reader.data, 864 + index * 8, 0xffffffff, -32768, 32767)
    def f(name, kind, size, target=None):
        return types.SimpleNamespace(name=name, kind=kind, size=size, struct=target, raw={}, count=1, type=kind)
    layouts = {
        "ScenarioStructureBSP": (52, [(0, f("surfaces", "TagReflexive", 12, "Surface")),
                                      (12, f("lightmaps", "TagReflexive", 12, "ScenarioStructureBSPLightmap")),
                                      (24, f("collision bsp", "TagReflexive", 12, "ModelCollisionGeometryBSP")),
                                      (36, f("lightmaps bitmap", "TagDependency", 16))]),
        "Surface": (6, []),
        "ScenarioStructureBSPLightmap": (16, [(0, f("bitmap", "prim", 2)), (4, f("materials", "TagReflexive", 12, "ScenarioStructureBSPMaterial"))]),
        "ScenarioStructureBSPMaterial": (64, [(0, f("shader", "TagDependency", 16)), (16, f("surfaces", "prim", 8)),
                                              (24, f("rendered vertices count", "prim", 4)),
                                              (28, f("lightmap vertices count", "prim", 4)),
                                              (32, f("compressed vertices", "TagDataOffset", 20))]),
        "ModelCollisionGeometryBSP": (96, [])}
    definitions = types.SimpleNamespace(size=lambda name: layouts[name][0], fields=lambda name: layouts[name][1],
                                        fourcc_struct=lambda _: "ScenarioStructureBSP", reader_sha256="1" * 64,
                                        source_manifest_sha256="2" * 64)
    return reader, definitions


class CacheReaderTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.path = Path(self.temporary.name) / "fixture.map"
        self.path.write_bytes(cache_bytes())

    def tearDown(self):
        self.temporary.cleanup()

    def open(self, **kwargs):
        return CacheReader(self.path, limits=ReadLimits(), **kwargs)

    def test_full_identity_and_generation_safe_datum(self):
        reader = self.open()
        self.assertEqual(reader.sha256, hashlib.sha256(self.path.read_bytes()).hexdigest())
        self.assertEqual(len(reader.tags), 2)
        self.assertEqual(reader.scenario.name, "levels\\test\\fixture")
        self.assertIsNone(reader.tag(0xffffffff))
        with self.assertRaises(SourceError):
            reader.tag(0x30001)

    def test_region_bounds_and_bsp_zero(self):
        reader = self.open()
        for address, size in [(BASE - 1, 1), (BASE + 2047, 2), (BASE, -1)]:
            with self.assertRaises(SourceError):
                reader.read(address, size)
        self.assertEqual(reader.load_bsps(), [])
        self.assertEqual(reader.load_bsps(), [])

    def test_invalid_bsp_count_and_reference_range(self):
        for count, pointer in [(65, BASE + 1800), (1, BASE + 2040), (-1, 0)]:
            def mutate(data):
                struct.pack_into("<iI", data, 2048 + 256 + 0x5a4, count, pointer)
            self.path.write_bytes(cache_bytes(mutate=mutate))
            with self.assertRaises(SourceError):
                self.open().load_bsps()

    def test_bounded_inflation_and_malformed_streams(self):
        original = self.path.read_bytes()
        bad = [original[:-2], original + b"x", original[:2048] + b"not zlib", original[:2048] + zlib.compress(bytes(8192))]
        for payload in bad:
            with self.subTest(length=len(payload)):
                self.path.write_bytes(payload)
                with self.assertRaises(SourceError):
                    self.open()

    def test_exact_padding(self):
        self.path.write_bytes(cache_bytes(padding=17))
        self.assertEqual(self.open().header["padding_bytes"], 17)
        self.path.write_bytes(self.path.read_bytes()[:-1] + b"x")
        with self.assertRaises(SourceError):
            self.open()

    def test_invalid_headers_and_tag_tables(self):
        changes = [lambda d: d.__setitem__(0, 0),
                   lambda d: struct.pack_into("<I", d, 4, 609),
                   lambda d: struct.pack_into("<I", d, 16, 4095),
                   lambda d: struct.pack_into("<I", d, 2060, 65536),
                   lambda d: struct.pack_into("<I", d, 2084 + 12, 0x10001),
                   lambda d: struct.pack_into("<I", d, 2084 + 16, BASE + 2047)]
        for mutate in changes:
            self.path.write_bytes(cache_bytes(mutate=mutate))
            with self.subTest(mutate=mutate), self.assertRaises(SourceError):
                self.open()

    def test_input_limits_and_cancellation(self):
        with self.assertRaises(SourceError):
            CacheReader(self.path, limits=ReadLimits(expanded_bytes=3000))
        with self.assertRaises(Cancelled):
            self.open(cancel=lambda: True)
        for values in [{"input_bytes": 0}, {"seconds": float("nan")}, {"seconds": "unbounded"}, {"tag_count": True}]:
            with self.assertRaises(SourceError):
                ReadLimits(**values)
        with self.assertRaises(SourceError):
            CacheReader(self.path.with_name("missing.map"), limits=ReadLimits())

    def test_changed_input_detection(self):
        changed = False
        def change(event):
            nonlocal changed
            if event["stage"] == "hash" and not changed:
                changed = True
                with self.path.open("ab") as stream:
                    stream.write(b"x")
        with self.assertRaises(SourceError) as error:
            inspect_source(self.path, limits=ReadLimits(), progress=change)
        self.assertEqual(error.exception.code, "INPUT_CHANGED")

    def test_resource_index_names_and_payload_bounds(self):
        self.path.write_bytes(resource_bytes())
        result = inspect_source(self.path, limits=ReadLimits(), resource_kind="bitmaps")
        self.assertEqual(result["identity"]["resource_count"], 1)
        payload = bytearray(self.path.read_bytes())
        struct.pack_into("<I", payload, len(payload) - 4, 10000)
        self.path.write_bytes(payload)
        with self.assertRaises(SourceError):
            inspect_source(self.path, limits=ReadLimits(), resource_kind="bitmaps")

    def test_dependency_graph_cycles_and_stale_references(self):
        def mutate(data):
            struct.pack_into("<4I", data, 2048 + 256, 0x6269746d, 0, 0, 0x20001)
            struct.pack_into("<4I", data, 2048 + 1800, 0x73636e72, 0, 0, 0x10000)
        self.path.write_bytes(cache_bytes(mutate=mutate))
        field = types.SimpleNamespace(raw={}, name="dependency", count=1, size=16, kind="TagDependency")
        definitions = types.SimpleNamespace(fourcc_struct=lambda _: "Root", size=lambda _: 16,
                                            fields=lambda _: [(0, field)])
        graph = transitive_graph(self.open(), definitions, [], limits=WorldLimits())
        self.assertEqual(len(graph["nodes"]), 2)
        self.assertEqual(len(graph["edges"]), 2)
        self.assertFalse(graph["semantic_graph_complete"])
        def stale(data):
            mutate(data)
            struct.pack_into("<I", data, 2048 + 256 + 12, 0x30001)
        self.path.write_bytes(cache_bytes(mutate=stale))
        with self.assertRaises(SourceError):
            transitive_graph(self.open(), definitions, [], limits=WorldLimits())

    def test_world_source_values_and_full_material_coverage(self):
        reader, definitions = world_fixture()
        result = extract_world(reader, definitions, limits=WorldLimits())
        bsp = result["bsps"][0]
        self.assertEqual(result["counts"], {"bsps": 1, "triangles": 1, "vertices": 3})
        self.assertEqual(bsp["surfaces"], [[0, 1, 2]])
        self.assertEqual(bsp["surface_material"], [0])
        self.assertEqual(bsp["materials"][0]["vertices"][0]["position"], (-1.25, 0.5, -0.125))
        self.assertEqual(bsp["materials"][0]["vertices"][0]["uv"], (-0.25, 1.5))
        self.assertEqual(bsp["materials"][0]["lightmap_vertices_packed"][0], [0xffffffff, -32768, 32767])
        self.assertEqual(bytes.fromhex(bsp["raw_bsp"]), reader.data)
        self.assertFalse(result["target_ready"])

    def test_world_rejects_missing_surfaces_indices_nonfinite_and_overflow(self):
        changes = [lambda data: struct.pack_into("<H", data, 512, 3),
                   lambda data: struct.pack_into("<i", data, 596, 0),
                   lambda data: struct.pack_into("<i", data, 592, -1),
                   lambda data: struct.pack_into("<I", data, 768, 0x7fc00000)]
        for change in changes:
            reader, definitions = world_fixture()
            change(reader.data)
            with self.subTest(change=change), self.assertRaises(SourceError):
                extract_world(reader, definitions, limits=WorldLimits())
        reader, definitions = world_fixture()
        with self.assertRaises(SourceError):
            extract_world(reader, definitions, limits=WorldLimits(vertices=2))
        with self.assertRaises(Cancelled):
            extract_world(reader, definitions, limits=WorldLimits(), cancel=lambda: True)
        with self.assertRaises(SourceError):
            extract_world(reader, definitions, limits=WorldLimits(output_bytes=100))


if __name__ == "__main__":
    unittest.main()

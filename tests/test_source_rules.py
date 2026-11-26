import struct
import types
import unittest

from installer.cache_reader import CacheReader, Cancelled, ReadLimits, SourceError, Tag
from installer.source_rules import RulesLimits, extract_rules


def rules_fixture():
    base = 0x90000000
    reader = object.__new__(CacheReader)
    reader.data = bytearray(512)
    reader.regions = [(base, 0, 512)]
    reader.limits = ReadLimits()
    reader.header = {"version": 5, "name": "fixture"}
    reader.sha256 = "0" * 64
    reader.tags = (Tag(0, 0x10000, 0x77656170, (), "weapon", base, 0),
                   Tag(1, 0x20001, 0x6269746d, (), "bitmap", base + 256, 0))
    struct.pack_into("<f", reader.data, 0, 2.25)
    struct.pack_into("<3I", reader.data, 4, 2, base + 128, 0)
    struct.pack_into("<4I", reader.data, 16, 0x6269746d, 0, 0, 0x20001)
    struct.pack_into("<IH", reader.data, 32, 5, 1)
    struct.pack_into("<2f", reader.data, 128, 1.5, 0.25)

    def field(name, type_name, size, kind="prim", target=None, **raw):
        return types.SimpleNamespace(name=name, type=type_name, size=size, kind=kind,
                                      struct=target, count=1, raw=raw)
    layouts = {"Weapon": (40, [(0, field("compiled rate", "float", 4, unit="source compile value")),
                               (4, field("rounds", "TagReflexive", 12, "TagReflexive", "Ammo")),
                               (16, field("image", "TagDependency", 16, "TagDependency")),
                               (32, field("flags", "WeaponFlags", 4)),
                               (36, field("kind", "AmmoKind", 2))]),
               "Ammo": (4, [(0, field("fraction", "Fraction", 4))])}
    definitions = types.SimpleNamespace(size=lambda kind: layouts[kind][0], fields=lambda kind: layouts[kind][1],
                                        fourcc_struct=lambda _: "Weapon", enums={"AmmoKind": {"options": ["first", "second"]}},
                                        bitfields={"WeaponFlags": {}}, reader_sha256="1" * 64, source_manifest_sha256="2" * 64)
    return reader, definitions, layouts


class GameplaySourceTests(unittest.TestCase):
    def test_values_nested_arrays_dependencies_and_raw_source_retained(self):
        reader, definitions, _ = rules_fixture()
        result = extract_rules(reader, definitions)
        self.assertEqual(result["tag_count"], 1)
        self.assertEqual(result["structure_count"], 3)
        fields = {row["name"]: row for row in result["tags"][0]["data"]["fields"]}
        self.assertEqual(fields["compiled rate"]["values"][0]["value"], 2.25)
        self.assertEqual(fields["rounds"]["values"][0]["items"][1]["fields"][0]["values"][0]["value"], 0.25)
        self.assertEqual(fields["image"]["values"][0]["path"], "bitmap")
        self.assertEqual(fields["flags"]["values"][0]["value"], 5)
        self.assertEqual(fields["kind"]["values"][0]["label"], "second")
        self.assertEqual(result["tags"][0]["data"]["raw"], reader.read(0x90000000, 40).hex())
        self.assertFalse(result["runtime_ready"])
        self.assertEqual(result, extract_rules(reader, definitions))

    def test_nonfinite_bad_pointers_and_stale_dependencies_fail(self):
        for at, data in ((0, struct.pack("<f", float("nan"))), (8, struct.pack("<I", 0x90000200)),
                         (28, struct.pack("<I", 0x30001))):
            reader, definitions, _ = rules_fixture()
            reader.data[at:at + len(data)] = data
            with self.assertRaises(SourceError):
                extract_rules(reader, definitions)

    def test_cycles_limits_and_cancellation_fail_closed(self):
        reader, definitions, layouts = rules_fixture()
        layouts["Ammo"] = (12, [(0, types.SimpleNamespace(name="cycle", type="TagReflexive", size=12,
                                                         kind="TagReflexive", struct="Ammo", count=1, raw={}))])
        struct.pack_into("<3I", reader.data, 128, 1, 0x90000080, 0)
        with self.assertRaises(SourceError):
            extract_rules(reader, definitions)
        reader, definitions, _ = rules_fixture()
        with self.assertRaises(SourceError):
            extract_rules(reader, definitions, limits=RulesLimits(structures=1))
        with self.assertRaises(SourceError):
            extract_rules(reader, definitions, limits=RulesLimits(retained_bytes=1))
        with self.assertRaises(Cancelled):
            extract_rules(reader, definitions, cancel=lambda: True)


if __name__ == "__main__":
    unittest.main()

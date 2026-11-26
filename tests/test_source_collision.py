import copy
import struct
import unittest

from installer.cache_reader import Cancelled, SourceError
from installer.source_collision import CollisionLimits, FORMATS, NULL, SIGN, decode_collision


def collision_fixture():
    rows = {"bsp3d nodes": [(0, NULL, SIGN)], "planes": [(0.0, 0.0, 1.0, 0.0)],
            "leaves": [(0, 1, 0)], "bsp2d references": [(0, SIGN)], "bsp2d nodes": [],
            "surfaces": [(0, 0, 0, -1, 0)],
            "edges": [(0, 1, 1, NULL, 0, NULL), (1, 2, 2, NULL, 0, NULL), (2, 0, 0, NULL, 0, NULL)],
            "vertices": [(0., 0., 0., 0), (1., 0., 0., 1), (0., 1., 0., 2)]}
    return {"index": 0, "arrays": [{"name": name, "count": len(rows[name]),
                                     "stride": struct.calcsize(format_string),
                                     "bytes": b"".join(struct.pack(format_string, *row) for row in rows[name]).hex()}
                                    for name, (_, format_string) in FORMATS.items()]}


def change(collision, name, row, column, value):
    array = next(item for item in collision["arrays"] if item["name"] == name)
    format_string = FORMATS[name][1]
    data = bytearray.fromhex(array["bytes"])
    stride = struct.calcsize(format_string)
    values = list(struct.unpack_from(format_string, data, row * stride))
    values[column] = value
    struct.pack_into(format_string, data, row * stride, *values)
    array["bytes"] = data.hex()


class CollisionTopologyTests(unittest.TestCase):
    def test_complete_triangle_source_retained_and_exact_roundtrip(self):
        source = collision_fixture()
        result = decode_collision(source)
        self.assertTrue(result["topology_validated"])
        self.assertEqual(result["surface_vertices"], [[0, 1, 2]])
        for array in source["arrays"]:
            key, format_string = FORMATS[array["name"]]
            self.assertEqual(array["bytes"], b"".join(struct.pack(format_string, *row)
                                                     for row in result["arrays"][key]).hex())

    def test_cycles_ranges_and_bad_surface_ownership(self):
        for name, row, column, value in (("bsp3d nodes", 0, 1, 0), ("bsp3d nodes", 0, 0, 7),
                                         ("leaves", 0, 1, 2), ("edges", 0, 4, NULL),
                                         ("edges", 0, 2, NULL), ("edges", 1, 0, 0),
                                         ("surfaces", 0, 1, 99), ("vertices", 0, 3, 99)):
            source = collision_fixture()
            change(source, name, row, column, value)
            with self.assertRaises(SourceError):
                decode_collision(source)

    def test_incomplete_duplicate_nonfinite_and_bad_hex_rejected(self):
        source = collision_fixture()
        source["arrays"].pop()
        with self.assertRaises(SourceError):
            decode_collision(source)
        source = collision_fixture()
        source["arrays"].append(copy.deepcopy(source["arrays"][0]))
        with self.assertRaises(SourceError):
            decode_collision(source)
        source = collision_fixture()
        change(source, "planes", 0, 0, float("inf"))
        with self.assertRaises(SourceError):
            decode_collision(source)
        for prefix in ("xx", "  "):
            source = collision_fixture()
            array = source["arrays"][0]
            array["bytes"] = prefix + array["bytes"][2:]
            with self.assertRaises(SourceError):
                decode_collision(source)

    def test_limits_cancellation_and_signed_plane(self):
        source = collision_fixture()
        change(source, "surfaces", 0, 0, SIGN)
        self.assertTrue(decode_collision(source)["topology_validated"])
        with self.assertRaises(SourceError):
            decode_collision(source, limits=CollisionLimits(elements=2))
        with self.assertRaises(SourceError):
            decode_collision(source, limits=CollisionLimits(visits=2))
        with self.assertRaises(Cancelled):
            decode_collision(source, cancel=lambda: True)


if __name__ == "__main__":
    unittest.main()

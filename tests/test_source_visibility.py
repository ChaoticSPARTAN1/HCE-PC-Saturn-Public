from dataclasses import replace
from fractions import Fraction
import struct
import unittest
from installer.cache_reader import Cancelled, SourceError
from installer.source_visibility import (VisibilityCapacity, VisibilityLimits, VisibilityTable,
    candidate_union, decode_visibility, encode_visibility, point_clusters, query_views, validate_table, validate_leaf_references)


def fixture():
    return VisibilityTable(0, 6, (3, 6, 5), ((0, 1), (1, 2), (3, 4)), (0, 1),
                           ((0, 0x80000001, 0x80000000),), ((1.0, 0.0, 0.0, 0.0),), (5,))


class VisibilityTests(unittest.TestCase):
    def setUp(self):
        self.table = fixture()
        self.limits = VisibilityLimits()

    def test_single_and_two_view_source_unions_include_unowned_once(self):
        self.assertEqual(candidate_union(self.table, ((0,),), capacity=6, limits=self.limits), (0, 1, 2, 5))
        self.assertEqual(candidate_union(self.table, ((0,), (1,)), capacity=6, limits=self.limits), (0, 1, 2, 3, 4, 5))
        result = query_views(self.table, ((1, 0, 0), (-1, 0, 0)), capacity=6, limits=self.limits)
        self.assertEqual(result["required_count"], 6)
        self.assertFalse(result["dynamic_portals_applied"])

    def test_exact_point_lookup_and_ambiguous_boundary_union(self):
        found = point_clusters(self.table, (Fraction(1, 1048576), 0, 0), limits=self.limits)
        self.assertEqual((found.status, found.leaves, found.clusters), ("LOCATED", (0,), (0,)))
        result = query_views(self.table, ((0, 0, 0),), capacity=6, limits=self.limits)
        self.assertEqual(result["status"], "AMBIGUOUS_UNION")
        self.assertEqual(result["locations"][0].leaves, (0, 1))
        with self.assertRaises(SourceError):
            query_views(self.table, ((0, 0, 0),), capacity=6, limits=self.limits, allow_boundary_union=False)

    def test_capacity_reports_required_without_partial_or_input_mutation(self):
        before = self.table
        with self.assertRaises(VisibilityCapacity) as error:
            candidate_union(self.table, ((0,), (1,)), capacity=5, limits=self.limits)
        self.assertEqual(error.exception.required_count, 6)
        self.assertEqual(self.table, before)

    def test_solid_unassigned_and_missing_collision_fail_ready_query(self):
        solid = replace(self.table, nodes=((0, 0xffffffff, 0x80000000),))
        self.assertEqual(point_clusters(solid, (-1, 0, 0), limits=self.limits).status, "SOLID")
        unassigned = replace(self.table, leaf_clusters=(0, 65535))
        self.assertEqual(point_clusters(unassigned, (-1, 0, 0), limits=self.limits).status, "UNASSIGNED")
        for table in (solid, unassigned):
            with self.assertRaises(SourceError):
                query_views(table, ((-1, 0, 0),), capacity=6, limits=self.limits)
        encoded = encode_visibility(self.table, limits=self.limits)
        with self.assertRaises(SourceError):
            point_clusters(decode_visibility(encoded, limits=self.limits), (1, 0, 0), limits=self.limits)

    def test_invalid_pvs_membership_coverage_and_leaf_indices(self):
        bad = [replace(self.table, rows=(0, 6, 5)), replace(self.table, rows=(11, 6, 5)),
               replace(self.table, members=((0, 0, 1), (1, 2), (3, 4))),
               replace(self.table, always_surfaces=()), replace(self.table, always_surfaces=(0, 5)),
               replace(self.table, leaf_clusters=(0, 3)), replace(self.table, members=((0, 6), (1, 2), (3, 4)))]
        for table in bad:
            with self.subTest(table=table), self.assertRaises(SourceError):
                validate_table(table, limits=self.limits)

    def test_cycles_invalid_planes_and_nonfinite_query(self):
        for table in [replace(self.table, nodes=((0, 0, 0x80000000),)),
                      replace(self.table, nodes=((3, 0x80000001, 0x80000000),)),
                      replace(self.table, nodes=((-1, 0x80000001, 0x80000000),)),
                      replace(self.table, planes=((float("inf"), 0, 0, 0),)),
                      replace(self.table, nodes=((0, 9, 9),))]:
            with self.assertRaises(SourceError):
                point_clusters(table, (0, 0, 0), limits=self.limits)
        with self.assertRaises(SourceError):
            point_clusters(self.table, (float("nan"), 0, 0), limits=self.limits)

    def test_binary_roundtrip_big_endian_counts_and_malformed_sections(self):
        encoded = encode_visibility(self.table, limits=self.limits)
        decoded = decode_visibility(encoded, limits=self.limits)
        self.assertEqual(encode_visibility(decoded, limits=self.limits), encoded)
        self.assertEqual(decoded.rows, self.table.rows)
        self.assertEqual(decoded.always_surfaces, (5,))
        for offset, value in [(12, 99999), (32, 65), (48, len(encoded) + 1), (60, 1)]:
            bad = bytearray(encoded)
            struct.pack_into(">I", bad, offset, value)
            with self.subTest(offset=offset), self.assertRaises(SourceError):
                decode_visibility(bad, limits=self.limits)
        with self.assertRaises(SourceError):
            decode_visibility(encoded[:-1], limits=self.limits)

    def test_cancellation_limits_and_invalid_view_requests(self):
        with self.assertRaises(Cancelled):
            point_clusters(self.table, (1, 0, 0), limits=self.limits, cancel=lambda: True)
        with self.assertRaises(Cancelled):
            candidate_union(self.table, ((0,),), capacity=6, limits=self.limits, cancel=lambda: True)
        for sets in [(), ((),), ((99,),), ((0,), (1,), (2,))]:
            with self.assertRaises(SourceError):
                candidate_union(self.table, sets, capacity=6, limits=self.limits)
        with self.assertRaises(SourceError):
            encode_visibility(self.table, limits=VisibilityLimits(output_bytes=64))

    def test_source_leaf_reference_ranges_nodes_and_full_coverage(self):
        leaf = struct.pack("<6B2xHhi", 0, 255, 1, 2, 3, 4, 0, 2, 0)
        refs = struct.pack("<4i", 0, -1, 1, 0)
        self.assertEqual(validate_leaf_references(leaf, refs, surfaces=2, nodes=1, limits=self.limits)[0], ((0, 2),))
        self.assertEqual(validate_leaf_references(leaf, refs, surfaces=3, nodes=1, limits=self.limits)[2], (2,))
        for bad_leaf, bad_refs in [(leaf[:-1], refs), (leaf, refs[:-1]),
                                   (leaf[:10] + struct.pack("<hi", -1, 0), refs),
                                   (leaf[:10] + struct.pack("<hi", 2, 1), refs),
                                   (leaf, struct.pack("<4i", 0, -1, 1, 1))]:
            with self.subTest(leaf=bad_leaf, refs=bad_refs), self.assertRaises(SourceError):
                validate_leaf_references(bad_leaf, bad_refs, surfaces=2, nodes=1, limits=self.limits)


if __name__ == "__main__":
    unittest.main()

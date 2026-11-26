from fractions import Fraction
import unittest
from installer.cache_reader import SourceError
from installer.source_diagnostic import exact_leaf


class DiagnosticVisibilityTests(unittest.TestCase):
    def test_exact_source_plane_point_and_solid(self):
        nodes = [(0, 0xffffffff, 0x80000002)]
        planes = [(1.0, 0.0, 0.0, 0.0)]
        self.assertEqual(exact_leaf(nodes, planes, (Fraction(1, 1048576), 0, 0)), 2)
        for position in [(0, 0, 0), (-1, 0, 0)]:
            with self.assertRaises(SourceError):
                exact_leaf(nodes, planes, position)

    def test_invalid_plane_child_and_cycles_fail_closed(self):
        for nodes, planes in [([(0, 0, 0)], [(1.0, 0.0, 0.0, 0.0)]),
                              ([(0, 2, 2)], [(1.0, 0.0, 0.0, 0.0)]),
                              ([(1, 0xffffffff, 0x80000000)], [(1.0, 0.0, 0.0, 0.0)])]:
            with self.assertRaises(SourceError):
                exact_leaf(nodes, planes, (1, 0, 0))


if __name__ == "__main__":
    unittest.main()

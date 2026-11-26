from fractions import Fraction
import unittest

from installer.collision_features import CapsuleFeatures


ONE = 65536


class CollisionFeatureTests(unittest.TestCase):
    def test_exact_face_and_edge_contacts(self):
        features = CapsuleFeatures({
            "arrays": {"vertices": [(0, 0, 0, 0), (2, 0, 0, 0), (0, 2, 0, 0)]},
            "surface_vertices": [[0, 1, 2]],
        })
        self.assertEqual(features.contacts((ONE // 2, ONE // 2, 0), ONE // 4, ONE), [(0, Fraction(1, 16))])
        self.assertEqual(features.contacts((ONE // 2, ONE // 2, 1), ONE // 4, ONE), [])
        self.assertEqual(features.contacts((-ONE // 4, ONE // 2, 0), ONE // 4, ONE, centered=True),
                         [(0, Fraction(1, 16))])
        self.assertEqual(features.contacts((3 * ONE // 2, 3 * ONE // 2, 0), ONE // 4, ONE), [])

    def test_axis_crosses_triangle_interior(self):
        features = CapsuleFeatures({
            "arrays": {"vertices": [(0, 0, 0.5, 0), (2, 0, 0.5, 0), (0, 2, 0.5, 0)]},
            "surface_vertices": [[0, 1, 2]],
        })
        self.assertEqual(features.contacts((ONE // 2, ONE // 2, 0), ONE // 4, ONE), [(0, Fraction(0))])

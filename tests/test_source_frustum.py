from dataclasses import replace
from fractions import Fraction as F
import unittest

from installer.cache_reader import Cancelled, SourceError
from installer.source_frustum import (Camera, FrustumLimits, FrustumScene, outside_frustum,
    portal_rectangle, prepare_scene, query_frustum, source_channel_tiles)
from installer.source_visibility import VisibilityCapacity, VisibilityLimits, VisibilityTable


def triangle(x, z):
    return ((F(x) - F(1, 10), F(-1, 10), F(z)), (F(x) + F(1, 10), F(-1, 10), F(z)), (F(x), F(1, 10), F(z)))


def portal(left, right, z):
    return tuple((F(x), F(y), F(z)) for x, y in ((left, -1), (right, -1), (right, 1), (left, 1)))


def fixture():
    table = VisibilityTable(0, 5, (7, 7, 7), ((0,), (1, 2), (3,)), (0, 1),
        ((0, 0x80000001, 0x80000000),), ((0, 0, 1, -1),), (4,))
    scene = FrustumScene(table, (triangle(0, 3), triangle(-3, 4), triangle(3, 4), triangle(F(5, 2), 5), triangle(0, -5)),
        (0, 0, 0, 0, 0), (((0,), (), (0, 1)), ((1, 2), (), (0, 2)), ((3,), (), (1, 2))),
        ((0, 1, portal(-2, -1, 2), 0), (0, 2, portal(1, 2, 2), 0), (2, 1, portal(1, 3, 3), 0)), 0)
    camera = Camera((F(0), F(0), F(0)), (F(1), F(0), F(0)), (F(0), F(1), F(0)), (F(0), F(0), F(1)), (F(-1), F(1), F(-1), F(1)))
    return scene, camera


class FrustumTests(unittest.TestCase):
    def setUp(self):
        self.scene, self.camera = fixture()
        self.limits = FrustumLimits()
        self.visibility_limits = VisibilityLimits()

    def query(self, scene=None, camera=None, **kwargs):
        return query_frustum(scene or self.scene, camera or self.camera, visibility_limits=self.visibility_limits,
            limits=kwargs.pop("limits", self.limits), capacity=kwargs.pop("capacity", 5), **kwargs)

    def test_cycles_and_multiple_apertures_are_revisited_conservatively(self):
        result = self.query()
        self.assertEqual(result.surfaces, (0, 1, 2, 3, 4))
        self.assertEqual(result.visible_clusters, (0, 1, 2))
        self.assertEqual(result.status, "SOURCE_FRUSTUM")
        self.assertFalse(result.dynamic_doors_applied)
        self.assertGreater(result.portal_steps, 6)

    def test_unowned_is_retained_even_behind_camera(self):
        scene = replace(self.scene, clusters=(((0,), (), ()), ((1, 2), (), ()), ((3,), (), ())))
        self.assertEqual(self.query(scene).surfaces, (0, 4))

    def test_portal_camera_plane_crossing_degeneracy_and_touch_are_conservative(self):
        crossing = ((F(-1), F(-1), F(-1)), (F(1), F(-1), F(1)), (F(0), F(1), F(1)))
        self.assertEqual(portal_rectangle(self.camera, crossing), self.camera.rectangle)
        self.assertEqual(portal_rectangle(self.camera, ()), self.camera.rectangle)
        self.assertIsNone(portal_rectangle(self.camera, portal(-1, 1, -1)))
        self.assertFalse(outside_frustum(((F(1), F(0), F(1)),), self.camera.rectangle))

    def test_work_exhaustion_and_camera_boundary_return_whole_pvs(self):
        for limits in (FrustumLimits(portal_steps=1), FrustumLimits(surface_tests=1)):
            result = self.query(limits=limits)
            self.assertEqual(result.status, "CONSERVATIVE_PVS")
            self.assertEqual(result.surfaces, (0, 1, 2, 3, 4))
        result = self.query(camera=replace(self.camera, eye=(F(0), F(0), F(-1))))
        self.assertEqual(result.status, "CONSERVATIVE_PVS")

    def test_capacity_cancel_and_singular_frame_fail_explicitly(self):
        with self.assertRaises(VisibilityCapacity) as error:
            self.query(capacity=1)
        self.assertEqual(error.exception.required_count, 5)
        with self.assertRaises(Cancelled):
            self.query(cancel=lambda: True)
        with self.assertRaises(SourceError):
            self.query(camera=replace(self.camera, forward=self.camera.right))
        with self.assertRaises(SourceError):
            self.query(camera=replace(self.camera, eye=(0.0, 0.0, 0.0)))

    def test_source_bounds_expand_to_cover_whole_assigned_triangles(self):
        table = VisibilityTable(0, 1, (1,), ((0,),), (0,), (), ())
        bsp = {"surfaces": [(0, 1, 2)], "materials": [{"index": 0, "first_surface": 0, "surface_count": 1,
            "vertices": [{"position": p} for p in triangle(0, 3)]}]}
        metadata = {"surface_count": 1, "clusters": [{"direct_surface_indices": [], "portal_indices": [],
            "subclusters": [{"bounds": (0, 0, 0, 0, 0, 0), "surface_indices": [0]}]}], "portals": []}
        scene = prepare_scene(bsp, metadata, table, limits=self.limits)
        self.assertEqual(scene.expanded_subcluster_bounds, 1)
        self.assertEqual(scene.clusters[0][1][0][0][5], 3)
        metadata["clusters"][0]["subclusters"][0]["surface_indices"] = []
        with self.assertRaises(SourceError):
            prepare_scene(bsp, metadata, table, limits=self.limits)

    def test_independent_aperture_samples_and_convex_triangle_points_are_never_rejected(self):
        bound = portal_rectangle(self.camera, portal(-2, 1, 3))
        for x in range(-20, 11):
            for y in range(-10, 11):
                px, py = F(x, 30), F(y, 30)
                self.assertTrue(bound[0] <= px <= bound[1] and bound[2] <= py <= bound[3])
        for x in range(-5, 6):
            for z in range(1, 6):
                points = triangle(x, z)
                for weight in (F(0), F(1, 3), F(1)):
                    p = tuple(points[0][i] * weight + points[1][i] * (1 - weight) for i in range(3))
                    if p[2] >= 0 and -p[2] <= p[0] <= p[2] and -p[2] <= p[1] <= p[2]:
                        self.assertFalse(outside_frustum(points, self.camera.rectangle))

    def test_source_tile_wrap_coverage_and_admission_do_not_change_resolution(self):
        pack = {"shaders": [{"datum": 1, "class": "senv", "dependencies": [{"field": "/base map", "tag_datum": 2}]}],
            "bitmaps": [{"tag_datum": 2, "descriptor": {"index": 0, "width": 64, "height": 32}, "layout": {"faces": 1},
                "planes": [{"chunk": "original.rgba", "provenance": {"mip": 0, "source_face": 0, "rgba_sha256": "sourcehash"}}]}]}
        bsp = {"surface_material": [0], "surfaces": [(0, 1, 2)], "lightmaps": [{"bitmap_index": -1}],
            "materials": [{"shader_datum": 1, "lightmap": 0, "vertices": [{"uv": uv} for uv in ((-1000, 0), (1000, 0), (0, 1))]}]}
        result = source_channel_tiles(pack, bsp, (0,))
        self.assertEqual((len(result["tiles"]), result["rgba8_bytes"], result["rgb16_aligned_bytes"]), (2, 8192, 4096))
        self.assertFalse(result["target_ready"])
        with self.assertRaises(SourceError):
            source_channel_tiles(pack, bsp, (0,), maximum_tiles=1)
        with self.assertRaises(Cancelled):
            source_channel_tiles(pack, bsp, (0,), cancel=lambda: True)


if __name__ == "__main__":
    unittest.main()

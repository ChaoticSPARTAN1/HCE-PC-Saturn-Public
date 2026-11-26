from dataclasses import replace
from fractions import Fraction as F
import unittest
from installer.cache_reader import Cancelled,SourceError
from installer.source_frustum import FrustumLimits
from installer.source_projection import ONE
from installer.source_target_visibility import TargetScene,native_path,projected_bounds,query_target_scene,surface_pvs_rows
from installer.source_visibility import VisibilityCapacity,VisibilityLimits,VisibilityTable


def quad(left,right,z):
    return tuple((int(x*ONE),int(y*ONE),int(z*ONE)) for x,y in ((left,-1),(right,-1),(right,1),(left,1)))


def fixture():
    points=[];triangles=[]
    for x,z in ((0,3),(-3,4),(3,4),(F(5,2),5),(0,-5)):
        first=len(points);points.extend((int(a*ONE),int(b*ONE),int(z*ONE)) for a,b in ((F(x)-F(1,10),F(-1,10)),(F(x)+F(1,10),F(-1,10)),(F(x),F(1,10))))
        triangles.append((first,first+1,first+2))
    table=VisibilityTable(0,5,(7,7,7),((0,),(1,2),(3,)),(0,1),((0,0x80000001,0x80000000),),((0,0,1,-1),),(4,))
    clusters=(((0,),(),(0,1)),((1,2),(),(0,2)),((3,),(),(1,2)))
    portals=((0,1,quad(-2,-1,2),0),(0,2,quad(1,2,2),0),(2,1,quad(1,3,3),0))
    bounds=tuple(v for axis in range(3) for v in (min(p[axis] for p in points),max(p[axis] for p in points)))
    return TargetScene(table,tuple(points),tuple(triangles),clusters,portals,bounds)


class TargetVisibilityTests(unittest.TestCase):
    def setUp(self):
        self.scene=fixture();self.matrix=(ONE,0,0,0,ONE,0,0,0,ONE,0,0,0)
    def query(self,scene=None,limits=None,**kwargs):
        return query_target_scene(scene or self.scene,self.matrix,(0,0,0),pd=160*ONE,near=160*ONE>>8,split=True,
            visibility_limits=VisibilityLimits(),limits=limits or FrustumLimits(),capacity=kwargs.pop('capacity',5),**kwargs)
    def test_native_profile_rejects_and_reconstruction_paths_are_explicit(self):
        self.assertEqual(native_path((32,32,32)),'NATIVE_REJECT')
        self.assertEqual(native_path((1,1,1)),'NATIVE_REJECT')
        self.assertEqual(native_path((32,0,0)),'EXCEPTION')
        self.assertEqual(native_path((16,0,0)),'EXCEPTION')
        self.assertEqual(native_path((0,0,0),special_texture_path=True),'EXCEPTION')
        self.assertEqual(native_path((1,2,0)),'DIRECT')
    def test_multiple_apertures_cycles_and_always_members_survive(self):
        result=self.query()
        self.assertEqual(result.surfaces,(0,1,2,3,4))
        self.assertIn(4,result.exception_surfaces)
        self.assertGreater(result.portal_steps,6)
    def test_reconstruction_exceptions_survive_unvisited_clusters(self):
        points=list(self.scene.points)
        for i in self.scene.triangles[2][:1]:points[i]=(points[i][0],points[i][1],1)
        scene=replace(self.scene,points=tuple(points),clusters=(((0,),(),()),((1,2),(),()),((3,),(),())))
        result=self.query(scene)
        self.assertEqual(result.visible_clusters,(0,))
        self.assertIn(2,result.exception_surfaces)
        self.assertIn(2,result.surfaces)
    def test_overflow_fallback_is_full_pvs_and_capacity_never_trims(self):
        result=self.query(limits=FrustumLimits(portal_steps=1))
        self.assertEqual((result.status,result.surfaces),('CONSERVATIVE_PVS',(0,1,2,3,4)))
        with self.assertRaises(VisibilityCapacity) as error:self.query(capacity=4)
        self.assertEqual(error.exception.required_count,5)
        with self.assertRaises(Cancelled):self.query(cancel=lambda:True)
    def test_eye_plane_portals_expand_and_negative_portals_reject(self):
        full=(-2,305,-2,81)
        crossing=((0,0,-1),(0,0,1),(1,1,1))
        self.assertEqual(projected_bounds(crossing,160*ONE,(152,39),full,(2,2,2)),full)
        self.assertIsNone(projected_bounds(quad(-1,1,-2),160*ONE,(152,39),full,(2,2,2)))
    def test_precomputed_rows_preserve_asymmetry_always_ids_and_bounds(self):
        table=replace(self.scene.table,rows=(1,3,6))
        self.assertEqual(surface_pvs_rows(table,limits=VisibilityLimits()),bytes((17,23,30)))
        with self.assertRaises(SourceError):surface_pvs_rows(table,limits=VisibilityLimits(output_bytes=2))
        with self.assertRaises(Cancelled):surface_pvs_rows(table,limits=VisibilityLimits(),cancel=lambda:True)


if __name__=='__main__':unittest.main()

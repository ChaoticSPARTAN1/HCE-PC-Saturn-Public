import unittest
from installer.cache_reader import SourceError
from installer.source_directions import retail_shader_frame


class DirectionSourceTests(unittest.TestCase):
    def setUp(self):
        self.transforms=[(((1,0,0),(0,1,0),(0,0,1)),(900,800,700)),
                         (((-1,0,0),(0,-1,0),(0,0,1)),(-900,-800,-700))]
        self.vertex={'position':(0,0,0),'normal':(1,0,0),'binormal':(0,1,0),'tangent':(0,0,1),
                     'node_indices':(0,1),'weights':(.75,.25)}

    def test_model_normal_retains_blended_length_without_translation(self):
        for program in (9,10,17):
            self.assertEqual(retail_shader_frame(self.vertex,self.transforms,program),((.5,0,0),))

    def test_tangent_shader_normalizes_each_axis_separately(self):
        for program in (14,18):
            self.assertEqual(retail_shader_frame(self.vertex,self.transforms,program),((1,0,0),(0,1,0),(0,0,1)))

    def test_zero_shader_direction_has_no_replacement(self):
        self.vertex['weights']=(.5,.5)
        self.assertEqual(retail_shader_frame(self.vertex,self.transforms,9),((0,0,0),))
        with self.assertRaises(SourceError):retail_shader_frame(self.vertex,self.transforms,18)

    def test_unqualified_shader_and_noncomplement_weights_fail(self):
        with self.assertRaises(SourceError):retail_shader_frame(self.vertex,self.transforms,7)
        self.vertex['weights']=(.75,.250000001)
        with self.assertRaises(SourceError):retail_shader_frame(self.vertex,self.transforms,9)


if __name__=='__main__':unittest.main()

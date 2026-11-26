import unittest
from installer.cache_reader import SourceError
from installer.source_actor_materials import unpack_frame_vector,source_frame


class ActorMaterialTests(unittest.TestCase):
    def test_signed_packed_endpoints_and_negative_zero(self):
        self.assertEqual(unpack_frame_vector(0),(0,0,0))
        self.assertEqual(unpack_frame_vector(1023|(1023<<11)|(511<<22)),(1,1,1))
        self.assertEqual(unpack_frame_vector(1024|(1024<<11)|(512<<22)),(-1,-1,-1))
        self.assertEqual(unpack_frame_vector(0xffffffff),(0,0,0))

    def test_packed_frame_retains_magnitude(self):
        word=1023|(1023<<11)|(511<<22)
        self.assertEqual(source_frame({'packed_frame':[word,0,word]}),((1,1,1),(0,0,0),(1,1,1)))

    def test_pc_frame_is_not_normalized_or_filled(self):
        v={'normal':[0,0,0],'binormal':[2,0,0],'tangent':[0,3,0]}
        self.assertEqual(source_frame(v),((0,0,0),(2,0,0),(0,3,0)))
        v['normal'][0]=float('nan')
        with self.assertRaises(SourceError):source_frame(v)
        for invalid in (-1,1<<32,True):
            with self.assertRaises(SourceError):unpack_frame_vector(invalid)


if __name__=='__main__':unittest.main()

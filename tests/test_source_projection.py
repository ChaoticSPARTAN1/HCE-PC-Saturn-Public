from fractions import Fraction as F
import math
import struct
import unittest
from installer.cache_reader import SourceError
from installer.source_projection import (fixed_dot,high_ram_from_state,look_at,normalize,optical_center_guard,
    perspective,project,sine,source_view,transform,trunc_div,vertex_screen_interval,view_error_units)


class ProjectionTests(unittest.TestCase):
    def setUp(self):
        self.table=tuple(round(math.sin(i*math.pi/2048)*65536) for i in range(1025))
        self.identity=(65536,0,0,0,65536,0,0,0,65536,0,0,0)

    def test_signed_division_mac_floor_and_overflow_are_distinct(self):
        self.assertEqual(trunc_div(-7,3),-2)
        self.assertEqual(fixed_dot((-1,0,0),(1,0,0)),-1)
        with self.assertRaises(SourceError):trunc_div(1,0)
        with self.assertRaises(SourceError):fixed_dot((1<<31,)*3,(1<<31,)*3)
        with self.assertRaises(SourceError):normalize((-(1<<31),)*3)

    def test_camera_integer_normalization_trig_wrap_and_lens(self):
        self.assertEqual(normalize((0,0,16*65536)),(0,0,65536))
        self.assertEqual(look_at((0,0,0),(0,0,16*65536),0,self.table),self.identity)
        self.assertEqual(sine(self.table,65536),0)
        self.assertEqual(sine(self.table,16384),65536)
        pd,near=perspective(self.table,70,8)
        self.assertEqual(near,pd>>8)

    def test_near_boundary_depth_mask_and_stored_coordinates(self):
        pd,near=perspective(self.table,70,8)
        for z in (near-1,near):
            xy,zc,stored=project((123,-456,z),pd=pd,near=near,center=(152,39),right=303,bottom=79)
            self.assertEqual((xy,zc&96,stored),(0,96,(123,-456)))
            self.assertEqual(zc&~127,z&~127)
        xy,zc,stored=project((0,0,near+1),pd=pd,near=near,center=(152,39),right=303,bottom=79)
        self.assertEqual((xy,zc&96,stored),((152<<16)|39,0,(0x6f6f6f6f,)*2))

    def test_source_quantization_interval_and_camera_optical_center_box(self):
        point=(F(1,7),F(2,9),F(-3,11))
        view=source_view(self.identity,point)
        self.assertEqual(view,(F(16,7),F(48,11),F(32,9)))
        self.assertEqual(view_error_units(self.identity),(F(3,2),)*3)
        radius,residual,center,norms=optical_center_guard(self.identity,(0,0,0))
        self.assertEqual((radius,residual,center,norms),(1,0,(0,0,0),(1,1,1)))
        self.assertIsNotNone(vertex_screen_interval(self.identity,point,pd=65536,near=1,center=(152,39)))
        self.assertIsNone(vertex_screen_interval(self.identity,(0,0,0),pd=65536,near=1,center=(152,39)))
        with self.assertRaises(SourceError):optical_center_guard((0,)*12,(0,0,0))

    def test_bounded_state_chunks_and_t2_byte_order(self):
        chunk=bytearray(0x210000);chunk[0x10000:0x10004]=b'\x22\x11\x44\x33'
        state=b'YSS\1'+struct.pack('<4I',2,0,0,0)+struct.pack('<4sII',b'OTHR',1,len(chunk))+chunk
        self.assertEqual(high_ram_from_state(state)[:4],b'\x11\x22\x33\x44')
        for bad in (state[:-1],b'BAD'+state[3:],state[:20]+struct.pack('<4sII',b'OTHR',1,0xffffffff)):
            with self.assertRaises(SourceError):high_ram_from_state(bad)


if __name__=='__main__':unittest.main()

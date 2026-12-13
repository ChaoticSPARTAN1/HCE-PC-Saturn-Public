"""Input retention, mip selection and installer mode invariants."""
import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from installer.cache_reader import SourceError
from installer.gui import _prepared_receipt
from installer.render_runtime import _planes, _source_mip
from installer import relief


class MipTests(unittest.TestCase):
    def test_only_retained_levels_and_narrow_axis(self):
        base = (256, 128, None)
        chain = {1: (128, 64, None), 3: (32, 16, None)}
        uv = [(0, 0), (1, 0), (1, 1), (0, 1)]
        self.assertEqual(_source_mip(base, chain, uv), (3, chain[3]))
        self.assertEqual(_source_mip(base, {}, uv), (0, base))
        self.assertEqual(_source_mip(base, {1: chain[1]}, uv), (1, chain[1]))
        self.assertEqual(_source_mip(base, chain, [(0, 0)] * 3), (0, base))
        self.assertEqual(_source_mip(base, chain, [(0, 0), (5, 0), (0, .05)]), (0, base))
        self.assertEqual(_source_mip(base, chain, [(0, 0), (-1, 0), (0, 1)])[0], 1)

    def test_level_validation_and_faces(self):
        pack = bytes(16 + 64 + 16)
        levels = [dict(provenance=dict(mip=i, source_face=0), chunk=str(i),
                       width=4 >> i, height=4 >> i) for i in range(2)]
        meta = dict(chunks=[dict(name='0', bytes=64, payload_offset=0),
                            dict(name='1', bytes=16, payload_offset=64)],
                    bitmaps=[dict(tag_datum=3,descriptor=dict(index=1,width=4,height=4),planes=levels)])
        mips = {}
        self.assertEqual(_planes(pack, meta, mip_chains=mips)[3, 1][:2], (4, 4))
        self.assertEqual(mips[3, 1][1][:2], (2, 2))
        levels.append(levels[1])
        with self.assertRaises(SourceError):
            _planes(pack, meta, mip_chains={})
        levels.pop()
        levels[1]['width'] = 4
        with self.assertRaises(SourceError):
            _planes(pack, meta, mip_chains={})
        levels[1]['provenance']['source_face'] = 1
        mips = {}
        _planes(pack, meta, mip_chains=mips)
        self.assertEqual(mips, {})

    def test_baked_and_mip_selections_are_bound_to_receipt(self):
        private = Path(__file__).resolve().parents[1] / '.private'
        private.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=private) as folder:
            out = Path(folder)
            doc = dict(reports={'relief/MANIFEST.json':'b'*64},baked_only=True,source_mips=True)
            data = json.dumps(doc).encode()
            (out/'GAME_DATA.json').write_bytes(data)
            self.assertEqual(_prepared_receipt(out,doc,'baked',True), hashlib.sha256(data).hexdigest())
            for lighting, mip in [(True,True), (False,True), ('baked',False)]:
                with self.assertRaises(SourceError):
                    _prepared_receipt(out,doc,lighting,mip)

    def test_large_grid_uses_finer_source_level_and_requires_new_receipt(self):
        base=(256,128,None)
        chain={1:(128,64,None),3:(32,16,None)}
        uv=[(0,0),(1,0),(1,1),(0,1)]
        self.assertEqual(_source_mip(base,chain,uv,patch_size=(32,32)),(1,chain[1]))
        private=Path(__file__).resolve().parents[1]/'.private'
        private.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=private) as folder:
            out=Path(folder)
            doc=dict(reports={'relief/MANIFEST.json':'a'*64},source_mips=True,near32=True)
            data=json.dumps(doc).encode()
            (out/'GAME_DATA.json').write_bytes(data)
            self.assertEqual(_prepared_receipt(out,doc,True,True,True),hashlib.sha256(data).hexdigest())
            with self.assertRaises(SourceError):
                _prepared_receipt(out,doc,True,True,False)

    def test_lossless_close_rows(self):
        import struct
        # First tile has alternating literal and copied words, including both
        # sides of the mask word boundary. Second tile is incompressible.
        for pc in (2,3):
            for base in (24,26):
                for count in (2,3):
                    table=bytes((-base)%4)+struct.pack('>I',count)+bytes((2*pc+3)&~3)
                    table+=bytes(count*628)+struct.pack('>I',2)+bytes((2*count+3)&~3)
                    words=list(range(512))
                    for j in range(8,512):
                        if j%7 not in (0,1):
                            words[j]=words[j-8]
                    first=bytes(range(116))+struct.pack('>512I',*words)
                    second=bytes(range(116))+struct.pack('>512I',*range(512))
                    geometry=bytes(range(24*count))
                    data=table+first+second+geometry
                    encoded=relief._close_rows(data,base,pc)
                    self.assertLess(len(encoded),len(data))
                    self.assertEqual(encoded[:len(table)],table)
                    records=encoded[len(table):]
                    a,b,end=struct.unpack_from('>3I',records)
                    self.assertEqual(a,12)
                    self.assertEqual(records[b:end],second)
                    self.assertEqual(records[end:],geometry)
                    self.assertEqual(records[a:a+116],first[:116])
                    bits=struct.unpack_from('>16I',records,a+116)
                    literals=iter(struct.iter_unpack('>I',records[a+180:b]))
                    result=[]
                    for j in range(512):
                        if bits[j//32] & (1<<(j%32)):
                            result.append(next(literals)[0])
                        else:
                            result.append(result[-8])
                    self.assertEqual(result,words)
                    self.assertIsNone(next(literals,None))
                    raw=table+second+second+geometry
                    self.assertIs(relief._close_rows(raw,base,pc),raw)
                    with self.assertRaises(SourceError):
                        relief._close_rows(data[:-1],base,pc)

    def test_close_source_alignment_and_fallback(self):
        import struct
        from collections import Counter
        from unittest.mock import Mock, patch
        def sample(verts, i, side=32):
            if i==1 and side==64:
                return None
            return (0,bytes([i])*(116+side*side//2))
        verts=[dict(position=[1,2,3]),dict(position=[0,4,2]),dict(position=[3,2,1])]
        rows=[(5-i,i,False,(verts,i)) for i in range(3)]
        stats=Counter()
        with patch.object(relief,"near_surface",side_effect=sample):
            data=relief.near_bank(3,142,rows,Mock(),stats)
        self.assertEqual(struct.unpack_from(">I3H",data,2),(3,1,2,3))
        off=2+12+628*3
        self.assertEqual(struct.unpack_from(">I3H",data,off),(2,1,0,2))
        self.assertEqual(len(data),off+12+2164*2+72)
        self.assertEqual(data[-2236:-72],bytes([2])*2164)
        self.assertEqual(struct.unpack_from(">12h",data,len(data)-24),
                         (128,256,384,0,512,256,384,256,128,384,256,128))
        self.assertEqual((stats['near_count'],stats['close_count']),(3,2))

    def test_supplementary_tiles_preserve_existing_indices_and_close_data(self):
        import struct
        from collections import Counter
        from unittest.mock import Mock, patch
        verts = [dict(position=p) for p in [(1,2,3),(0,4,2),(3,2,1)]]
        def sample(points, index, *args, side=32, reference=False):
            if index == 3:
                return None
            return 0, bytes([index])*(116+side*side//2)
        candidates = [(8-i,i,False,(verts,i,None,None,None,None,None,None)) for i in (1,2,3,4)]
        for pc in (5,6):
            for base in (142,144):
                stats = Counter()
                with patch.object(relief,'near_surface',side_effect=sample), patch.object(relief,'_closer_to_source',return_value=True):
                    original = relief.near_bank(pc,base,candidates[:1],Mock(),stats)
                    for free in (0,700):
                        self.assertIs(relief._fill_detail_tail(original,base,candidates,Mock(),
                                                              stats,[None]*pc,free),original)
                    result = relief._fill_detail_tail(original,base,candidates,Mock(),stats,[None]*pc,1402)
                prefix = (-base)%4
                self.assertEqual(struct.unpack_from('>I5H',result,prefix),(3,0,1,2,0,3))
                start = prefix+4+((2*pc+3)&~3)
                self.assertEqual(result[start:start+628],original[start:start+628])
                self.assertEqual(result[start+628:start+1256],bytes([2])*628)
                self.assertEqual(result[start+1256:start+1884],bytes([4])*628)
                offset = start+1884
                self.assertEqual(struct.unpack_from('>I3H',result,offset),(1,1,0,0))
                self.assertEqual(result[offset+12:offset+12+2164+24],original[start+628+8:])
                self.assertEqual(stats['near_count'],3)
                self.assertEqual(stats['supplementary_tiles'],2)
                self.assertLessEqual(len(result)-len(original)+2*(2+36+7),1402)

    def test_source_error_requires_improvement_without_extra_black_area(self):
        def patch(color, width, height):
            return relief.rr.encode_clut4([color]*(width*height),width=width,height=height)[0]
        white = patch(65535,16,8)
        dim = patch(32769,16,8)
        fine = patch(65535,32,32)
        black = patch(32768,32,32)
        high = [(65025,65025,65025)]*4096
        low = [(0,0,0)]*4096
        self.assertTrue(relief._closer_to_source(high,dim,fine))
        self.assertFalse(relief._closer_to_source(high,white,fine))
        self.assertFalse(relief._closer_to_source(low,dim,fine))
        self.assertFalse(relief._closer_to_source(low,dim,black))

    def test_diffuse_uses_mesh_normals_and_unchanged_palette(self):
        verts=[dict(position=pos,normal=(0,0,1)) for pos in [(0,0,0),(3,0,0),(0,3,0)]]
        for side in (32,64):
            data=relief.rr.encode_clut4([0xA468]*(side*side),width=side,height=side)[0]
            result=relief._mesh_diffuse(data,verts,side)
            self.assertEqual(result[14:42],data[2:30])
            self.assertEqual(result[6:14],bytes(8))
            self.assertEqual(result[42:45],bytes([0,0,127]))
            self.assertEqual(relief.RECORD.unpack(result)[:3],(128,128,0))
        verts[1]['normal']=(0,0,0)
        self.assertEqual(relief._mesh_diffuse(data,verts,side),bytes(84))
        verts[1]['position']=(300,0,0)
        self.assertEqual(relief._light_scale(verts),1)
        self.assertEqual(int.from_bytes(relief._light_corners(verts)[6:8],'big'),300*64)
        verts[1]['position']=(1390,0,0)
        self.assertEqual(relief._light_scale(verts),3)
        verts[1]['position']=(32768,0,0)
        with self.assertRaises(SourceError):
            relief._light_corners(verts)

    def test_close_mip_keeps_real_source_level(self):
        base=(256,256,None)
        chain={1:(128,128,None),2:(64,64,None),3:(32,32,None)}
        uv=[(0,0),(1,0),(1,1),(0,1)]
        self.assertEqual(_source_mip(base,chain,uv,patch_size=(64,64)),(1,chain[1]))
        self.assertEqual(_source_mip(base,chain,uv,patch_size=(32,32)),(2,chain[2]))

    def test_lighting_layout_and_missing_dependency(self):
        self.assertEqual(16+relief.LIGHT_BYTES,136)
        self.assertEqual(len(relief._BINDINGS),20)
        self.assertEqual(relief._BINDINGS[12][1], 'super detonation')
        self.assertNotEqual(relief._BINDINGS[14],relief._BINDINGS[15])
        with self.assertRaises(SourceError):
            relief._lamp(None,None,{},0)

"""Source detail blend, UV sampling and installer option contracts."""
from fractions import Fraction
import struct
import hashlib
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock

from installer.cache_reader import SourceError
from installer.gui import InstallerWindow, _prepared_receipt
from installer.relief import _floor_bounds, _floor_order, rr, _terrain_layers, _terrain_pixels


class LitPatchTests(unittest.TestCase):
    def test_shaded_palette_and_normals_fall_back_together(self):
        from installer.relief import _guard_relief
        def tile(front, rest, record):
            palette = struct.pack('>16H',0,0x8000,0x8001,*([0]*13))
            return (palette+bytes([front])+bytes([rest])*511,record)
        before = tile(0x12,0x22,b'original')
        different = tile(0x21,0x22,b'changed')
        same = tile(0x12,0x22,b'new normals')
        self.assertIs(_guard_relief(different, lambda:before),before)
        self.assertIs(_guard_relief(same, lambda:before),same)
        visible = tile(0x22,0x22,b'visible')
        self.assertIs(_guard_relief(visible, lambda:self.fail('unused black slot')),visible)

    def test_threshold_and_endpoints(self):
        from installer.relief import _lit_patch, decode_clut4
        raw = [(0,0,0), (4*255,0,0), (5*205,0,0), (65025,)*3]*32
        tile = _lit_patch(raw,(16,8))
        self.assertEqual(list(decode_clut4(tile,width=16,height=8)),
                         [0x8000,0x8000,0x8001,0xffff]*32)
        self.assertEqual(tile[:2]+tile[30:32],bytes(4))

    def test_lit_palette_bounds_per_texel(self):
        import random
        from installer.relief import _lit_patch, decode_clut4
        rng = random.Random(527)
        def error(word, target):
            return sum((255*rr._expand5((word >> shift)&31)-v)**2
                       for v,shift in zip(target,(0,5,10)))
        for w,h in [(16,8),(32,32),(64,64)]:
            for k in (24,256):
                products = [tuple(rng.randrange(k)*rng.randrange(256) for _ in range(3))
                            for _ in range(w*h)]
                words = [rr._nearest555(tuple(v//255 for v in x)) for x in products]
                encoded,old = rr.encode_clut4(words,width=w,height=h)
                tile = _lit_patch(products,(w,h))
                self.assertEqual(tile,_lit_patch(products,(w,h)))
                self.assertEqual(len(tile),len(encoded))
                new = decode_clut4(tile,width=w,height=h)
                for a,b,t in zip(old,new,products):
                    self.assertTrue(b & 0x8000)
                    self.assertFalse(b==0x8000 and a!=0x8000)
                    self.assertLessEqual(error(b,t),error(a,t))

    def test_invalid_products(self):
        from installer.relief import _lit_patch
        for x in ([(-1,0,0)]*128,[(0,0,65026)]*128,[(0,0,0)]*127):
            with self.assertRaises(SourceError):
                _lit_patch(x,(16,8))


class ShoreWaveTests(unittest.TestCase):
    def test_receiver_inverse(self):
        import numpy as np
        from installer.relief import _bed_coordinates
        rng = np.random.default_rng(403)
        u,v = rng.uniform(.001,.999,(2,128,1))
        for verts in (((0,1),(2,0),(1,3)), ((0,0),(2,1),(2,3),(0,1)), ((0,0),(1,2),(4,2),(2,0))):
            corners = np.array(verts)
            a,b,c,d = corners[[0,1,2,-1]]
            points = (a*(1-u)+u*b)*(1-v) + (d*(1-u)+u*c)*v
            ok,s,t = _bed_coordinates(np.vstack([points,[7,7]]),corners)
            self.assertTrue(ok[:-1].all())
            self.assertFalse(ok[-1])
            np.testing.assert_allclose(s[:-1],u[:,0],atol=1e-8)
            np.testing.assert_allclose(t[:-1],v[:,0],atol=1e-8)
        self.assertIsNone(_bed_coordinates(points, np.zeros((3,2))))

    def test_source_alpha_and_cutout(self):
        import numpy as np
        from installer.relief import _wave_composite
        previous = np.array([0,0x8001,0x8002,0x8003,0x8004])
        background = np.array([0x801f,0,0x801f,0x801f,0x801f])
        rgba = np.array([[0,1,0,a] for a in (1,1,0,.5,1)])
        result, mask = _wave_composite(previous, rgba, background)
        self.assertEqual(result.tolist(),[0,0x8001,0x801f,0x8210,0x83e0])
        self.assertEqual(mask.tolist(),[False,False,True,True,True])

    def test_wave_stage_offset_and_coverage(self):
        import numpy as np
        from installer.relief import _wave_rgba
        def stage(values, offset=0):
            return ((1,2,bytes(values)), None, 1., None), np.array([0.,offset])
        white = stage([255]*8)
        clear = stage([0]*8)
        offset = stage([0,0,255,255,255,0,0,255], .5)
        uv = np.array([[.5,.25]]*3)
        rgba = _wave_rgba(uv, [white,clear,offset,white])
        np.testing.assert_array_equal(rgba, np.tile([1,0,0,1],(128,1)))
        self.assertFalse(_wave_rgba(uv, [clear,white,white,white]).any())



class WaterSamplingTests(unittest.TestCase):
    def test_ripple_origins_weights_and_tiling(self):
        import numpy as np
        from installer.relief import _water_normals
        tile = (2, 1, bytes((20, 80, 128, 255, 220, 160, 128, 255)))
        # Fixed texel centers at a repeat above the older six-tile cap.
        uv = np.asarray([(0.25 / 50, .5)] * 3)
        layers = [(1, (0, 0), 50, tile, {}), (3, (.5, 0), 50, tile, {})]
        actual = _water_normals(uv, (1, 1), layers)
        np.testing.assert_allclose(actual, [[170, 140, 128]])

    def test_ripple_filter_at_large_footprints(self):
        import numpy as np
        from installer.relief import _ocean_mips, _water_normals
        tile = (2, 2, bytes((12, 40, 160, 255, 240, 200, 180, 255)) * 2)
        uv = np.asarray([(0, 0), (1, 0), (1, 1), (0, 1)])
        layers = [(1, (0, .5), 50, tile, _ocean_mips(tile))]
        actual = _water_normals(uv, (1, 1), layers)
        np.testing.assert_allclose(actual, [[126, 120, 170]])


class SourceAreaTests(unittest.TestCase):
    def test_wrapped_color_and_weight(self):
        from installer.relief import _area_pixels
        pixels = bytes([0, 24, 64, 255, 200, 128, 192, 1])*8
        uv = [(-1, 0), (0, 0), (0, 1), (-1, 1)]
        self.assertEqual(_area_pixels((8, 2, pixels), uv, (1, 2)), [[100, 76, 128, 128]]*2)
        self.assertEqual(_area_pixels((8, 2, pixels), uv, (8, 2))[1], [200, 128, 192, 1])
        with self.assertRaises(SourceError):
            _area_pixels((8, 2, pixels[:-1]), uv, (8, 2))

    def test_collapsed_corner_matches_triangle(self):
        from installer.relief import _area_pixels
        plane = (8, 8, bytes(range(256)))
        uv = [(0, 0), (2, 0), (1, 1)]
        self.assertEqual(_area_pixels(plane, uv, (16, 8)), _area_pixels(plane, uv + [uv[-1]], (16, 8)))

    def test_identity_gate_precedes_filter(self):
        from installer.relief import near_surface
        base = (32, 1, bytes([0, 0, 0, 255, 248, 248, 248, 255])*16)
        light = (1, 1, bytes([255]*4))
        uv = [(0, 0), (1, 0), (1, 1), (0, 1)]
        verts = [dict(uv=k) for k in uv]
        baseline = rr.encode_clut4([rr._nearest555((248,)*3)]*128, width=16, height=8)[0]
        def sample(reference, chain, enabled):
            return near_surface(verts, base, light, chain, uv, reference, None, None, enabled, side=16)
        levels = {1: (16, 1, bytes([124]*64))}
        self.assertIsNone(sample(bytes(96), levels, True))
        self.assertEqual(sample(baseline, None, True)[1], baseline)
        self.assertEqual(sample(baseline, levels, False)[1], baseline)
        result = sample(baseline, levels, True)[1]
        self.assertEqual(set(rr.decode_clut4(result, width=16, height=8)), {rr._nearest555((124,)*3)})


class MountedLightTests(unittest.TestCase):
    def test_follow_actual_mount_and_selected_trigger(self):
        from unittest.mock import patch
        from types import SimpleNamespace
        from installer import relief
        reader = Mock()
        reader.tag.return_value = SimpleNamespace(group_name="proj", name="attached", datum=31)
        tags = {("mount", "vehi"): SimpleNamespace(address=1),
                ("gun", "weap"): SimpleNamespace(address=2, datum=21, name="gun")}
        def block(reader, defs, address, layout, field):
            return {"weapons": (1, 100, 16, "mount"),
                    "triggers": (2, 200, 32, "trigger")}[field]
        def offsets(defs, layout):
            return {"weapon": (4,), "projectile": (8,)}
        def get(index):
            return relief._trigger_source(reader, None, tags, "gun", index, "mount")
        with patch.object(relief, "_block", block), patch.object(relief, "fields", offsets), \
                patch.object(relief, "_dependency", side_effect=lambda reader, at: {104:21, 240:31}[at]):
            self.assertEqual(get(1)["projectile_datum"], 31)
            reader.tag.assert_called_once_with(31)
            reader.tag.return_value = None
            with self.assertRaises(SourceError):
                get(1)
            with self.assertRaises(SourceError):
                get(2)
            tags["gun", "weap"].datum = 22
            with self.assertRaises(SourceError):
                get(1)

    def test_missing_donor_or_mount_is_rejected(self):
        from unittest.mock import patch
        from types import SimpleNamespace
        from installer import relief
        reader = SimpleNamespace(header={"version": 5}, tags=[])
        def light(reader, definitions, tags, slot, binding):
            return bytes([slot])*6, {"slot": slot}
        with patch.object(relief, "_lamp", light):
            with self.assertRaises(SourceError):
                relief._extra_lights(reader, None, None)
            with patch.object(relief, "_trigger_source", side_effect=SourceError("INTEGRITY", "missing")):
                with self.assertRaises(SourceError):
                    relief._extra_lights(reader, None, (bytes(6), {"slot":22}))


class HighlightFiltering(unittest.TestCase):
    def test_constant_direction_and_non_square_grid(self):
        from installer.relief import _highlight_normals, np
        world = np.tile([0.6, 0.0, 0.8], (128, 1))
        self.assertTrue(np.allclose(_highlight_normals(world, (16, 8)), world))

    def test_directional_outlier_stays_local(self):
        from installer.relief import _highlight_normals, np
        world = np.tile([0.0, 0.0, 1.0], (16, 1))
        world[0] = [1.0, 0.0, 0.0]
        out = _highlight_normals(world, (4, 4))
        self.assertTrue(np.array_equal(out[0], [9/16, 0, 7/16]))
        self.assertTrue(np.array_equal(out[5], [1/16, 0, 15/16]))
        self.assertLess(np.linalg.norm(out[0]), 1)
        self.assertTrue(np.array_equal(out[[3, 12, 15]], world[[3, 12, 15]]))
        self.assertTrue(np.array_equal(world[0], [1, 0, 0]))


class FloorOrdering(unittest.TestCase):
    def test_interior_and_rounding(self):
        unit = 8192
        quad = [(x * unit, y * unit, -unit - 1) for x, y in
                [(-4, -3), (-4, 3), (4, 3), (4, -3)]]
        self.assertEqual(_floor_bounds(quad), (-3, -2, 3, 2, -1))
        self.assertIsNone(_floor_bounds(quad[::-1]))
        self.assertIsNone(_floor_bounds(quad[:3]))
        self.assertIsNone(_floor_bounds(quad[:3] + [(4 * unit, -3 * unit, -unit)]))
        self.assertIsNone(_floor_bounds([(x, y, 32768 * unit) for x, y, _ in quad]))

    def test_only_unique_opaque_floor_and_fully_covered_children(self):
        def rect(radius, z):
            return [(x * radius, -z, y * radius) for x, y in
                    [(-1, -1), (-1, 1), (1, 1), (1, -1)]]
        vertices = (rect(8, 0) + rect(4, -1) + rect(8, -1) + rect(4, 0) + rect(4, 1))
        page = rr.GEOMETRY_HEADER.pack(b'HCGP', 4, 0, 0, 5, 20, 12, rr.RUNTIME_QUAD.size)
        page += b''.join(struct.pack('>3i', *(8192 * c for c in v)) for v in vertices)
        page += b''.join(rr.RUNTIME_QUAD.pack(*range(4*i, 4*i+4), 0, i) for i in range(5))
        header = rr.INDEX_HEADER.pack(b'', *([0]*8 + [1] + [0]*5), b'')
        entry = rr.INDEX_ENTRY.pack(rr.PROJECTION, 0, 0, 5, len(header) + rr.INDEX_ENTRY.size,
                                    len(page), *([0]*10))

        def table(pixels=b'\x11'*64, near=(0,), refs=(0, 1, 2, 3, 4)):
            return _floor_order(header + entry + page, [0, 5], refs,
                                [bytes(32) + pixels]*5, near, Mock())
        self.assertEqual(table(), struct.pack('>HH5h4H', 1, 1, -7, -7, 7, 7, 0, 0, 0, 1, 1))
        self.assertEqual(table(near=()), bytes(4))
        self.assertEqual(table(refs=(0, 1, 1, 3, 4)), bytes(4))
        self.assertEqual(table(refs=(0, 1, 0, 3, 4)), bytes(4))
        for hole in (b'\x10', b'\x01'):
            self.assertEqual(table(b'\x11'*63 + hole), bytes(4))


class TerrainContracts(unittest.TestCase):
    def test_base_alpha_selects_the_authored_detail(self):
        uv=[(Fraction(u),Fraction(v)) for u,v in [(0,0),(1,0),(1,1),(0,1)]]
        primary=((1,1,bytes([255,0,0,255])),None,Fraction(1),1)
        secondary=((1,1,bytes([0,255,0,255])),None,Fraction(1),2)
        base=[(150,100,100,255),(100,100,100,0),(100,100,100,128)]
        self.assertEqual(_terrain_pixels(base,uv,(3,1),(primary,secondary)),
                         [[255,0,0],[0,200,0],[100,100,0]])

    def test_detail_scale_wrap_and_center(self):
        uv=[(Fraction(u),Fraction(v)) for u,v in [(0,0),(1,0),(1,1)]]
        plane=(2,1,bytes([255,255,255,0,0,0,0,0]))
        primary=(plane,None,Fraction(4),1)
        self.assertEqual(_terrain_pixels([(100,100,100,255)]*4,uv,(4,1),(primary,primary)),
                         [[200]*3,[0]*3,[200]*3,[0]*3])

    def test_retained_level_for_large_footprint(self):
        uv=[(Fraction(u),Fraction(v)) for u,v in [(0,0),(1,0),(1,1),(0,1)]]
        fine=(4,4,bytes([255,0,0,255])*16)
        coarse=(1,1,bytes([0,255,0,255]))
        layer=(fine,{2:coarse},Fraction(1),1)
        base=[(100,100,100,255)]
        self.assertEqual(_terrain_pixels(base,uv,(1,1),(layer,layer)),[[0,200,0]])
        self.assertEqual(_terrain_pixels(base*4,uv,(2,2),(layer,layer)),[[100,100,0]]*4)

    def test_unsupported_and_missing_layers_keep_base(self):
        fields={'shader environment type':1,'detail map function':0,'diffuse flags':0,
                'primary detail map':1,'primary detail map scale':2.0,
                'secondary detail map':2,'secondary detail map scale':4.0}
        def read(k,fmt):
            return (fields[k],)
        planes={(1,0):object(),(2,0):object()}
        self.assertEqual(len(_terrain_layers(read,planes,{})),2)
        for field,value in [('diffuse flags',1),('shader environment type',0),
                            ('detail map function',2),('primary detail map scale',float('nan')),
                            ('secondary detail map',0xffffffff)]:
            saved=fields[field]
            fields[field]=value
            self.assertIsNone(_terrain_layers(read,planes,{}))
            fields[field]=saved

    def test_mode_change_and_prepared_data_binding(self):
        gui=Mock()
        gui.terrain.get.return_value=True
        InstallerWindow.terrain_changed(gui)
        gui.relief.set.assert_called_once_with("near32")
        gui.texture_mode_changed.assert_called_once()
        gui.relief.get.return_value="live"
        InstallerWindow.texture_mode_changed(gui)
        gui.terrain.set.assert_called_once_with(False)
        private=Path(__file__).resolve().parents[1]/".private"
        private.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=private) as tmp:
            out=Path(tmp)
            result=dict(reports={"relief/MANIFEST.json":"f"*64},source_mips=True,
                        near32=True,terrain_detail=True)
            data=json.dumps(result).encode()
            (out/"GAME_DATA.json").write_bytes(data)
            self.assertEqual(_prepared_receipt(out,result,True,True,True,True),
                             hashlib.sha256(data).hexdigest())
            with self.assertRaises(SourceError):
                _prepared_receipt(out,result,True,True,True)

    def test_priority_uses_bounds_and_preserves_tile_inputs(self):
        from installer.relief import _priority_order
        def patch(offset, up, number):
            points = [(offset, 0, 0), (offset + 1, 0, 0), (offset, 1, 0)]
            return (1.0, number, up, ([{'position': p} for p in points],))
        rows = [patch(0, False, 7), patch(2, True, 3), patch(0, True, 1)]
        budget = Mock()
        ranked = _priority_order(rows, [(0, 0, 0)], budget)
        self.assertEqual([r[0] for r in ranked], [1.0, 0.4, 2.0])
        self.assertEqual([r[1:] for r in ranked], [r[1:] for r in rows])
        self.assertEqual(_priority_order([], [(0, 0, 0)], budget), [])
        budget.check.assert_called_once()
        with self.assertRaises(SourceError):
            _priority_order([patch(float('nan'), False, 8)], [(0, 0, 0)], budget)

    def test_priority_input_limits_and_cancellation(self):
        from installer.relief import _gameplay_points
        from unittest.mock import patch
        import struct
        reader = Mock()
        budget = Mock()
        with patch('installer.relief._block', return_value=(4097, 1, 12, 'group')):
            with self.assertRaises(SourceError):
                _gameplay_points(reader, Mock(), budget, {})
        with patch('installer.relief._block', return_value=(1, 1, 12, 'group')), \
                patch('installer.relief.fields', return_value={'position': (0, None)}):
            reader.read.return_value = struct.pack('<3f', 0, 0, float('inf'))
            with self.assertRaises(SourceError):
                _gameplay_points(reader, Mock(), budget, {})
            reader.read.return_value = struct.pack('<3f', 0, 0, 0)
            budget.check.side_effect = InterruptedError()
            with self.assertRaises(InterruptedError):
                _gameplay_points(reader, Mock(), budget, {})

    def test_priority_is_independent_of_terrain_blend(self):
        gui = Mock()
        gui.priority.get.return_value = True
        InstallerWindow.priority_changed(gui)
        gui.relief.set.assert_called_once_with("near32")
        gui.terrain.set.assert_not_called()
        gui.relief.get.return_value = "standard"
        InstallerWindow.texture_mode_changed(gui)
        gui.priority.set.assert_called_once_with(False)
        private = Path(__file__).resolve().parents[1] / ".private"
        private.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=private) as tmp:
            out = Path(tmp)
            result = dict(reports={"relief/MANIFEST.json": "f" * 64}, source_mips=True,
                          near32=True, placement_priority=True)
            data = json.dumps(result).encode()
            (out / "GAME_DATA.json").write_bytes(data)
            self.assertEqual(_prepared_receipt(out, result, True, True, True, False, True),
                             hashlib.sha256(data).hexdigest())
            with self.assertRaises(SourceError):
                _prepared_receipt(out, result, True, True, True, False, False)

    def test_normal_mip_footprint_and_invalid_fallback(self):
        from installer import relief as r
        from installer import render_runtime as rr
        from collections import Counter
        # Four texture repeats cover this test quad. The coarse source is
        # flat, while the base normal tilts to the right.
        coords = [(Fraction(x), Fraction(y)) for x, y in ((0,0),(4,0),(4,4),(0,4))]
        vs = [dict(position=(float(x), float(y), 0), tangent=(1,0,0), binormal=(0,1,0),
                   normal=(0,0,1)) for x,y in coords]
        normal = (16, 8, bytes([204,128,230,255])*128)
        flat = (4, 2, bytes([128,128,255,255])*8)
        invalid = (4, 2, bytes([128,128,128,255])*8)
        patch = rr.encode_clut4([0xC210]*128, width=16, height=8)[0]
        def sample(chain):
            stats = Counter()
            value = r.patch_record(patch, vs, coords, normal, [], 1, [], stats, chain)
            self.assertIsNotNone(value)
            return value[1], stats['filtered_normals']
        old, count = sample(None)
        self.assertEqual(count, 0)
        self.assertEqual(sample({2: invalid}), (old, 0))
        filtered, count = sample({2: flat})
        self.assertEqual(count, 1)
        self.assertEqual(old[:42], filtered[:42])
        self.assertGreater(old[42], 64)
        self.assertLessEqual(filtered[42], 1)
        self.assertEqual(filtered[44], 127)

    def test_filtered_sampling_and_palette_follow_byte_check(self):
        from installer import relief as r
        from installer import render_runtime as rr
        # Two adjacent light values, white base and coordinates spanning
        # both texel centers. Cover a quad and a collapsed fourth corner.
        zero, one = Fraction(0), Fraction(1)
        base = (1, 1, bytes([255, 255, 255, 255]))
        light = (2, 1, bytes([0, 0, 0, 255, 255, 255, 255, 255]))
        for count, sampler in [(3, rr._pixels), (4, rr._quad_pixels)]:
            coords = [(zero, zero), (one, zero), (one, one), (zero, one)][:count]
            verts = [dict(uv=uv) for uv in coords]
            def encoded(linear):
                samples = sampler(light, coords, wrap=False, linear=linear)
                return rr.encode_clut4([rr._nearest555(c[:3]) for c in samples],
                                       width=16, height=8)[0]
            old = encoded(False)
            smooth = encoded(True)
            self.assertNotEqual(old, smooth)
            args = (verts, base, light, None, coords, old, None)
            self.assertEqual(r.near_surface(*args, side=16)[1], old)
            # The white base preserves every source sample exactly before
            # palette reduction. Independently select the closest gray in
            # the filtered palette and preserve the old index on ties.
            palette = struct.unpack(">16H", smooth[:32])
            indices = [i for byte in smooth[32:] for i in (byte >> 4, byte & 15)]
            samples = sampler(light, coords, wrap=False, linear=True)
            for j, (prior, target) in enumerate(zip(indices, samples)):
                def cost(index):
                    return sum((rr._expand5((palette[index] >> shift) & 31)-value)**2
                               for shift, value in zip((0, 5, 10), target[:3]))
                allowed = [i for i in range(1, 15) if palette[i] and
                           (palette[i] != 0x8000 or palette[prior] == 0x8000)]
                indices[j] = min([prior]+allowed, key=cost)
            expected = smooth[:32]+bytes((a << 4) | b for a,b in zip(indices[::2],indices[1::2]))
            self.assertEqual(r.near_surface(*args, side=16, filter_lightmaps=True)[1], expected)
            self.assertIsNone(r.near_surface(verts, base, light, None, coords, smooth, None,
                                              side=16, filter_lightmaps=True))
            self.assertEqual(set(r.decode_clut4(old,width=16,height=8)), {32768, 65535})

    def test_filtered_lightmap_mode_binding(self):
        gui = Mock()
        gui.filter_lightmaps.get.return_value = True
        InstallerWindow.lightmap_filter_changed(gui)
        gui.relief.set.assert_called_once_with("near32")
        gui.terrain.set.assert_not_called()
        gui.priority.set.assert_not_called()
        gui.relief.get.return_value = "standard"
        InstallerWindow.texture_mode_changed(gui)
        gui.filter_lightmaps.set.assert_called_once_with(False)
        private = Path(__file__).resolve().parents[1] / ".private"
        private.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=private) as tmp:
            out = Path(tmp)
            result = dict(reports={"relief/MANIFEST.json": "f" * 64}, source_mips=True,
                          near32=True, filter_lightmaps=True)
            data = json.dumps(result).encode()
            (out / "GAME_DATA.json").write_bytes(data)
            self.assertEqual(_prepared_receipt(out, result, True, True, True, filter_lightmaps=True),
                             hashlib.sha256(data).hexdigest())
            with self.assertRaises(SourceError):
                _prepared_receipt(out, result, True, True, True)

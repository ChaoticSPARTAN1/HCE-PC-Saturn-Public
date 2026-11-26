"""Unit tests for deterministic BSP quad-merging, bilinear quad baking, and HCGP v4."""
from dataclasses import dataclass
from fractions import Fraction
import math
import struct
import unittest
import zlib

from installer.cache_reader import Budget, SourceError
from installer.map_runtime import (
    GEOMETRY,
    GEOMETRY_HEADER,
    INDEX_ENTRY,
    INDEX_HEADER,
    PORTALS,
    PORTALS_HEADER,
    PROJECTION,
    RUNTIME_QUAD,
    RUNTIME_TRIANGLE,
    Page,
    _encode_portals,
    _map_bank,
    _projection_pages,
)
from installer.quad_merge import plan_bsp_quads
from installer.render_runtime import (
    HEIGHT,
    NO_PATCH,
    WIDTH,
    _map_quad_plans,
    _pixels,
    _quad_pixels,
    _surface_patches,
)
from installer.source_pack import fixed
from installer.source_surface_cache import decode_clut4
from installer.source_visibility import VisibilityTable


def _make_bsp(vertices, surfaces, *, lightmap_uvs=None, clusters=None):
    material = {
        "index": 0,
        "first_surface": 0,
        "surface_count": len(surfaces),
        "shader_datum": 0x3001,
        "lightmap": 0,
        "vertices": [{"position": list(pos), "uv": list(uv)} for pos, uv in vertices],
    }
    if lightmap_uvs is not None:
        material["lightmap_vertices"] = [{"uv": list(uv)} for uv in lightmap_uvs]
    bsp = {
        "index": 0,
        "lightmaps_bitmap_datum": 0x1003,
        "lightmaps": [{"bitmap_index": 0}],
        "surfaces": [list(tri) for tri in surfaces],
        "surface_material": [0] * len(surfaces),
        "materials": [material],
    }
    if clusters is not None:
        bsp["clusters"] = clusters
    return bsp


def _normal3(p0, p1, p2):
    ax, ay, az = p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]
    bx, by, bz = p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]
    cx, cy, cz = ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx
    length = math.sqrt(cx * cx + cy * cy + cz * cz)
    return (cx / length, cy / length, cz / length)


def _dot3(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


@dataclass(frozen=True)
class _FakeTag:
    datum: int
    group_name: str
    address: int
    name: str


class _FakeReader:
    def __init__(self, tags, memory):
        self._tags = {t.datum: t for t in tags}
        self._memory = memory

    def tag(self, datum):
        return self._tags.get(datum)

    def read(self, address, size):
        return self._memory[address:address + size]


class _FakeDefinitions:
    def __init__(self):
        self.structs = {
            "ShaderEnvironment": {
                "type": "struct",
                "name": "ShaderEnvironment",
                "fields": [
                    {"name": "shader environment flags", "type": "uint16", "size": 2},
                    {"name": "shader environment type", "type": "uint16", "size": 2},
                    {"name": "base map", "type": "TagDependency", "size": 16},
                    {"name": "detail map function", "type": "uint16", "size": 2},
                    {"name": "micro detail map function", "type": "uint16", "size": 2},
                    {"name": "primary detail map", "type": "TagDependency", "size": 16},
                    {"name": "secondary detail map", "type": "TagDependency", "size": 16},
                    {"name": "micro detail map", "type": "TagDependency", "size": 16},
                ],
            }
        }

    def fields(self, name):
        from installer.tag_layouts import LayoutField

        out = []
        offset = 0
        for f in self.structs[name]["fields"]:
            out.append((offset, LayoutField(f["name"], f["type"], "primitive", f["size"], 1, None, f)))
            offset += f["size"]
        return out


def _senv_bytes(base_datum=0x1001):
    buf = bytearray()
    buf += struct.pack("<HH", 0, 0)
    buf += struct.pack("<12xI", base_datum)
    buf += struct.pack("<HH", 0, 0)
    for _ in range(3):
        buf += struct.pack("<12xI", 0xFFFFFFFF)
    return bytes(buf)


class QuadMergeTests(unittest.TestCase):
    def test_flat_rectangle_merges_and_preserves_ccw_winding_all_rotations(self):
        # Unit square in XY plane (CCW normal = +Z):
        # 0=(0,0,0), 1=(1,0,0), 2=(1,1,0), 3=(0,1,0)
        verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((1.0, 1.0, 0.0), (1.0, 1.0)),
            ((0.0, 1.0, 0.0), (0.0, 1.0)),
        ]
        # Test all cyclic rotations of both triangles sharing diagonal (0, 2)
        base_t0 = (0, 1, 2)
        base_t1 = (0, 2, 3)
        for r0 in range(3):
            for r1 in range(3):
                t0 = base_t0[r0:] + base_t0[:r0]
                t1 = base_t1[r1:] + base_t1[:r1]
                bsp = _make_bsp(verts, [t0, t1])
                plan = plan_bsp_quads(bsp, [(0, 2)])
                self.assertEqual(plan.emitted_primitives, 1)
                self.assertEqual(plan.merged_quads, 1)
                self.assertEqual(plan.absorbed, frozenset({1}))
                prim = plan.by_surface[0]
                self.assertTrue(prim.is_quad)
                self.assertEqual(prim.absorbed, 1)
                a, b, c, d = prim.vertices
                pos = [v[0] for v in verts]
                # Both half-triangles (a,b,c) and (a,c,d) must preserve +Z CCW normal.
                self.assertGreater(_dot3(_normal3(pos[a], pos[b], pos[c]), (0.0, 0.0, 1.0)), 0.9999)
                self.assertGreater(_dot3(_normal3(pos[a], pos[c], pos[d]), (0.0, 0.0, 1.0)), 0.9999)
                self.assertEqual({a, b, c, d}, {0, 1, 2, 3})

    def test_split_seam_vertices_merge_when_uvs_agree_and_reject_when_uvs_differ(self):
        # Duplicate vertices 4 and 5 at positions of 0 and 2 with matching UVs -> merges!
        verts_ok = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((1.0, 1.0, 0.0), (1.0, 1.0)),
            ((0.0, 1.0, 0.0), (0.0, 1.0)),
            ((0.0, 0.0, 0.0), (0.0002, 0.0)),
            ((1.0, 1.0, 0.0), (1.0, 0.9998)),
        ]
        plan_ok = plan_bsp_quads(_make_bsp(verts_ok, [(0, 1, 2), (4, 5, 3)]), [(0, 2)])
        self.assertEqual(plan_ok.merged_quads, 1)

        # Seam UV jump > 1e-3 -> MUST NOT merge!
        verts_bad = list(verts_ok)
        verts_bad[4] = ((0.0, 0.0, 0.0), (0.5, 0.0))
        plan_bad = plan_bsp_quads(_make_bsp(verts_bad, [(0, 1, 2), (4, 5, 3)]), [(0, 2)])
        self.assertEqual(plan_bad.merged_quads, 0)
        self.assertEqual(plan_bad.emitted_primitives, 2)

    def test_folded_mirrored_uv_rejected(self):
        # Physically flat square, but vertex 3 mirrors vertex 1's UV across diagonal!
        verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((1.0, 1.0, 0.0), (1.0, 1.0)),
            ((0.0, 1.0, 0.0), (1.0, 0.0)),  # mirrored UV!
        ]
        plan = plan_bsp_quads(_make_bsp(verts, [(0, 1, 2), (0, 2, 3)]), [(0, 2)])
        self.assertEqual(plan.merged_quads, 0)

    def test_convexity_rejects_concave_reflex_and_bowtie_pairs(self):
        # Concave dart: 0=(0,0), 1=(2,0), 2=(0.4,0.4), 3=(0,2)
        # Shared edge (0,2): tri0=(0,1,2) CCW (+Z), tri1=(0,2,3) CCW (+Z), reflex at vertex 2!
        concave_verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((2.0, 0.0, 0.0), (2.0, 0.0)),
            ((0.4, 0.4, 0.0), (0.4, 0.4)),
            ((0.0, 2.0, 0.0), (0.0, 2.0)),
        ]
        plan = plan_bsp_quads(_make_bsp(concave_verts, [(0, 1, 2), (0, 2, 3)]), [(0, 2)])
        self.assertEqual(plan.merged_quads, 0)
        self.assertEqual(plan.emitted_primitives, 2)

        # Bowtie / folded overlapping pair: vertex 3 placed on same side of diagonal as vertex 1
        bowtie_verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((1.0, 1.0, 0.0), (1.0, 1.0)),
            ((0.8, 0.2, 0.0), (0.8, 0.2)),
        ]
        plan_bt = plan_bsp_quads(_make_bsp(bowtie_verts, [(0, 1, 2), (0, 2, 3)]), [(0, 2)])
        self.assertEqual(plan_bt.merged_quads, 0)

    def test_dihedral_threshold_accepts_gentle_slope_rejects_sharp_bend(self):
        def hinged(angle_deg):
            rad = math.radians(angle_deg)
            return [
                ((0.0, 0.0, 0.0), (0.0, 0.0)),
                ((1.0, 0.5, 0.0), (1.0, 0.5)),
                ((0.0, 1.0, 0.0), (0.0, 1.0)),
                ((-math.cos(rad), 0.5, math.sin(rad)), (-1.0, 0.5)),
            ]

        # Shared edge (0, 2): tri0=(0,1,2), tri1=(0,2,3)
        # DEFAULT_MIN_NORMAL_DOT = 0.9999 (~0.81 deg): 0.5 deg merges, 2.0 deg & 5.0 deg reject!
        gentle = plan_bsp_quads(_make_bsp(hinged(0.5), [(0, 1, 2), (0, 2, 3)]), [(0, 2)])
        self.assertEqual(gentle.merged_quads, 1)

        grazing = plan_bsp_quads(_make_bsp(hinged(2.0), [(0, 1, 2), (0, 2, 3)]), [(0, 2)])
        self.assertEqual(grazing.merged_quads, 0)

        sharp = plan_bsp_quads(_make_bsp(hinged(5.0), [(0, 1, 2), (0, 2, 3)]), [(0, 2)])
        self.assertEqual(sharp.merged_quads, 0)

    def test_max_edge_length_caps_large_architectural_quads(self):
        # 6x2 wu vertical wall (|nz| < 0.5): exceeds default 4.0 wu cap -> stays 2 triangles
        big_wall = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((6.0, 0.0, 0.0), (6.0, 0.0)),
            ((6.0, 0.0, 2.0), (6.0, 2.0)),
            ((0.0, 0.0, 2.0), (0.0, 2.0)),
        ]
        big_bsp = _make_bsp(big_wall, [(0, 1, 2), (0, 2, 3)])
        self.assertEqual(plan_bsp_quads(big_bsp, [(0, 2)]).merged_quads, 0)
        self.assertEqual(plan_bsp_quads(big_bsp, [(0, 2)], max_edge_length=8.0).merged_quads, 1)

        # 6x2 wu flat floor/terrain (|nz| >= 0.5): stays merged to preserve outdoor quad budget
        flat_floor = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((6.0, 0.0, 0.0), (6.0, 0.0)),
            ((6.0, 2.0, 0.0), (6.0, 2.0)),
            ((0.0, 2.0, 0.0), (0.0, 2.0)),
        ]
        self.assertEqual(plan_bsp_quads(_make_bsp(flat_floor, [(0, 1, 2), (0, 2, 3)]), [(0, 2)]).merged_quads, 1)

        # 3.5x2 wu vertical wall: within default 4.0 wu cap -> merges cleanly
        ok_wall = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((3.5, 0.0, 0.0), (3.5, 0.0)),
            ((3.5, 0.0, 2.0), (3.5, 2.0)),
            ((0.0, 0.0, 2.0), (0.0, 2.0)),
        ]
        self.assertEqual(plan_bsp_quads(_make_bsp(ok_wall, [(0, 1, 2), (0, 2, 3)]), [(0, 2)]).merged_quads, 1)

    def test_hcpt_portal_section_encoding_and_empty_omission(self):
        empty_rec = {"bsp": 0, "clusters": [{"portal_indices": []}], "portals": []}
        self.assertIsNone(_encode_portals(empty_rec))

        rec = {
            "bsp": 0,
            "clusters": [{"portal_indices": [0]}, {"portal_indices": [0]}],
            "portals": [{
                "front": 0,
                "back": 1,
                "vertices": [(1.0, 2.0, -3.0), (2.5, 2.0, -3.0), (2.5, 2.0, -1.0)],
            }],
        }
        page = _encode_portals(rec)
        self.assertIsNotNone(page)
        self.assertEqual((page.kind, page.bsp, page.first, page.count), (PORTALS, 0, 0, 1))
        magic, ver, bsp_id, ccnt, pcnt, vcnt, icnt = PORTALS_HEADER.unpack_from(page.payload, 0)
        self.assertEqual((magic, ver, bsp_id, ccnt, pcnt, vcnt, icnt), (b"HCPT", 1, 0, 2, 1, 3, 2))
        self.assertEqual(len(page.payload), 28 + ccnt * 4 + pcnt * 8 + icnt * 2 + vcnt * 6)
        # First vertex (x=1, y=2, z=-3) -> Saturn native Jo (x*16=16, -z*16=48, y*16=32)
        v0 = struct.unpack_from(">3h", page.payload, 28 + ccnt * 4 + pcnt * 8 + icnt * 2)
        self.assertEqual(v0, (16, 48, 32))

    def test_pvs_cluster_and_page_boundary_isolation(self):
        verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((1.0, 1.0, 0.0), (1.0, 1.0)),
            ((0.0, 1.0, 0.0), (0.0, 1.0)),
        ]
        bsp = _make_bsp(verts, [(0, 1, 2), (0, 2, 3)])

        # Different PVS clusters -> MUST NOT merge
        vis_diff = VisibilityTable(
            bsp=0, surface_count=2, rows=(3, 3), members=((0,), (1,)),
            leaf_clusters=(0, 1), nodes=(), planes=(), always_surfaces=(),
        )
        self.assertEqual(plan_bsp_quads(bsp, [(0, 2)], visibility=vis_diff).merged_quads, 0)

        # Identical multi-cluster set {0, 1} -> merges cleanly!
        vis_same = VisibilityTable(
            bsp=0, surface_count=2, rows=(3, 3), members=((0, 1), (0, 1)),
            leaf_clusters=(0, 1), nodes=(), planes=(), always_surfaces=(),
        )
        self.assertEqual(plan_bsp_quads(bsp, [(0, 2)], visibility=vis_same).merged_quads, 1)

        # Separate geometry pages [0, 1) and [1, 2) -> MUST NOT merge across page boundary!
        self.assertEqual(plan_bsp_quads(bsp, [(0, 1), (1, 1)], visibility=vis_same).merged_quads, 0)

    def test_four_triangle_strip_pairs_into_two_quads_deterministically(self):
        # 2x1 grid split into 4 triangles along alternating diagonals -> must pair into 2 quads!
        verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((2.0, 0.0, 0.0), (2.0, 0.0)),
            ((0.0, 1.0, 0.0), (0.0, 1.0)),
            ((1.0, 1.0, 0.0), (1.0, 1.0)),
            ((2.0, 1.0, 0.0), (2.0, 1.0)),
        ]
        # Strip: T0=(0,1,3), T1=(1,4,3), T2=(1,2,4), T3=(2,5,4)
        tris = [(0, 1, 3), (1, 4, 3), (1, 2, 4), (2, 5, 4)]
        bsp = _make_bsp(verts, tris)
        p1 = plan_bsp_quads(bsp, [(0, 4)])
        p2 = plan_bsp_quads(bsp, [(0, 4)])
        self.assertEqual(p1, p2)
        self.assertEqual(p1.merged_quads, 2)
        self.assertEqual(p1.emitted_primitives, 2)
        emitted_surfaces = [prim.surface for prim in p1.primitives_by_page[0]]
        self.assertEqual(emitted_surfaces, sorted(emitted_surfaces))

    def test_micro_sliver_pruning_and_non_empty_page_guard(self):
        # Triangle 0: real unit triangle; Triangle 1: collinear zero-altitude sliver
        verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((0.0, 1.0, 0.0), (0.0, 1.0)),
            ((2.0, 0.0, 0.0), (2.0, 0.0)),
            ((2.5, 1e-5, 0.0), (2.5, 0.0)),
            ((3.0, 0.0, 0.0), (3.0, 0.0)),
        ]
        plan = plan_bsp_quads(_make_bsp(verts, [(0, 1, 2), (3, 4, 5)]), [(0, 2)])
        self.assertEqual(plan.pruned_slivers, 1)
        self.assertEqual(plan.pruned, frozenset({1}))
        self.assertEqual(plan.emitted_primitives, 1)

        # Page with ONLY slivers must retain 1 primitive (never 0!)
        only_slivers = plan_bsp_quads(_make_bsp(verts, [(3, 4, 5)]), [(0, 1)])
        self.assertEqual(only_slivers.emitted_primitives, 1)
        self.assertEqual(only_slivers.pruned_slivers, 0)

    def test_quad_pixels_reduces_identically_to_triangle_pixels_when_d_equals_c(self):
        # 4x4 distinct RGBA test texture
        raw = bytearray()
        for y in range(4):
            for x in range(4):
                raw.extend((20 + x * 60, 30 + y * 55, (x + y) * 35, 255))
        plane = (4, 4, bytes(raw))
        uv3 = (
            (Fraction(1, 7), Fraction(2, 9)),
            (Fraction(11, 5), Fraction(3, 8)),
            (Fraction(4, 3), Fraction(13, 6)),
        )
        uv4 = (uv3[0], uv3[1], uv3[2], uv3[2])
        for wrap in (False, True):
            for linear in (False, True):
                self.assertEqual(
                    list(_quad_pixels(plane, uv4, wrap=wrap, linear=linear)),
                    list(_pixels(plane, uv3, wrap=wrap, linear=linear)),
                )

    def test_quad_pixels_matches_vdp1_four_corner_order(self):
        # 2x2 texture with distinct color per quadrant:
        # (0,0)=Red, (1,0)=Green, (0,1)=Blue, (1,1)=Yellow
        raw = bytes([
            255, 0, 0, 255,      # top-left (u=0, v=0)
            0, 255, 0, 255,      # top-right (u=1, v=0)
            0, 0, 255, 255,      # bottom-left (u=0, v=1)
            255, 255, 0, 255,    # bottom-right (u=1, v=1)
        ])
        plane = (2, 2, raw)
        # VDP1 corner order: a=(0,0) TL, b=(1,0) TR, c=(1,1) BR, d=(0,1) BL
        uv4 = (
            (Fraction(0), Fraction(0)),
            (Fraction(1), Fraction(0)),
            (Fraction(1), Fraction(1)),
            (Fraction(0), Fraction(1)),
        )
        px = list(_quad_pixels(plane, uv4, wrap=False, linear=False))
        self.assertEqual(len(px), WIDTH * HEIGHT)
        # Top-left texel -> a -> Red
        self.assertEqual(px[0], (255, 0, 0, 255))
        # Top-right texel -> b -> Green
        self.assertEqual(px[WIDTH - 1], (0, 255, 0, 255))
        # Bottom-left texel -> d -> Blue
        self.assertEqual(px[(HEIGHT - 1) * WIDTH], (0, 0, 255, 255))
        # Bottom-right texel -> c -> Yellow
        self.assertEqual(px[HEIGHT * WIDTH - 1], (255, 255, 0, 255))

    def test_surface_patches_skips_absorbed_and_bakes_bilinear_quad(self):
        defs = _FakeDefinitions()
        reader = _FakeReader(
            [_FakeTag(0x3001, "senv", 0, "test/quad")],
            _senv_bytes(base_datum=0x1001),
        )
        raw = bytes([
            255, 0, 0, 255,      # TL Red
            0, 255, 0, 255,      # TR Green
            0, 0, 255, 255,      # BL Blue
            255, 255, 0, 255,    # BR Yellow
        ])
        planes = {
            (0x1001, 0): (2, 2, raw),
            (0x1003, 0): (2, 2, bytes((255, 255, 255, 255)) * 4),
        }
        verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((1.0, 1.0, 0.0), (1.0, 1.0)),
            ((0.0, 1.0, 0.0), (0.0, 1.0)),
        ]
        lm_uvs = [(0.1, 0.1), (0.9, 0.1), (0.9, 0.9), (0.1, 0.9)]
        bsp = _make_bsp(verts, [(0, 1, 2), (0, 2, 3)], lightmap_uvs=lm_uvs)
        plan = plan_bsp_quads(bsp, [(0, 2)])
        world = {"bsps": [bsp]}
        starts, surfs, patches, _, _, _, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission={}, xbox_authority=False, default_2d=0x9000,
            quad_plans=(plan,),
        )
        self.assertEqual(starts, [0, 2])
        self.assertEqual(len(surfs), 2)
        self.assertEqual(surfs[0], 0)
        self.assertEqual(surfs[1], NO_PATCH)
        self.assertEqual(len(patches), 1)
        decoded = decode_clut4(patches[0], width=WIDTH, height=HEIGHT)
        # All 4 corner colors must be present in the single baked quad patch!
        self.assertEqual(decoded[0] & 31, 31)                        # TL Red
        self.assertEqual((decoded[WIDTH - 1] >> 5) & 31, 31)         # TR Green
        self.assertEqual((decoded[(HEIGHT - 1) * WIDTH] >> 10) & 31, 31)  # BL Blue
        br = decoded[HEIGHT * WIDTH - 1]
        self.assertEqual((br & 31, (br >> 5) & 31), (31, 31))        # BR Yellow

    def test_hcgp_v4_encode_and_cross_verify_round_trip(self):
        # Build a 3-triangle BSP: 2 coplanar triangles forming a quad + 1 angled standalone triangle
        verts = [
            ((0.0, 0.0, 0.0), (0.0, 0.0)),
            ((1.0, 0.0, 0.0), (1.0, 0.0)),
            ((1.0, 1.0, 0.0), (1.0, 1.0)),
            ((0.0, 1.0, 0.0), (0.0, 1.0)),
            ((2.0, 0.5, 1.0), (2.0, 0.5)),
        ]
        tris = [(0, 1, 2), (0, 2, 3), (1, 4, 2)]
        bsp = _make_bsp(verts, tris)
        vis = VisibilityTable(
            bsp=0, surface_count=3, rows=(1,), members=((0, 1, 2),),
            leaf_clusters=(0,), nodes=(), planes=(), always_surfaces=(),
        )
        # Build a matching v2 GEOMETRY page with 40-byte vertices
        local_v = bytearray()
        coords = []
        for pos, _ in verts:
            q = (fixed(pos[0], 16), fixed(-pos[2], 16), fixed(pos[1], 16))
            coords.append(q)
            local_v.extend(struct.pack(">3i28x", *q))
        bounds = tuple(
            val for axis in range(3)
            for val in (min(c[axis] for c in coords), max(c[axis] for c in coords))
        )
        v2_tris = b"".join(RUNTIME_TRIANGLE.pack(a, b, c, 0) for a, b, c in tris)
        v2_payload = GEOMETRY_HEADER.pack(b"HCGP", 2, 0, 0, 3, len(verts), 40, 8) + bytes(local_v) + v2_tris
        geom_page = Page(GEOMETRY, 0, 0, 3, v2_payload, bounds)

        proj_pages, stats = _projection_pages([geom_page], [bsp], [vis], 32768, Budget(60))
        self.assertEqual(len(proj_pages), 1)
        self.assertEqual(stats, {"primitives": 2, "merged_quads": 1, "standalone_triangles": 1, "pruned_slivers": 0})

        pp = proj_pages[0]
        self.assertEqual((pp.kind, pp.bsp, pp.first, pp.count), (PROJECTION, 0, 0, 3))
        magic, version, p_bsp, p_first, prim_count, v_count, v_stride, t_stride = GEOMETRY_HEADER.unpack_from(
            pp.payload, 0
        )
        self.assertEqual((magic, version, p_bsp, p_first, prim_count, v_stride, t_stride), (b"HCGP", 4, 0, 0, 2, 12, 12))
        self.assertEqual(len(pp.payload), 32 + v_count * 12 + prim_count * 12)
        p0 = RUNTIME_QUAD.unpack_from(pp.payload, 32 + v_count * 12)
        p1 = RUNTIME_QUAD.unpack_from(pp.payload, 32 + v_count * 12 + 12)
        # First primitive is merged quad (d != c, surface_delta = 0), second is standalone tri (d == c, surface_delta = 2)
        self.assertNotEqual(p0[2], p0[3])
        self.assertEqual(p0[5], 0)
        self.assertEqual(p1[2], p1[3])
        self.assertEqual(p1[5], 2)

        # Pack into a minimal HCMAP001 bank and cross-verify via render_runtime._map_quad_plans()
        from installer.source_visibility import VisibilityLimits, encode_visibility
        from installer.map_runtime import VISIBILITY

        vis_payload = encode_visibility(vis, limits=VisibilityLimits(), compact=True)
        bank = bytes(_map_bank(
            "00" * 32, 0, "xbox", 1, len(verts), 3,
            [geom_page, pp, Page(VISIBILITY, 0, 0, 3, vis_payload)],
            32768,
        ))
        plans = _map_quad_plans({"bsps": [bsp]}, bank)
        self.assertEqual(len(plans), 1)
        self.assertEqual(plans[0].merged_quads, 1)
        self.assertEqual(plans[0].standalone_triangles, 1)

        # Tampering surface_delta inside the HCGP v4 page must fail closed!
        tampered = bytearray(bank)
        proj_offset = INDEX_ENTRY.unpack_from(bank, INDEX_HEADER.size + INDEX_ENTRY.size)[4]
        prim1_off = proj_offset + 32 + v_count * 12 + 12
        struct.pack_into(">H", tampered, prim1_off + 10, 1)  # wrong surface_delta
        with self.assertRaises(SourceError) as ctx:
            _map_quad_plans({"bsps": [bsp]}, bytes(tampered))
        self.assertEqual(ctx.exception.code, "INTEGRITY")


if __name__ == "__main__":
    unittest.main()

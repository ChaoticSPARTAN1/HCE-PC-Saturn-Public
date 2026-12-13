"""Unit tests for the Saturn headless Blender articulated hybrid vehicle cooker (v3 CLUT4 atlas)."""

import os
from pathlib import Path
import shutil
import subprocess
import unittest
from uuid import uuid4

from installer.cache_reader import SourceError
from installer.dependencies import find_blender
from installer.vehicle_blender import (
    BINARY_VERSION,
    DEFAULT_WHEEL_CELL,
    FACE_FLAG_EMISSIVE,
    FACE_FLAG_IS_TRI,
    FACE_FLAG_TWO_SIDED,
    HC_SATURN_VEHICLE_HYBRID_SPRITE_CAP,
    HC_SATURN_VEHICLE_MAX_FACES,
    HC_SATURN_VEHICLE_MAX_VERTS,
    HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES,
    HC_VEHICLE_AXES_Y_UP_Z_FWD,
    MAX_CLUT4_PATCH_COLORS,
    PATCH_FLAG_HALF_TRANS,
    PATCH_SIZE_16X8,
    PATCH_SIZE_8X8,
    VEHICLE_SPECS,
    _composite_chicago_stages,
    _composite_soso_rgba,
    _model_vram_stats,
    _vehicle_node_layout,
    build_symmetric_wheel_table,
    build_vehicle_hybrid_from_blend,
    emit_hybrid_header,
    encode_hybrid_bank,
    pack_vehicle_clut4_atlas,
    quantize_patch_clut4,
    rgb555_from_float,
    validate_hybrid_model,
    verify_hybrid_bank,
)


def _sample_model(vehicle_id=0, faces_count=12, has_wheels=False, verts_count=None):
    vcount = verts_count if verts_count is not None else min(HC_SATURN_VEHICLE_MAX_VERTS, max(8, faces_count + 2))
    verts = [[i * 65536, (i % 3) * 65536, (i // 3) * 65536] for i in range(vcount)]
    raw_faces = []
    for i in range(faces_count):
        is_quad = (i % 2 == 0)
        a = 0
        b = (i + 1) % vcount
        c = (i + 2) % vcount
        d = (i + 3) % vcount if is_quad else c
        sc = PATCH_SIZE_16X8 if is_quad else PATCH_SIZE_8X8
        texels = 128 if is_quad else 64
        px = [0x8000 | ((j + i) % 12) | (((j + i) % 10) << 5) for j in range(texels)]
        flags = (0 if is_quad else FACE_FLAG_IS_TRI) | (FACE_FLAG_TWO_SIDED if i % 5 == 0 else 0)
        raw_faces.append({
            "verts": [a, b, c, d],
            "flags": flags,
            "part_id": 0 if i < faces_count // 2 else 1,
            "shader_group": i % 3,
            "size_code": sc,
            "pixels": px,
        })
    palettes, atlas_bytes, packed_faces = pack_vehicle_clut4_atlas(raw_faces)
    p0 = vcount // 2
    p1 = (vcount * 3) // 4
    model = {
        "vehicle_id": vehicle_id,
        "vertices": verts,
        "faces": packed_faces,
        "palettes": palettes,
        "atlas_bytes": atlas_bytes,
        "part_vert_end": [p0, p1, vcount],
        "part_pivots": [[0, 0, 0], [0, 450000, -500000], [0, 800000, -220000]],
        "axes": HC_VEHICLE_AXES_Y_UP_Z_FWD,
        "has_wheels": has_wheels,
        "wheel_cell": DEFAULT_WHEEL_CELL if has_wheels else 0,
        "bounding_radius": 1048576,
        "ground_offset": 0,
    }
    if has_wheels:
        model["wheel_centers"] = [
            [-400000, 200000, 700000],
            [-400000, 200000, -660000],
            [400000, 200000, 700000],
            [400000, 200000, -660000],
        ]
        model["wheel_radius"] = 209715
        cell_px = [0x8000 | (10 << 5)] * (DEFAULT_WHEEL_CELL * DEFAULT_WHEEL_CELL)
        model["wheel_frames"] = [list(cell_px) for _ in range(HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES)]
        model["wheel_table"] = build_symmetric_wheel_table()
    return model


class VehicleBlenderUnitTests(unittest.TestCase):
    def test_chassis_rotation_envelope(self):
        import re
        source = (Path(__file__).resolve().parents[1] / "src/vehicle_motion.c").read_text(encoding="utf-8")
        wave = re.search(r"quarter\[\]\s*=\s*\{([^}]+)\}", source)
        quarter = [int(x) for x in wave.group(1).split(",")]
        self.assertEqual(len(quarter), 17)
        self.assertEqual(quarter, sorted(quarter))
        self.assertTrue(all(x*x+y*y <= 65538**2 for x, y in zip(quarter, reversed(quarter))))
        self.assertLess((65540/65536)**3, 1+1/4096)

    def test_chassis_supports_use_only_original_rigid_vertices(self):
        from installer.vehicle_runtime import chassis_supports
        sample = _sample_model(vehicle_id=5)
        bank = encode_hybrid_bank({5: sample, 0: _sample_model()})
        points = chassis_supports(bank)
        self.assertEqual(set(points), {"HC_SCORPION"})
        actual = points["HC_SCORPION"]
        self.assertTrue(0 < len(actual) <= 12)
        self.assertEqual(len(set(actual)), len(actual))
        end = sample["part_vert_end"][0]
        rigid = {(z//16, x//16, y//16) for x, y, z in sample["vertices"][:end]}
        self.assertLessEqual(set(actual), rigid)
        with self.assertRaises(SourceError):
            chassis_supports(bank[:-1])

    def test_quantize_patch_clut4_caps_colors_deterministically(self):
        patch = [rgb555_from_float((i / 63.0, ((i * 3) % 64) / 63.0, ((i * 7) % 64) / 63.0, 1.0), False) for i in range(64)]
        q1 = quantize_patch_clut4(patch)
        q2 = quantize_patch_clut4(patch)
        self.assertEqual(q1, q2)
        self.assertEqual(len(q1), 64)
        self.assertLessEqual(len(set(q1)), MAX_CLUT4_PATCH_COLORS)

        small = [0x8000 | (i % 10) for i in range(64)]
        self.assertEqual(quantize_patch_clut4(small), small)

    def test_pack_vehicle_clut4_atlas_shared_palettes_and_dedup(self):
        # 2 distinct shaders + duplicate face patches -> 2 palettes, 8-byte aligned deduplicated atlas.
        px_a = [0x8000 | 5 | (10 << 5)] * 128
        px_b = [0x8000 | 20 | (4 << 10)] * 64
        raw = [
            {"verts": [0, 1, 2, 3], "flags": 0, "part_id": 0, "shader_group": 0, "size_code": PATCH_SIZE_16X8, "pixels": px_a},
            {"verts": [0, 2, 3, 1], "flags": FACE_FLAG_TWO_SIDED, "part_id": 0, "shader_group": 0, "size_code": PATCH_SIZE_16X8, "pixels": px_a},
            {"verts": [1, 2, 3, 3], "flags": FACE_FLAG_IS_TRI | FACE_FLAG_EMISSIVE, "part_id": 2, "shader_group": 1, "size_code": PATCH_SIZE_8X8, "pixels": px_b},
        ]
        pals, atlas, faces = pack_vehicle_clut4_atlas(raw)
        self.assertEqual(len(pals), 2)
        self.assertEqual(len(atlas), 64 + 32)  # Face 0 & 1 deduplicated into one 64 B patch!
        self.assertEqual(faces[0][4], faces[1][4])
        self.assertEqual(faces[2][4], 8)  # 64 / 8 = 8
        self.assertEqual((faces[2][6] >> 3) & 3, 2)  # part_id = 2
        self.assertEqual((faces[2][6] >> 5) & 7, 1)  # palette_id = 1
        self.assertEqual(faces[2][6] & 7, FACE_FLAG_IS_TRI | FACE_FLAG_EMISSIVE)

    def test_composite_soso_rgba_pc_and_xbox_multipurpose_channels(self):
        # 2x1 base texture: pixel 0 = dark maroon armor (120, 40, 40), pixel 1 = grey metal (80, 80, 80).
        base = bytes([120, 40, 40, 255, 80, 80, 80, 255])
        # PC multipurpose: R=detail, G=illum, B=reflection, A=color-change.
        mp_pc = bytes([255, 0, 255, 255, 0, 200, 0, 0])
        out_pc = _composite_soso_rgba(
            2, 1, base, mp_pc, use_xbox_mp=False,
            change_color=(0.5, 0.5, 0.5),
            refl_rgb=(0.4, 0.2, 0.6),
            illum_rgb=(0.4, 0.5, 0.8),
        )
        # Pixel 0: change_color (0.5) + purple cubemap reflection -> strong blue boost over red-only base.
        self.assertGreater(out_pc[2], out_pc[0])
        # Pixel 1: no reflection/change-color, G=200 self-illum -> bright blue-tinted emission.
        self.assertGreater(out_pc[6], 200)

        # Xbox multipurpose: R=reflection, G=illum, B=color-change, A=detail.
        mp_xbox = bytes([255, 0, 255, 255, 0, 200, 0, 0])
        out_xbox = _composite_soso_rgba(
            2, 1, base, mp_xbox, use_xbox_mp=True,
            change_color=(0.5, 0.5, 0.5),
            refl_rgb=(0.4, 0.2, 0.6),
            illum_rgb=(0.4, 0.5, 0.8),
        )
        self.assertEqual(out_xbox, out_pc)

    def test_composite_soso_rgba_fresnel_energy_conservation_prevents_hot_pink(self):
        # Owned gun_turret soso parameters: crimson base armor (109, 56, 54), PC mp reflection mask ~220,
        # cubemap banshee (0.424, 0.163, 0.571), perp_b=0.8 perp_t=(1,1,1), para_b=0.5 para_t=(0.549,0.584,1.0).
        base = bytes([109, 56, 54, 255, 135, 42, 42, 255])
        mp_pc = bytes([220, 0, 220, 210, 235, 0, 235, 210])
        fresnel = (0.60 * 0.8 * 1.0 + 0.40 * 0.5 * 0.549,
                   0.60 * 0.8 * 1.0 + 0.40 * 0.5 * 0.584,
                   0.60 * 0.8 * 1.0 + 0.40 * 0.5 * 1.000)
        cube = (0.424, 0.163, 0.571)
        refl_rgb = tuple(cube[c] * fresnel[c] for c in range(3))
        out = _composite_soso_rgba(
            2, 1, base, mp_pc, use_xbox_mp=False,
            refl_rgb=refl_rgb, refl_strength=max(fresnel),
        )
        # Pixel 0 (mean carapace): deep Covenant violet-purple (B >= R, never washed-out hot pink R > 130).
        self.assertGreaterEqual(out[2], out[0])
        self.assertLess(out[0], 115)
        # Pixel 1 (peak crimson carapace): energy-conserved dark Covenant violet, never bright pink R > 125.
        self.assertLess(out[4], 120)
        self.assertGreater(out[6], 95)

    def test_composite_chicago_stages_multiply_and_additive_cutout(self):
        # Stage 0 = white/grey noise, Stage 1 = cyan tendril on black background (fb_blend=3 ADD).
        stage0 = (2, 1, bytes([200, 200, 200, 255, 200, 200, 200, 255]), 2)  # cfn=2 multiply
        stage1 = (2, 1, bytes([10, 10, 10, 0, 20, 180, 220, 255]), 0)
        w, h, rgba = _composite_chicago_stages([stage0, stage1], fb_blend=3)
        self.assertEqual((w, h), (2, 1))
        # Pixel 0 (dark background) is cut out cleanly to transparent black.
        self.assertEqual(tuple(rgba[0:4]), (0, 0, 0, 0))
        # Pixel 1 (cyan tendril) stays opaque and vibrant cyan-blue.
        self.assertEqual(rgba[7], 255)
        self.assertGreater(rgba[6], 200)
        self.assertGreater(rgba[5], 160)

    def test_half_transparent_patch_flag_validation_and_bank_roundtrip(self):
        m = _sample_model(7, faces_count=12, has_wheels=False)
        m["faces"][0][5] = PATCH_SIZE_16X8 | PATCH_FLAG_HALF_TRANS
        m["faces"][1][5] = PATCH_SIZE_8X8 | PATCH_FLAG_HALF_TRANS
        validate_hybrid_model(m)
        bank = encode_hybrid_bank({7: m})
        info = verify_hybrid_bank(bank)
        self.assertEqual(info["count"], 1)

        # Invalid upper bits in size_code must still fail closed.
        bad = _sample_model(7, faces_count=4, has_wheels=False)
        bad["faces"][0][5] = 0x04
        with self.assertRaises(SourceError) as ctx:
            validate_hybrid_model(bad)
        self.assertEqual(ctx.exception.code, "INTEGRITY")

    def test_symmetric_wheel_table_covers_all_72_frames(self):
        table = build_symmetric_wheel_table()
        self.assertEqual(len(table), 256)
        frames_seen = {entry >> 1 for entry in table}
        self.assertEqual(frames_seen, set(range(HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES)))
        self.assertEqual(table[0], 0)
        self.assertEqual(table[1], 1)

    def test_validate_hybrid_model_fail_closed_checks(self):
        validate_hybrid_model(_sample_model(0, faces_count=210, has_wheels=True))
        validate_hybrid_model(_sample_model(5, faces_count=240, has_wheels=False))

        # Face cap exceeded (> 256).
        with self.assertRaises(SourceError) as ctx:
            validate_hybrid_model(_sample_model(5, faces_count=HC_SATURN_VEHICLE_MAX_FACES + 1))
        self.assertEqual(ctx.exception.code, "CAPACITY")

        # Vertex cap exceeded (> 256).
        with self.assertRaises(SourceError) as ctx:
            validate_hybrid_model(_sample_model(5, faces_count=8, verts_count=HC_SATURN_VEHICLE_MAX_VERTS + 1))
        self.assertEqual(ctx.exception.code, "CAPACITY")

        # Out-of-range vertex index.
        bad_vert = _sample_model(3, faces_count=2)
        bad_vert["faces"][0][2] = 999
        with self.assertRaises(SourceError) as ctx:
            validate_hybrid_model(bad_vert)
        self.assertEqual(ctx.exception.code, "INTEGRITY")

        # Out-of-bounds atlas offset.
        bad_off = _sample_model(3, faces_count=2)
        bad_off["faces"][0][4] = 9999
        with self.assertRaises(SourceError) as ctx:
            validate_hybrid_model(bad_off)
        self.assertEqual(ctx.exception.code, "INTEGRITY")

        # Invalid part_vert_end monotonicity.
        bad_part = _sample_model(3, faces_count=4)
        bad_part["part_vert_end"] = [5, 2, len(bad_part["vertices"])]
        with self.assertRaises(SourceError) as ctx:
            validate_hybrid_model(bad_part)
        self.assertEqual(ctx.exception.code, "INTEGRITY")

        # Wheel table referencing invalid frame.
        bad_wheel = _sample_model(0, faces_count=4, has_wheels=True)
        bad_wheel["wheel_table"][10] = HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES * 2
        with self.assertRaises(SourceError) as ctx:
            validate_hybrid_model(bad_wheel)
        self.assertEqual(ctx.exception.code, "INTEGRITY")

    def test_header_and_binary_bank_v3_roundtrip_and_corruption_checks(self):
        models = {
            0: _sample_model(0, faces_count=12, has_wheels=True),
            5: _sample_model(5, faces_count=24, has_wheels=False),
        }
        header1 = emit_hybrid_header(models)
        header2 = emit_hybrid_header(models)
        self.assertEqual(header1, header2)
        text = header1.decode("ascii")
        self.assertIn("static const HcSaturnVehicleHybridBank hc_saturn_vehicle_hybrid_bank", text)
        self.assertIn("HcSaturnVehicleFace", text)
        self.assertIn(".part_vert_end =", text)
        self.assertIn(".part_pivots =", text)
        self.assertIn(".palette_count =", text)
        self.assertIn("[HC_WARTHOG_XBOX] = &hc_vh_warthog_xbox_model,", text)
        self.assertIn("[HC_SCORPION] = &hc_vh_scorpion_model,", text)

        bank1 = encode_hybrid_bank(models)
        bank2 = encode_hybrid_bank(models)
        self.assertEqual(bank1, bank2)
        info = verify_hybrid_bank(bank1)
        self.assertEqual(info["version"], BINARY_VERSION)
        self.assertEqual(info["count"], 2)

        corrupt = bytearray(bank1)
        corrupt[-5] ^= 0x55
        with self.assertRaises(SourceError) as ctx:
            verify_hybrid_bank(bytes(corrupt))
        self.assertEqual(ctx.exception.code, "INTEGRITY")

        bad_magic = bytearray(bank1)
        bad_magic[0:4] = b"BAD!"
        with self.assertRaises(SourceError) as ctx:
            verify_hybrid_bank(bytes(bad_magic))
        self.assertEqual(ctx.exception.code, "INTEGRITY")

    def test_all_six_pc_vehicles_fit_v3_clut4_vram_and_100_sprite_budget(self):
        pc_specs = [s for s in VEHICLE_SPECS if s["edition"] == "pc"]
        by_enum = {s["enum"]: s for s in pc_specs}
        self.assertEqual(by_enum["HC_SCORPION"]["target_faces"], 240)
        self.assertEqual(by_enum["HC_WARTHOG_PC"]["target_faces"], 210)
        self.assertEqual(by_enum["HC_ROCKET_WARTHOG"]["target_faces"], 216)
        self.assertEqual(by_enum["HC_BANSHEE"]["target_faces"], 192)
        self.assertEqual(by_enum["HC_GUN_TURRET"]["target_faces"], 176)
        self.assertEqual(by_enum["HC_GHOST_PC"]["target_faces"], 164)

        total_hull_vram = 0
        total_hull_sprites = 0
        total_wheel_vram = 0
        total_wheel_sprites = 0
        for s in pc_specs:
            m = _sample_model(s["id"], faces_count=s["target_faces"], has_wheels=s["has_wheels"])
            st = _model_vram_stats(m)
            total_hull_vram += st["clut4_hull_vram_bytes"]
            total_hull_sprites += st["hull_sprites"]
            if s["has_wheels"]:
                self.assertEqual(st["wheel_sprites"], 1)
                total_wheel_vram += st["wheel_vram_bytes"]
                total_wheel_sprites += st["wheel_sprites"]

        # All 6 PC vehicles + BOTH distinct Warthog and Rocket Warthog CLUT4 wheel slabs
        # fit in 8 Jo sprite IDs (<= 100) and <= 135 KiB VDP1 VRAM (<= 164 KiB cap).
        total_sprites = total_hull_sprites + total_wheel_sprites
        total_vram = total_hull_vram + total_wheel_vram
        self.assertEqual(total_sprites, 8)
        self.assertLessEqual(total_sprites, HC_SATURN_VEHICLE_HYBRID_SPRITE_CAP)
        self.assertLessEqual(total_vram, 135 * 1024)

    def test_death_island_both_warthogs_distinct_wheels_fit_caps(self):
        # Regression test: HC_WARTHOG_PC (id=1) and HC_ROCKET_WARTHOG (id=2) carry distinct
        # source tire/rim textures (different wheel CRC32). With single-slab CLUT4 wheel banks,
        # all 6 Death Island vehicles (1,2,4,5,6,7) fit with 8 Jo sprite IDs and ~100 KiB VRAM.
        pc_specs = [s for s in VEHICLE_SPECS if s["edition"] == "pc"]
        models = {}
        for s in pc_specs:
            m = _sample_model(s["id"], faces_count=s["target_faces"], has_wheels=s["has_wheels"])
            if s["id"] == 2:
                # Distinct Rocket Warthog steel-grey wheel pixels (different CRC32 from id=1).
                m["wheel_frames"] = [
                    [0x8000 | 7 | (7 << 5) | (8 << 10)] * (DEFAULT_WHEEL_CELL * DEFAULT_WHEEL_CELL)
                    for _ in range(HC_SATURN_VEHICLE_MAX_WHEEL_FRAMES)
                ]
            models[s["id"]] = m
        bank = encode_hybrid_bank(models)
        info = verify_hybrid_bank(bank)
        self.assertEqual([row["vehicle_id"] for row in info["models"]], [1, 2, 4, 5, 6, 7])
        total_vram = sum(_model_vram_stats(m)["total_vram_bytes"] for m in models.values())
        total_sprites = sum(
            _model_vram_stats(m)["hull_sprites"] + _model_vram_stats(m)["wheel_sprites"]
            for m in models.values()
        )
        self.assertEqual(total_sprites, 8)
        self.assertLessEqual(total_sprites, HC_SATURN_VEHICLE_HYBRID_SPRITE_CAP)
        self.assertLessEqual(total_vram, 164 * 1024)

    def test_shade_turret_node_layout_assigns_gun_pod_to_part_2(self):
        # Verify c_gun_turret node partitioning places tripod on part 0, yaw joint on part 1,
        # and twin-plasma gun pod ('frame turret end') strictly on part 2 for recoil animation.
        ident_rot = [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0]
        def _node(name, parent, first_child, next_sib, tx, ty, tz):
            return {"values": {
                "name": name,
                "parent node index": parent,
                "first child node index": first_child,
                "next sibling node index": next_sib,
                "default translation": [tx, ty, tz],
                "default rotation": [0.0, 0.0, 0.0, 1.0],
                "scale": 1.0,
                "rotation": ident_rot,
                "translation": [-tx, -ty, -tz],
            }}
        model_row = {"data": {"values": {"nodes": [
            _node("frame body", 65535, 1, 65535, 0.106, 0.0, 0.332),
            _node("frame left arm base", 0, 65535, 2, 0.013, 0.093, -0.112),
            _node("frame turret", 0, 3, 65535, -0.026, 0.0, 0.0),
            _node("frame turret end", 2, 65535, 65535, -0.092, 0.0, 0.124),
        ]}}}
        node_to_part, node_to_comp, pivots, budgets = _vehicle_node_layout(model_row, "turret")
        self.assertEqual(node_to_part[0], 0)
        self.assertEqual(node_to_part[1], 0)
        self.assertEqual(node_to_part[2], 1)
        self.assertEqual(node_to_part[3], 2)
        self.assertEqual(node_to_comp[3], "pod")
        self.assertEqual(budgets["pod"][0], 2)
        # Pivot 2 is frame turret end in Y_UP_Z_FWD (+X=hy, +Y=hz, +Z=hx).
        self.assertAlmostEqual(pivots[2][1], 0.332 + 0.124, places=3)
        self.assertAlmostEqual(pivots[2][2], 0.106 - 0.026 - 0.092, places=3)

    def test_verified_blend_mode_decimates_scorpion_and_stays_readonly(self):
        blender = find_blender()
        if not blender:
            self.skipTest("Blender executable is not installed on this host")

        base = Path(".private/installer") / f"test-vehicle-blend-{uuid4().hex[:8]}"
        base.mkdir(parents=True, exist_ok=False)
        try:
            blend_path = base / "fixture_vehicles.blend"
            atlas_path = base / "atlas.png"
            creator = base / "make_fixture.py"
            creator.write_text(
                "\n".join([
                    "import bpy, bmesh, sys",
                    "from pathlib import Path",
                    "blend_out, atlas_out = (Path(p).resolve() for p in sys.argv[sys.argv.index('--')+1:])",
                    "bpy.ops.wm.read_factory_settings(use_empty=True)",
                    "img = bpy.data.images.new('atlas.png', width=64, height=64, alpha=True)",
                    "img.colorspace_settings.name = 'sRGB'",
                    "px = []",
                    "for y in range(64):",
                    "    for x in range(64):",
                    "        px.extend([(x%8)/7.0, (y%8)/7.0, 0.25, 1.0])",
                    "img.pixels = px",
                    "img.filepath_raw = str(atlas_out)",
                    "img.file_format = 'PNG'",
                    "img.save()",
                    "specs = [",
                    "    ('warthog_low', 'WARTHOG_LOW', 2),",
                    "    ('rwarthog_low', 'RWARTHOG_LOW', 2),",
                    "    ('ghost_low', 'GHOST_LOW', 1),",
                    "    ('scorpion_low', 'SCORPION_LOW', 4),",  # 1280 tris -> decimation triggers!
                    "    ('banshee_low', 'BANSHEE_LOW', 1),",
                    "    ('turret_low', 'TURRET_LOW', 2),",
                    "]",
                    "for col_name, obj_name, subdiv in specs:",
                    "    col = bpy.data.collections.new(col_name)",
                    "    bpy.context.scene.collection.children.link(col)",
                    "    mesh = bpy.data.meshes.new(obj_name)",
                    "    bm = bmesh.new()",
                    "    bmesh.ops.create_icosphere(bm, subdivisions=subdiv, radius=1.0)",
                    "    uv = bm.loops.layers.uv.new('UVMap')",
                    "    for f in bm.faces:",
                    "        for loop in f.loops:",
                    "            loop[uv].uv = (0.5 + 0.4 * loop.vert.co.x, 0.5 + 0.4 * loop.vert.co.y)",
                    "    bm.to_mesh(mesh)",
                    "    bm.free()",
                    "    mat = bpy.data.materials.new(col_name + '_mat')",
                    "    mat.use_nodes = True",
                    "    tree = mat.node_tree",
                    "    tree.nodes.clear()",
                    "    tex = tree.nodes.new('ShaderNodeTexImage')",
                    "    tex.image = img",
                    "    tex.interpolation = 'Closest'",
                    "    em = tree.nodes.new('ShaderNodeEmission')",
                    "    out = tree.nodes.new('ShaderNodeOutputMaterial')",
                    "    tree.links.new(tex.outputs['Color'], em.inputs['Color'])",
                    "    tree.links.new(em.outputs['Emission'], out.inputs['Surface'])",
                    "    mesh.materials.append(mat)",
                    "    ob = bpy.data.objects.new(obj_name, mesh)",
                    "    col.objects.link(ob)",
                    "bpy.ops.wm.save_as_mainfile(filepath=str(blend_out))",
                ]),
                encoding="utf-8",
            )
            flags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
            proc = subprocess.run(
                [blender, "--background", "--factory-startup", "--python-exit-code", "1",
                 "--python", str(creator), "--", str(blend_path), str(atlas_path)],
                capture_output=True, text=True, timeout=60, creationflags=flags,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)

            out1 = base / "out1"
            out2 = base / "out2"
            work = base / "work"
            m1 = build_vehicle_hybrid_from_blend(blend_path=blend_path, output=out1, blender=blender, work_root=work)
            m2 = build_vehicle_hybrid_from_blend(blend_path=blend_path, output=out2, blender=blender, work_root=work)

            self.assertEqual((out1 / "vehicle_hybrid_source.h").read_bytes(), (out2 / "vehicle_hybrid_source.h").read_bytes())
            self.assertEqual((out1 / "VEHHYBR.HCB").read_bytes(), (out2 / "VEHHYBR.HCB").read_bytes())
            self.assertEqual((out1 / "MANIFEST.json").read_bytes(), (out2 / "MANIFEST.json").read_bytes())
            self.assertEqual(m1["binary_version"], BINARY_VERSION)
            self.assertEqual(m1["model_count"], 8)
            scorpion = [row for row in m1["models"] if row["enum"] == "HC_SCORPION"][0]
            self.assertGreater(scorpion["source_faces"], HC_SATURN_VEHICLE_MAX_FACES)
            self.assertTrue(scorpion["decimated"])
            self.assertLessEqual(scorpion["faces"], HC_SATURN_VEHICLE_MAX_FACES)
            self.assertLessEqual(scorpion["vertices"], HC_SATURN_VEHICLE_MAX_VERTS)
        finally:
            if base.exists():
                shutil.rmtree(base)


if __name__ == "__main__":
    unittest.main()

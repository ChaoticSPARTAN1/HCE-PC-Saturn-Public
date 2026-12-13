"""Unit tests for deterministic environment material & render-runtime cooking."""
from dataclasses import dataclass
import struct
import unittest

from installer.cache_reader import Budget, SourceError
from installer.environment_materials import (
    XBOX_ENVIRONMENT_PROGRAMS,
    xbox_environment_authority,
)
from installer.render_runtime import (
    HEADER,
    HEIGHT,
    NO_PATCH,
    PATCH_BYTES,
    PATCHES_PER_SECTOR,
    SECTOR,
    WIDTH,
    _encode,
    _surface_patches,
    _xbox_emission_lanes,
    death_island_water_trim,
)
from installer.source_surface_cache import decode_clut4


def _highlight565(color555):
    if color555 == 0:
        return False
    val565 = ((color555 & 31) << 11) | (((color555 >> 5) & 31) << 6) | ((color555 >> 10) & 31)
    red, green, blue = val565 >> 11, (val565 >> 5) & 63, val565 & 31
    return red >= 27 and (green >= 49 or green <= 15) and blue < 24


def _make_illumination(*, bitmap=0x1002, primary_on=(0.215686, 0.592157, 0.815686),
                       secondary_on=(0.0, 0.0, 0.0), plasma_fn=0,
                       plasma_on=(0.0, 0.0, 0.0), plasma_off=(0.0, 0.0, 0.0),
                       material_color=(1.0, 1.0, 1.0), env_flags=0, si_flags=0):
    return {
        "bitmap": bitmap,
        "bump_bitmap": 0xffffffff,
        "environment_flags": env_flags,
        "flags": si_flags,
        "scale": 1.0,
        "bump_scale_xy": [1.0, 1.0],
        "material_color": list(material_color),
        "scroll": {
            "u": {"function": 0, "period": 1.0, "scale": 1.0},
            "v": {"function": 0, "period": 1.0, "scale": 1.0},
        },
        "channels": {
            "primary": {"on": list(primary_on), "off": [0.0, 0.0, 0.0],
                        "function": 0, "period": 1.0, "phase": 0.0},
            "secondary": {"on": list(secondary_on), "off": [0.0, 0.0, 0.0],
                          "function": 0, "period": 1.0, "phase": 0.0},
            "plasma": {"on": list(plasma_on), "off": list(plasma_off),
                       "function": plasma_fn, "period": 1.0, "phase": 0.0},
        },
    }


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

    def block(self, address, stride):
        count, pointer = struct.unpack("<II", self._memory[address:address + 8])
        return count, pointer


class _FakeDefinitions:
    """Minimal shader struct layouts for unit testing _surface_patches."""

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
            },
            "ShaderTransparentGenericMap": {
                "type": "struct",
                "name": "ShaderTransparentGenericMap",
                "fields": [
                    {"name": "map u scale", "type": "float", "size": 4},
                    {"name": "map v scale", "type": "float", "size": 4},
                    {"name": "map u offset", "type": "float", "size": 4},
                    {"name": "map v offset", "type": "float", "size": 4},
                    {"name": "map rotation", "type": "float", "size": 4},
                    {"name": "map", "type": "TagDependency", "size": 16},
                ],
            },
            "ShaderTransparentGeneric": {
                "type": "struct",
                "name": "ShaderTransparentGeneric",
                "fields": [
                    {"name": "framebuffer blend function", "type": "uint16", "size": 2},
                    {"name": "maps", "type": "TagReflexive", "size": 12, "struct": "ShaderTransparentGenericMap"},
                ],
            },
            "ShaderTransparentChicagoMap": {
                "type": "struct",
                "name": "ShaderTransparentChicagoMap",
                "fields": [
                    {"name": "flags", "type": "uint16", "size": 2},
                    {"name": "color function", "type": "uint16", "size": 2},
                    {"name": "alpha function", "type": "uint16", "size": 2},
                    {"name": "map u scale", "type": "float", "size": 4},
                    {"name": "map v scale", "type": "float", "size": 4},
                    {"name": "map u offset", "type": "float", "size": 4},
                    {"name": "map v offset", "type": "float", "size": 4},
                    {"name": "map rotation", "type": "float", "size": 4},
                    {"name": "mipmap bias", "type": "float", "size": 4},
                    {"name": "map", "type": "TagDependency", "size": 16},
                    {"name": "u animation source", "type": "uint16", "size": 2},
                    {"name": "u animation function", "type": "uint16", "size": 2},
                    {"name": "u animation period", "type": "float", "size": 4},
                    {"name": "u animation phase", "type": "float", "size": 4},
                    {"name": "u animation scale", "type": "float", "size": 4},
                    {"name": "v animation source", "type": "uint16", "size": 2},
                    {"name": "v animation function", "type": "uint16", "size": 2},
                    {"name": "v animation period", "type": "float", "size": 4},
                    {"name": "v animation phase", "type": "float", "size": 4},
                    {"name": "v animation scale", "type": "float", "size": 4},
                    {"name": "rotation animation source", "type": "uint16", "size": 2},
                    {"name": "rotation animation function", "type": "uint16", "size": 2},
                    {"name": "rotation animation period", "type": "float", "size": 4},
                    {"name": "rotation animation phase", "type": "float", "size": 4},
                    {"name": "rotation animation scale", "type": "float", "size": 4},
                ],
            },
            "ShaderTransparentChicago": {
                "type": "struct",
                "name": "ShaderTransparentChicago",
                "fields": [
                    {"name": "shader transparent chicago flags", "type": "uint8", "size": 1},
                    {"name": "first map type", "type": "uint16", "size": 2},
                    {"name": "framebuffer blend function", "type": "uint16", "size": 2},
                    {"name": "framebuffer fade mode", "type": "uint16", "size": 2},
                    {"name": "framebuffer fade source", "type": "uint16", "size": 2},
                    {"name": "extra layers", "type": "TagReflexive", "size": 12},
                    {"name": "maps", "type": "TagReflexive", "size": 12, "struct": "ShaderTransparentChicagoMap"},
                    {"name": "extra flags", "type": "uint32", "size": 4},
                ],
            },
            "ShaderTransparentChicagoExtended": {
                "type": "struct",
                "name": "ShaderTransparentChicagoExtended",
                "fields": [
                    {"name": "framebuffer blend function", "type": "uint16", "size": 2},
                    {"name": "maps 4 stage", "type": "TagReflexive", "size": 12, "struct": "ShaderTransparentChicagoMap"},
                ],
            },
            "ShaderTransparentGlass": {
                "type": "struct",
                "name": "ShaderTransparentGlass",
                "fields": [
                    {"name": "background tint color", "type": "ColorRGB", "size": 12},
                    {"name": "perpendicular brightness", "type": "float", "size": 4},
                    {"name": "perpendicular tint color", "type": "ColorRGB", "size": 12},
                    {"name": "parallel brightness", "type": "float", "size": 4},
                    {"name": "parallel tint color", "type": "ColorRGB", "size": 12},
                    {"name": "reflection map", "type": "TagDependency", "size": 16},
                    {"name": "diffuse map scale", "type": "float", "size": 4},
                    {"name": "diffuse map", "type": "TagDependency", "size": 16},
                ],
            },
            "ShaderTransparentWater": {
                "type": "struct",
                "name": "ShaderTransparentWater",
                "fields": [
                    {"name": "base map", "type": "TagDependency", "size": 16},
                    {"name": "view perpendicular brightness", "type": "float", "size": 4},
                    {"name": "view perpendicular tint color", "type": "ColorRGB", "size": 12},
                    {"name": "view parallel brightness", "type": "float", "size": 4},
                    {"name": "view parallel tint color", "type": "ColorRGB", "size": 12},
                    {"name": "reflection map", "type": "TagDependency", "size": 16},
                    {"name": "ripple scale", "type": "float", "size": 4},
                    {"name": "ripple maps", "type": "TagDependency", "size": 16},
                ],
            },
        }

    def fourcc_struct(self, fourcc):
        return {
            "scex": "ShaderTransparentChicagoExtended",
            "schi": "ShaderTransparentChicago",
            "sotr": "ShaderTransparentGeneric",
            "swat": "ShaderTransparentWater",
        }[fourcc]

    def size(self, name):
        return sum(f["size"] for f in self.structs[name]["fields"])

    def fields(self, name):
        from installer.tag_layouts import LayoutField
        out = []
        offset = 0
        for f in self.structs[name]["fields"]:
            out.append((offset, LayoutField(f["name"], f["type"], "primitive", f["size"], 1, f.get("struct"), f)))
            offset += f["size"]
        return out


def _build_senv_bytes(*, env_flags=0, base_datum=0x1001):
    buf = bytearray()
    buf += struct.pack("<HH", env_flags, 0)
    buf += struct.pack("<12xI", base_datum)
    buf += struct.pack("<HH", 0, 0)
    for _ in range(3):
        buf += struct.pack("<12xI", 0xffffffff)
    return bytes(buf)


def _solid_plane(width, height, rgba):
    return (width, height, bytes(rgba) * (width * height))


class RenderRuntimeTests(unittest.TestCase):
    def test_xbox_emission_lanes_static_has_no_bogus_lightmap_attenuation(self):
        glow_plane = _solid_plane(4, 4, (148, 0, 0, 255))
        illumination = _make_illumination(bitmap=0x2001)
        glow, pending = _xbox_emission_lanes(illumination, {(0x2001, 0): glow_plane}, lightmap_page=0)
        self.assertIsNotNone(glow)
        self.assertEqual(pending, ())
        plane, lanes, plasma_on, material_color, fixed_alpha = glow
        self.assertIs(plane, glow_plane)
        self.assertEqual(lanes[0], (55, 151, 208))
        self.assertEqual(lanes[1], (0, 0, 0))
        self.assertEqual(lanes[2], (0, 0, 0))
        self.assertEqual(plasma_on, (0, 0, 0))
        self.assertEqual(material_color, (255, 255, 255))
        self.assertTrue(fixed_alpha)

    def test_xbox_emission_lanes_animated_plasma_tracks_only_plasma_response(self):
        glow_plane = _solid_plane(4, 4, (128, 0, 200, 255))
        illumination = _make_illumination(bitmap=0x2002, plasma_fn=6, plasma_on=(1.0, 1.0, 1.0))
        glow, pending = _xbox_emission_lanes(illumination, {(0x2002, 0): glow_plane}, lightmap_page=2)
        self.assertIsNotNone(glow)
        self.assertEqual(pending, ("plasma-response",))

    def test_xbox_emission_lanes_fails_closed_on_alpha_test_and_missing_plane(self):
        glow_plane = _solid_plane(2, 2, (0, 0, 0, 255))
        glow, pending = _xbox_emission_lanes(
            _make_illumination(bitmap=0x2003, env_flags=1), {(0x2003, 0): glow_plane}, lightmap_page=0
        )
        self.assertIsNone(glow)
        self.assertEqual(pending, ("bump-alpha-test",))
        with self.assertRaises(SourceError) as ctx:
            _xbox_emission_lanes(_make_illumination(bitmap=0x2999), {}, lightmap_page=0)
        self.assertEqual(ctx.exception.code, "MISSING_SOURCE")

    def test_chillout_strips_two_pass_avoids_lightmap_padding_blowout(self):
        """Regression test for Chill Out covenant metal strips wide neon yellow/red blowout.

        A lightmap with bright yellow (255,255,0) and red (255,0,0) unused atlas padding
        at (u=1,v=1)/(u=0,v=1) MUST NOT bleed onto emissive surfaces whose tiled base_uv + (1,1)
        would clamp into the atlas corners, and self-illumination must compose via the exact
        Xbox two-pass pipeline: base * min(255, lm * material_color + emitted).
        """
        defs = _FakeDefinitions()
        senv_bytes = _build_senv_bytes(env_flags=0, base_datum=0x1001)
        reader = _FakeReader(
            [_FakeTag(0x3001, "senv", 0, r"levels\a50\shaders\covenant metal strips wide")],
            senv_bytes,
        )
        # Base plane: dark Covenant steel (115, 110, 136) on left half, bright strip (189, 195, 214) on right half
        base_raw = bytearray()
        glow_raw = bytearray()
        for _y in range(4):
            for x in range(4):
                if x < 2:
                    base_raw.extend((115, 110, 136, 255))
                    glow_raw.extend((0, 0, 0, 255))
                else:
                    base_raw.extend((189, 195, 214, 255))
                    glow_raw.extend((148, 0, 0, 255))
        # Lightmap atlas: valid interior texels are dark blue-grey (40, 44, 64),
        # while the right/bottom atlas padding edges are Bungie tool's pure red & yellow!
        lm_raw = bytearray()
        for y in range(4):
            for x in range(4):
                if x == 3 and y == 3:
                    lm_raw.extend((255, 255, 0, 255))  # yellow atlas padding sentinel
                elif x == 3 or y == 3:
                    lm_raw.extend((255, 0, 0, 255))    # red atlas padding sentinel
                else:
                    lm_raw.extend((40, 44, 64, 255))

        planes = {
            (0x1001, 0): (4, 4, bytes(base_raw)),
            (0x1002, 0): (4, 4, bytes(glow_raw)),
            (0x1003, 0): (4, 4, bytes(lm_raw)),
        }
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0x1003,
                "lightmaps": [{"bitmap_index": 0}],
                "surfaces": [[0, 1, 2]],
                "materials": [{
                    "shader_datum": 0x3001,
                    "lightmap": 0,
                    "first_surface": 0,
                    "surface_count": 1,
                    # Tiled base_uv > 1.0 that previously clamped (base_uv + 1) to lightmap (1, 1)!
                    "vertices": [
                        {"uv": [1.0, 0.0]},
                        {"uv": [2.0, 0.0]},
                        {"uv": [1.5, 3.0]},
                    ],
                    # Lightmap UV cleanly inside the dark blue-grey interior
                    "lightmap_vertices": [
                        {"uv": [0.1, 0.1]},
                        {"uv": [0.4, 0.1]},
                        {"uv": [0.25, 0.4]},
                    ],
                }],
            }]
        }
        emission = {0x3001: _make_illumination(bitmap=0x1002)}
        starts1, surfs1, patches1, unres1, meas1, passes1, em1 = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission=emission, xbox_authority=True, default_2d=0x9000,
        )
        # Repeat cook must be byte-identical
        starts2, surfs2, patches2, unres2, meas2, passes2, em2 = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission=emission, xbox_authority=True, default_2d=0x9000,
        )
        self.assertEqual((starts1, surfs1, patches1, unres1, meas1, passes1, em1),
                         (starts2, surfs2, patches2, unres2, meas2, passes2, em2))
        self.assertEqual(len(patches1), 1)
        self.assertEqual(em1["static_pass_surfaces"], 1)
        self.assertEqual(em1["unresolved_surfaces"], 0)
        self.assertEqual(em1["pending_components"], {})
        self.assertGreater(meas1["fixed_emission_samples"], 0)

        # Decode CLUT4 palette & pixels: zero yellow/red blowout, dark cool Covenant palette!
        palette = struct.unpack_from(">16H", patches1[0], 0)
        self.assertEqual(sum(1 for c in palette if _highlight565(c)), 0)
        decoded = decode_clut4(patches1[0], width=WIDTH, height=HEIGHT)
        max_r = max((c & 31) * 8 for c in decoded if c)
        max_b = max(((c >> 10) & 31) * 8 for c in decoded if c)
        self.assertLess(max_r, 80, "Steel + cyan glow should never blow out red")
        self.assertGreater(max_b, max_r, "Cool cyan glow should remain blue-dominant")

    def test_material_color_modulates_lightmap_before_base_multiply(self):
        """Verify Chiron red light-door (base=(255,0,0), material_color=(1,0,0)) stays pure red."""
        defs = _FakeDefinitions()
        reader = _FakeReader(
            [_FakeTag(0x3002, "senv", 0, r"levels\a10\shaders\light-door closed")],
            _build_senv_bytes(env_flags=0, base_datum=0x1011),
        )
        planes = {
            (0x1011, 0): _solid_plane(2, 2, (255, 0, 0, 255)),
            (0x1012, 0): _solid_plane(2, 2, (255, 0, 0, 255)),
            (0x1013, 0): _solid_plane(2, 2, (128, 128, 128, 255)),
        }
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0x1013,
                "lightmaps": [{"bitmap_index": 0}],
                "surfaces": [[0, 1, 2]],
                "materials": [{
                    "shader_datum": 0x3002,
                    "lightmap": 0,
                    "first_surface": 0,
                    "surface_count": 1,
                    "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                    "lightmap_vertices": [{"uv": [0.25, 0.25]}, {"uv": [0.75, 0.25]}, {"uv": [0.25, 0.75]}],
                }],
            }]
        }
        emission = {
            0x3002: _make_illumination(
                bitmap=0x1012,
                primary_on=(1.0, 0.05098, 0.05098),
                material_color=(1.0, 0.0, 0.0),
            )
        }
        _, _, patches, _, _, _, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission=emission, xbox_authority=True, default_2d=0x9000,
        )
        decoded = decode_clut4(patches[0], width=WIDTH, height=HEIGHT)
        for c in decoded:
            self.assertEqual(c & 31, 31)          # R = 31 (255)
            self.assertEqual((c >> 5) & 31, 0)    # G = 0 (masked by base=(255,0,0))
            self.assertEqual((c >> 10) & 31, 0)   # B = 0

    def test_death_island_water_trim_valid_and_fail_closed(self):
        valid_world = {
            "source_header": {"name": "deathisland"},
            "tag_graph": {
                "nodes": [
                    {"datum": 10, "class": "swat", "name": r"levels\b30\shaders\water"},
                    {"datum": 11, "class": "swat", "name": r"levels\test\deathisland\shaders\distant water"},
                ]
            },
            "bsps": [{
                "surfaces": [[0, 1, 2]] * 100,
                "materials": [
                    {"shader_datum": 10, "first_surface": 20, "surface_count": 40},
                    {"shader_datum": 11, "first_surface": 60, "surface_count": 32},
                ],
            }],
        }
        self.assertEqual(
            death_island_water_trim(valid_world),
            {
                "first": 20, "count": 72,
                "shore_first": 20, "shore_count": 40,
                "distant_first": 60, "distant_count": 32,
            },
        )
        # Non-Death-Island returns None
        other_world = {"source_header": {"name": "chillout"}}
        self.assertIsNone(death_island_water_trim(other_world))
        # Overlapping or non-contiguous water ranges fail closed
        for bad_first in (50, 65):
            bad_world = {
                "source_header": {"name": "deathisland"},
                "tag_graph": valid_world["tag_graph"],
                "bsps": [{
                    "surfaces": [[0, 1, 2]] * 120,
                    "materials": [
                        {"shader_datum": 10, "first_surface": 20, "surface_count": 40},
                        {"shader_datum": 11, "first_surface": bad_first, "surface_count": 32},
                    ],
                }],
            }
            with self.assertRaises(SourceError) as ctx:
                death_island_water_trim(bad_world)
            self.assertEqual(ctx.exception.code, "INTEGRITY")

    def test_xbox_environment_authority_tracks_bsp_pass_and_fails_closed(self):
        self.assertIn("self_illumination_bsp_pass", XBOX_ENVIRONMENT_PROGRAMS)
        self.assertIn("self_illumination_bsp_setup", XBOX_ENVIRONMENT_PROGRAMS)
        self.assertEqual(XBOX_ENVIRONMENT_PROGRAMS["self_illumination_bsp_pass"], (0x44740, 0x4479f))
        self.assertEqual(XBOX_ENVIRONMENT_PROGRAMS["self_illumination_bsp_setup"], (0x68660, 0x68755))
        with self.assertRaises(SourceError) as ctx:
            xbox_environment_authority(b"XBEH" + b"\x00" * 16)
        self.assertEqual(ctx.exception.code, "UNSUPPORTED_VERSION")

    def test_invisible_additive_radiosity_emitters_omitted_as_no_patch(self):
        """Pure additive all-black (c10_inv) and null-map radiosity emitters stay NO_PATCH."""
        defs = _FakeDefinitions()
        mem = bytearray()
        # sotr at 0: fb=3 (add), 1 map at offset 14
        sotr_addr = len(mem)
        mem += struct.pack("<HIII", 3, 1, 14, 0)
        mem += struct.pack("<5f12xI", 1.0, 1.0, 0.0, 0.0, 0.0, 0x2001)
        # schi at len(mem): fb=3 (add), 1 null map (0xffffffff)
        schi_addr = len(mem)
        schi_map_addr = schi_addr + defs.size("ShaderTransparentChicago")
        mem += struct.pack("<BHHHHIII", 0, 0, 3, 0, 0, 0, 0, 0)
        mem += struct.pack("<III", 1, schi_map_addr, 0)
        mem += struct.pack("<I", 0)
        mem += struct.pack("<HHH6f12xI", 0, 0, 0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0xffffffff)
        mem += struct.pack("<HH3fHH3fHH3f", 0, 0, 1.0, 0.0, 1.0, 0, 0, 1.0, 0.0, 1.0, 0, 0, 1.0, 0.0, 360.0)

        reader = _FakeReader(
            [
                _FakeTag(0x4001, "sotr", sotr_addr, r"levels\test\damnation\shaders\dam_conelight"),
                _FakeTag(0x4002, "schi", schi_addr, r"levels\test\icefields\shaders\icefields_light"),
            ],
            bytes(mem),
        )
        planes = {(0x2001, 0): _solid_plane(4, 4, (0, 0, 0, 255))}
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0xffffffff,
                "lightmaps": [],
                "surfaces": [[0, 1, 2], [0, 1, 2]],
                "materials": [
                    {
                        "shader_datum": 0x4001, "lightmap": -1, "first_surface": 0, "surface_count": 1,
                        "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                    },
                    {
                        "shader_datum": 0x4002, "lightmap": -1, "first_surface": 1, "surface_count": 1,
                        "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                    },
                ],
            }]
        }
        _, surfs, patches, unres, _, passes, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission={}, xbox_authority=True, default_2d=0x9000,
        )
        self.assertEqual(surfs, [NO_PATCH, NO_PATCH])
        self.assertEqual(patches, [])
        self.assertEqual(passes, {})
        self.assertEqual(unres, {"sotr-omitted-invisible": 1, "schi-omitted-invisible": 1})

    def test_emissive_light_panel_cooked_and_deduplicated_and_sparse_decal_cutout(self):
        """Repeated emissive light panels deduplicate to 1 patch; sparse additive decals key out black."""
        defs = _FakeDefinitions()
        mem = bytearray()
        # sotr 0 (light panel, opaque)
        light_addr = len(mem)
        light_map = light_addr + defs.size("ShaderTransparentGeneric")
        mem += struct.pack("<HIII", 3, 1, light_map, 0)
        mem += struct.pack("<5f12xI", 1.0, 1.0, 0.0, 0.0, 0.0, 0x2010)
        # sotr 1 (sparse red arrow decal: 75% black, 25% red)
        decal_addr = len(mem)
        decal_map = decal_addr + defs.size("ShaderTransparentGeneric")
        mem += struct.pack("<HIII", 3, 1, decal_map, 0)
        mem += struct.pack("<5f12xI", 1.0, 1.0, 0.0, 0.0, 0.0, 0x2011)

        decal_raw = bytearray()
        for _y in range(8):
            for x in range(8):
                decal_raw.extend((240, 0, 0, 255) if x == 0 else (0, 0, 0, 255))
        planes = {
            (0x2010, 0): _solid_plane(4, 4, (180, 200, 220, 255)),
            (0x2011, 0): (8, 8, bytes(decal_raw)),
        }
        reader = _FakeReader(
            [
                _FakeTag(0x4010, "sotr", light_addr, r"levels\test\hangemhigh\shaders\hangemhigh blue light"),
                _FakeTag(0x4011, "sotr", decal_addr, r"levels\test\dangercanyon\shaders\dangercanyon_arrow_red"),
            ],
            bytes(mem),
        )
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0xffffffff,
                "lightmaps": [],
                "surfaces": [[0, 1, 2], [0, 1, 2], [0, 1, 2]],
                "materials": [
                    {
                        "shader_datum": 0x4010, "lightmap": -1, "first_surface": 0, "surface_count": 2,
                        "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                    },
                    {
                        "shader_datum": 0x4011, "lightmap": -1, "first_surface": 2, "surface_count": 1,
                        "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                    },
                ],
            }]
        }
        _, surfs, patches, unres, _, passes, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission={}, xbox_authority=True, default_2d=0x9000,
        )
        self.assertEqual(unres, {})
        self.assertEqual(passes, {"generic-emissive-opaque": 2, "generic-additive-cutout": 1})
        self.assertEqual(surfs[0], surfs[1], "Identical light panel surfaces must share one patch ID")
        self.assertEqual(len(patches), 2)
        decal_decoded = decode_clut4(patches[surfs[2]], width=WIDTH, height=HEIGHT)
        self.assertGreater(decal_decoded.count(0), 64, "Black margin of additive decal must be transparent")
        self.assertTrue(any((c & 31) >= 24 for c in decal_decoded if c), "Red arrow pixels must survive cutout")

    def test_glass_shader_keeps_opaque_frame_and_translucent_pane(self):
        """ShaderTransparentGlass (sgla) cooks opaque diffuse borders and transparent mesh panes."""
        defs = _FakeDefinitions()
        mem = struct.pack(
            "<3ff3ff3f12xIf12xI",
            0.45, 0.62, 0.67,
            0.75, 0.37, 0.51, 0.62,
            0.65, 0.61, 0.71, 0.79,
            0x2021,
            1.0,
            0x2020,
        )
        # Left edge opaque etched border (alpha=220), majority clear pane (alpha=24)
        diff_raw = bytearray()
        for _y in range(8):
            for x in range(8):
                diff_raw.extend((140, 160, 180, 220) if x < 2 else (20, 30, 45, 24))
        planes = {
            (0x2020, 0): (8, 8, bytes(diff_raw)),
            (0x2021, 0): _solid_plane(4, 4, (60, 80, 100, 255)),
        }
        reader = _FakeReader([_FakeTag(0x4020, "sgla", 0, r"levels\b30\shaders\glass floor")], mem)
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0xffffffff,
                "lightmaps": [],
                "surfaces": [[0, 1, 2]],
                "materials": [{
                    "shader_datum": 0x4020, "lightmap": -1, "first_surface": 0, "surface_count": 1,
                    "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                }],
            }]
        }
        _, surfs, patches, unres, _, passes, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission={}, xbox_authority=True, default_2d=0x9000,
        )
        self.assertEqual(unres, {})
        self.assertEqual(passes, {"glass-diffuse-reflection": 1})
        decoded = decode_clut4(patches[surfs[0]], width=WIDTH, height=HEIGHT)
        transparent = decoded.count(0)
        self.assertGreater(transparent, 20, "Clear glass pane must remain see-through")
        self.assertLess(transparent, len(decoded) - 20, "Etched glass frame and mesh sheen must remain visible")

    def test_scex_multi_stage_combiner_cooks_green_teleporter_shield(self):
        """Multi-stage scex add/multiply combiner resolves PC teleporter_shield into translucent green."""
        defs = _FakeDefinitions()
        mem = bytearray()
        scex_addr = 0
        stages_addr = defs.size("ShaderTransparentChicagoExtended")
        mem += struct.pack("<HIII", 3, 4, stages_addr, 0)
        stage_defs = [
            (4, 10, 0x2030),  # dust add
            (2, 10, 0x2030),  # dust multiply
            (4, 2, 0x2031),   # mask add, alpha multiply
            (0, 0, 0x2031),   # mask
        ]
        for cf, af, bm in stage_defs:
            mem += struct.pack("<HHH6f12xI", 0, cf, af, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, bm)
            mem += struct.pack("<HH3fHH3fHH3f", 0, 0, 1.0, 0.0, 1.0, 0, 0, 1.0, 0.0, 1.0, 0, 0, 1.0, 0.0, 360.0)
        planes = {
            (0x2030, 0): _solid_plane(4, 4, (90, 90, 90, 255)),
            (0x2031, 0): _solid_plane(4, 4, (0, 120, 0, 100)),
        }
        reader = _FakeReader(
            [_FakeTag(0x4030, "scex", scex_addr, r"scenery\teleporter_shield\shaders\teleporter_shield")],
            bytes(mem),
        )
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0xffffffff,
                "lightmaps": [],
                "surfaces": [[0, 1, 2]],
                "materials": [{
                    "shader_datum": 0x4030, "lightmap": -1, "first_surface": 0, "surface_count": 1,
                    "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                }],
            }]
        }
        _, surfs, patches, unres, _, passes, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission={}, xbox_authority=False, default_2d=0x9000,
        )
        self.assertEqual(unres, {})
        self.assertEqual(passes, {"chicago-extended-scex-multi": 1})
        decoded = decode_clut4(patches[surfs[0]], width=WIDTH, height=HEIGHT)
        opaque = [c for c in decoded if c]
        self.assertGreater(len(opaque), 0)
        self.assertGreater(decoded.count(0), 0, "Teleporter shield mid-alpha must remain translucent")
        for c in opaque:
            self.assertEqual(c & 31, 0)
            self.assertGreater((c >> 5) & 31, 15, "Teleporter shield must be green-dominant")
            self.assertEqual((c >> 10) & 31, 0)

    def test_waves_four_stage_combiner_preserves_stage0_alpha_mask(self):
        """Death Island 4-stage waves scex must preserve stage 0 mask transparency."""
        defs = _FakeDefinitions()
        mem = bytearray()
        stages_addr = defs.size("ShaderTransparentChicagoExtended")
        mem += struct.pack("<HIII", 0, 4, stages_addr, 0)
        stage_defs = [
            (2, 2, 0x2040),  # waves mask (multiply)
            (9, 9, 0x2041),  # waves (blend current alpha)
            (9, 9, 0x2041),  # waves (blend current alpha)
            (0, 0, 0x2042),  # opaque water detail (alpha=255)
        ]
        for cf, af, bm in stage_defs:
            mem += struct.pack("<HHH6f12xI", 0, cf, af, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, bm)
            mem += struct.pack("<HH3fHH3fHH3f", 0, 0, 1.0, 0.0, 1.0, 0, 0, 1.0, 0.0, 1.0, 0, 0, 1.0, 0.0, 360.0)
        # Left half mask alpha=0 (beach), right half mask alpha=220 (foam line)
        mask_raw = bytearray()
        for _y in range(8):
            for x in range(8):
                mask_raw.extend((150, 160, 165, 0 if x < 4 else 220))
        planes = {
            (0x2040, 0): (8, 8, bytes(mask_raw)),
            (0x2041, 0): _solid_plane(4, 4, (140, 165, 175, 180)),
            (0x2042, 0): _solid_plane(4, 4, (215, 218, 222, 255)),
        }
        @dataclass(frozen=True)
        class _FourccTag(_FakeTag):
            group: str = "scex"
        reader = _FakeReader(
            [_FourccTag(0x4040, "scex", 0, r"levels\b30\shaders\waves")],
            bytes(mem),
        )
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0xffffffff,
                "lightmaps": [],
                "surfaces": [[0, 1, 2]],
                "materials": [{
                    "shader_datum": 0x4040, "lightmap": -1, "first_surface": 0, "surface_count": 1,
                    "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                }],
            }]
        }
        _, surfs, patches, unres, _, passes, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission={}, xbox_authority=False, default_2d=0x9000,
        )
        self.assertEqual(unres, {})
        self.assertEqual(passes, {"chicago-extended-water": 1})
        decoded = decode_clut4(patches[surfs[0]], width=WIDTH, height=HEIGHT)
        self.assertGreater(decoded.count(0), 60, "Stage 0 waves mask alpha=0 must stay transparent")
        self.assertTrue(any(c != 0 for c in decoded), "Wave foam band must survive cutout")

    def test_empty_and_sparse_wave_cutout_patches_omitted_as_no_patch(self):
        """Fully transparent patches and sparse <=12.5% wave fringes emit NO_PATCH."""
        defs = _FakeDefinitions()
        mem = bytearray()
        stages_addr = defs.size("ShaderTransparentChicagoExtended")
        mem += struct.pack("<HIII", 0, 2, stages_addr, 0)
        for cf, af, bm in ((2, 2, 0x2060), (0, 0, 0x2061)):
            mem += struct.pack("<HHH6f12xI", 0, cf, af, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, bm)
            mem += struct.pack("<HH3fHH3fHH3f", 0, 0, 1.0, 0.0, 1.0, 0, 0, 1.0, 0.0, 1.0, 0, 0, 1.0, 0.0, 360.0)
        # 8x8 mask: only 1 corner texel (x=7, y=7) has alpha=200 (sparse <=12.5% fringe),
        # and another plane is 100% alpha=0.
        sparse_raw = bytearray()
        for y in range(8):
            for x in range(8):
                sparse_raw.extend((200, 215, 225, 200 if (x == 7 and y == 7) else 0))
        planes = {
            (0x2060, 0): (8, 8, bytes(sparse_raw)),
            (0x2061, 0): _solid_plane(4, 4, (210, 220, 230, 255)),
        }
        @dataclass(frozen=True)
        class _FourccTag(_FakeTag):
            group: str = "scex"
        reader = _FakeReader(
            [_FourccTag(0x4060, "scex", 0, r"levels\b30\shaders\waves")],
            bytes(mem),
        )
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0xffffffff,
                "lightmaps": [],
                "surfaces": [[0, 1, 2], [3, 4, 5]],
                "materials": [{
                    "shader_datum": 0x4060, "lightmap": -1, "first_surface": 0, "surface_count": 2,
                    "vertices": [
                        {"uv": [0.0, 0.0]}, {"uv": [0.4, 0.0]}, {"uv": [0.0, 0.4]},  # 100% empty
                        {"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [1.0, 1.0]},  # sparse 1-texel corner
                    ],
                }],
            }]
        }
        _, surfs, patches, unres, meas, passes, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission={}, xbox_authority=False, default_2d=0x9000,
        )
        self.assertEqual(unres, {})
        self.assertEqual(passes, {"chicago-extended-water": 2})
        self.assertEqual(surfs, [NO_PATCH, NO_PATCH])
        self.assertEqual(patches, [])
        self.assertEqual(meas["opaque_samples"], 0)

    def test_swat_water_respects_base_alpha_cutout_and_teal_tint(self):
        """Ocean swat preserves base-map shoreline cutout and cool teal tint (no white washout)."""
        defs = _FakeDefinitions()
        mem = struct.pack(
            "<12xIf3ff3f12xIf12xI",
            0x2050,
            0.10, 0.30, 0.51, 0.49,
            1.00, 1.00, 1.00, 1.00,
            0x2051,
            50.0,
            0x2052,
        )
        # Left half alpha=0 (island cutout), right half alpha=255 (open ocean), pure white RGB
        base_raw = bytearray()
        for _y in range(8):
            for x in range(8):
                base_raw.extend((255, 255, 255, 0 if x < 4 else 255))
        planes = {
            (0x2050, 0): (8, 8, bytes(base_raw)),
            (0x2051, 0): _solid_plane(4, 4, (110, 120, 175, 255)),
            (0x2052, 0): _solid_plane(4, 4, (128, 128, 255, 255)),
        }
        reader = _FakeReader([_FakeTag(0x4050, "swat", 0, r"levels\b30\shaders\water")], mem)
        world = {
            "bsps": [{
                "lightmaps_bitmap_datum": 0xffffffff,
                "lightmaps": [],
                "surfaces": [[0, 1, 2]],
                "materials": [{
                    "shader_datum": 0x4050, "lightmap": -1, "first_surface": 0, "surface_count": 1,
                    "vertices": [{"uv": [0.0, 0.0]}, {"uv": [1.0, 0.0]}, {"uv": [0.0, 1.0]}],
                }],
            }]
        }
        _, surfs, patches, unres, _, passes, _ = _surface_patches(
            reader, defs, world, planes, Budget(60),
            emission={}, xbox_authority=False, default_2d=0x9000,
        )
        self.assertEqual(unres, {})
        self.assertEqual(passes, {"water-reflection-ripple": 1})
        decoded = decode_clut4(patches[surfs[0]], width=WIDTH, height=HEIGHT)
        self.assertGreater(decoded.count(0), 60, "Base map alpha=0 island silhouette must stay transparent")
        opaque = [c for c in decoded if c]
        self.assertGreater(len(opaque), 20)
        avg_r = sum((c & 31) * 8 for c in opaque) / len(opaque)
        avg_b = sum(((c >> 10) & 31) * 8 for c in opaque) / len(opaque)
        self.assertLess(avg_r, 120, "Ocean water must not blow out white")
        self.assertGreater(avg_b, avg_r + 20, "Ocean water must stay cool blue-teal")


class TextureTransferTests(unittest.TestCase):
    def test_packed_coordinates(self):
        from pathlib import Path
        import os
        import shutil
        import subprocess
        import tempfile
        cc = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("No host C compiler available")
        source = (Path(__file__).resolve().parents[1] / "target/saturn/scene_transaction.c").read_text()
        start = source.index("static inline __attribute__((always_inline)) int valid_quad_coords(")
        code = """
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
typedef uint32_t __attribute__((may_alias)) SceneWord32;
typedef struct {
    uint16_t prefix[6];
    int16_t xa,ya,xb,yb,xc,yc,xd,yd;
    uint16_t tail[2];
} jo_vdp1_command;
""" + source[start:source.index("\n}",start)+2] + """
int main(void) {
    _Alignas(4) jo_vdp1_command c={0};
    int16_t *p[]={&c.xa,&c.ya,&c.xb,&c.yb,&c.xc,&c.yc,&c.xd,&c.yd};
    for(unsigned j=0;j<8;++j) *p[j]=j&1 ? 1023 : -1024;
    for(unsigned j=0;j<8;++j) {
        for(int v=-32768;v<=32767;++v) {
            *p[j]=(int16_t)v;
            assert(valid_quad_coords(&c)==(v>=-1024 && v<=1023));
        }
        *p[j]=j&1 ? -1 : 0;
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp)/"coordinates.c", Path(tmp)/"coordinates.exe"
            src.write_text(code, encoding="utf-8")
            subprocess.run([cc,"-std=c11","-O2",str(src),"-o",str(exe)],check=True)
            subprocess.run([str(exe)],check=True)

    def test_sequential_vram_runs(self):
        from pathlib import Path
        import os
        import shutil
        import subprocess
        import tempfile
        cc = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("No host C compiler available")
        root = Path(__file__).resolve().parents[1]
        target = root / "target/saturn"
        header = (target / "render_patch_cache.h").read_text()
        source = (target / "render_patch_cache.c").read_text()
        bank = (root / "src/render_patch_bank.c").read_text()
        code = """
#include "hc/render_patch_bank.h"
#include <string.h>
#include <stdbool.h>
#include <assert.h>
typedef HcStatus (*HcSaturnMapRead)(void *, uint32_t, uint32_t, HcBuffer *);
enum { S=32, N=84, B=HC_RENDER_PATCH_BYTES, K=HC_MAP_SECTOR_BYTES };
static uint8_t memory[S*B], payload[4*K];
static unsigned copies, fail_offset=UINT32_MAX;
#define JO_VDP1_VRAM ((uintptr_t)memory)
static void jo_dma_copy(const void *src,void *dst,unsigned n) {
    assert((uint8_t *)dst>=memory && (uint8_t *)dst+n<=memory+sizeof(memory) && n<=K);
    memcpy(dst,src,n);
    ++copies;
}
static uint32_t be32(const uint8_t *p) { (void)p; assert(0); return 0; }
static HcStatus read_bytes(void *ctx,uint32_t offset,uint32_t n,HcBuffer *buf) {
    assert(offset+n<=sizeof(payload) && n<=buf->capacity);
    if (offset==fail_offset) return HC_IO_ERROR;
    memcpy(buf->data,(uint8_t *)ctx+offset,n);
    buf->used=n;
    return HC_OK;
}
HcStatus hc_render_patch_validate_sector(const HcRenderPatchBank *b,uint32_t off,const void *p,size_t n) {
    assert(n==K && !memcmp(payload+off,p,n)); return HC_OK;
}
HcStatus hc_render_patch_validate(const HcRenderPatch *p,const void *data,size_t n) {
    assert(n==B && !memcmp(payload+p->sector_offset+p->patch_offset,data,n)); return HC_OK;
}
"""
        code += header[header.index("typedef struct {"):header.index("size_t hc_saturn_patch_cache_workspace")]
        code += bank[bank.index("HcStatus hc_render_patch_at("):bank.index("HcStatus hc_render_patch_validate_sector(")]
        code += source[source.index("enum {\n    PATCH_WORKSPACE"):source.index("#ifdef HC_RENDER_WORLD_CLIP\n#include")]
        code += source[source.index("static const uint8_t patch_bit["):source.index("static inline int proxy(")]
        code += source[source.index("typedef struct { uint32_t first, count; }"):source.index("HC_PATCH_COLD HcStatus hc_saturn_patch_cache_prefill")]
        code += """
int main(void) {
    for (unsigned b=0;b<8;++b) assert(patch_bit[b]==(1u<<b));
    for (unsigned bits=1;bits<256;++bits) {
        unsigned bit=(bits & 15u) ? first_bit[bits & 15u] : 4u+first_bit[bits >> 4];
        assert(bit<8 && (bits & (0u-bits))==patch_bit[bit]);
    }
    uint8_t sector[K], needed_bits[(N+7)/8]={0};
    uint16_t slots[S],lookup[N];
    memset(slots,255,sizeof(slots)); memset(lookup,255,sizeof(lookup));
    HcRenderPatchBank bank={.index=payload,.patches=N,.sector_crc=1};
    HcSaturnPatchCache cache={.bank=&bank,.sector=sector,.slots=S,.slot_patch=slots,
        .patch_slot=lookup,.needed=needed_bits,.read=read_bytes,.read_context=payload,
        .validated_ram_bytes=3*K,.sector_offset=UINT32_MAX};
    for (unsigned i=0;i<N;++i)
        memset(payload+(i/21)*K+(i%21)*B,i+1,B);
    PatchRun run={0};
    for (unsigned i=0;i<S;++i) assert(load_patch(&cache,i,&run)==HC_OK);
    flush_run(&cache,&run);
    assert(copies==2 && cache.cursor==0);
    needed_bits[0]=4; /* protect slot 2 */
    for (unsigned i=S;i<40;++i) assert(load_patch(&cache,i,&run)==HC_OK);
    fail_offset=(40/21)*K+(40%21)*B;
    assert(load_patch(&cache,40,&run)==HC_IO_ERROR);
    flush_run(&cache,&run);
    assert(lookup[40]==HC_RENDER_NO_PATCH && slots[2]==2 && copies==4);
    assert(load_patch(&cache,41,&run)==HC_OK);
    assert(load_patch(&cache,64,&run)==HC_OK); /* first unverified sector */
    assert(!run.count && copies==6 && cache.sector_reads==1);
    for (unsigned i=0;i<S;++i) {
        unsigned id=slots[i];
        assert(id<N && lookup[id]==i);
        assert(!memcmp(memory+i*B,payload+(id/21)*K+(id%21)*B,B));
    }
#ifdef HC_NEAR32
    /* Exercise both sides of every sector-aligned split. The ordinary
       reader is unavailable throughout the verified part of the test. */
    for (unsigned split=0; split<=3; ++split) {
        uint8_t high[3*K], low[3*K];
        memcpy(high,payload,split*K);
        memcpy(low,payload+split*K,(3-split)*K);
        cache.verified_high=split ? high : NULL;
        cache.verified_low=split<3 ? low : NULL;
        cache.high_bytes=split*K;
        cache.read=NULL;
        cache.cursor=0;
        memset(slots,255,sizeof(slots));
        memset(lookup,255,sizeof(lookup));
        memset(needed_bits,0,sizeof(needed_bits));
        for (unsigned id=0; id<63; ++id) {
            assert(load_patch(&cache,id,&run)==HC_OK);
            if ((id&7)==7 || id==62) {
                flush_run(&cache,&run);
                for (unsigned i=0;i<S;++i) if(slots[i]!=HC_RENDER_NO_PATCH) {
                    unsigned active=slots[i];
                    assert(active<N && lookup[active]==i);
                    assert(!memcmp(memory+i*B,payload+(active/21)*K+(active%21)*B,B));
                }
            }
        }
        cache.read=read_bytes;
        fail_offset=3*K;
        assert(load_patch(&cache,63,&run)==HC_IO_ERROR);
        assert(lookup[63]==HC_RENDER_NO_PATCH);
    }
#endif
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp)/"transfer.c", Path(tmp)/"transfer.exe"
            src.write_text(code,encoding="utf-8")
            subprocess.run([cc,"-std=c11","-O2","-I",str(root/"include"),str(src),"-o",str(exe)],check=True)
            subprocess.run([str(exe)],check=True)
            subprocess.run([cc,"-std=c11","-O2","-DHC_NEAR32","-I",str(root/"include"),str(src),"-o",str(exe)],check=True)
            subprocess.run([str(exe)],check=True)


class GlassCoverageTests(unittest.TestCase):
    @staticmethod
    def samples(alpha, size=(16, 8), triangle=False):
        from collections import Counter
        from fractions import Fraction
        from installer.render_runtime import _eval_transparent_patch_colors
        plane = (1, 1, bytes((160, 112, 70, alpha)))
        spec = ('sgla', plane, None, (0, 0, 0), (0, 0, 0), Fraction(1))
        uv = [(Fraction(a), Fraction(b)) for a, b in ((0, 0), (1, 0), (1, 1), (0, 1))]
        return _eval_transparent_patch_colors(spec, uv[:3] if triangle else uv, Counter(), glass_size=size)

    def test_zero_opacity_has_no_pattern(self):
        self.assertEqual(self.samples(0), [0] * 128)

    def test_opaque_preserves_coverage_without_reflection_map(self):
        from installer.render_runtime import _nearest555
        self.assertEqual(self.samples(255), [_nearest555((160, 112, 70))] * 128)

    def test_fractional_area_respects_grid_and_rounding(self):
        for size in ((16, 8), (32, 32)):
            for triangle in (False, True):
                values = self.samples(39, size, triangle)
                self.assertEqual(len(values), size[0] * size[1])
                self.assertEqual(sum(bool(v) for v in values), (39 * len(values) + 127) // 255)


if __name__ == "__main__":
    unittest.main()

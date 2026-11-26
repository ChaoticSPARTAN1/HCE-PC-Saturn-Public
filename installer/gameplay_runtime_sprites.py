"""Bake original first-person weapon and hand poses for the Saturn viewport."""
from array import array
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import sys
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .gameplay_runtime import WEAPON_NAMES
from .gameplay_sniper_scope import SNIPER, _cube_uv, bind_scope_materials, bind_sniper_reflections, paint_scope
from .pc_cache_reader import PcCacheReader
from .source_actor_materials import prepare_actor_materials, source_frame
from .source_animations import bind_skeleton, channel_layout, decode_pose, extract_animations, graph_parents
from .source_bitmaps import load_palette
from .source_models import extract_models
from .source_pack import PackLimits, SourcePack, encode_pack, inspect_pack
from .source_pose import bind_error, compose, frame_transforms, hierarchy, matrix, model_bind, multiply, skin_position, vector
from .source_world import fields
from .xiso import _private_output


FILE_NAME = "MATCHFP.HCF"
BANDED_FILE_NAME = "PLASMAFP.HCB"
UNIFIED_BANDED_FILE_NAME = "MATCHFP.HCB"
METER_FILE_NAME = "PLASMAMETER.hsp"
ARM_MASK_FILE_NAME = "FPARMS.HCM"
ARM_MASK_MAGIC = b"HCFA"
ARM_MASK_VERSION = 1
ARM_MASK_MAX_BYTES = 16 << 10
ARM_MODEL_PATH = "characters\\cyborg\\fp\\fp"
SHIELD_NOISE_BITMAP_PATH = "characters\\elite\\bitmaps\\plasma shield noise"
METER_PACK_LIMIT = 512 << 10
METER_SHADERS = {
    "plasma rifle": "weapons\\plasma rifle\\fp\\shaders\\gauge",
    "plasma pistol": "weapons\\plasma pistol\\shaders\\pp gauge",
}
SECTOR = 2048
ROW = 32
MAX_PACK = 256 << 20
WIDTH = 320
HEIGHTS = (224, 112)
BANDED_POSE_CAPS = (56 << 10, 24 << 10)
SCALE_LADDER = ((0, 1, 1), (1, 2, 1), (2, 2, 2))
NEAR_CLIP = 0.01171875
# Retail camera uses tan(70 degrees / 2) * 0.85 overscan * 3/4.
VERTICAL_TANGENT = math.tan(math.radians(35)) * .85 * .75
SOURCES = (("beavercreek", "xbox", 8), ("dangercanyon", "pc", 10))
BASE_POSES = (0, 2, 7, 8)
MELEE_POSE = 13
PLASMA_POSES = {9: "first-person overheated", 12: "first-person overcharged",
                14: "first-person fire-2", 21: "first-person overheating",
                26: "first-person o-h-exit", 27: "first-person o-h-s-enter"}
OVERHEAT_POSES = {9: "first-person overheated", 21: "first-person overheating"}
SHOTGUN_POSES = {23: "first-person enter", 24: "first-person exit-empty", 25: "first-person exit-full"}
MAGAZINE_WEAPONS = frozenset({"pistol", "assault rifle", "sniper rifle", "rocket launcher",
                              "needler", "shotgun", "flamethrower"})
THERMAL_OVERHEAT_WEAPONS = frozenset({"plasma rifle", "plasma_cannon", "flamethrower"})
NEEDLER_AMMO_SLOT = 17
NEEDLER_AMMO_FRAMES = (20, 15, 10, 5, 0)
CRYSTAL_WEAPONS = frozenset({"needler"})


def _banded_pixels(bounds, pixels):
    _, _, width, height = bounds
    bands, payload = [], bytearray()
    for y in range(0, height, 24):
        occupied = []
        for row in range(y, min(y + 24, height)):
            opaque = [x for x in range(width) if pixels[(row * width + x) * 2] & 0x80]
            if opaque:
                occupied.append((row, opaque[0], opaque[-1]))
        if not occupied:
            continue
        left = min(first for _, first, _ in occupied)
        right = max(last for _, _, last in occupied) + 1
        stride = (right - left + 7) & ~7
        left = min(left, width - stride)
        top, bottom = occupied[0][0], occupied[-1][0] + 1
        bands.append((left, top, stride, bottom - top))
        for row in range(top, bottom):
            start = (row * width + left) * 2
            payload.extend(pixels[start:start + stride * 2])
    if not 0 < len(bands) <= 10:
        raise SourceError("INTEGRITY", "Plasma sprite has no valid opaque bands")
    # Verify the authored pixels with transparent padding restored.
    restored = bytearray(len(pixels))
    start = 0
    for left, top, stride, rows in bands:
        for row in range(top, top + rows):
            dest = (row * width + left) * 2
            restored[dest:dest + stride * 2] = payload[start:start + stride * 2]
            start += stride * 2
    if restored != pixels:
        raise SourceError("INTEGRITY", "Banded plasma sprite does not reproduce its original pixels")
    return bands, bytes(payload)


def _banded_bank(entries):
    selected = [row for row in entries if row[0][3] in PLASMA_POSES]
    if len(selected) != 4 * len(PLASMA_POSES):
        raise SourceError("MISSING_SOURCE", "Incomplete plasma sprite band inventory")
    bank = bytearray(SECTOR)
    receipts = []
    for i, (key, bounds, pixels, clip, frame, _) in enumerate(selected):
        bands, texture = _banded_pixels(bounds, pixels)
        payload = struct.pack(">2I", len(bands), 0) + b"".join(struct.pack(">4H", *b) for b in bands) + texture
        struct.pack_into(">4B3I6HI", bank, 16 + i * ROW, *key, len(bank), len(payload),
                         zlib.crc32(payload), *bounds, clip, frame, 0)
        bank.extend(payload)
        bank.extend(bytes(-len(bank) % SECTOR))
        receipts.append({"key": key, "bands": len(bands), "texture_bytes": len(texture),
                         "source_pixels_sha256": _sha(pixels), "texture_sha256": _sha(texture)})
    struct.pack_into(">4s2H2I", bank, 0, b"HCFB", 1, ROW, len(selected), len(bank))
    return bank, {"file": BANDED_FILE_NAME, "bytes": len(bank), "sha256": _sha(bank), "entries": receipts}


def _unified_banded_bank(entries):
    """Pack all 10 weapons and multi-keyframe/sub-frame poses into HCFB v4 (MATCHFP.HCB)."""
    ordered = sorted(entries, key=lambda row: row[0])
    if not ordered:
        raise SourceError("MISSING_SOURCE", "Unified banded viewmodel bank has no entries")
    index_bytes = (16 + ROW * len(ordered) + SECTOR - 1) // SECTOR * SECTOR
    if index_bytes > 16 * SECTOR:
        raise SourceError("CAPACITY", "Unified banded viewmodel index exceeds 16-sector limit")
    bank = bytearray(index_bytes)
    receipts = []
    max_by_layout = [0, 0]
    group_payloads = {}
    current_group = None
    for i, (key, bounds, pixels, clip, frame, scale_code, trace) in enumerate(ordered):
        edition_id, layout, weapon_id, pose, sub_frame = key
        if not 0 <= sub_frame < 8:
            raise SourceError("INTEGRITY", "First-person sub-frame index is out of range")
        if scale_code not in (0, 1, 2):
            raise SourceError("INTEGRITY", "First-person scale code is out of range")
        bands, texture = _banded_pixels(bounds, pixels)
        cap = BANDED_POSE_CAPS[layout]
        if len(texture) > cap:
            raise SourceError(
                "CAPACITY",
                f"Banded viewmodel pose {key} ({len(texture)} B) exceeds {cap} B slot limit",
            )
        if len(texture) > max_by_layout[layout]:
            max_by_layout[layout] = len(texture)
        payload = struct.pack(">2I", len(bands), 0) + b"".join(struct.pack(">4H", *b) for b in bands) + texture
        crc = zlib.crc32(payload) & 0xFFFFFFFF
        group = (edition_id, layout, weapon_id)
        if group != current_group:
            current_group = group
            group_payloads = {}
        # Deduplicate identical payloads within the same (edition, layout, weapon) group
        # so every weapon remains 100% contiguous on disc for single-read streaming.
        dedup_key = (bounds, scale_code, payload)
        if dedup_key in group_payloads:
            offset = group_payloads[dedup_key]
        else:
            offset = len(bank)
            group_payloads[dedup_key] = offset
            bank.extend(payload)
            bank.extend(bytes(-len(bank) % SECTOR))
        struct.pack_into(
            ">4B3I6H4B", bank, 16 + i * ROW,
            edition_id, layout, weapon_id, pose,
            offset, len(payload), crc, *bounds, clip, frame,
            sub_frame, scale_code, 0, 0,
        )
        receipts.append({
            **trace,
            "key": list(key),
            "sub_frame": sub_frame,
            "scale_code": scale_code,
            "bounds": list(bounds),
            "offset": offset,
            "payload_bytes": len(payload),
            "bands": len(bands),
            "texture_bytes": len(texture),
            "crc32": crc,
            "source_pixels_sha256": _sha(pixels),
            "texture_sha256": _sha(texture),
        })
    struct.pack_into(">4s2H2I", bank, 0, b"HCFB", 4, ROW, len(ordered), len(bank))
    return bytes(bank), {
        "file": UNIFIED_BANDED_FILE_NAME,
        "version": 4,
        "bytes": len(bank),
        "index_bytes": index_bytes,
        "count": len(ordered),
        "max_texture_bytes": {"solo": max_by_layout[0], "split": max_by_layout[1]},
        "sha256": _sha(bank),
        "entries": receipts,
    }


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _json(row):
    return json.dumps(row, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()


def _read(path, limit):
    path = checked_path(path)
    if path.stat().st_size > limit:
        raise SourceError("CAPACITY", "Original sprite source exceeds its byte bound")
    data = path.read_bytes()
    if len(data) > limit:
        raise SourceError("CAPACITY", "Original sprite source grew beyond its byte bound")
    return data


def _retained(root, map_name, member, digest_key):
    root = Path(root)
    receipt = json.loads(_read(root / "MANIFEST.json", 8 << 20))
    rows = [row for row in receipt["rows"] if row["map"] == map_name]
    if len(rows) != 1:
        raise SourceError("MISSING_SOURCE", "First-person source receipt is missing or ambiguous")
    data = _read(root / (map_name + member), MAX_PACK)
    if _sha(data) != rows[0][digest_key]:
        raise SourceError("INTEGRITY", "Retained first-person source hash differs")
    return data


@dataclass(frozen=True)
class _Texture:
    width: int
    height: int
    rgba: bytes
    alpha_test: bool
    uv_scale: tuple
    evidence: dict

    def sample(self, u, v):
        # D3D wrap and linear sampling about the source texel center.
        u = (u % 1) * self.width - .5
        v = (v % 1) * self.height - .5
        x, y = math.floor(u), math.floor(v)
        a, b = u - x, v - y
        i, j = x % self.width, (x + 1) % self.width
        k, l = y % self.height, (y + 1) % self.height
        tl, tr = (k * self.width + i) * 4, (k * self.width + j) * 4
        bl, br = (l * self.width + i) * 4, (l * self.width + j) * 4
        w, x, y, z = (1 - a) * (1 - b), a * (1 - b), (1 - a) * b, a * b

        def channel(c):
            return round(self.rgba[tl + c] * w + self.rgba[tr + c] * x +
                         self.rgba[bl + c] * y + self.rgba[br + c] * z)

        return tuple(channel(c) for c in range(4))

    def color(self, u, v):
        red, green, blue, alpha = self.sample(u,v)
        if self.alpha_test and alpha <= 127:
            return 0
        return 0x8000 | (red >> 3) | (green >> 3) << 5 | (blue >> 3) << 10


class _MeterSamples(_Texture):
    def color(self, u, v):
        # Keep coverage even when the source sample is transparent black.
        return 1 + int.from_bytes(bytes(self.sample(u, v)), "big")


class _SelfIllumTexture(_Texture):
    def __init__(self, width, height, rgba, alpha_test, uv_scale, evidence, mp_tex, illum_rgb):
        super().__init__(width, height, rgba, alpha_test, uv_scale, evidence)
        object.__setattr__(self, "_mp_tex", mp_tex)
        object.__setattr__(self, "_illum_rgb", illum_rgb)

    def sample(self, u, v):
        r, g, b, a = super().sample(u, v)
        mask = self._mp_tex.sample(u, v)[1] / 255.0
        if mask > 0.0:
            ir, ig, ib = self._illum_rgb
            r = min(255, round(r + mask * ir * 255.0))
            g = min(255, round(g + mask * ig * 255.0))
            b = min(255, round(b + mask * ib * 255.0))
        return r, g, b, a


class _GlassCrystalShader:
    """Owned ShaderTransparentGlass (sgla) crystal shell pass with Fresnel & reflection."""
    blend = "glass"

    def __init__(self, diffuse, cube, perp_tint, para_tint, bg_tint, uv_scale, evidence):
        self.diffuse = diffuse
        self.cube = cube
        self.perp_tint = perp_tint
        self.para_tint = para_tint
        self.bg_tint = bg_tint
        self.uv_scale = uv_scale
        self.evidence = evidence

    def shade_rgba(self, u, v, normal, ray):
        nlen = math.sqrt(sum(n * n for n in normal)) if normal else 0.0
        rlen = math.sqrt(sum(r * r for r in ray))
        ndotv = abs(sum(n * r for n, r in zip(normal, ray))) / (nlen * rlen) if (nlen > 1e-8 and rlen > 1e-8) else 0.5
        fresnel = max(0.0, min(1.0, 1.0 - ndotv))
        tint = tuple(a + (b - a) * fresnel for a, b in zip(self.perp_tint, self.para_tint))
        dr, dg, db, da = self.diffuse.sample(u, v) if self.diffuse is not None else (0, 0, 0, 0)
        refl = (0.0, 0.0, 0.0)
        if self.cube is not None and nlen > 1e-8:
            twice_dot = 2.0 * sum(r * n for r, n in zip(ray, normal)) / (nlen * nlen)
            forward, left, up = (r - twice_dot * n for r, n in zip(ray, normal))
            face, cu, cv = _cube_uv(-left, up, forward)
            tex = self.cube[face]
            edge = 0.5 / tex.width
            rr, rg, rb, _ = tex.sample(max(edge, min(1.0 - edge, cu)), max(edge, min(1.0 - edge, cv)))
            refl = (rr / 255.0, rg / 255.0, rb / 255.0)
        df = da / 255.0
        # Combine authored glass tint, reflection highlights, and diffuse glass texture.
        r = min(255, round((tint[0] * (0.72 + 0.45 * refl[0]) + (dr / 255.0) * df * 0.65) * 255.0))
        g = min(255, round((tint[1] * (0.72 + 0.45 * refl[1]) + (dg / 255.0) * df * 0.65) * 255.0))
        b = min(255, round((tint[2] * (0.72 + 0.45 * refl[2]) + (db / 255.0) * df * 0.65) * 255.0))
        alpha = min(255, max(140, round((0.60 + 0.32 * fresnel + 0.20 * df) * 255.0)))
        return r, g, b, alpha


class _CoreCrystalShader:
    """Owned ShaderTransparentGeneric/ChicagoExtended/Chicago translucent crystal core pass."""
    def __init__(self, maps, tint_rgb, blend_mode, uv_scale, evidence):
        self.maps = maps
        self.tint_rgb = tint_rgb
        self.blend = blend_mode
        self.uv_scale = uv_scale
        self.evidence = evidence

    def shade_rgba(self, u, v, _normal, _ray):
        if not self.maps:
            return 0, 0, 0, 0
        # Multiply/combine mask & plasma maps authored on the shader.
        intensity = 1.0
        mr, mg, mb = 255.0, 255.0, 255.0
        for idx, tex in enumerate(self.maps):
            sr, sg, sb, sa = tex.sample(u, v)
            if idx == len(self.maps) - 1:
                # Final mask bitmap (e.g. needle plasma mask) shapes the core glow.
                intensity *= sa / 255.0
                if sr | sg | sb:
                    mr, mg, mb = sr, sg, sb
            else:
                lum = (sr + sg + sb) / (3.0 * 255.0)
                intensity *= 0.45 + 0.55 * lum
        if intensity <= 0.02:
            return 0, 0, 0, 0
        tr, tg, tb = self.tint_rgb
        r = min(255, round(intensity * (0.70 * tr * 255.0 + 0.30 * mr)))
        g = min(255, round(intensity * (0.70 * tg * 255.0 + 0.30 * mg)))
        b = min(255, round(intensity * (0.70 * tb * 255.0 + 0.30 * mb)))
        alpha = min(255, round(intensity * 255.0))
        return r, g, b, alpha


def _composite_self_illum(rgba, mp_rgba, illum_rgb):
    ir, ig, ib = illum_rgb
    out = bytearray(rgba)
    for i in range(0, len(out), 4):
        mask = mp_rgba[i + 1]
        if mask:
            f = mask / 255.0
            out[i] = min(255, round(out[i] + f * ir * 255.0))
            out[i + 1] = min(255, round(out[i + 1] + f * ig * 255.0))
            out[i + 2] = min(255, round(out[i + 2] + f * ib * 255.0))
    return bytes(out)


class _Materials:
    def __init__(self, reader, definitions, raw, metadata):
        start = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) // 16 * 16
        self.raw = memoryview(raw)[start:]
        self.chunks = {row["name"]: row for row in metadata["chunks"]}
        graph = json.loads(self.chunk("source-shader-graph.json"))
        self.nodes = {row["datum"]: row for row in graph["nodes"]}
        self.edges = {(row["from"], row["field"]): row["to"] for row in graph["edges"]}
        self.images = {row["tag_datum"]: row for row in metadata["bitmaps"]
                       if row["descriptor"]["index"] == 0}
        self.reader = reader
        self.definitions = definitions
        self.shaders = {}
        self.translucent_shaders = {}

    def chunk(self, key):
        row = self.chunks[key]
        return bytes(self.raw[row["payload_offset"]:row["payload_offset"] + row["bytes"]])

    def shader(self, datum):
        if datum in self.shaders:
            return self.shaders[datum]
        node = self.nodes[datum]
        if node["class"] != "soso":
            result = (None, node["class"])
        else:
            result = self._model_shader(datum, node)
        self.shaders[datum] = result
        return result

    def _model_shader(self, datum, node):
        layout = fields(self.definitions, node["structure"])
        source = self.reader.read(node["address"], self.definitions.size(node["structure"]))
        if _sha(source) != node["root_structure_sha256"]:
            raise SourceError("INTEGRITY", "First-person source shader differs from retained bytes")
        flags = struct.unpack_from("<H", source, layout["shader model flags"][0])[0]
        if flags & 8:
            return None, "alpha-blended-decal"
        if (datum, "/base map") not in self.edges:
            return None, "soso-no-base-map"
        bitmap_datum = self.edges[datum, "/base map"]
        scales = tuple(struct.unpack_from("<f", source, layout[f"map {axis} scale"][0])[0] for axis in "uv")
        if not all(math.isfinite(x) and x > 0 for x in scales):
            raise SourceError("INTEGRITY", "First-person source shader UV scale is invalid")
        bitmap = self.bitmap(bitmap_datum)
        if bitmap is None:
            return None, "unsupported-base-image"
        width, height, rgba, rgba_sha = bitmap
        evidence = {"shader_datum": datum, "shader_sha256": node["root_structure_sha256"],
                    "bitmap_datum": bitmap_datum, "rgba_sha256": rgba_sha,
                    "two_sided": bool(flags & 2), "uv_scale": scales}
        # Composite owned soso self-illumination (multipurpose map green channel * self-illum color).
        if (datum, "/multipurpose map") in self.edges:
            lo = struct.unpack_from("<3f", source, layout["animation color lower bound"][0])
            hi = struct.unpack_from("<3f", source, layout["animation color upper bound"][0])
            illum = lo if any(0.0 < c <= 1.0 for c in lo) else (hi if any(0.0 < c <= 1.0 for c in hi) else None)
            if illum is not None and all(math.isfinite(c) and 0.0 <= c <= 1.0 for c in illum):
                mp_datum = self.edges[datum, "/multipurpose map"]
                mp_bm = self.bitmap(mp_datum)
                if mp_bm is not None:
                    mp_w, mp_h, mp_rgba, mp_sha = mp_bm
                    evidence["self_illumination"] = {
                        "multipurpose_datum": mp_datum,
                        "multipurpose_rgba_sha256": mp_sha,
                        "color": [round(c, 4) for c in illum],
                    }
                    if (mp_w, mp_h) == (width, height):
                        rgba = _composite_self_illum(rgba, mp_rgba, illum)
                        return _Texture(width, height, rgba, not bool(flags & 4), scales, evidence), None
                    mp_tex = _Texture(mp_w, mp_h, mp_rgba, False, scales, {})
                    return _SelfIllumTexture(width, height, rgba, not bool(flags & 4), scales,
                                             evidence, mp_tex, illum), None
        return _Texture(width, height, rgba, not bool(flags & 4), scales, evidence), None

    def crystal_shader(self, datum, *, xbox):
        """Bind owned translucent crystal shaders (sgla/sotr/scex/schi) for post-opaque passes."""
        cache_key = (datum, bool(xbox))
        if cache_key in self.translucent_shaders:
            return self.translucent_shaders[cache_key]
        node = self.nodes[datum]
        cls = node["class"]
        if cls == "sgla":
            result = self._glass_shader(datum, node, xbox=xbox)
        elif cls in ("sotr", "scex", "schi"):
            result = self._transparent_core_shader(datum, node, cls)
        else:
            result = (None, cls)
        self.translucent_shaders[cache_key] = result
        return result

    def _glass_shader(self, datum, node, *, xbox):
        layout = fields(self.definitions, node["structure"])
        source = self.reader.read(node["address"], self.definitions.size(node["structure"]))
        if _sha(source) != node["root_structure_sha256"]:
            raise SourceError("INTEGRITY", "First-person glass shader differs from retained bytes")
        flags = struct.unpack_from("<H", source, layout["shader transparent glass flags"][0])[0]
        bg_tint = struct.unpack_from("<3f", source, layout["background tint color"][0])
        perp_tint = struct.unpack_from("<3f", source, layout["perpendicular tint color"][0])
        para_tint = struct.unpack_from("<3f", source, layout["parallel tint color"][0])
        diffuse_scale = struct.unpack_from("<f", source, layout["diffuse map scale"][0])[0]
        if not math.isfinite(diffuse_scale) or diffuse_scale <= 0.0:
            diffuse_scale = 1.0
        diffuse = None
        diffuse_evidence = None
        if (datum, "/diffuse map") in self.edges:
            bm_datum = self.edges[datum, "/diffuse map"]
            bm = self.bitmap(bm_datum)
            if bm is not None:
                w, h, rgba, sha = bm
                diffuse = _Texture(w, h, rgba, False, (diffuse_scale, diffuse_scale), {})
                diffuse_evidence = {"datum": bm_datum, "rgba_sha256": sha}
        cube = None
        cube_evidence = None
        if (datum, "/reflection map") in self.edges:
            cube_datum = self.edges[datum, "/reflection map"]
            order = (0, 2, 1, 3, 4, 5) if xbox else range(6)
            faces = tuple(self.bitmap_plane(cube_datum, image_type=2, face=idx) for idx in order)
            if all(row is not None and row[0] == row[1] for row in faces):
                cube = tuple(_Texture(*row[:3], False, (1.0, 1.0), {}) for row in faces)
                cube_evidence = {"datum": cube_datum, "face_rgba_sha256": [row[3] for row in faces]}
        evidence = {
            "shader_datum": datum,
            "shader_class": "sgla",
            "shader_sha256": node["root_structure_sha256"],
            "two_sided": bool(flags & 4),
            "perpendicular_tint": [round(c, 4) for c in perp_tint],
            "parallel_tint": [round(c, 4) for c in para_tint],
            "background_tint": [round(c, 4) for c in bg_tint],
            "diffuse": diffuse_evidence,
            "reflection": cube_evidence,
        }
        return _GlassCrystalShader(diffuse, cube, perp_tint, para_tint, bg_tint,
                                   (diffuse_scale, diffuse_scale), evidence), None

    def _transparent_core_shader(self, datum, node, cls):
        layout = fields(self.definitions, node["structure"])
        source = self.reader.read(node["address"], self.definitions.size(node["structure"]))
        if _sha(source) != node["root_structure_sha256"]:
            raise SourceError("INTEGRITY", "First-person transparent shader differs from retained bytes")
        flag_name = {
            "sotr": "shader transparent generic flags",
            "scex": "shader transparent chicago extended flags",
            "schi": "shader transparent chicago flags",
        }[cls]
        flags = struct.unpack_from("<B", source, layout[flag_name][0])[0]
        blend_fn = struct.unpack_from("<H", source, layout["framebuffer blend function"][0])[0]
        blend_mode = "add" if blend_fn == 3 else "glass"
        group = "maps 4 stage" if cls == "scex" else "maps"
        map_edges = sorted((field, to) for (fr, field), to in self.edges.items()
                           if fr == datum and field.startswith(f"/{group}[") and field.endswith("/map"))
        if not map_edges and cls == "scex":
            map_edges = sorted((field, to) for (fr, field), to in self.edges.items()
                               if fr == datum and field.startswith("/maps 2 stage[") and field.endswith("/map"))
        textures, map_trace = [], []
        seen_datums = set()
        for field, bm_datum in map_edges:
            if bm_datum in seen_datums:
                continue
            bm = self.bitmap(bm_datum)
            if bm is None:
                continue
            w, h, rgba, sha = bm
            # Skip offset-only normal/displacement maps that have zero RGB across the whole texture.
            if not any(rgba[c] for i in range(0, len(rgba), 4) for c in (i, i + 1, i + 2)):
                continue
            seen_datums.add(bm_datum)
            textures.append(_Texture(w, h, rgba, False, (1.0, 1.0), {}))
            map_trace.append({"field": field, "datum": bm_datum, "rgba_sha256": sha})
        if not textures:
            return None, f"{cls}-no-visible-maps"
        # Extract authored tint from sotr stage colors if available, or from the sibling soso/sgla shader.
        tint_rgb = None
        if cls == "sotr" and "stages" in layout:
            st_off, st_field = layout["stages"]
            stride = self.definitions.size(st_field.struct)
            st_count, st_ptr = self.reader.block(node["address"] + st_off, stride, maximum=16)
            st_lay = fields(self.definitions, st_field.struct)
            acc = [0.0, 0.0, 0.0]
            for idx in range(st_count):
                sraw = self.reader.read(st_ptr + idx * stride, stride)
                up = struct.unpack_from("<3f", sraw, st_lay["color0 animation upper bound"][0])
                lo = struct.unpack_from("<3f", sraw, st_lay["color0 animation lower bound"][0])
                for c in range(3):
                    acc[c] = max(acc[c], up[c] if 0.0 <= up[c] <= 1.0 else 0.0,
                                 lo[c] if 0.0 <= lo[c] <= 1.0 else 0.0)
            if any(v > 0.0 for v in acc):
                tint_rgb = (acc[0], min(acc[1], 0.55) if (acc[0] > 0.5 and acc[2] > 0.5) else acc[1], acc[2])
        if tint_rgb is None:
            # PC ShaderTransparentChicagoExtended stores tint on the companion weapon shader in the same folder.
            prefix = node["name"].rsplit("\\", 1)[0] + "\\" if "\\" in node["name"] else ""
            for sib in self.nodes.values():
                if sib["class"] == "soso" and sib["name"].startswith(prefix):
                    s_lay = fields(self.definitions, sib["structure"])
                    s_raw = self.reader.read(sib["address"], self.definitions.size(sib["structure"]))
                    up = struct.unpack_from("<3f", s_raw, s_lay["animation color upper bound"][0])
                    if all(math.isfinite(c) and 0.0 <= c <= 1.0 for c in up) and any(c > 0.0 for c in up):
                        tint_rgb = up
                        break
        if tint_rgb is None:
            tint_rgb = (1.0, 1.0, 1.0)
        evidence = {
            "shader_datum": datum,
            "shader_class": cls,
            "shader_sha256": node["root_structure_sha256"],
            "two_sided": bool(flags & 4),
            "blend": blend_mode,
            "tint": [round(c, 4) for c in tint_rgb],
            "maps": map_trace,
        }
        return _CoreCrystalShader(tuple(textures), tint_rgb, blend_mode, (1.0, 1.0), evidence), None

    def bitmap(self, datum):
        return self.bitmap_plane(datum, image_type=0, face=0)

    def bitmap_plane(self, datum, *, image_type, face):
        image = self.images.get(datum)
        if not image or image["descriptor"]["type"] != image_type:
            return None
        plane = next((row for row in image["planes"] if row["provenance"]["mip"] == 0 and
                      row["provenance"]["source_face"] == face), None)
        if plane is None:
            raise SourceError("INTEGRITY", "First-person source bitmap base plane is missing")
        rgba = self.chunk(plane["chunk"])
        digest = _sha(rgba)
        if len(rgba) != plane["width"] * plane["height"] * 4 or digest != plane["provenance"]["rgba_sha256"]:
            raise SourceError("INTEGRITY", "First-person source texture bytes differ")
        return plane["width"], plane["height"], rgba, digest


def _clip(triangle):
    """Clip camera-space depth before dividing; keep source UVs attached."""
    result = []
    p = triangle[-1]
    for q in triangle:
        if (p[0] >= NEAR_CLIP) != (q[0] >= NEAR_CLIP):
            t = (NEAR_CLIP - p[0]) / (q[0] - p[0])
            result.append((NEAR_CLIP, *(a + (b - a) * t for a, b in zip(p[1:], q[1:]))))
        if q[0] >= NEAR_CLIP:
            result.append(q)
        p = q
    return result


def _morton3(x, y, z):
    value = 0
    for bit in range(5):
        value |= ((x >> bit) & 1) << (3 * bit)
        value |= ((y >> bit) & 1) << (3 * bit + 1)
        value |= ((z >> bit) & 1) << (3 * bit + 2)
    return value


def _load_shield_noise_volume(reader, definitions, *, resource=None):
    """Decode owned 32x32x32 3D plasma shield noise bitmap from Xbox or PC cache."""
    matches = [tag for tag in reader.tags
               if tag.group_name == "bitm" and tag.name == SHIELD_NOISE_BITMAP_PATH]
    if len(matches) != 1:
        raise SourceError("MISSING_SOURCE", "Owned plasma shield noise bitmap tag is missing or ambiguous")
    tag = matches[0]
    offset = fields(definitions, "Bitmap")["bitmap data"][0]
    count, pointer = reader.block(tag.address + offset, 48, maximum=64)
    if count < 1:
        raise SourceError("MISSING_SOURCE", "Owned plasma shield noise bitmap has no image descriptors")
    raw_desc = reader.read(pointer, 48)
    signature, width, height, depth, kind, fmt, flags, _, _, _, pixel_offset, size = struct.unpack_from(
        "<4sHHHHHHhhHxxII", raw_desc)
    if signature != b"mtib" or (width, height, depth) != (32, 32, 32) or kind != 1:
        raise SourceError("INTEGRITY", "Owned plasma shield noise bitmap shape differs from 32x32x32 volume")
    voxels = width * height * depth
    if fmt == 3 and (flags & 8) and not (flags & 0x100):
        # Xbox swizzled a8y8 3D volume (2 bytes per voxel: y, a).
        need = voxels * 2
        if size < need or pixel_offset + need > len(reader.data):
            raise SourceError("INTEGRITY", "Xbox plasma shield noise volume payload is truncated")
        src = reader.data[pixel_offset:pixel_offset + need]
        volume = bytes(src[_morton3(x, y, z) * 2]
                       for z in range(depth) for y in range(height) for x in range(width))
    elif fmt == 11 and (flags & 0x100):
        # PC external linear a8r8g8b8 3D volume in bitmaps.map.
        if resource is None or not resource.get("path"):
            raise SourceError("MISSING_SOURCE", "PC bitmaps resource required for plasma shield noise volume")
        res_path = checked_path(resource["path"])
        need = voxels * 4
        if size < need or pixel_offset + need > res_path.stat().st_size:
            raise SourceError("INTEGRITY", "PC plasma shield noise volume payload is truncated")
        with res_path.open("rb") as stream:
            stream.seek(pixel_offset)
            src = stream.read(need)
        if len(src) != need:
            raise SourceError("INTEGRITY", "PC plasma shield noise volume read short")
        volume = bytes(src[2::4])
    else:
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported plasma shield noise bitmap storage format")
    # Pack slice 0 (32x32) into 512-byte 4-bit tile (2 texels per byte, high nibble first).
    tile = bytearray(512)
    for i in range(512):
        hi = volume[i * 2] >> 4
        lo = volume[i * 2 + 1] >> 4
        tile[i] = (hi << 4) | lo
    evidence = {
        "tag": SHIELD_NOISE_BITMAP_PATH,
        "datum": tag.datum,
        "dimensions": [width, height, depth],
        "format": fmt,
        "volume_sha256": _sha(volume),
        "tile_sha256": _sha(bytes(tile)),
    }
    return volume, bytes(tile), evidence


def _arm_model_datum(reader, binding):
    components = binding.get("qualification", {}).get("components", ())
    if len(components) != 2:
        raise SourceError("INTEGRITY", "First-person animation binding must contain weapon and arm components")
    weapon_datum = components[0]["model_datum"]
    arm_datum = components[1]["model_datum"]
    arm_tag = reader.tag(arm_datum)
    if arm_tag is None or arm_tag.name != ARM_MODEL_PATH or arm_datum == weapon_datum:
        raise SourceError("INTEGRITY", "First-person component[1] is not characters\\cyborg\\fp\\fp")
    return arm_datum


class _Raster:
    def __init__(self, height, *, scale_x=1, scale_y=1, track_arms=False, noise_volume=None):
        self.scale_x = scale_x
        self.scale_y = scale_y
        self.width = WIDTH // scale_x
        self.height = height // scale_y
        base_focal = (height / 2) / VERTICAL_TANGENT
        self.focal = base_focal / scale_y
        self.focal_x = base_focal / scale_x
        self.focal_y = base_focal / scale_y
        self.depth = [0.0] * (self.width * self.height)
        self.pixels = array("H", [0]) * (self.width * self.height)
        self.track_arms = track_arms
        self.noise_volume = noise_volume
        self._drawing_arm = False
        if track_arms:
            self.is_arm = bytearray(self.width * self.height)
            self.is_weapon = bytearray(self.width * self.height)
            self.arm_fresnel = bytearray(self.width * self.height)
            self.arm_noise = bytearray(self.width * self.height)

    def triangle(self, triangle, texture, *, is_arm=False):
        self._drawing_arm = bool(is_arm)
        polygon = _clip(triangle)
        if len(polygon) < 3:
            return
        projected = []
        hw, hh = self.width / 2, self.height / 2
        fx, fy = self.focal_x, self.focal_y
        for d, y, z, u, v, *normal in polygon:
            inv = 1 / d
            projected.append((hw - y * fx * inv, hh - z * fy * inv,
                              inv, u * inv, v * inv, *(n * inv for n in normal)))
        for i in range(1, len(projected) - 1):
            self._projected(projected[0], projected[i], projected[i + 1], texture)

    def _projected(self, a, b, c, texture, *, perspective=True):
        ax, ay, ad, au, av, *an = a
        bx, by, bd, bu, bv, *bn = b
        cx, cy, cd, cu, cv, *cn = c
        area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
        # The original model pass culls counterclockwise source strips.
        if not area or (area < 0 and not texture.evidence["two_sided"]):
            return
        rw = self.width
        x0 = max(0, math.ceil(min(ax, bx, cx) - .5))
        x1 = min(rw - 1, math.floor(max(ax, bx, cx) - .5))
        y0 = max(0, math.ceil(min(ay, by, cy) - .5))
        y1 = min(self.height - 1, math.floor(max(ay, by, cy) - .5))
        dbx, dby = (cy - ay) / area, (ax - cx) / area
        dcx, dcy = (ay - by) / area, (bx - ax) / area
        normals = tuple(zip(an, bn, cn))
        has_shade = hasattr(texture, "shade")
        track_arms = self.track_arms
        drawing_arm = self._drawing_arm
        noise_volume = self.noise_volume
        hw, hh = rw / 2, self.height / 2
        fx, fy = self.focal_x, self.focal_y
        for y in range(y0, y1 + 1):
            ry = y + .5 - ay
            for x in range(x0, x1 + 1):
                rx = x + .5 - ax
                wb, wc = rx * dbx + ry * dby, rx * dcx + ry * dcy
                wa = 1 - wb - wc
                if min(wa, wb, wc) < -1e-10:
                    continue
                depth = wa * ad + wb * bd + wc * cd
                at = y * rw + x
                if depth <= self.depth[at]:
                    continue
                divisor = depth if perspective else 1
                u = (wa * au + wb * bu + wc * cu) / divisor
                v = (wa * av + wb * bv + wc * cv) / divisor
                if normals and has_shade:
                    # Normal length cancels in the reflection equation.
                    normal = tuple(wa * p + wb * q + wc * r for p, q, r in normals)
                    ray = (1, (hw - x - .5) / fx, (hh - y - .5) / fy)
                    color = texture.shade(u, v, normal, ray)
                else:
                    color = texture.color(u, v)
                if color:
                    self.depth[at] = depth
                    self.pixels[at] = color
                    if track_arms:
                        if drawing_arm:
                            self.is_arm[at] = 1
                            self.is_weapon[at] = 0
                            if normals:
                                nx, ny, nz = (wa * p + wb * q + wc * r for p, q, r in normals)
                                nlen = math.sqrt(nx * nx + ny * ny + nz * nz)
                                rxv = 1.0
                                ryv = (hw - x - .5) / fx
                                rzv = (hh - y - .5) / fy
                                rlen = math.sqrt(rxv * rxv + ryv * ryv + rzv * rzv)
                                ndotv = abs(nx * rxv + ny * ryv + nz * rzv) / (nlen * rlen) if (nlen > 1e-8 and rlen > 1e-8) else 1.0
                                fresnel = max(0.0, min(1.0, 1.0 - ndotv))
                                self.arm_fresnel[at] = int(round(fresnel * 255.0))
                            if noise_volume is not None:
                                nu = int((u * 4.0) * 32.0) & 31
                                nv = int((v * 4.0) * 32.0) & 31
                                nw = int((depth * 8.0) * 32.0) & 31
                                self.arm_noise[at] = noise_volume[(nw * 32 + nv) * 32 + nu]
                        else:
                            # Weapon pixel strictly clears arm ownership so shield FX never leaks onto weapons.
                            self.is_arm[at] = 0
                            self.is_weapon[at] = 1
                            self.arm_fresnel[at] = 0
                            self.arm_noise[at] = 0

    def paint_translucent(self, triangles):
        """Composite translucent crystal/core passes sorted after opaque geometry against self.depth."""
        if not triangles:
            return 0
        opaque_depth = self.depth.copy()
        glass_tris = [(tri, tex) for tri, tex in triangles if getattr(tex, "blend", "glass") != "add"]
        add_tris = [(tri, tex) for tri, tex in triangles if getattr(tex, "blend", "glass") == "add"]
        changed = 0
        if glass_tris:
            pass_depth = opaque_depth.copy()
            for tri, tex in glass_tris:
                changed += self._triangle_translucent(tri, tex, opaque_depth, pass_depth, additive=False)
        if add_tris:
            for tri, tex in add_tris:
                changed += self._triangle_translucent(tri, tex, opaque_depth, None, additive=True)
        return changed

    def _triangle_translucent(self, triangle, texture, opaque_depth, pass_depth, *, additive):
        polygon = _clip(triangle)
        if len(polygon) < 3:
            return 0
        projected = []
        hw, hh = self.width / 2, self.height / 2
        fx, fy = self.focal_x, self.focal_y
        for d, y, z, u, v, *normal in polygon:
            inv = 1 / d
            projected.append((hw - y * fx * inv, hh - z * fy * inv,
                              inv, u * inv, v * inv, *(n * inv for n in normal)))
        changed = 0
        for i in range(1, len(projected) - 1):
            changed += self._projected_translucent(
                projected[0], projected[i], projected[i + 1], texture, opaque_depth, pass_depth, additive=additive)
        return changed

    def _projected_translucent(self, a, b, c, texture, opaque_depth, pass_depth, *, additive):
        ax, ay, ad, au, av, *an = a
        bx, by, bd, bu, bv, *bn = b
        cx, cy, cd, cu, cv, *cn = c
        area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
        if not area or (area < 0 and not texture.evidence.get("two_sided")):
            return 0
        rw = self.width
        x0 = max(0, math.ceil(min(ax, bx, cx) - .5))
        x1 = min(rw - 1, math.floor(max(ax, bx, cx) - .5))
        y0 = max(0, math.ceil(min(ay, by, cy) - .5))
        y1 = min(self.height - 1, math.floor(max(ay, by, cy) - .5))
        dbx, dby = (cy - ay) / area, (ax - cx) / area
        dcx, dcy = (ay - by) / area, (bx - ax) / area
        normals = tuple(zip(an, bn, cn))
        track_arms = self.track_arms
        hw, hh = rw / 2, self.height / 2
        fx, fy = self.focal_x, self.focal_y
        changed = 0
        for y in range(y0, y1 + 1):
            ry = y + .5 - ay
            for x in range(x0, x1 + 1):
                rx = x + .5 - ax
                wb, wc = rx * dbx + ry * dby, rx * dcx + ry * dcy
                wa = 1 - wb - wc
                if min(wa, wb, wc) < -1e-10:
                    continue
                depth = wa * ad + wb * bd + wc * cd
                at = y * rw + x
                if depth <= opaque_depth[at]:
                    continue
                if pass_depth is not None and depth <= pass_depth[at]:
                    continue
                u = (wa * au + wb * bu + wc * cu) / depth
                v = (wa * av + wb * bv + wc * cv) / depth
                normal = tuple(wa * p + wb * q + wc * r for p, q, r in normals) if normals else ()
                ray = (1.0, (hw - x - .5) / fx, (hh - y - .5) / fy)
                sr, sg, sb, sa = texture.shade_rgba(u, v, normal, ray)
                if not sa:
                    continue
                prior = self.pixels[at]
                if additive:
                    if prior:
                        dr = (prior & 31) * 255 // 31
                        dg = ((prior >> 5) & 31) * 255 // 31
                        db = ((prior >> 10) & 31) * 255 // 31
                    else:
                        dr = dg = db = 0
                    rr = min(255, dr + sr)
                    rg = min(255, dg + sg)
                    rb = min(255, db + sb)
                else:
                    if pass_depth is not None:
                        pass_depth[at] = depth
                    if prior:
                        dr = (prior & 31) * 255 // 31
                        dg = ((prior >> 5) & 31) * 255 // 31
                        db = ((prior >> 10) & 31) * 255 // 31
                        rr = (sr * sa + dr * (255 - sa) + 127) // 255
                        rg = (sg * sa + dg * (255 - sa) + 127) // 255
                        rb = (sb * sa + db * (255 - sa) + 127) // 255
                    else:
                        rr, rg, rb = sr, sg, sb
                result = 0x8000 | (rr >> 3) | ((rg >> 3) << 5) | ((rb >> 3) << 10)
                if result != prior:
                    self.pixels[at] = result
                    changed += 1
                    if track_arms:
                        self.is_arm[at] = 0
                        self.is_weapon[at] = 1
                        self.arm_fresnel[at] = 0
                        self.arm_noise[at] = 0
        return changed

    def crop(self):
        rw = self.width
        ys, xs = [], []
        for i, color in enumerate(self.pixels):
            if color:
                y, x = divmod(i, rw)
                xs.append(x)
                ys.append(y)
        if not xs:
            raise SourceError("UNSUPPORTED_FORMAT", "First-person source base pass has no visible texels")
        left, right = min(xs) & ~7, min(rw, (max(xs) + 8) & ~7)
        top, bottom = min(ys), max(ys) + 1
        cropped = array("H")
        for y in range(top, bottom):
            cropped.extend(self.pixels[y * rw + left:y * rw + right])
        if sys.byteorder == "little":
            cropped.byteswap()
        return (left * self.scale_x, top * self.scale_y, right - left, bottom - top), cropped.tobytes(), len(xs)

    def encode_arm_mask_2x2(self):
        """Encode strictly arm-only 2x2 Fresnel+noise levels (0..3) with zero weapon pixel bleed."""
        if not self.track_arms:
            return None
        height = self.height
        is_arm = self.is_arm
        is_weapon = self.is_weapon
        arm_fresnel = self.arm_fresnel
        arm_noise = self.arm_noise
        pixel_level = bytearray(WIDTH * height)
        for y in range(height):
            row = y * WIDTH
            for x in range(WIDTH):
                at = row + x
                if not is_arm[at]:
                    continue
                edge = (x == 0 or not is_arm[at - 1] or x == WIDTH - 1 or not is_arm[at + 1] or
                        y == 0 or not is_arm[at - WIDTH] or y == height - 1 or not is_arm[at + WIDTH])
                fresnel = arm_fresnel[at] / 255.0
                noise = arm_noise[at] / 255.0
                score = fresnel * 0.65 + noise * 0.35
                if edge or (fresnel >= 0.62 and noise >= 0.15) or score >= 0.72:
                    lvl = 3
                elif fresnel >= 0.34 or score >= 0.45:
                    lvl = 2
                elif noise >= 0.14 or fresnel >= 0.14:
                    lvl = 1
                else:
                    lvl = 0
                pixel_level[at] = lvl

        grid_w = WIDTH // 2
        grid_h = height // 2
        cells = bytearray(grid_w * grid_h)
        min_cx, min_cy, max_cx, max_cy = grid_w, grid_h, -1, -1
        arm_cells = 0
        for cy in range(grid_h):
            py = cy * 2
            row0 = py * WIDTH
            row1 = row0 + WIDTH
            for cx in range(grid_w):
                px = cx * 2
                p00, p01, p10, p11 = row0 + px, row0 + px + 1, row1 + px, row1 + px + 1
                # Fail-closed zero-weapon-pixel invariant: never mark any 2x2 cell containing a weapon pixel.
                if is_weapon[p00] or is_weapon[p01] or is_weapon[p10] or is_weapon[p11]:
                    continue
                arm_hits = is_arm[p00] + is_arm[p01] + is_arm[p10] + is_arm[p11]
                if arm_hits < 2:
                    continue
                lvl = max(pixel_level[p00], pixel_level[p01], pixel_level[p10], pixel_level[p11])
                if not lvl:
                    lvl = 1
                cells[cy * grid_w + cx] = lvl
                arm_cells += 1
                if cx < min_cx:
                    min_cx = cx
                if cx > max_cx:
                    max_cx = cx
                if cy < min_cy:
                    min_cy = cy
                if cy > max_cy:
                    max_cy = cy
        if not arm_cells:
            return None
        cell_w = max_cx - min_cx + 1
        cell_h = max_cy - min_cy + 1
        total_cells = cell_w * cell_h
        packed = bytearray((total_cells + 3) // 4)
        idx = 0
        for cy in range(min_cy, max_cy + 1):
            row_base = cy * grid_w
            for cx in range(min_cx, max_cx + 1):
                lvl = cells[row_base + cx]
                if lvl:
                    packed[idx >> 2] |= (lvl & 3) << (6 - 2 * (idx & 3))
                idx += 1
        return (min_cx * 2, min_cy * 2, cell_w, cell_h), bytes(packed), arm_cells


def _pack_arm_mask_bank(arm_entries, noise_tile, noise_evidence):
    """Pack deduplicated arm-only 2x2 Fresnel masks and owned noise tile into FPARMS.HCM."""
    if len(noise_tile) != 512:
        raise SourceError("INTEGRITY", "Owned plasma shield noise tile must be exactly 512 bytes")
    sorted_entries = sorted(arm_entries, key=lambda row: row[0])
    header_size = 32
    dir_size = len(sorted_entries) * 12
    noise_offset = (header_size + dir_size + 3) & ~3
    payload_start = noise_offset + len(noise_tile)

    payload_offsets = {}
    payloads = bytearray()
    directory = bytearray()
    receipts = []
    for key, bounds, packed, arm_cells in sorted_entries:
        edition_id, layout, weapon_id, pose = key
        bx, by, cell_w, cell_h = bounds
        if not (0 <= bx < WIDTH and 0 <= by < HEIGHTS[layout] and 0 < cell_w <= 160 and 0 < cell_h <= 112):
            raise SourceError("INTEGRITY", "First-person arm mask bounds are out of range")
        dedup_key = (cell_w, cell_h, packed)
        if dedup_key not in payload_offsets:
            offset = payload_start + len(payloads)
            if offset > 0xFFFF:
                raise SourceError("CAPACITY", "First-person arm mask offset exceeds uint16 range")
            payload_offsets[dedup_key] = offset
            payloads.extend(packed)
        offset = payload_offsets[dedup_key]
        directory.extend(struct.pack(">4BH4BH", edition_id, layout, weapon_id, pose,
                                     bx, by, cell_w, cell_h, 0, offset))
        receipts.append({
            "key": list(key), "x": bx, "y": by, "cell_w": cell_w, "cell_h": cell_h,
            "arm_cells": arm_cells, "bytes": len(packed), "offset": offset,
            "payload_sha256": _sha(packed),
        })

    body = bytearray(noise_offset - 16)
    struct.pack_into(">I2H2I", body, 0, noise_offset, 32, 0, 0, 0)
    body[16:16 + len(directory)] = directory
    blob_tail = bytes(body) + noise_tile + bytes(payloads)
    file_bytes = 16 + len(blob_tail)
    if file_bytes > ARM_MASK_MAX_BYTES:
        raise SourceError("CAPACITY", f"FPARMS.HCM ({file_bytes} B) exceeds {ARM_MASK_MAX_BYTES} B limit")
    crc = zlib.crc32(blob_tail) & 0xFFFFFFFF
    header_prefix = struct.pack(">4s2H2I", ARM_MASK_MAGIC, ARM_MASK_VERSION, len(sorted_entries),
                                file_bytes, crc)
    blob = header_prefix + blob_tail
    manifest = {
        "schema": "saturn-fp-arm-masks-v1",
        "file": ARM_MASK_FILE_NAME,
        "bytes": len(blob),
        "unique_payloads": len(payload_offsets),
        "entries_count": len(sorted_entries),
        "crc32": crc,
        "sha256": _sha(blob),
        "noise_source": noise_evidence,
        "entries": receipts,
    }
    return blob, manifest


def _overlay_frame_transforms(graph_data, binding, models, clip_index, frame, overlay_clip, overlay_frame):
    """Compose an owned type=1 overlay frame (e.g. Needler ammunition) onto an owned type=0 base pose."""
    qualified = bind_skeleton(graph_data, binding, models)
    if not qualified.get("qualified"):
        raise SourceError("UNQUALIFIED_BINDING", "Source graph/model topology is unqualified")
    values = graph_data["values"]
    if not 0 <= clip_index < len(values["animations"]) or not 0 <= overlay_clip < len(values["animations"]):
        raise SourceError("INVALID_ARGUMENT", "Source clip index is out of range")
    base_clip = values["animations"][clip_index]
    ov_clip = values["animations"][overlay_clip]
    if base_clip["values"]["type"] != 0:
        raise SourceError("UNSUPPORTED_ANIMATION_TYPE", "Base pose must be type 0")
    if ov_clip["values"]["type"] != 1:
        raise SourceError("UNSUPPORTED_ANIMATION_TYPE", "Overlay pose must be type 1")
    base_poses = decode_pose(base_clip, frame)
    ov_poses = decode_pose(ov_clip, overlay_frame)
    ov_layout, _, _ = channel_layout(ov_clip["values"])
    if len(base_poses) != len(ov_poses):
        raise SourceError("INTEGRITY", "Overlay node count differs from base animation")
    if values["nodes"]:
        parents = graph_parents(values["nodes"])
    else:
        component = qualified["components"][0]
        parents = [n["values"]["parent node index"]
                   for n in models[component["model_datum"]]["data"]["values"]["nodes"]]
    local = []
    for bp, op, ch in zip(base_poses, ov_poses, ov_layout):
        scale = bp["scale"]
        if not math.isfinite(scale) or scale <= 0:
            raise SourceError("UNSUPPORTED_SCALE", "Nonpositive source pose scale is unqualified")
        rot = matrix(bp["rotation_raw"])
        tr = bp["translation"]
        if ch[0][0]:
            rot = multiply(rot, matrix(op["rotation_raw"]))
        if ch[1][0]:
            tr = tuple(a + b for a, b in zip(tr, op["translation"]))
        if ch[2][0]:
            if not math.isfinite(op["scale"]) or op["scale"] <= 0:
                raise SourceError("UNSUPPORTED_SCALE", "Nonpositive overlay pose scale is unqualified")
            scale = scale * op["scale"]
        local.append((tuple(tuple(x * scale for x in row) for row in rot), tr))
    world = hierarchy(parents, local)
    result = {}
    for component in qualified["components"]:
        model = models[component["model_datum"]]
        error = bind_error(model)
        if max(error["rotation_max_abs"], error["translation_max_abs"]) > 2**-18:
            raise SourceError("UNQUALIFIED_BIND", "Compiled inverse bind differs from source defaults")
        _, inverse = model_bind(model)
        result[model["datum"]] = [compose(world[g], inv) for g, inv in zip(component["graph_indices"], inverse)]
    return result


def _source_pose(graph, binding, models, materials, clip_index, frame, cancel,
                 select_shader=None, arm_datum=None, overlay_clip=None, overlay_frame=None):
    if overlay_clip is not None:
        transforms = _overlay_frame_transforms(
            graph["data"], binding, models, clip_index, frame, overlay_clip, overlay_frame)
    else:
        transforms = frame_transforms(graph["data"], binding, models, clip_index, frame)
    return _model_polygons(models, transforms, materials, cancel, select_shader, arm_datum=arm_datum)


_SOLO_FOCAL = (HEIGHTS[0] / 2) / VERTICAL_TANGENT
_FIRE_RAW_SCRATCH_CAP = 86000


def _pose_displacement(t_idle, t_frame):
    total = 0.0
    for datum, idle_nodes in t_idle.items():
        frame_nodes = t_frame.get(datum)
        if frame_nodes is None:
            continue
        for (r0, p0), (r1, p1) in zip(idle_nodes, frame_nodes):
            dp = math.dist(p0, p1)
            dr = math.sqrt(sum((a - b) ** 2 for row0, row1 in zip(r0, r1) for a, b in zip(row0, row1)))
            total += dp + 0.1 * dr
    return total


def _projected_bbox_bytes(models, transforms):
    xs, ys = [], []
    for datum, tf in transforms.items():
        val = models[datum]["data"]["values"]
        for reg in val["regions"]:
            geom = reg["values"]["permutations"][0]["values"]["super high"]
            for part in val["geometries"][geom]["values"]["parts"]:
                for v in part["payload"]["vertices"]:
                    d, y, z = skin_position(v, tf)
                    if d >= NEAR_CLIP:
                        sx = WIDTH / 2 - y * _SOLO_FOCAL / d
                        sy = HEIGHTS[0] / 2 - z * _SOLO_FOCAL / d
                        if 0.0 <= sx < WIDTH and 0.0 <= sy < HEIGHTS[0]:
                            xs.append(sx)
                            ys.append(sy)
    if not xs:
        return 0
    left = max(0, int(min(xs)) & ~7)
    right = min(WIDTH, (int(max(xs)) + 8) & ~7)
    top = max(0, int(min(ys)))
    bottom = min(HEIGHTS[0], int(max(ys)) + 1)
    return max(0, right - left) * max(0, bottom - top) * 2


def _select_fire_frame(graph, binding, models, clip, frame_count, idle_transforms):
    """Select peak recoil frame by node displacement against idle."""
    if frame_count <= 1:
        return 0
    hi = min(frame_count, max(frame_count // 2 + 1, 8))
    candidates = []
    for cand in range(1, hi):
        tf = frame_transforms(graph["data"], binding, models, clip, cand)
        candidates.append((cand, _pose_displacement(idle_transforms, tf), _projected_bbox_bytes(models, tf)))
    max_d = max(d for _, d, _ in candidates)
    fit = [c for c in candidates if c[1] >= 0.75 * max_d and 0 < c[2] <= _FIRE_RAW_SCRATCH_CAP]
    if not fit:
        fit = [c for c in candidates if c[2] > 0]
    if not fit:
        fit = candidates
    return max(fit, key=lambda c: (c[1], -c[2]))[0]


def _select_reload_keyframes(frame_count):
    """Select 3 owned keyframes (~20%, 50%, 80%) for magazine reload animations."""
    if frame_count <= 1:
        return (0,)
    if frame_count == 2:
        return (0, 1)
    if frame_count == 3:
        return (0, 1, 2)
    f0 = max(1, round(0.20 * (frame_count - 1)))
    f1 = max(f0 + 1, round(0.50 * (frame_count - 1)))
    f2 = min(frame_count - 1, max(f1 + 1, round(0.80 * (frame_count - 1))))
    if f1 >= f2:
        f1 = max(f0, f2 - 1)
    return (f0, f1, f2)


def _select_melee_keyframes(frame_count, key_frame):
    """Select 3 owned keyframes (windup, key_frame impact, ~75% follow-through) for melee."""
    if frame_count <= 1:
        return (0,)
    if frame_count == 2:
        return (0, 1)
    impact = key_frame if 1 <= key_frame < frame_count - 1 else max(1, min(frame_count - 2, round(0.25 * (frame_count - 1))))
    windup = max(1, min(impact - 1, round(0.25 * (frame_count - 1)))) if impact > 1 else 0
    follow = min(frame_count - 1, max(impact + 1, round(0.75 * (frame_count - 1))))
    return (windup, impact, follow)


def _select_overheat_keyframes(frame_count, pose):
    """Select 2 owned keyframes for overheating (cowl opening) or overheated (venting open cowl)."""
    if frame_count <= 1:
        return (0,)
    if pose == 21:
        f0 = max(1, round(0.35 * (frame_count - 1)))
        f1 = min(frame_count - 1, max(f0 + 1, round(0.75 * (frame_count - 1))))
    else:
        f0 = max(1, round(0.25 * (frame_count - 1)))
        f1 = min(frame_count - 1, max(f0 + 1, round(0.70 * (frame_count - 1))))
    return (f0, f1)


def _find_fire_clip(values, slots):
    clip = slots[2]["values"]["animation"] if 2 < len(slots) else 65535
    if clip == 65535:
        for idx, anim in enumerate(values["animations"]):
            av = anim["values"]
            if av["type"] == 0 and av["name"] == "first-person firing":
                return idx
    return clip


def _plan_unified_weapon_poses(graph, binding, models, weapon, idle_transforms):
    """Plan all owned (pose, sub_frame, clip, frame, overlay_clip, overlay_frame, source) rows for MATCHFP.HCB."""
    values = graph["data"]["values"]
    slots = values["first person weapons"][0]["values"]["animations"]
    anims = values["animations"]
    idle_clip = slots[0]["values"]["animation"]
    if not 0 <= idle_clip < len(anims):
        raise SourceError("MISSING_SOURCE", "Original first-person idle clip index is missing")
    idle_source = anims[idle_clip]["values"]
    planned = []

    # 1. IDLE (pose 0): Needler evaluates 5 owned ammunition overlay states (20, 15, 10, 5, 0 needles).
    if weapon == "needler":
        ammo_clip = slots[NEEDLER_AMMO_SLOT]["values"]["animation"] if NEEDLER_AMMO_SLOT < len(slots) else 65535
        if ammo_clip == 65535 or not 0 <= ammo_clip < len(anims):
            raise SourceError("MISSING_SOURCE", "Owned Needler first-person ammunition overlay clip is missing")
        ammo_src = anims[ammo_clip]["values"]
        if ammo_src["type"] != 1 or ammo_src["name"] != "first-person ammunition" or ammo_src["frame count"] < 21:
            raise SourceError("INTEGRITY", "Owned Needler first-person ammunition overlay clip differs")
        for sf, ammo_frame in enumerate(NEEDLER_AMMO_FRAMES):
            planned.append((0, sf, idle_clip, 0, ammo_clip, ammo_frame, idle_source))
    else:
        planned.append((0, 0, idle_clip, 0, None, None, idle_source))

    # 2. FIRE (pose 2): peak recoil frame when bound.
    fire_clip = _find_fire_clip(values, slots)
    if fire_clip != 65535 and 0 <= fire_clip < len(anims):
        fire_src = anims[fire_clip]["values"]
        if fire_src["type"] == 0 and fire_src["frame count"] > 0:
            fire_frame = 0 if weapon == "plasma pistol" else _select_fire_frame(
                graph, binding, models, fire_clip, fire_src["frame count"], idle_transforms)
            planned.append((2, 0, fire_clip, fire_frame, None, None, fire_src))

    # 3. RELOAD_EMPTY (7) & RELOAD_FULL (8): 3 owned keyframes for all 7 magazine weapons.
    if weapon in MAGAZINE_WEAPONS:
        for pose in (7, 8):
            if pose >= len(slots):
                continue
            clip = slots[pose]["values"]["animation"]
            if clip == 65535 or not 0 <= clip < len(anims):
                continue
            src = anims[clip]["values"]
            if src["type"] != 0 or src["frame count"] <= 0:
                continue
            for sf, frame in enumerate(_select_reload_keyframes(src["frame count"])):
                planned.append((pose, sf, clip, frame, None, None, src))

    # 4. SHOTGUN authentic enter / exit-empty / exit-full cycle.
    if weapon == "shotgun":
        for pose, expected_name in SHOTGUN_POSES.items():
            if pose >= len(slots):
                raise SourceError("MISSING_SOURCE", "Original shotgun reload slot is missing")
            clip = slots[pose]["values"]["animation"]
            if not 0 <= clip < len(anims):
                raise SourceError("MISSING_SOURCE", "Original shotgun reload clip is missing")
            src = anims[clip]["values"]
            if src["type"] != 0 or src["name"] != expected_name or src["frame count"] <= 0:
                raise SourceError("INTEGRITY", "Original shotgun reload binding differs")
            planned.append((pose, 0, clip, src["frame count"] // 2, None, None, src))

    # 5. MELEE (pose 13): 3 owned keyframes for ALL 10 weapons.
    if MELEE_POSE >= len(slots):
        raise SourceError("MISSING_SOURCE", f"Original first-person melee slot missing for {weapon}")
    melee_clip = slots[MELEE_POSE]["values"]["animation"]
    if melee_clip == 65535 or not 0 <= melee_clip < len(anims):
        raise SourceError("MISSING_SOURCE", f"Original first-person melee clip missing for {weapon}")
    melee_src = anims[melee_clip]["values"]
    if melee_src["type"] != 0 or melee_src["frame count"] <= 0:
        raise SourceError("INTEGRITY", f"Original first-person melee clip is invalid for {weapon}")
    for sf, frame in enumerate(_select_melee_keyframes(melee_src["frame count"], melee_src["key frame index"])):
        planned.append((MELEE_POSE, sf, melee_clip, frame, None, None, melee_src))

    # 6. OVERHEATING (21) & OVERHEATED (9) for Plasma Rifle, Fuel Rod, Flamethrower;
    #    plus full 6-pose thermal/charge suite for Plasma Pistol.
    if weapon == "plasma pistol":
        for pose, expected_name in PLASMA_POSES.items():
            if pose >= len(slots):
                raise SourceError("MISSING_SOURCE", "Original plasma pistol presentation slot is missing")
            clip = slots[pose]["values"]["animation"]
            if not 0 <= clip < len(anims):
                raise SourceError("MISSING_SOURCE", "Original plasma pistol presentation clip is missing")
            src = anims[clip]["values"]
            if src["type"] != 0 or src["name"] != expected_name or src["frame count"] <= 0:
                raise SourceError("INTEGRITY", "Original plasma pistol presentation binding differs")
            planned.append((pose, 0, clip, src["frame count"] // 2, None, None, src))
    elif weapon in THERMAL_OVERHEAT_WEAPONS:
        for pose, expected_name in OVERHEAT_POSES.items():
            if pose >= len(slots):
                continue
            clip = slots[pose]["values"]["animation"]
            if clip == 65535 or not 0 <= clip < len(anims):
                continue
            src = anims[clip]["values"]
            if src["type"] != 0 or src["name"] != expected_name or src["frame count"] <= 0:
                raise SourceError("INTEGRITY", f"Original overheat clip differs for {weapon}")
            for sf, frame in enumerate(_select_overheat_keyframes(src["frame count"], pose)):
                planned.append((pose, sf, clip, frame, None, None, src))

    return planned


def _select_pose_clip_and_frame(graph, binding, models, pose, extra, idle_transforms):
    """Select the authored clip and peak-action keyframe for a legacy HCFP 1P weapon pose."""
    values = graph["data"]["values"]
    slots = values["first person weapons"][0]["values"]["animations"]
    if pose >= len(slots):
        raise SourceError("MISSING_SOURCE", "Original first-person animation slot is missing")
    clip = slots[pose]["values"]["animation"]
    if clip == 65535 and pose:
        if pose in extra:
            raise SourceError("MISSING_SOURCE", "Original weapon presentation clip is missing")
        if pose == 2:
            clip = _find_fire_clip(values, slots)
        if clip == 65535:
            return None, None, None
    if not 0 <= clip < len(values["animations"]):
        raise SourceError("MISSING_SOURCE", "Original first-person clip index is missing")
    source = values["animations"][clip]["values"]
    if pose in extra and (source["type"] != 0 or source["name"] != extra[pose]):
        raise SourceError("INTEGRITY", "Original weapon presentation binding differs")
    if source["type"] != 0 and pose:
        return None, None, None
    frame_count = source["frame count"]
    if frame_count <= 0:
        raise SourceError("INTEGRITY", "Original first-person clip has no frames")
    if pose == 0 or frame_count <= 1:
        frame = 0
    elif pose in extra:
        frame = frame_count // 2
    elif pose == 2:
        frame = 0 if extra is PLASMA_POSES else _select_fire_frame(
            graph, binding, models, clip, frame_count, idle_transforms)
    elif pose in (7, 8):
        idle_clip = slots[0]["values"]["animation"]
        return idle_clip, 0, values["animations"][idle_clip]["values"]
    else:
        frame = source["key frame index"]
    if not 0 <= frame < frame_count:
        raise SourceError("INTEGRITY", "Original first-person key frame is out of range")
    return clip, frame, source


def _reflection_normal(vertex, transforms):
    normal, _, _ = source_frame(vertex)
    result = [0.0] * 3
    for index, weight in zip(vertex["node_indices"], vertex["weights"]):
        if weight:
            for axis, value in enumerate(vector(transforms[index][0], normal)):
                result[axis] += weight * value
    return result


def _model_polygons(models, transforms, materials, cancel, select_shader=None, arm_datum=None):
    triangles, omitted, permutations, shaders = [], Counter(), [], {}
    for datum, transform in transforms.items():
        is_arm = arm_datum is not None and datum == arm_datum
        value = models[datum]["data"]["values"]
        source_uv = value["base map u scale"], value["base map v scale"]
        selected = set()
        for index, region in enumerate(value["regions"]):
            permutation = region["values"]["permutations"][0]["values"]
            geometry = permutation["super high"]
            if geometry >= len(value["geometries"]):
                raise SourceError("MISSING_SOURCE", "First-person source super-high geometry is absent")
            selected.add(geometry)
            permutations.append([datum, index, 0, permutation["name"], geometry])
        for geometry in sorted(selected):
            for part in value["geometries"][geometry]["values"]["parts"]:
                cancel()
                payload = part["payload"]
                reference = value["shaders"][part["values"]["shader index"]]["values"]
                shader = reference["shader"]["datum"]
                texture, unsupported = (select_shader(shader,reference["permutation"]) if select_shader
                                        else materials.shader(shader))
                if unsupported:
                    omitted[unsupported] += payload["strip"]["nondegenerate_windows"]
                    continue
                shaders[shader] = texture.evidence
                uv = tuple(a * b for a, b in zip(texture.uv_scale, source_uv))
                need_normals = hasattr(texture, "shade") or hasattr(texture, "shade_rgba") or is_arm
                vertices = [(*skin_position(row, transform), *(a * b for a, b in zip(row["uv"], uv)),
                             *(_reflection_normal(row, transform) if need_normals else ())) for row in payload["vertices"]]
                strip = payload["indices"]
                admitted = 0
                for i, (a, b, c) in enumerate(zip(strip, strip[1:], strip[2:])):
                    if a == b or b == c or c == a:
                        continue
                    if i & 1:
                        a, b = b, a
                    if arm_datum is not None:
                        triangles.append(((vertices[a], vertices[b], vertices[c]), texture, is_arm))
                    else:
                        triangles.append(((vertices[a], vertices[b], vertices[c]), texture))
                    admitted += 1
                if admitted != payload["strip"]["nondegenerate_windows"]:
                    raise SourceError("INTEGRITY", "First-person original strip coverage differs")
    return triangles, {"model_permutations": permutations, "textured_triangles": len(triangles),
                       "omitted_triangles": dict(sorted(omitted.items())),
                       "source_shaders": [shaders[key] for key in sorted(shaders)]}


def _meter_source(materials, binding, shader_path, add_chunk):
    reader, definitions = materials.reader, materials.definitions
    nodes = [row for row in materials.nodes.values()
             if row["class"] == "smet" and reader.tag(row["datum"]).name == shader_path]
    if len(nodes) != 1:
        raise SourceError("MISSING_SOURCE", "Original first-person gauge shader is missing or ambiguous")
    node = nodes[0]
    datum, kind = node["datum"], "ShaderTransparentMeter"
    raw = reader.read(node["address"], definitions.size(kind))
    if node["structure"] != kind or _sha(raw) != node["root_structure_sha256"]:
        raise SourceError("INTEGRITY", "Original first-person gauge shader changed")
    layout = fields(definitions, kind)
    flags, = struct.unpack_from("<H", raw, layout["meter flags"][0])
    if flags:
        raise SourceError("UNSUPPORTED_FORMAT", "Original first-person gauge flags require another sampling path")
    bitmap_datum = materials.edges.get((datum, "/map"))
    bitmap = materials.bitmap(bitmap_datum)
    if bitmap is None:
        raise SourceError("MISSING_SOURCE", "Original first-person gauge bitmap is missing")
    width, height, rgba, digest = bitmap
    texture = _MeterSamples(width, height, rgba, False, (1, 1), {"two_sided": False})

    weapon = reader.tag(binding["object_datum"])
    if weapon is None or weapon.group_name != "weap" or weapon.name != binding["object_path"]:
        raise SourceError("INTEGRITY", "Original first-person gauge weapon differs from the animation binding")
    layout_weapon = fields(definitions, "Weapon")
    at, field = layout_weapon["functions"]
    stride = definitions.size(field.struct)
    count, address = reader.block(weapon.address + at, stride, maximum=4)
    value_source, = struct.unpack_from("<H", raw, layout["value source"][0])
    if not 1 <= value_source <= count:
        raise SourceError("UNSUPPORTED_FORMAT", "Original first-person gauge value source is unbound")
    inputs = {}
    for name in "abcd":
        offset, _ = layout_weapon[f"weapon {name} in"]
        inputs[name], = struct.unpack("<H", reader.read(weapon.address + offset, 2))
    functions = reader.read(address, count * stride)
    fn_layout = fields(definitions, field.struct)
    offset = (value_source - 1) * stride
    scale, = struct.unpack_from("<H", functions, offset + fn_layout["scale function by"][0])
    if not 1 <= scale <= 4:
        raise SourceError("UNSUPPORTED_FORMAT", "Original first-person gauge does not directly scale from a weapon input")
    controls = {name: struct.unpack_from("<H", raw, field_offset)[0]
                for name, (field_offset, _) in layout.items() if name.endswith(" source")}
    trace = {"shader": shader_path, "shader_datum": datum, "shader_chunk": add_chunk(raw, "tag"),
             "bitmap": reader.tag(bitmap_datum).name, "bitmap_datum": bitmap_datum,
             "bitmap_size": [width, height], "bitmap_chunk": add_chunk(rgba, "rgba"), "bitmap_sha256": digest,
             "weapon": weapon.name, "weapon_datum": weapon.datum, "weapon_inputs": inputs,
             "shader_sources": controls, "value_weapon_input": inputs["abcd"[scale - 1]],
             "functions_chunk": add_chunk(functions, "functions"), "function_stride": stride}
    return datum, texture, trace


def _meter_pose(graph, binding, models, materials, clip, frame, check, datum, texture, viewports):
    def select_shader(shader, _permutation):
        return (texture, None) if shader == datum else (None, "other pass")

    triangles, _ = _source_pose(graph, binding, models, materials, clip, frame, check, select_shader=select_shader)
    if not triangles:
        raise SourceError("MISSING_SOURCE", "Original first-person pose has no gauge geometry")
    for base in viewports:
        raster = _Raster(base.height)
        raster.depth = base.depth.copy()
        raster.pixels = array("Q", [0]) * (WIDTH * base.height)
        for polygon, material in triangles:
            raster.triangle(polygon, material)
        samples = bytearray()
        for index, sample in enumerate(raster.pixels):
            if sample:
                y, x = divmod(index, WIDTH)
                samples.extend(struct.pack(">BHI", y, x, sample - 1))
        yield bytes(samples)


def _source_rows(reader, definitions, *, map_name, resource, palette, actors_root, animations_root, check,
                 actor_only=False):
    if actors_root is not None:
        raw = _retained(actors_root, map_name, ".hcsa", "pack_sha256")
        animation_bytes = _retained(animations_root, map_name, ".json", "output_sha256")
        animation = json.loads(animation_bytes)
    else:
        snapshot = extract_models(reader, definitions, cancel=check)
        animation = extract_animations(reader, definitions, snapshot, cancel=check)
        selected = {component["model_datum"]
                    for graph in animation["graphs"] for binding in graph["bindings"]
                    if ((binding["role"] == "animation graph" and binding["object_path"] == "characters\\cyborg_mp\\cyborg_mp")
                        if actor_only else binding["role"] == "first person animations")
                    for component in binding["qualification"].get("components", ())}
        limits = PackLimits(bytes=MAX_PACK)
        pack = prepare_actor_materials(reader, definitions, snapshot, selected,
                                       resource_path=resource["path"] if resource else None,
                                       expected_resource_sha256=resource["sha256"] if resource else None,
                                       palette=palette, limits=limits, cancel=check)
        raw = encode_pack(pack, limit=MAX_PACK)
        animation_bytes = _json(animation)
    metadata = inspect_pack(raw, limit=MAX_PACK)
    for row in (metadata, animation):
        if (row["source_sha256"] != reader.sha256 or
            row["layout_manifest_sha256"] != definitions.source_manifest_sha256 or
            row["layout_reader_sha256"] != definitions.reader_sha256):
            raise SourceError("INTEGRITY", "First-person source cache or verified definitions differ")
    if (metadata["model_content_sha256"] != animation["model_content_sha256"] or
        metadata["resource_sha256"] != (resource["sha256"] if resource else None)):
        raise SourceError("INTEGRITY", "First-person model, animation or original resource identity differs")
    materials = _Materials(reader, definitions, raw, metadata)
    models = {row["datum"]: row for row in json.loads(materials.chunk("source-models.json"))["models"]}
    return animation, models, materials, {"cache_sha256": reader.sha256, "actor_pack_sha256": _sha(raw),
                                         "animation_sha256": _sha(animation_bytes),
                                         "model_content_sha256": metadata["model_content_sha256"],
                                         "resource_sha256": metadata["resource_sha256"]}


def build_gameplay_sprite_bundle(*, catalogue, definitions, output, palette=None,
                                 actors_root=None, animations_root=None, cancel=None, progress=None):
    """Build original idle, fire and reload keyframes for the source viewmodels."""
    if (actors_root is None) != (animations_root is None):
        raise SourceError("INVALID_ARGUMENT", "Supply both first-person retention roots or neither")
    if palette is not None and not isinstance(palette, bytes):
        palette = load_palette(palette)
    sources = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Gameplay sprite output or staging already exists")
    budget = Budget(900.0, cancel, progress)

    def check():
        budget.check()
        return False

    entries, unified_entries, evidence = [], [], []
    arm_entries = []
    noise_tile = None
    noise_evidence = []
    meter_sources, meter_rows, meter_chunks = [], [], {}
    seen_meter_keys = set()

    def add_meter_chunk(data, extension):
        key = f"{_sha(data)}.{extension}"
        meter_chunks[key] = data
        return key

    for edition_id, (map_name, edition, count) in enumerate(SOURCES):
        record = sources[edition + ":" + map_name]
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(record["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != record["sha256"] or reader.header["name"] != map_name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Selected first-person source map changed")
        pc_bitmaps = sources["pc:bitmaps"] if edition == "pc" else None
        noise_volume, ed_noise_tile, ed_noise_ev = _load_shield_noise_volume(
            reader, definitions, resource=pc_bitmaps)
        if noise_tile is None:
            noise_tile = ed_noise_tile
        elif ed_noise_tile != noise_tile:
            raise SourceError("INTEGRITY", "Owned plasma shield noise tile differs across editions")
        noise_evidence.append({"map": map_name, "edition": edition, **ed_noise_ev})
        animation, models, materials, trace = _source_rows(
            reader, definitions, map_name=map_name, resource=pc_bitmaps,
            palette=palette, actors_root=actors_root, animations_root=animations_root, check=check)
        evidence.append({"map": map_name, "edition": edition, **trace})
        for weapon_id, weapon in enumerate(WEAPON_NAMES[:count]):
            budget.check(stage="gameplay-sprites", map=map_name, weapon=weapon)
            path = f"weapons\\{weapon}\\{weapon}"
            matches = [(graph, binding) for graph in animation["graphs"] for binding in graph["bindings"]
                       if binding["role"] == "first person animations" and binding["object_path"] == path]
            if len(matches) != 1:
                raise SourceError("MISSING_SOURCE", "Original first-person weapon graph is missing or ambiguous")
            graph, binding = matches[0]
            arm_datum = _arm_model_datum(reader, binding)
            values = graph["data"]["values"]
            slots = values["first person weapons"][0]["values"]["animations"]
            rendered = {}
            meter = None
            scope = bind_scope_materials(materials, _Texture) if weapon == SNIPER else {}
            reflections = bind_sniper_reflections(materials, _Texture, xbox=edition == "xbox") if scope else {}
            use_crystals = weapon in CRYSTAL_WEAPONS

            def base_shader(datum, _):
                return (reflections[datum], None) if datum in reflections else materials.shader(datum)

            def crystal_select(datum, _):
                return materials.crystal_shader(datum, xbox=edition == "xbox")

            if weapon in METER_SHADERS:
                datum, texture, meter_trace = _meter_source(materials, binding, METER_SHADERS[weapon], add_meter_chunk)
                meter = datum, texture
                meter_sources.append({"edition": edition_id, "weapon_id": weapon_id, **meter_trace})
            extra = PLASMA_POSES if weapon == "plasma pistol" else SHOTGUN_POSES if weapon == "shotgun" else {}
            idle_clip = slots[0]["values"]["animation"]
            if not 0 <= idle_clip < len(values["animations"]):
                raise SourceError("MISSING_SOURCE", "Original first-person idle clip index is missing")
            idle_transforms = frame_transforms(graph["data"], binding, models, idle_clip, 0)

            def render_pose(clip, frame, overlay_clip=None, overlay_frame=None, *, need_meter=False, fit_banded=False):
                cache_key = (clip, frame, overlay_clip, overlay_frame)
                if cache_key in rendered:
                    viewports, unified_vp, receipt, samples, arm_masks = rendered[cache_key]
                    if (not need_meter or samples) and (not fit_banded or unified_vp is not None):
                        return viewports, unified_vp, receipt, samples, arm_masks
                triangles, receipt = _source_pose(
                    graph, binding, models, materials, clip, frame, check,
                    select_shader=base_shader if reflections else None,
                    arm_datum=arm_datum, overlay_clip=overlay_clip, overlay_frame=overlay_frame)
                viewports, unified_vp, base, arm_masks = [], [], [], []
                scope_geometry, scope_pixels = (), []
                crystal_geometry, crystal_pixels, crystal_receipt = (), [], None
                if scope:
                    scope_geometry, _ = _source_pose(
                        graph, binding, models, materials, clip, frame, check,
                        select_shader=lambda datum, _: (scope[datum], None) if datum in scope else (None, "other-pass"))
                if use_crystals:
                    crystal_geometry, crystal_receipt = _source_pose(
                        graph, binding, models, materials, clip, frame, check,
                        select_shader=crystal_select,
                        overlay_clip=overlay_clip, overlay_frame=overlay_frame)

                def rasterize_layout(height, sx, sy, *, track_arms=False):
                    r = _Raster(height, scale_x=sx, scale_y=sy, track_arms=track_arms,
                                noise_volume=noise_volume if track_arms else None)
                    for polygon, texture, is_arm in triangles:
                        r.triangle(polygon, texture, is_arm=is_arm)
                    c_px = r.paint_translucent(crystal_geometry) if crystal_geometry else 0
                    s_px = 0
                    if scope:
                        before = r.pixels[:]
                        if sx == 1 and sy == 1:
                            s_px = paint_scope(r, scope_geometry, _Raster)
                        else:
                            def scaled_raster(h):
                                return _Raster(h * sy, scale_x=sx, scale_y=sy)
                            s_px = paint_scope(r, scope_geometry, scaled_raster)
                        if track_arms:
                            for idx, (old_px, new_px) in enumerate(zip(before, r.pixels)):
                                if new_px != old_px:
                                    r.is_arm[idx] = 0
                                    r.is_weapon[idx] = 1
                    return r, c_px, s_px

                for layout_idx, height in enumerate(HEIGHTS):
                    raster, c_px, s_px = rasterize_layout(height, 1, 1, track_arms=True)
                    if crystal_geometry:
                        crystal_pixels.append(c_px)
                    if scope:
                        scope_pixels.append(s_px)
                    cropped = raster.crop()
                    viewports.append(cropped)
                    arm_masks.append(raster.encode_arm_mask_2x2())
                    if meter and need_meter:
                        base.append(raster)
                    if fit_banded:
                        cap = BANDED_POSE_CAPS[layout_idx]
                        chosen = (cropped[0], cropped[1], cropped[2], 0)
                        _, tex = _banded_pixels(cropped[0], cropped[1])
                        if len(tex) > cap:
                            for scode, sx, sy in SCALE_LADDER[1:]:
                                sr, _, _ = rasterize_layout(height, sx, sy, track_arms=False)
                                scrop = sr.crop()
                                _, stex = _banded_pixels(scrop[0], scrop[1])
                                chosen = (scrop[0], scrop[1], scrop[2], scode)
                                if len(stex) <= cap:
                                    break
                        unified_vp.append(chosen)
                samples = ()
                if meter and need_meter:
                    samples = tuple(_meter_pose(graph, binding, models, materials, clip, frame, check, *meter, base))
                if scope:
                    receipt["scope_display"] = {"source_materials": [material.evidence for material in scope.values()],
                                                "changed_pixels_by_layout": scope_pixels}
                if crystal_geometry:
                    receipt["crystal_pass"] = {
                        "source_shaders": crystal_receipt["source_shaders"],
                        "textured_triangles": crystal_receipt["textured_triangles"],
                        "changed_pixels_by_layout": crystal_pixels,
                    }
                uvp = unified_vp if fit_banded else None
                rendered[cache_key] = viewports, uvp, receipt, samples, arm_masks
                return viewports, uvp, receipt, samples, arm_masks

            # 1. Unified multi-keyframe/sub-frame banded poses (MATCHFP.HCB v4) + Plasma Rifle overheat meter rows.
            unified_plan = _plan_unified_weapon_poses(graph, binding, models, weapon, idle_transforms)
            for pose, sub_frame, clip, frame, ov_clip, ov_frame, source in unified_plan:
                want_meter = (
                    meter is not None
                    and sub_frame == 0
                    and (pose in (0, 2, 9, 21) or (weapon == "plasma pistol" and pose in PLASMA_POSES))
                )
                _, unified_vp, receipt, samples, _ = render_pose(
                    clip, frame, ov_clip, ov_frame, need_meter=want_meter, fit_banded=True)
                for layout, (bounds, pixels, visible, scale_code) in enumerate(unified_vp):
                    ukey = (edition_id, layout, weapon_id, pose, sub_frame)
                    utrace = {
                        "edition": edition, "weapon": weapon, "pose_slot": pose, "sub_frame": sub_frame,
                        "graph_datum": graph["datum"], "clip": clip, "clip_name": source["name"],
                        "frame": frame, "source_frames": source["frame count"], "layout": layout,
                        "visible_pixels": visible, **receipt,
                    }
                    if ov_clip is not None:
                        utrace["overlay_clip"] = ov_clip
                        utrace["overlay_frame"] = ov_frame
                    unified_entries.append((ukey, bounds, pixels, clip, frame, scale_code, utrace))
                    if want_meter:
                        mkey = (edition_id, layout, weapon_id, pose)
                        if mkey not in seen_meter_keys:
                            seen_meter_keys.add(mkey)
                            data = samples[layout]
                            meter_rows.append({"key": mkey, "clip": clip, "frame": frame,
                                               "pixels": len(data) // 7,
                                               "samples": add_meter_chunk(data, "pixels") if data else None})

            # 2. Legacy rectangular HCFP v3 + PLASMAFP.HCB v1 + FPARMS.HCM compatibility bank.
            for pose in (*BASE_POSES, *extra):
                clip, frame, source = _select_pose_clip_and_frame(
                    graph, binding, models, pose, extra, idle_transforms)
                if clip is None:
                    continue
                ov_clip = ov_frame = None
                if weapon == "needler" and pose == 0:
                    ov_clip = slots[NEEDLER_AMMO_SLOT]["values"]["animation"]
                    ov_frame = NEEDLER_AMMO_FRAMES[0]
                want_meter = meter is not None and (edition_id, 0, weapon_id, pose) not in seen_meter_keys
                viewports, _, receipt, samples, arm_masks = render_pose(
                    clip, frame, ov_clip, ov_frame, need_meter=want_meter, fit_banded=False)
                for layout, (bounds, pixels, visible) in enumerate(viewports):
                    key = edition_id, layout, weapon_id, pose
                    entries.append((key, bounds, pixels, clip, frame,
                                    {"edition": edition, "weapon": weapon, "pose_slot": pose,
                                     "graph_datum": graph["datum"], "clip": clip, "clip_name": source["name"],
                                     "frame": frame, "source_frames": source["frame count"], "layout": layout,
                                     "visible_pixels": visible, **receipt}))
                    if pose in BASE_POSES and arm_masks[layout] is not None:
                        arm_bounds, arm_packed, arm_cells = arm_masks[layout]
                        arm_entries.append((key, arm_bounds, arm_packed, arm_cells))
                    if want_meter:
                        mkey = (edition_id, layout, weapon_id, pose)
                        if mkey not in seen_meter_keys:
                            seen_meter_keys.add(mkey)
                            data = samples[layout]
                            meter_rows.append({"key": mkey, "clip": clip, "frame": frame,
                                               "pixels": len(data) // 7,
                                               "samples": add_meter_chunk(data, "pixels") if data else None})
    entries.sort(key=lambda row: row[0])
    if not 0 < len(entries) <= 2 * len(HEIGHTS) * (len(WEAPON_NAMES) * len(BASE_POSES) +
                                                 len(PLASMA_POSES) + len(SHOTGUN_POSES)):
        raise SourceError("CAPACITY", "First-person source sprite index exceeds the native key domain")
    index_bytes = (16 + ROW * len(entries) + SECTOR - 1) // SECTOR * SECTOR
    bank = bytearray(index_bytes)
    receipts = []
    for i, (key, bounds, pixels, clip, frame, trace) in enumerate(entries):
        budget.check()
        offset = len(bank)
        crc = zlib.crc32(pixels)
        struct.pack_into(">4B3I6HI", bank, 16 + i * ROW, *key, offset, len(pixels), crc, *bounds, clip, frame, 0)
        bank.extend(pixels)
        bank.extend(bytes(-len(bank) % SECTOR))
        receipts.append({**trace, "bounds": bounds, "offset": offset, "bytes": len(pixels),
                         "crc32": crc, "pixels_sha256": _sha(pixels)})
    struct.pack_into(">4s2H2I", bank, 0, b"HCFP", 3, ROW, len(entries), len(bank))
    compact, compact_manifest = _banded_bank(entries)
    unified_blob, unified_manifest = _unified_banded_bank(unified_entries)
    arm_mask_blob, arm_mask_manifest = _pack_arm_mask_bank(arm_entries, noise_tile, noise_evidence)
    if not meter_rows or not all(any(row["pixels"] for row in meter_rows
                                    if row["key"][0] == source["edition"] and row["key"][2] == source["weapon_id"])
                                 for source in meter_sources):
        raise SourceError("MISSING_SOURCE", "Original first-person gauge has no visible samples for a source weapon")
    meter_data = encode_pack(SourcePack({"schema": "source-pack-v1", "content": "first-person-plasma-meter-inputs-v1",
                                         "sources": evidence, "materials": meter_sources, "rows": meter_rows,
                                         "samples_format": "big-endian y:u8 x:u16 rgba:u8[4]"},
                                        tuple(sorted(meter_chunks.items()))), limit=METER_PACK_LIMIT)
    inspect_pack(meter_data, limit=METER_PACK_LIMIT)
    meter_manifest = {"file": METER_FILE_NAME, "sha256": _sha(meter_data), "bytes": len(meter_data),
                      "poses": len(meter_rows), "visible_poses": sum(bool(row["pixels"]) for row in meter_rows)}
    manifest = {"schema": "saturn-gameplay-sprites-v3", "file": FILE_NAME, "bytes": len(bank), "index_bytes": index_bytes,
                "sha256": _sha(bank), "sources": evidence, "frames": receipts, "banded": compact_manifest,
                "unified_banded": unified_manifest,
                "plasma_meter_source": meter_manifest, "fp_arm_masks": arm_mask_manifest,
                "projection": {"observer_degrees": 70, "overscan": .85, "vertical_reference_aspect": .75,
                               "first_person_near": NEAR_CLIP, "native_viewports": [[WIDTH, h] for h in HEIGHTS]},
                "limitations": ["Idle, primary-fire, multi-keyframe reload, multi-keyframe melee, plasma rifle/fuel rod open-cowl overheat, and Needler 5-state ammunition overlay poses baked from owned caches into unified lossless banded MATCHFP.HCB (v4).",
                                "Sniper display materials use their authored stationary UV transforms. Housing reflections are baked at a fixed camera orientation. Procedural display motion and moving reflections are open.",
                                "Linear source texture sampling, soso self-illumination compositing, and post-opaque sgla/sotr/scex crystal passes. Full dynamic lighting, mip selection, and detail passes are open.",
                                "Xbox stock weapon edition and native PC edition use separate representative owned caches. PC-exclusive weapons use native PC assets."]}
    staging.mkdir(parents=True, exist_ok=False)
    for path, content in ((staging / FILE_NAME, bank), (staging / BANDED_FILE_NAME, compact),
                          (staging / UNIFIED_BANDED_FILE_NAME, unified_blob),
                          (staging / METER_FILE_NAME, meter_data),
                          (staging / ARM_MASK_FILE_NAME, arm_mask_blob),
                          (staging / "MANIFEST.json", _json(manifest) + b"\n")):
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY", "First-person sprite output failed readback")
    staging.rename(target)
    return manifest


def cook_fp_arm_masks(*, catalogue, definitions, output, palette=None,
                      actors_root=None, animations_root=None, cancel=None, progress=None):
    """Cook standalone FPARMS.HCM (1P arm-only Fresnel shield masks) from owned Xbox+PC caches."""
    if (actors_root is None) != (animations_root is None):
        raise SourceError("INVALID_ARGUMENT", "Supply both first-person retention roots or neither")
    if palette is not None and not isinstance(palette, bytes):
        palette = load_palette(palette)
    sources = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "First-person arm mask output or staging already exists")
    budget = Budget(900.0, cancel, progress)

    def check():
        budget.check()
        return False

    arm_entries = []
    evidence = []
    noise_tile = None
    noise_evidence = []
    for edition_id, (map_name, edition, count) in enumerate(SOURCES):
        record = sources[edition + ":" + map_name]
        reader_type = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_type(record["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != record["sha256"] or reader.header["name"] != map_name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Selected first-person source map changed")
        pc_bitmaps = sources["pc:bitmaps"] if edition == "pc" else None
        noise_volume, ed_noise_tile, ed_noise_ev = _load_shield_noise_volume(
            reader, definitions, resource=pc_bitmaps)
        if noise_tile is None:
            noise_tile = ed_noise_tile
        elif ed_noise_tile != noise_tile:
            raise SourceError("INTEGRITY", "Owned plasma shield noise tile differs across editions")
        noise_evidence.append({"map": map_name, "edition": edition, **ed_noise_ev})
        animation, models, materials, trace = _source_rows(
            reader, definitions, map_name=map_name, resource=pc_bitmaps,
            palette=palette, actors_root=actors_root, animations_root=animations_root, check=check)
        evidence.append({"map": map_name, "edition": edition, **trace})
        for weapon_id, weapon in enumerate(WEAPON_NAMES[:count]):
            budget.check(stage="fp-arm-masks", map=map_name, weapon=weapon)
            path = f"weapons\\{weapon}\\{weapon}"
            matches = [(graph, binding) for graph in animation["graphs"] for binding in graph["bindings"]
                       if binding["role"] == "first person animations" and binding["object_path"] == path]
            if len(matches) != 1:
                raise SourceError("MISSING_SOURCE", "Original first-person weapon graph is missing or ambiguous")
            graph, binding = matches[0]
            arm_datum = _arm_model_datum(reader, binding)
            values = graph["data"]["values"]
            slots = values["first person weapons"][0]["values"]["animations"]
            rendered = {}
            idle_clip = slots[0]["values"]["animation"]
            if not 0 <= idle_clip < len(values["animations"]):
                raise SourceError("MISSING_SOURCE", "Original first-person idle clip index is missing")
            idle_transforms = frame_transforms(graph["data"], binding, models, idle_clip, 0)
            for pose in BASE_POSES:
                clip, frame, _ = _select_pose_clip_and_frame(
                    graph, binding, models, pose, {}, idle_transforms)
                if clip is None:
                    continue
                if (clip, frame) not in rendered:
                    triangles, _ = _source_pose(graph, binding, models, materials, clip, frame, check,
                                                arm_datum=arm_datum)
                    arm_masks = []
                    for height in HEIGHTS:
                        raster = _Raster(height, track_arms=True, noise_volume=noise_volume)
                        for polygon, texture, is_arm in triangles:
                            raster.triangle(polygon, texture, is_arm=is_arm)
                        arm_masks.append(raster.encode_arm_mask_2x2())
                    rendered[clip, frame] = arm_masks
                arm_masks = rendered[clip, frame]
                for layout, mask_row in enumerate(arm_masks):
                    if mask_row is not None:
                        arm_bounds, arm_packed, arm_cells = mask_row
                        arm_entries.append(((edition_id, layout, weapon_id, pose), arm_bounds, arm_packed, arm_cells))

    blob, manifest = _pack_arm_mask_bank(arm_entries, noise_tile, noise_evidence)
    manifest["sources"] = evidence
    staging.mkdir(parents=True, exist_ok=False)
    for path, content in ((staging / ARM_MASK_FILE_NAME, blob),
                          (staging / "MANIFEST.json", _json(manifest) + b"\n")):
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY", "First-person arm mask output failed readback")
    staging.rename(target)
    return manifest

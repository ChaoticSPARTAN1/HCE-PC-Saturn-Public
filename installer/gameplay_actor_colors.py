"""Cook animated profile-color variants of the original multiplayer biped sprite."""

from array import array
import json
import math
import os
import struct
import sys

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, check_span
from .gameplay_runtime import verify_retail_physics
from .gameplay_runtime_sprites import (
    _Raster,
    _Texture,
    _model_polygons,
    _read,
    _sha,
    _source_pose,
    _source_rows,
)
from .pc_cache_reader import PcCacheReader
from .source_animations import bind_skeleton, decode_pose, graph_parents
from .source_bitmaps import load_palette
from .source_pc_bitmaps import PcBitmapResources
from .source_pose import bind_error, compose, frame_transforms, hierarchy, matrix, model_bind, point
from .source_surface_cache import decode_clut4, encode_clut4
from .source_world import fields
from .xiso import _private_output


COLORS = 18
TEAM_COLORS = ((255, 0, 0), (0, 0, 255))
PROFILE_COLOR_OFFSET = 2034304
PROFILE_COLOR_SHA = "1a359e1b4ea25af0b08dfe89b383fdc3ee2b2dca14d60d5aa8860059cee9e89f"
SOURCES = (("beavercreek", "xbox"), ("timberland", "pc"))
ACTOR_PATH = "characters\\cyborg_mp\\cyborg_mp"
SHIELD_NOISE_PATH = "characters\\elite\\bitmaps\\plasma shield noise"
RASTER_HEIGHT = 96
CLUT4_FLAG = 1
CLUT4_OPAQUE_COLORS = 14
LIVE_POSES = (
    ("idle", "stand rifle idle", 0, 1),
    ("run-0", "stand rifle move-front", 0, 4),
    ("run-1", "stand rifle move-front", 1, 4),
    ("run-2", "stand rifle move-front", 2, 4),
    ("run-3", "stand rifle move-front", 3, 4),
    ("crouch", "crouch rifle idle", 0, 1),
    ("airborne", "stand rifle airborne", 0, 1),
    ("fire", "stand missile fire-1", 0, 1),
)
DEATH_CLIP = "stand landing-dead"

# ACTORCOL.HCC v4: shared-geometry 4-bit CLUT with 5 baked yaw angles (mirrored at runtime
# for full 8-direction coverage), 14 infantry poses plus six mounted poses,
# and silhouette-edge Fresnel noise buckets in CLUT indices 12..15.
V4_VERSION = 4
V4_FLAG_SHARED_CLUT4 = 3
V4_ANGLES = (0, 45, 90, 135, 180)
V4_REF_HEIGHT = 40
V4_SUPERSAMPLE_HEIGHT = 128
V4_MAX_VRAM_BYTES = 48 * 1024
V4_CLUT_SLOTS_PER_ACTOR = 13
V4_MAX_ACTORS = 4

# (pose_name, clip_name, frame_num, frame_den, is_final, tile_w, tile_h)
V4_POSES = (
    ("idle", "stand rifle idle", 0, 1, False, 32, 40),
    ("run-0", "stand rifle move-front", 0, 4, False, 32, 40),
    ("run-1", "stand rifle move-front", 1, 4, False, 32, 40),
    ("run-2", "stand rifle move-front", 2, 4, False, 32, 40),
    ("run-3", "stand rifle move-front", 3, 4, False, 32, 40),
    ("crouch", "crouch rifle idle", 0, 1, False, 32, 32),
    ("airborne", "stand rifle airborne", 0, 1, False, 32, 40),
    ("fire", "stand missile fire-1", 0, 1, False, 32, 40),
    ("melee", "stand rifle ar melee", 10, 36, False, 32, 40),
    ("grenade", "stand rifle throw-grenade", 15, 38, False, 32, 40),
    ("flinch", "stand rifle stunned-front", 6, 19, False, 32, 40),
    ("death-0", "h-kill front gut", 10, 46, False, 32, 40),
    ("death-1", "h-kill front gut", 22, 46, False, 32, 32),
    ("death-2", "h-kill front gut", 1, 1, True, 48, 24),
    ("hog-driver", "W-driver unarmed idle", 0, 1, False, 16, 16),
    ("hog-gunner", "W-gunner fixed idle", 0, 1, False, 16, 20),
    ("hog-passenger", "W-passenger rifle idle", 0, 1, False, 16, 16),
    ("ghost-driver", "G-driver unarmed idle", 0, 1, False, 16, 16),
    ("shade-gunner", "GT-gunner fixed idle", 0, 1, False, 16, 16),
    ("tank-passenger", "scorpionLF rifle idle", 0, 1, False, 16, 16),
)

# Shared 4-bit CLUT layout (index 0 = transparent, 1..15 opaque with ECD=1):
#   1..4:  unmasked dark undersuit, visor crevices, and shadows
#   5..11: primary change-color armor shading ramp (7 steps: dark -> highlight)
#   12..15: Fresnel silhouette-edge buckets modulated by plasma shield noise
_CLUT_UNMASKED = (1, 2, 3, 4)
_CLUT_ARMOR = (5, 6, 7, 8, 9, 10, 11)
_CLUT_FRESNEL = (12, 13, 14, 15)


def _profile_palette(authority):
    verify_retail_physics(authority)
    data = _read(authority, 2535424)
    table = data[PROFILE_COLOR_OFFSET:PROFILE_COLOR_OFFSET+COLORS*4]
    if _sha(table) != PROFILE_COLOR_SHA:
        raise SourceError("INTEGRITY", "Original multiplayer profile palette differs")
    return [((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255)
            for rgb, in struct.iter_unpack("<I", table)]


def _morton3(x, y, z):
    v = 0
    for bit in range(5):
        v |= ((x >> bit) & 1) << (3 * bit)
        v |= ((y >> bit) & 1) << (3 * bit + 1)
        v |= ((z >> bit) & 1) << (3 * bit + 2)
    return v


def _load_plasma_shield_noise(reader, definitions, edition, resource):
    """Decode owned 32x32x32 plasma shield noise 3D volume from cache/bitmaps."""
    matches = [tag for tag in reader.tags if tag.group_name == "bitm" and tag.name == SHIELD_NOISE_PATH]
    if len(matches) != 1:
        raise SourceError("MISSING_SOURCE", "Original plasma shield noise bitmap tag is absent")
    tag = matches[0]
    bm_fields = fields(definitions, "Bitmap")
    bd_off = bm_fields["bitmap data"][0]
    bd_stride = definitions.size("BitmapData")
    count, ptr = reader.block(tag.address + bd_off, bd_stride, maximum=8)
    if count < 1:
        raise SourceError("MISSING_SOURCE", "Original plasma shield noise has no image descriptors")
    raw = reader.read(ptr, bd_stride)
    sig, width, height, depth, kind, fmt, flags, _, _, _, poff, size = struct.unpack_from("<4sHHHHHHhhHxxII", raw)
    if sig != b"mtib" or (width, height, depth) != (32, 32, 32) or kind != 1:
        raise SourceError("UNSUPPORTED_FORMAT", "Unexpected plasma shield noise volume layout")

    voxels = bytearray(width * height * depth)
    if edition == "xbox":
        if fmt != 3:
            raise SourceError("UNSUPPORTED_FORMAT", "Unexpected Xbox plasma shield noise pixel format")
        mip0_bytes = width * height * depth * 2
        if size < mip0_bytes:
            raise SourceError("INTEGRITY", "Xbox plasma shield noise payload is truncated")
        check_span(poff, mip0_bytes, len(reader.data), "plasma shield noise")
        src = reader.data[poff:poff + mip0_bytes]
        swizzled = bool(flags & 8)
        for z in range(depth):
            for y in range(height):
                for x in range(width):
                    idx = _morton3(x, y, z) if swizzled else ((z * height + y) * width + x)
                    voxels[(z * height + y) * width + x] = src[idx * 2]
        source_sha = _sha(bytes(src))
    else:
        if resource is None:
            raise SourceError("MISSING_SOURCE", "PC bitmap resource is required for plasma shield noise")
        if fmt not in (3, 11):
            raise SourceError("UNSUPPORTED_FORMAT", "Unexpected PC plasma shield noise pixel format")
        bpp = 2 if fmt == 3 else 4
        mip0_bytes = width * height * depth * bpp
        if size < mip0_bytes:
            raise SourceError("INTEGRITY", "PC plasma shield noise payload is truncated")
        with PcBitmapResources(
            resource["path"],
            limits=ReadLimits(),
            expected_sha256=resource["sha256"],
        ) as res:
            src = res.read(poff, mip0_bytes)
        for i in range(width * height * depth):
            voxels[i] = src[i * bpp]
        source_sha = _sha(src)

    volume = bytes(voxels)
    evidence = {
        "tag": SHIELD_NOISE_PATH,
        "datum": tag.datum,
        "dimensions": [width, height, depth],
        "source_sha256": source_sha,
        "volume_sha256": _sha(volume),
    }
    return volume, evidence


def _cube_uv(x, y, z):
    axis = max(range(3), key=(abs(x), abs(y), abs(z)).__getitem__)
    if axis == 0:
        face, u, v, scale = (0, -z, -y, x) if x > 0 else (1, z, -y, -x)
    elif axis == 1:
        face, u, v, scale = (2, x, z, y) if y > 0 else (3, x, -z, -y)
    else:
        face, u, v, scale = (4, x, -y, z) if z > 0 else (5, -x, -y, -z)
    return face, (1.0 + u / scale) * 0.5, (1.0 + v / scale) * 0.5


class _MaskedTexture:
    def __init__(
        self,
        base,
        mask,
        channel,
        evidence,
        noise_volume=None,
        *,
        cube_faces=None,
        refl_channel=0,
        perp_gain=(0.0, 0.0, 0.0),
        para_gain=(0.0, 0.0, 0.0),
    ):
        self.base, self.mask, self.channel, self.evidence = base, mask, channel, evidence
        self.uv_scale = base.uv_scale
        self.noise_volume = noise_volume
        self.cube_faces = cube_faces
        self.refl_channel = refl_channel
        self.perp_gain = perp_gain
        self.para_gain = para_gain

    def color(self, u, v):
        red, green, blue, alpha = self.base.sample(u, v)
        if self.base.alpha_test and alpha <= 127:
            return 0
        weight = self.mask.sample(u, v)[self.channel] if self.mask else 0
        return 1 << 32 | weight << 24 | blue << 16 | green << 8 | red

    def shade(self, u, v, normal, ray):
        red, green, blue, alpha = self.base.sample(u, v)
        if self.base.alpha_test and alpha <= 127:
            return 0
        mask_rgba = self.mask.sample(u, v) if self.mask else None
        weight = mask_rgba[self.channel] if (mask_rgba is not None and self.channel is not None) else 0
        nx, ny, nz = normal
        nlen = math.sqrt(nx * nx + ny * ny + nz * nz)
        rx, ry, rz = ray
        rlen = math.sqrt(rx * rx + ry * ry + rz * rz)
        sr5 = sg5 = sb5 = 0
        if nlen > 1e-9 and rlen > 1e-9:
            ndotv = abs((nx * rx + ny * ry + nz * rz) / (nlen * rlen))
            fresnel_t = max(0.0, min(1.0, 1.0 - min(1.0, ndotv)))
            fresnel = max(0, min(255, int(round(fresnel_t * 255.0))))
            nz_unit = nz / nlen
            if self.cube_faces is not None:
                refl_mask = (mask_rgba[self.refl_channel] / 255.0) if mask_rgba is not None else 1.0
                if refl_mask > 0.0:
                    twice_dot = 2.0 * (rx * nx + ry * ny + rz * nz) / (nlen * nlen)
                    rf_x = rx - twice_dot * nx
                    rf_y = ry - twice_dot * ny
                    rf_z = rz - twice_dot * nz
                    face, cu, cv = _cube_uv(-rf_y, rf_z, rf_x)
                    ctex = self.cube_faces[face]
                    edge = 0.5 / ctex.width
                    cr, cg, cb, _ = ctex.sample(
                        max(edge, min(1.0 - edge, cu)),
                        max(edge, min(1.0 - edge, cv)),
                    )
                    # Authentic Halo CE soso reflection cubemap + Fresnel grazing sheen:
                    # perpendicular/parallel brightness are 1.0 on cyborg armor, so curved
                    # plates pick up crisp metallic gunmetal highlights even on Black armor.
                    f_boost = min(1.6, refl_mask * (0.75 + 1.15 * fresnel_t))
                    gr = (self.perp_gain[0] * (1.0 - fresnel_t) + self.para_gain[0] * fresnel_t) * f_boost
                    gg = (self.perp_gain[1] * (1.0 - fresnel_t) + self.para_gain[1] * fresnel_t) * f_boost
                    gb = (self.perp_gain[2] * (1.0 - fresnel_t) + self.para_gain[2] * fresnel_t) * f_boost
                    sr5 = min(31, max(0, int(round(cr * gr)) >> 3))
                    sg5 = min(31, max(0, int(round(cg * gg)) >> 3))
                    sb5 = min(31, max(0, int(round(cb * gb)) >> 3))
        else:
            fresnel = 0
            nz_unit = 0.0
        if self.noise_volume is not None:
            ix = int(math.floor((u * 2.0) * 32.0)) & 31
            iy = int(math.floor((v * 2.0) * 32.0)) & 31
            iz = int(math.floor((nz_unit * 0.5 + 0.5) * 31.0)) & 31
            noise = self.noise_volume[(iz * 32 + iy) * 32 + ix]
        else:
            noise = 128
        return (
            (sb5 << 59)
            | (sg5 << 54)
            | (sr5 << 49)
            | (1 << 48)
            | (noise << 40)
            | (fresnel << 32)
            | (weight << 24)
            | (blue << 16)
            | (green << 8)
            | red
        )


class _ActorMaterials:
    def __init__(self, materials, edition, noise_volume=None):
        self.materials, self.edition, self.noise_volume, self.cached = materials, edition, noise_volume, {}
        self._cubes = {}

    def shader(self, datum):
        if datum not in self.cached:
            self.cached[datum] = self._shader(datum)
        return self.cached[datum]

    def _cubemap(self, cube_datum):
        if cube_datum not in self._cubes:
            order = (0, 2, 1, 3, 4, 5) if self.edition == "xbox" else range(6)
            faces = tuple(self.materials.bitmap_plane(cube_datum, image_type=2, face=idx) for idx in order)
            if any(row is None or row[0] != row[1] for row in faces):
                self._cubes[cube_datum] = (None, None)
            else:
                texs = tuple(_Texture(*row[:3], False, (1, 1), {}) for row in faces)
                shas = [row[3] for row in faces]
                self._cubes[cube_datum] = (texs, shas)
        return self._cubes[cube_datum]

    def _shader(self, datum):
        source = self.materials
        base, unsupported = source.shader(datum)
        if unsupported:
            return base, unsupported
        node = source.nodes[datum]
        layout = fields(source.definitions, node["structure"])
        raw = source.reader.read(node["address"], source.definitions.size(node["structure"]))
        flags = struct.unpack_from("<H", raw, layout["shader model flags"][0])[0]
        xbox_layout = self.edition == "xbox" or bool(flags & 64)
        channel = 2 if xbox_layout else 3
        refl_channel = 0 if xbox_layout else 2
        selection = struct.unpack_from("<H", raw, layout["change color source"][0])[0]
        if selection > 4:
            raise SourceError("INTEGRITY", "Original actor change color source is invalid")

        mask = None
        trace = dict(base.evidence)
        mask_datum = source.edges.get((datum, "/multipurpose map"))
        if selection > 0:
            if mask_datum not in source.images:
                raise SourceError("MISSING_SOURCE", "Actor change-color mask is absent")
        if mask_datum in source.images:
            image = source.images[mask_datum]
            plane = next(row for row in image["planes"] if row["provenance"]["mip"] == row["provenance"]["source_face"] == 0)
            rgba = source.chunk(plane["chunk"])
            if len(rgba) != plane["width"] * plane["height"] * 4 or _sha(rgba) != plane["provenance"]["rgba_sha256"]:
                raise SourceError("INTEGRITY", "Original actor color mask changed")
            trace.update({
                "mask_datum": mask_datum,
                "mask_channel": channel if selection > 0 else None,
                "refl_channel": refl_channel,
                "change_source": selection,
                "mask_sha256": _sha(rgba),
            })
            mask = _Texture(plane["width"], plane["height"], rgba, False, base.uv_scale, trace)

        cube_faces = None
        perp_gain = (0.0, 0.0, 0.0)
        para_gain = (0.0, 0.0, 0.0)
        cube_datum = source.edges.get((datum, "/reflection cube map"))
        if cube_datum in source.images:
            cube_faces, cube_shas = self._cubemap(cube_datum)
            if cube_faces is not None:
                perp_b = struct.unpack_from("<f", raw, layout["perpendicular brightness"][0])[0]
                para_b = struct.unpack_from("<f", raw, layout["parallel brightness"][0])[0]
                perp_rgb = struct.unpack_from("<3f", raw, layout["perpendicular tint color"][0])
                para_rgb = struct.unpack_from("<3f", raw, layout["parallel tint color"][0])
                perp_gain = tuple(max(0.0, min(1.0, perp_b * c)) for c in perp_rgb)
                para_gain = tuple(max(0.0, min(1.0, para_b * c)) for c in para_rgb)
                trace["reflection_cubemap"] = {
                    "datum": cube_datum,
                    "face_rgba_sha256": cube_shas,
                    "perpendicular_gain": [round(v, 4) for v in perp_gain],
                    "parallel_gain": [round(v, 4) for v in para_gain],
                }

        return _MaskedTexture(
            base,
            mask,
            channel if selection > 0 else None,
            trace,
            self.noise_volume,
            cube_faces=cube_faces,
            refl_channel=refl_channel,
            perp_gain=perp_gain,
            para_gain=para_gain,
        ), None


def _node_flag_set(flag_words, index):
    word = index // 32
    if word >= len(flag_words):
        return False
    return bool((flag_words[word] >> (index % 32)) & 1)


def _replacement_transforms(graph_data, binding, models, base_clip_index, repl_clip_index, frame):
    """Compose a Halo CE type-2 replacement clip over a type-0 base clip."""
    qualified = bind_skeleton(graph_data, binding, models)
    if not qualified.get("qualified"):
        raise SourceError("UNQUALIFIED_BINDING", "Source graph/model topology is unqualified")
    values = graph_data["values"]
    base_clip = values["animations"][base_clip_index]
    repl_clip = values["animations"][repl_clip_index]
    if base_clip["values"]["type"] != 0 or repl_clip["values"]["type"] != 2:
        raise SourceError("UNSUPPORTED_ANIMATION_TYPE", "Expected base type-0 and replacement type-2 clips")
    base_poses = decode_pose(base_clip, 0)
    repl_poses = decode_pose(repl_clip, frame)
    if len(base_poses) != len(repl_poses):
        raise SourceError("INTEGRITY", "Replacement clip node count differs from base pose")
    rot_flags = repl_clip["values"]["node rotation flag data"]
    trans_flags = repl_clip["values"]["node transform flag data"]
    scale_flags = repl_clip["values"]["node scale flag data"]
    if values["nodes"]:
        parents = graph_parents(values["nodes"])
    else:
        component = qualified["components"][0]
        parents = [n["values"]["parent node index"] for n in models[component["model_datum"]]["data"]["values"]["nodes"]]
    local = []
    for idx, (bp, rp) in enumerate(zip(base_poses, repl_poses)):
        rot = rp["rotation_raw"] if _node_flag_set(rot_flags, idx) else bp["rotation_raw"]
        trans = rp["translation"] if _node_flag_set(trans_flags, idx) else bp["translation"]
        scale = rp["scale"] if _node_flag_set(scale_flags, idx) else bp["scale"]
        if not math.isfinite(scale) or scale <= 0:
            raise SourceError("UNSUPPORTED_SCALE", "Nonpositive source pose scale is unqualified")
        local.append((tuple(tuple(x * scale for x in row) for row in matrix(rot)), tuple(trans)))
    world = hierarchy(parents, local)
    result = {}
    for component in qualified["components"]:
        model = models[component["model_datum"]]
        error = bind_error(model)
        if max(error["rotation_max_abs"], error["translation_max_abs"]) > 2**-18:
            raise SourceError("UNQUALIFIED_BIND", "Compiled inverse bind differs from source defaults")
        _, inverse = model_bind(model)
        result[model["datum"]] = [
            compose(world[node], inv) for node, inv in zip(component["graph_indices"], inverse)
        ]
    return result


def _actor_polygons(graph, binding, models, materials, clip_index, frame, base_clip_index, check):
    clip = graph["data"]["values"]["animations"][clip_index]
    if clip["values"]["type"] == 0:
        return _source_pose(graph, binding, models, materials, clip_index, frame, check)
    if clip["values"]["type"] == 2:
        transforms = _replacement_transforms(graph["data"], binding, models, base_clip_index, clip_index, frame)
        return _model_polygons(models, transforms, materials, check)
    raise SourceError("UNSUPPORTED_ANIMATION_TYPE", f"Unsupported actor animation clip type {clip['values']['type']}")


def _rotate_polygons(polygons, angle_deg):
    if angle_deg == 0:
        return polygons
    rad = math.radians(angle_deg)
    ca, sa = math.cos(rad), math.sin(rad)
    rotated = []
    for triangle, texture in polygons:
        tri = []
        for v in triangle:
            x, y, z, u, rv = v[0], v[1], v[2], v[3], v[4]
            rx = x * ca - y * sa
            ry = x * sa + y * ca
            if len(v) >= 8:
                nx, ny, nz = v[5], v[6], v[7]
                rnx = nx * ca - ny * sa
                rny = nx * sa + ny * ca
                tri.append((rx, ry, z, u, rv, rnx, rny, nz))
            else:
                tri.append((rx, ry, z, u, rv))
        rotated.append((tri, texture))
    return rotated


def _raster_pose(polygons, evidence):
    vertices = [v for triangle, _ in polygons for v in triangle]
    height = max(v[2] for v in vertices) - min(v[2] for v in vertices)
    center = min(v[2] for v in vertices) + height / 2
    raster = _Raster(RASTER_HEIGHT)
    raster.pixels = array("Q", [0]) * len(raster.pixels)
    center_x = (max(v[0] for v in vertices) + min(v[0] for v in vertices)) / 2
    center_y = (max(v[1] for v in vertices) + min(v[1] for v in vertices)) / 2
    distance = max(v[0] for v in vertices) + max(height, 1.0) - center_x
    for triangle, texture in polygons:
        raster.triangle([(distance - v[0] + center_x, center_y - v[1], v[2] - center, v[3], v[4]) for v in triangle], texture)
    covered = [(i % 320, i // 320) for i, pixel in enumerate(raster.pixels) if pixel]
    if not covered:
        raise SourceError("INTEGRITY", "Original cyborg pose has no visible pixels")
    left, right = min(x for x, _ in covered) & ~7, (max(x for x, _ in covered) + 8) & ~7
    top, bottom = min(y for _, y in covered), max(y for _, y in covered) + 1
    pixels = [raster.pixels[y * 320 + x] for y in range(top, bottom) for x in range(left, right)]
    masked = sum(bool((p >> 24) & 255) for p in pixels)
    if not 0 < masked < len(covered):
        raise SourceError("INTEGRITY", "Actor sprite lacks both masked and unmasked texels")
    return (right - left, bottom - top), pixels, {"masked_pixels": masked, "opaque_pixels": len(covered), **evidence}


def _raster_v4_tile(polygons, angle_deg, tile_w, tile_h, ref_world_height, seat_width=None, grip=None):
    """Rasterize one pose+angle with exact 3D normals into a (tile_w, tile_h) rich-pixel grid."""
    rotated = _rotate_polygons(polygons, angle_deg)
    vertices = [v for triangle, _ in rotated for v in triangle]
    min_x = min(v[0] for v in vertices)
    max_x = max(v[0] for v in vertices)
    min_y = min(v[1] for v in vertices)
    max_y = max(v[1] for v in vertices)
    min_z = min(v[2] for v in vertices)
    max_z = max(v[2] for v in vertices)
    center_x = (min_x + max_x) * 0.5
    center_y = (min_y + max_y) * 0.5
    center_z = (min_z + max_z) * 0.5
    pose_h = max_z - min_z
    pose_w = max_y - min_y

    raster = _Raster(V4_SUPERSAMPLE_HEIGHT)
    raster.pixels = array("Q", [0]) * len(raster.pixels)
    distance = max(max_x - center_x + max(ref_world_height, pose_h, 0.8), 1.2)
    if seat_width:
        # Keep the animation origin at the seat marker in all five directions.
        # Fit the original mesh to a fixed world rectangle with a long lens.
        center_x = center_y = center_z = 0.0
        distance = 128.0
        raster.focal_x = distance * 128 / seat_width
        raster.focal_y = distance * 128 / (11 / 16)
    for triangle, texture in rotated:
        cam_tri = []
        for v in triangle:
            x, y, z, u, rv = v[0], v[1], v[2], v[3], v[4]
            if len(v) >= 8:
                nx, ny, nz = v[5], v[6], v[7]
                cam_tri.append((distance - x + center_x, center_y - y, z - center_z, u, rv, -nx, -ny, nz))
            else:
                cam_tri.append((distance - x + center_x, center_y - y, z - center_z, u, rv))
        raster.triangle(cam_tri, texture)

    covered = [(i % 320, i // 320) for i, px in enumerate(raster.pixels) if px]
    if not covered:
        raise SourceError("INTEGRITY", "Original cyborg v4 pose angle has no visible pixels")
    min_px = min(x for x, _ in covered)
    max_px = max(x for x, _ in covered)
    min_py = min(y for _, y in covered)
    max_py = max(y for _, y in covered)
    src_w = max(1, max_px - min_px + 1)
    src_h = max(1, max_py - min_py + 1)

    # Preserve authentic proportional height relative to standing reference while fitting
    # comfortably inside (tile_w, tile_h) with bottom-aligned feet.
    desired_h = max(6.0, min(float(tile_h - 1), (pose_h / max(ref_world_height, 1e-4)) * (V4_REF_HEIGHT - 2)))
    scale = desired_h / src_h
    if src_w * scale > tile_w - 2:
        scale = (tile_w - 2) / src_w
    dst_w_f = src_w * scale
    dst_h_f = src_h * scale
    x_pad = (tile_w - dst_w_f) * 0.5
    y_pad = tile_h - dst_h_f

    if seat_width:
        if min_px < 96 or max_px >= 224 or min_py <= 0 or max_py >= 127:
            raise SourceError("CAPACITY", "Vehicle pose exceeds marker-relative projection")
        min_px, min_py = 96, 0
        max_px, max_py = 223, 127
        x_pad = y_pad = 0
        scale = tile_h / 128
    if grip is not None:
        # Use exactly the same camera, silhouette crop and bottom alignment as
        # the corresponding ACTORCOL tile. Both coordinates are in tile units.
        radians = math.radians(angle_deg)
        ca, sa = math.cos(radians), math.sin(radians)
        gx, gy, gz = grip
        x = gx * ca - gy * sa
        y = gx * sa + gy * ca
        depth = distance - x + center_x
        if not math.isfinite(depth) or depth <= 0:
            raise SourceError("INTEGRITY", "Actor grip falls behind the tile camera")
        sx = raster.width / 2 - (center_y - y) * raster.focal_x / depth
        sy = raster.height / 2 - (gz - center_z) * raster.focal_y / depth
        fractions = ((x_pad + (sx - min_px) * scale) / tile_w,
                     (y_pad + (sy - min_py) * scale) / tile_h)
        if not all(-0.5 <= v <= 1.5 for v in fractions):
            raise SourceError("INTEGRITY", "Actor grip exceeds the tile bounds")
        return tuple(round(v * 256) for v in fractions)
    out = [0] * (tile_w * tile_h)
    for ty in range(tile_h):
        sy0 = min_py + (ty - y_pad) / scale
        sy1 = min_py + (ty + 1.0 - y_pad) / scale
        iy0 = max(min_py, int(math.floor(sy0)))
        iy1 = min(max_py, int(math.ceil(sy1)) - 1)
        if iy0 > iy1:
            continue
        x_scale = tile_w / 128 if seat_width else scale
        for tx in range(tile_w):
            sx0 = min_px + (tx - x_pad) / x_scale
            sx1 = min_px + (tx + 1.0 - x_pad) / x_scale
            ix0 = max(min_px, int(math.floor(sx0)))
            ix1 = min(max_px, int(math.ceil(sx1)) - 1)
            if ix0 > ix1:
                continue
            r_sum = g_sum = b_sum = m_sum = f_sum = n_sum = 0
            sr_sum = sg_sum = sb_sum = 0
            total = 0
            hits = 0
            for sy in range(iy0, iy1 + 1):
                row_off = sy * 320
                for sx in range(ix0, ix1 + 1):
                    total += 1
                    p = raster.pixels[row_off + sx]
                    if p:
                        hits += 1
                        r_sum += p & 255
                        g_sum += (p >> 8) & 255
                        b_sum += (p >> 16) & 255
                        m_sum += (p >> 24) & 255
                        f_sum += (p >> 32) & 255
                        n_sum += (p >> 40) & 255
                        sr_sum += (p >> 49) & 31
                        sg_sum += (p >> 54) & 31
                        sb_sum += (p >> 59) & 31
            if hits * 3 >= total and hits > 0:
                r = r_sum // hits
                g = g_sum // hits
                b = b_sum // hits
                m = m_sum // hits
                f_avg = f_sum // hits
                n = n_sum // hits
                sr5 = sr_sum // hits
                sg5 = sg_sum // hits
                sb5 = sb_sum // hits
                out[ty * tile_w + tx] = (
                    (sb5 << 59)
                    | (sg5 << 54)
                    | (sr5 << 49)
                    | (1 << 48)
                    | (n << 40)
                    | (f_avg << 32)
                    | (m << 24)
                    | (b << 16)
                    | (g << 8)
                    | r
                )

    opaque = sum(1 for p in out if p)
    if opaque == 0:
        raise SourceError("INTEGRITY", "Downsampled v4 actor tile has zero visible pixels")
    return out, {"opaque_pixels": opaque, "src_box": [src_w, src_h], "pose_height": round(pose_h, 4), "pose_width": round(pose_w, 4)}


def _is_silhouette_border(grid, w, h, x, y):
    if x == 0 or y == 0 or x == w - 1 or y == h - 1:
        return True
    for dx, dy in ((-1, 0), (1, 0), (0, -1), (0, 1)):
        if grid[(y + dy) * w + (x + dx)] == 0:
            return True
    return False


def _rgb555_from_rgb(r, g, b):
    return 0x8000 | ((r >> 3) & 31) | (((g >> 3) & 31) << 5) | (((b >> 3) & 31) << 10)


def _quantize_shared_edition_v4(edition_tiles, profile_colors, team_colors=TEAM_COLORS):
    """Quantize all pose*angle tiles of one edition into shared CLUT4 indices + per-color CLUTs.

    Index 0: transparent.
    Indices 1..4: unmasked dark undersuit, visor crevices, and shadows.
    Indices 5..11: primary change-color armor shading ramp (7 steps: dark -> highlight).
    Indices 12..15: silhouette-edge Fresnel buckets modulated by plasma shield noise.
    """
    unmasked_samples = []
    armor_samples = []
    fresnel_samples = []

    classified_tiles = []
    for tile_num, ((tile_w, tile_h), grid) in enumerate(edition_tiles):
        # Keep all original infantry tiles and their shared palette byte-stable.
        sample = tile_num < 14 * len(V4_ANGLES)
        tags = [None] * (tile_w * tile_h)
        for y in range(tile_h):
            row = y * tile_w
            for x in range(tile_w):
                p = grid[row + x]
                if not p:
                    continue
                r = p & 255
                g = (p >> 8) & 255
                b = (p >> 16) & 255
                mask = (p >> 24) & 255
                fresnel = (p >> 32) & 255
                noise = (p >> 40) & 255
                sr = ((p >> 49) & 31) << 3
                sg = ((p >> 54) & 31) << 3
                sb = ((p >> 59) & 31) << 3
                lum = (r * 77 + g * 150 + b * 29) >> 8
                spec_lum = (sr * 77 + sg * 150 + sb * 29) >> 8
                sort_lum = lum + (spec_lum * 2)
                border = _is_silhouette_border(grid, tile_w, tile_h, x, y)
                # Silhouette-edge Fresnel rim modulated by owned plasma shield noise (~30-35%).
                is_fresnel = (border and (fresnel >= 96 or noise >= 96)) or (
                    fresnel >= 196 and (fresnel + (noise >> 2)) >= 224
                )
                if is_fresnel:
                    tags[row + x] = ("fresnel", r, g, b, mask, noise, sort_lum, sr, sg, sb)
                    if sample: fresnel_samples.append((noise, r, g, b, mask, sort_lum))
                elif mask < 32:
                    tags[row + x] = ("unmasked", r, g, b, mask, noise, sort_lum, sr, sg, sb)
                    if sample: unmasked_samples.append((sort_lum, r, g, b, mask))
                else:
                    tags[row + x] = ("armor", r, g, b, mask, noise, sort_lum, sr, sg, sb)
                    if sample: armor_samples.append((sort_lum, r, g, b, mask))
        classified_tiles.append((tile_w, tile_h, tags))

    if not armor_samples or not fresnel_samples or not unmasked_samples:
        raise SourceError("INTEGRITY", "Actor v4 edition lacks armor, unmasked, or Fresnel edge pixels")

    def quantile_cuts(values, bucket_count):
        if not values or bucket_count <= 1:
            return ()
        ordered = sorted(values)
        return tuple(ordered[(len(ordered) * k) // bucket_count] for k in range(1, bucket_count))

    def bucket_of(value, cuts):
        idx = 0
        for cut in cuts:
            if value > cut:
                idx += 1
        return idx

    unmasked_cuts = quantile_cuts([s[0] for s in unmasked_samples], len(_CLUT_UNMASKED))
    armor_cuts = quantile_cuts([s[0] for s in armor_samples], len(_CLUT_ARMOR))
    fresnel_cuts = quantile_cuts([s[0] for s in fresnel_samples], len(_CLUT_FRESNEL))

    # Accumulate average (r, g, b, mask, sr, sg, sb) per CLUT index 1..15.
    acc = [[0, 0, 0, 0, 0, 0, 0, 0] for _ in range(16)]
    packed_tiles = []
    fresnel_pixel_count = 0
    opaque_pixel_count = 0
    for tile_w, tile_h, tags in classified_tiles:
        indices = bytearray(tile_w * tile_h)
        for i, entry in enumerate(tags):
            if entry is None:
                continue
            opaque_pixel_count += 1
            kind, r, g, b, mask, noise, sort_lum, sr, sg, sb = entry
            if kind == "fresnel":
                c_idx = _CLUT_FRESNEL[bucket_of(noise, fresnel_cuts)]
                fresnel_pixel_count += 1
            elif kind == "unmasked":
                c_idx = _CLUT_UNMASKED[bucket_of(sort_lum, unmasked_cuts)]
            else:
                c_idx = _CLUT_ARMOR[bucket_of(sort_lum, armor_cuts)]
            indices[i] = c_idx
            if len(packed_tiles) >= 14 * len(V4_ANGLES):
                continue
            slot = acc[c_idx]
            slot[0] += r
            slot[1] += g
            slot[2] += b
            slot[3] += mask
            slot[4] += 1
            slot[5] += sr
            slot[6] += sg
            slot[7] += sb
        packed = bytearray((tile_w * tile_h) // 2)
        for j in range(0, tile_w * tile_h, 2):
            packed[j // 2] = (indices[j] << 4) | indices[j + 1]
        packed_tiles.append(bytes(packed))

    # Build representative (r, g, b, mask, sr, sg, sb) for every bucket 1..15.
    means = [(0, 0, 0, 0, 0, 0, 0)]
    for c_idx in range(1, 16):
        r_s, g_s, b_s, m_s, cnt, sr_s, sg_s, sb_s = acc[c_idx]
        if cnt > 0:
            means.append((r_s // cnt, g_s // cnt, b_s // cnt, m_s // cnt, sr_s // cnt, sg_s // cnt, sb_s // cnt))
        elif c_idx in _CLUT_UNMASKED:
            means.append((64, 68, 72, 0, 0, 0, 0))
        else:
            means.append((140, 140, 140, 200, 0, 0, 0))

    def build_clut(tint_rgb):
        entries = [0]
        tint_lum = (tint_rgb[0] * 77 + tint_rgb[1] * 150 + tint_rgb[2] * 29) >> 8
        # Dark/Black armor retains 100% of owned cubemap Fresnel specular highlight so it reads as
        # glossy charcoal/gunmetal instead of flat 0x8000 pitch black; bright armor stays balanced.
        spec_weight = 255 - (tint_lum >> 1)
        for c_idx in range(1, 16):
            br, bg, bb, mask, msr, msg, msb = means[c_idx]
            out_rgb = []
            for base_c, tint_c, spec_c in zip((br, bg, bb), tint_rgb, (msr, msg, msb)):
                mult = 255 - mask + (mask * tint_c + 127) // 255
                diffuse = (base_c * mult + 127) // 255
                specular = (spec_c * spec_weight + 127) // 255
                out_rgb.append(min(255, diffuse + specular))
            entries.append(_rgb555_from_rgb(out_rgb[0], out_rgb[1], out_rgb[2]))
        return struct.pack(">16H", *entries)

    profile_cluts = [build_clut(c) for c in profile_colors]
    team_cluts = [build_clut(c) for c in team_colors]
    stats = {
        "opaque_pixels": opaque_pixel_count,
        "fresnel_pixels": fresnel_pixel_count,
        "fresnel_ratio": round(fresnel_pixel_count / max(1, opaque_pixel_count), 4),
        "bucket_counts": [acc[i][4] for i in range(1, 16)],
        "specular_means": [[means[i][4], means[i][5], means[i][6]] for i in range(1, 16)],
    }
    return packed_tiles, profile_cluts, team_cluts, stats


def objective_grips(reader, definitions, name, edition, resources, palette, check):
    """Return the cyborg hand marker for every shared actor pose and direction."""
    return _bake_v4_edition(reader, definitions, name, edition, resources, palette, check, grips_only=True)


def _bake_v4_edition(reader, definitions, name, edition, resources, palette, check, *, grips_only=False):
    animation, models, materials, trace = _source_rows(
        reader,
        definitions,
        map_name=name,
        resource=resources,
        palette=palette,
        actors_root=None,
        animations_root=None,
        check=check,
        actor_only=True,
    )
    noise_volume, noise_evidence = _load_plasma_shield_noise(reader, definitions, edition, resources)
    (graph, binding), = [
        (g, b)
        for g in animation["graphs"]
        for b in g["bindings"]
        if b["object_path"] == ACTOR_PATH and b["role"] == "animation graph"
    ]
    actor_materials = _ActorMaterials(materials, edition, noise_volume=noise_volume)
    clips = graph["data"]["values"]["animations"]

    def find_clip(clip_name):
        matches = [(i, item["values"]) for i, item in enumerate(clips) if item["values"]["name"] == clip_name]
        if len(matches) != 1:
            raise SourceError("MISSING_SOURCE", f"Original cyborg clip {clip_name!r} is absent")
        return matches[0]

    idle_clip_idx, _ = find_clip("stand rifle idle")
    idle_polys, _ = _actor_polygons(graph, binding, models, actor_materials, idle_clip_idx, 0, idle_clip_idx, check)
    idle_verts = [v for tri, _ in idle_polys for v in tri]
    ref_world_height = max(v[2] for v in idle_verts) - min(v[2] for v in idle_verts)

    if grips_only:
        components = binding["qualification"]["components"]
        if len(components) != 1:
            raise SourceError("MISSING_SOURCE", "An unambiguous cyborg model is required for objective grips")
        datum = components[0]["model_datum"]
        model = models[datum]
        markers = [m["values"] for m in model["data"]["values"]["markers"]
                   if m["values"]["name"] == "right hand"]
        if len(markers) != 1 or len(markers[0]["instances"]) != 1:
            raise SourceError("MISSING_SOURCE", "The cyborg right hand marker is missing or ambiguous")
        marker = markers[0]["instances"][0]["values"]
        node = marker["node index"]
        bind, _ = model_bind(model)
        if not 0 <= node < len(bind):
            raise SourceError("INTEGRITY", "Actor hand marker node is outside the skeleton")
        bind_grip = point(bind[node], marker["translation"])
        grips = bytearray()

    pose_dims = []
    edition_tiles = []
    pose_evidence = []
    for pose_name, clip_name, frame_num, frame_den, is_final, tile_w, tile_h in V4_POSES:
        clip_idx, row = find_clip(clip_name)
        frame = row["frame count"] - 1 if is_final else (frame_num * row["frame count"]) // frame_den
        frame = max(0, min(row["frame count"] - 1, frame))
        polygons, source = _actor_polygons(graph, binding, models, actor_materials, clip_idx, frame, idle_clip_idx, check)
        pose_dims.append((tile_w, tile_h))
        seat_width = None
        if len(pose_dims) > 14:
            seat_width = (9 if pose_name == "hog-gunner" else 14) / 16
        if grips_only:
            if row["type"] == 0:
                transforms = frame_transforms(graph["data"], binding, models, clip_idx, frame)
            else:
                transforms = _replacement_transforms(graph["data"], binding, models, idle_clip_idx, clip_idx, frame)
            grip = point(transforms[datum][node], bind_grip)
            for angle_deg in V4_ANGLES:
                check()
                xy = _raster_v4_tile(polygons, angle_deg, tile_w, tile_h, ref_world_height, seat_width, grip)
                grips.extend(struct.pack(">hh", *xy))
            pose_evidence.append({"pose": pose_name, "clip": clip_idx, "clip_name": clip_name, "frame": frame})
            continue
        angle_rows = []
        for angle_deg in V4_ANGLES:
            grid, tile_info = _raster_v4_tile(polygons, angle_deg, tile_w, tile_h, ref_world_height, seat_width)
            edition_tiles.append(((tile_w, tile_h), grid))
            angle_rows.append({"angle": angle_deg, **tile_info})
        pose_evidence.append({
            "pose": pose_name,
            "clip": clip_idx,
            "clip_name": clip_name,
            "frame": frame,
            "width": tile_w,
            "height": tile_h,
            "angles": angle_rows,
            **source,
        })

    if grips_only:
        return bytes(grips), {"marker": "right hand", "node": node, "model_datum": datum, "trace": trace,
                              "poses": pose_evidence, "angles": V4_ANGLES, "format": "tile fractions Q8.8",
                              "sha256": _sha(grips)}
    return {
        "edition": edition,
        "map": name,
        "pose_dims": tuple(pose_dims),
        "tiles": tuple(edition_tiles),
        "poses": pose_evidence,
        "noise": noise_evidence,
        "trace": trace,
    }


def encode_actor_bank_v4(editions_v4, profile_colors, team_colors=TEAM_COLORS):
    """Pack 2 editions of shared-geometry CLUT4 actor sprites into HCCS v4 binary format."""
    if len(editions_v4) != 2:
        raise SourceError("INVALID_ARGUMENT", "Actor bank v4 requires exactly 2 editions")
    if len(profile_colors) != COLORS or len(team_colors) != len(TEAM_COLORS):
        raise SourceError("INVALID_ARGUMENT", "Actor bank v4 color count mismatch")
    pose_count = len(editions_v4[0]["pose_dims"])
    angle_count = len(V4_ANGLES)
    if pose_count != len(V4_POSES) or len(editions_v4[1]["pose_dims"]) != pose_count:
        raise SourceError("INVALID_ARGUMENT", "Actor bank v4 pose count mismatch")

    quantized = []
    for ed in editions_v4:
        if len(ed["tiles"]) != pose_count * angle_count:
            raise SourceError("INVALID_ARGUMENT", "Actor bank v4 tile count mismatch")
        for w, h in ed["pose_dims"]:
            if not (8 <= w <= 64 and (w % 8) == 0 and 8 <= h <= 64 and (h % 2) == 0):
                raise SourceError("INVALID_ARGUMENT", "Actor bank v4 tile dimensions out of bounds")
        quantized.append(_quantize_shared_edition_v4(ed["tiles"], profile_colors, team_colors))

    bank = bytearray(
        struct.pack(
            ">4s6H",
            b"HCCS",
            V4_VERSION,
            COLORS,
            pose_count,
            angle_count,
            V4_FLAG_SHARED_CLUT4,
            V4_REF_HEIGHT,
        )
    )
    for ed in editions_v4:
        for w, h in ed["pose_dims"]:
            bank.extend(struct.pack(">2H", w, h))

    metadata = []
    for ed, (packed_tiles, profile_cluts, team_cluts, qstats) in zip(editions_v4, quantized):
        tiles_offset = len(bank)
        tile_offsets = []
        rel = 0
        for p_idx, (w, h) in enumerate(ed["pose_dims"]):
            tile_bytes = (w * h) // 2
            if tile_bytes % 32 != 0:
                raise SourceError("INTEGRITY", f"Actor v4 pose {p_idx} tile bytes ({tile_bytes}) not 32-byte aligned")
            for a_idx in range(angle_count):
                tile = packed_tiles[p_idx * angle_count + a_idx]
                if len(tile) != tile_bytes:
                    raise SourceError("INTEGRITY", "Actor v4 packed tile size mismatch")
                tile_offsets.append(rel)
                bank.extend(tile)
                rel += tile_bytes
        tiles_bytes = rel
        dynamic_clut_bytes = V4_MAX_ACTORS * V4_CLUT_SLOTS_PER_ACTOR * 32
        total_vram_bytes = ((tiles_bytes + dynamic_clut_bytes + 127) // 128) * 128
        if total_vram_bytes > V4_MAX_VRAM_BYTES:
            raise SourceError(
                "CAPACITY",
                f"Actor v4 VRAM footprint ({total_vram_bytes} B) exceeds 48 KiB limit",
            )
        metadata.append({
            "edition": ed["edition"],
            "map": ed["map"],
            "tiles_offset": tiles_offset,
            "tiles_bytes": tiles_bytes,
            "tile_count": len(packed_tiles),
            "dynamic_clut_bytes_4_actors": dynamic_clut_bytes,
            "total_vram_bytes": total_vram_bytes,
            "quantization": qstats,
            "noise": ed["noise"],
            "poses": ed["poses"],
            "trace": ed["trace"],
            "_profile_cluts": profile_cluts,
            "_team_cluts": team_cluts,
        })

    for row in metadata:
        row["profile_clut_offset"] = len(bank)
        for clut in row.pop("_profile_cluts"):
            bank.extend(clut)
    for row in metadata:
        row["team_clut_offset"] = len(bank)
        for clut in row.pop("_team_cluts"):
            bank.extend(clut)

    # Verify CLUT4 layout (index 0 transparent, indices 1..15 opaque RGB555 with ECD=1).
    for ed, row in zip(editions_v4, metadata):
        w0, h0 = ed["pose_dims"][0]
        t0 = bytes(bank[row["tiles_offset"]:row["tiles_offset"] + (w0 * h0) // 2])
        c0 = struct.unpack(">16H", bank[row["profile_clut_offset"]:row["profile_clut_offset"] + 32])
        if c0[0] != 0 or any((entry & 0x8000) == 0 for entry in c0[1:]):
            raise SourceError("INTEGRITY", "Actor v4 CLUT4 header/opacity invariants failed")
        opaque = sum((1 if (b >> 4) else 0) + (1 if (b & 0xF) else 0) for b in t0)
        if opaque == 0:
            raise SourceError("INTEGRITY", "Actor v4 CLUT4 decode verification produced no opaque pixels")

    return bytes(bank), metadata


def _bake(reader, definitions, name, edition, resources, palette, check):
    animation, models, materials, trace = _source_rows(
        reader, definitions, map_name=name, resource=resources, palette=palette,
        actors_root=None, animations_root=None, check=check, actor_only=True)
    (graph, binding), = [(g, b) for g in animation["graphs"] for b in g["bindings"]
                        if b["object_path"] == ACTOR_PATH and b["role"] == "animation graph"]
    materials = _ActorMaterials(materials, edition)
    clips = graph["data"]["values"]["animations"]

    def pose(pose_name, clip_name, frame_num, frame_den, final):
        matches = [(i, item["values"]) for i, item in enumerate(clips)
                   if item["values"]["name"] == clip_name]
        if len(matches) != 1:
            raise SourceError("MISSING_SOURCE", f"Original cyborg clip {clip_name!r} is absent")
        clip, row = matches[0]
        frame = row["frame count"] - 1 if final else (frame_num * row["frame count"]) // frame_den
        polygons, source = _source_pose(graph, binding, models, materials, clip, frame, check)
        if final:
            # View the settled body from the side so its length is visible.
            polygons = [([(v[1], -v[0], v[2], v[3], v[4]) for v in triangle], texture)
                        for triangle, texture in polygons]
        return _raster_pose(polygons, {"edition": edition, "map": name, "pose": pose_name, "clip": clip,
                            "frame": frame, "clip_name": clip_name, **trace, **source})

    live = tuple(pose(pose_name, clip_name, num, den, False)
                 for pose_name, clip_name, num, den in LIVE_POSES)
    death = pose("death", DEATH_CLIP, 0, 1, True)
    return live, death


def _colorize_values(pixels, color):
    result = []
    for p in pixels:
        if not p:
            result.append(0)
            continue
        mask = (p >> 24) & 255
        rgb = []
        for c, tint in enumerate(color):
            base = (p >> (c * 8)) & 255
            multiplier = 255 - mask + (mask * tint + 127) // 255
            rgb.append(((base * multiplier + 127) // 255) >> 3)
        result.append(0x8000 | rgb[0] | rgb[1] << 5 | rgb[2] << 10)
    return result


def _colorize(pixels, color):
    result = array("H", _colorize_values(pixels, color))
    if sys.byteorder == "little":
        result.byteswap()
    return result.tobytes()


def _colorize_clut4(pixels, color, width, height):
    values = _colorize_values(pixels, color)
    encoded, decoded = encode_clut4(values, width=width, height=height, opaque_colors=CLUT4_OPAQUE_COLORS)
    if decode_clut4(encoded, width=width, height=height) != decoded:
        raise SourceError("INTEGRITY", "Actor CLUT4 sprite round trip failed")
    return encoded


def encode_actor_bank_v3(editions_poses, profile_colors, team_colors=TEAM_COLORS):
    """Pack 2 editions of multi-pose CLUT4 actor sprites into HCCS v3 binary format."""
    if len(editions_poses) != 2:
        raise SourceError("INVALID_ARGUMENT", "Actor bank v3 requires exactly 2 editions")
    pose_count = len(editions_poses[0])
    if not 1 <= pose_count <= len(LIVE_POSES) or len(editions_poses[1]) != pose_count:
        raise SourceError("INVALID_ARGUMENT", "Actor bank v3 pose count mismatch")
    if len(profile_colors) != COLORS or len(team_colors) != len(TEAM_COLORS):
        raise SourceError("INVALID_ARGUMENT", "Actor bank v3 color count mismatch")

    bank = bytearray(struct.pack(">4s4H", b"HCCS", 3, COLORS, pose_count, CLUT4_FLAG))
    for poses in editions_poses:
        for (width, height), _, _ in poses:
            bank.extend(struct.pack(">2H", width, height))

    metadata = []
    for poses in editions_poses:
        edition_offset = len(bank)
        color_stride = sum(32 + (w * h) // 2 for (w, h), _, _ in poses)
        vram_per_actor = sum((32 + (w * h) // 2 + 31) & ~31 for (w, h), _, _ in poses)
        for color in profile_colors:
            for (width, height), pixels, _ in poses:
                bank.extend(_colorize_clut4(pixels, color, width, height))
        pose_rows = []
        rel = 0
        for (width, height), _, evidence in poses:
            frame_bytes = 32 + (width * height) // 2
            pose_rows.append({
                "width": width, "height": height,
                "pose_offset": rel, "frame_bytes": frame_bytes,
                "vram_bytes": (frame_bytes + 31) & ~31,
                **evidence,
            })
            rel += frame_bytes
        metadata.append({
            "offset": edition_offset,
            "color_stride": color_stride,
            "vram_bytes_per_actor": vram_per_actor,
            "poses": pose_rows,
        })

    for edition_index, poses in enumerate(editions_poses):
        metadata[edition_index]["team_offset"] = len(bank)
        for color in team_colors:
            for (width, height), pixels, _ in poses:
                bank.extend(_colorize_clut4(pixels, color, width, height))

    return bytes(bank), metadata


def build_actor_color_bundle(*, catalogue, definitions, xbe_path, output, palette, cancel=None, progress=None):
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR", "Actor sprite output or staging already exists")
    budget = Budget(360, cancel, progress)

    def check():
        budget.check()
        return False

    rgb = _profile_palette(xbe_path)
    palette = load_palette(palette)

    editions_v4 = []
    death_bank = bytearray(struct.pack(">4s2H", b"HCCS", 2, COLORS))
    death_variants, death_team_frames = [], []
    for name, edition in SOURCES:
        budget.check(stage="actor-color-sprites", map=name)
        source = sources[edition + ":" + name]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(source["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != source["sha256"] or reader.header["name"] != name:
            raise SourceError("INTEGRITY", "Original actor cache changed")
        pc_res = sources["pc:bitmaps"] if edition == "pc" else None
        editions_v4.append(_bake_v4_edition(reader, definitions, name, edition, pc_res, palette, check))

        # Keep legacy ACTORDED.HCC for any downstream tooling referencing it.
        _, death_pose = _bake(reader, definitions, name, edition, pc_res, palette, check)
        (width, height), pixels, evidence = death_pose
        death_bank.extend(struct.pack(">2H", width, height))
        start = len(death_bank)
        for color in rgb:
            death_bank.extend(_colorize(pixels, color))
        death_team_frames.append(tuple(_colorize(pixels, color) for color in TEAM_COLORS))
        death_variants.append({"width": width, "height": height, "offset": start, "frame_bytes": width * height * 2, **evidence})

    for edition_row, frames in zip(death_variants, death_team_frames):
        edition_row["team_offset"] = len(death_bank)
        for frame in frames:
            death_bank.extend(frame)

    live_bank, live_meta = encode_actor_bank_v4(editions_v4, rgb, TEAM_COLORS)
    receipt = {
        "schema": "saturn-actor-color-sprites-v4",
        "file": "ACTORCOL.HCC",
        "sha256": _sha(live_bank),
        "bytes": len(live_bank),
        "version": V4_VERSION,
        "format": "shared-clut4",
        "pose_count": len(V4_POSES),
        "angle_count": len(V4_ANGLES),
        "angles_deg": list(V4_ANGLES),
        "ref_height": V4_REF_HEIGHT,
        "fresnel_clut_indices": list(_CLUT_FRESNEL),
        "colors": rgb,
        "palette_sha256": PROFILE_COLOR_SHA,
        "editions": live_meta,
        "poses": [row["poses"][0] for row in live_meta],
        "death": {"file": "ACTORDED.HCC", "sha256": _sha(death_bank), "version": 2, "poses": death_variants},
        "team_colors": TEAM_COLORS,
        "team_color_authority": "Original team change-color path uses global red and blue RGB endpoints.",
        "limits": [
            "Shared-geometry 4-bit CLUT bank: 20 source-derived third-person poses (idle, 4-frame run, crouch, airborne, fire, melee, grenade, flinch, 3-frame death, six mounted idle poses) x 5 baked yaw angles mirrored at runtime for 8-direction coverage.",
            "CLUT indices 12..15 encode silhouette-edge Fresnel pixels modulated by owned plasma shield noise for per-actor dynamic shield hit, depletion, recharge wipe, overshield, and active camo swaps.",
        ],
    }
    stage.mkdir(parents=True)
    for filename, data in (
        ("ACTORCOL.HCC", live_bank),
        ("ACTORDED.HCC", death_bank),
        ("MANIFEST.json", (json.dumps(receipt, sort_keys=True, indent=2) + "\n").encode()),
    ):
        path = stage / filename
        with path.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(data):
            raise SourceError("INTEGRITY", "Actor color sprite output failed readback")
    budget.check()
    stage.rename(target)
    return receipt

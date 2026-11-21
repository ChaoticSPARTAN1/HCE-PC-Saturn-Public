"""Lossy source-channel diagnostic data, separate from game content acceptance."""
import hashlib
from fractions import Fraction
import math
import struct
from .cache_reader import SourceError
from .source_pack import fixed
from .source_world import _block, fields


def exact_leaf(nodes, planes, position):
    at = 0
    seen = set()
    while at != 0xffffffff and not at & 0x80000000:
        if at >= len(nodes) or at in seen:
            raise SourceError("INTEGRITY", "Invalid or cyclic source BSP point traversal")
        seen.add(at)
        plane, back, front = nodes[at]
        if plane >= len(planes):
            raise SourceError("INTEGRITY", "Source BSP plane index out of range")
        values = planes[plane]
        distance = sum(Fraction(values[i]) * Fraction(position[i]) for i in range(3)) - Fraction(values[3])
        if not distance:
            raise SourceError("NOT_READY", "Diagnostic camera lies on a source BSP plane")
        at = front if distance > 0 else back
    if at == 0xffffffff:
        raise SourceError("NOT_READY", "Diagnostic camera lies in source solid space")
    return at & 0x7fffffff


def make_diagnostic(reader, definitions, world, rgba_lookup):
    if len(world["bsps"]) != 1:
        raise SourceError("UNSUPPORTED_FORMAT", "Diagnostic currently supports one complete source BSP")
    bsp = world["bsps"][0]
    textures = []
    texture_ids = {}
    triangle_textures = [65535] * len(bsp["surfaces"])
    points = []
    polygons = []
    materials = []
    unavailable = []
    no_lightmap = 0
    def sample(image, u, v, wrap):
        width, height, data = image
        if wrap:
            u, v = u % 1, v % 1
        x, y = min(width - 1, max(0, math.floor(u * width))), min(height - 1, max(0, math.floor(v * height)))
        return data[(y * width + x) * 4:(y * width + x) * 4 + 4]
    for material in bsp["materials"]:
        start = len(points)
        source_vertices = material["vertices"]
        if len(source_vertices) > 2048:
            raise SourceError("CAPACITY", "A source material exceeds the pinned renderer's vertex limit")
        points.extend((fixed(v["position"][0], 16), fixed(-v["position"][2], 16), fixed(v["position"][1], 16)) for v in source_vertices)
        materials.append((start, len(source_vertices), material["first_surface"], material["surface_count"]))
        tag = reader.tag(material["shader_datum"])
        supported = tag is not None and tag.group_name == "senv"
        if supported:
            offsets = fields(definitions, "ShaderEnvironment")
            bitmap = struct.unpack("<I", reader.read(tag.address + offsets["base map"][0] + 12, 4))[0]
            supported = bitmap != 0xffffffff
        if supported:
            base = rgba_lookup(bitmap, 0)
            flags = struct.unpack("<H", reader.read(tag.address + offsets["shader environment flags"][0], 2))[0]
        else:
            unavailable.append({"material": material["index"], "shader": material["shader_datum"],
                                "surfaces": material["surface_count"], "reason": "No qualified environment base-channel diagnostic for this shader"})
        group = bsp["lightmaps"][material["lightmap"]]
        page = group["bitmap_index"]
        lm = rgba_lookup(bsp["lightmaps_bitmap_datum"], page) if supported and page >= 0 and material["lightmap_vertices_packed"] else None
        if supported and lm is None:
            no_lightmap += material["surface_count"]
        if material["first_surface"] != len(polygons):
            raise SourceError("INTEGRITY", "Diagnostic requires source material surface order")
        for surface in range(material["first_surface"], material["first_surface"] + material["surface_count"]):
            indices = bsp["surfaces"][surface]
            polygons.append((indices[0], indices[1], indices[2], indices[2]))
            if not supported:
                continue
            vertices = [source_vertices[index] for index in indices]
            light_uv = [material["lightmap_vertices_packed"][index][1:] for index in indices] if lm else None
            patch = bytearray()
            for y in range(8):
                for x in range(8):
                    u, v = (x + 0.5) / 8, (y + 0.5) / 8
                    weights = ((1 - u) * (1 - v), u * (1 - v), v)
                    uv = [sum(weights[i] * vertices[i]["uv"][axis] for i in range(3)) for axis in range(2)]
                    rgba = sample(base, *uv, True)
                    color = list(rgba[:3])
                    if lm:
                        luv = [sum(weights[i] * light_uv[i][axis] / 32767 for i in range(3)) for axis in range(2)]
                        light = sample(lm, *luv, False)
                        color = [color[axis] * light[axis] // 255 for axis in range(3)]
                    rgb = 0 if flags & 1 and rgba[3] == 0 else 0x8000 | (color[0] >> 3) | ((color[1] >> 3) << 5) | ((color[2] >> 3) << 10)
                    patch.extend(struct.pack(">H", rgb))
            patch = bytes(patch)
            if patch not in texture_ids:
                texture_ids[patch] = len(textures)
                textures.append(patch)
            triangle_textures[surface] = texture_ids[patch]
    if len(polygons) != len(bsp["surfaces"]):
        raise SourceError("INTEGRITY", "Source surfaces are not in material order")
    base_address = bsp["address"]
    count, pointer, stride, _ = _block(reader, definitions, base_address, "ScenarioStructureBSP", "clusters")
    clusters = []
    covered = set()
    for index in range(count):
        address = pointer + index * stride
        n, p, _, _ = _block(reader, definitions, address, "ScenarioStructureBSPCluster", "surface indices")
        members = set(struct.unpack("<%uI" % n, reader.read(p, n * 4))) if n else set()
        n, p, size, _ = _block(reader, definitions, address, "ScenarioStructureBSPCluster", "subclusters")
        bounds = []
        for sub in range(n):
            bounds.append(struct.unpack("<6f", reader.read(p + sub * size, 24)))
            amount, addr, _, _ = _block(reader, definitions, p + sub * size, "ScenarioStructureBSPSubcluster", "surface indices")
            if amount:
                members.update(struct.unpack("<%uI" % amount, reader.read(addr, amount * 4)))
        if any(member >= len(polygons) for member in members):
            raise SourceError("INTEGRITY", "Source cluster surface index is out of range")
        covered.update(members)
        clusters.append((members, bounds))
    if covered != set(range(len(polygons))):
        raise SourceError("INTEGRITY", "Source cluster memberships do not cover the full BSP")
    bo = fields(definitions, "ScenarioStructureBSP")
    size, _, _, pointer, _ = struct.unpack("<5I", reader.read(base_address + bo["cluster data"][0], 20))
    words = (count + 31) // 32
    if size != count * words * 4:
        raise SourceError("UNSUPPORTED_FORMAT", "Unqualified source cluster visibility matrix")
    pvs = reader.read(pointer, size)
    collision = bsp["collision"]
    if len(collision) != 1:
        raise SourceError("UNSUPPORTED_FORMAT", "Static camera classifier requires one collision BSP")
    arrays = {item["name"]: item for item in collision[0]["arrays"]}
    nodes = list(struct.iter_unpack("<3I", bytes.fromhex(arrays["bsp3d nodes"]["bytes"])))
    planes = list(struct.iter_unpack("<4f", bytes.fromhex(arrays["planes"]["bytes"])))
    leaf_count = arrays["leaves"]["count"]
    render_count, render_pointer, render_stride, _ = _block(reader, definitions, base_address, "ScenarioStructureBSP", "leaves")
    if render_count != leaf_count or render_stride != 16:
        raise SourceError("INTEGRITY", "Collision and render leaf tables are incompatible")
    cluster_offset = fields(definitions, "ScenarioStructureBSPLeaf")["cluster"][0]
    biped = next((tag for tag in reader.tags if tag.group_name == "bipd" and tag.name == "characters\\cyborg_mp\\cyborg_mp"), None)
    if biped is None:
        raise SourceError("MISSING_SOURCE", "Source multiplayer biped camera parameters unavailable")
    bf = fields(definitions, "Biped")
    eye = struct.unpack("<f", reader.read(biped.address + bf["standing camera height"][0], 4))[0]
    fov = struct.unpack("<f", reader.read(biped.address + bf["camera field of view"][0], 4))[0]
    n, p, stride, _ = _block(reader, definitions, reader.scenario.address, "Scenario", "player starting locations")
    if n < 4 or not 0 < eye < 4 or not 0 < fov < math.pi:
        raise SourceError("INTEGRITY", "Source diagnostic camera parameters are invalid")
    sf = fields(definitions, "ScenarioPlayerStartingLocation")
    cameras = []
    for index in range(2):
        spawn = (2, 4)[index]
        pos = list(struct.unpack("<3f", reader.read(p + spawn * stride + sf["position"][0], 12)))
        yaw = struct.unpack("<f", reader.read(p + spawn * stride + sf["facing"][0], 4))[0]
        pos[2] += eye
        transform = lambda value: (fixed(value[0], 16), fixed(-value[2], 16), fixed(value[1], 16))
        target_position = transform(pos)
        quantized_source = (Fraction(target_position[0], 16 * 65536), Fraction(target_position[2], 16 * 65536), Fraction(-target_position[1], 16 * 65536))
        leaf = exact_leaf(nodes, planes, quantized_source)
        if leaf != exact_leaf(nodes, planes, pos) or leaf >= render_count:
            raise SourceError("NOT_READY", "Camera quantization changes its source BSP leaf")
        eye_cluster = struct.unpack("<H", reader.read(render_pointer + leaf * render_stride + cluster_offset, 2))[0]
        if eye_cluster >= count:
            raise SourceError("INTEGRITY", "Source render leaf has no valid visibility cluster")
        visible = {ci for ci in range(count) if struct.unpack_from("<I", pvs, (eye_cluster * words + ci // 32) * 4)[0] & (1 << (ci % 32))}
        if eye_cluster not in visible:
            raise SourceError("INTEGRITY", "Source visibility row does not include the eye cluster")
        members = set().union(*(clusters[ci][0] for ci in visible))
        batches, ranges = [], []
        for mi, (_, _, first, amount) in enumerate(materials):
            start_range = len(ranges)
            active_start = None
            for surface in range(first, first + amount + 1):
                active = surface < first + amount and surface in members and triangle_textures[surface] != 65535
                if active and active_start is None:
                    active_start = surface - first
                elif not active and active_start is not None:
                    ranges.append((active_start, surface - first - active_start))
                    active_start = None
            if len(ranges) > start_range:
                batches.append((mi, start_range, len(ranges) - start_range))
        target = (pos[0] + math.cos(yaw), pos[1] + math.sin(yaw), pos[2])
        cameras.append({"position": transform(pos), "target": transform(target), "ranges": ranges, "batches": batches,
                        "source_collision_leaf": leaf, "source_render_cluster": eye_cluster, "visible_clusters": sorted(visible),
                        "pvs_candidate_surfaces": len(members), "submitted_source_surfaces": sum(amount for _, amount in ranges),
                        "source_spawn_index": spawn})
    return {"points": points, "polygons": polygons, "materials": materials, "textures": textures,
            "triangle_textures": triangle_textures, "cameras": cameras, "fov_degrees": round(fov * 180 / math.pi),
            "unsupported_surfaces": sum(item["surfaces"] for item in unavailable), "unsupported_materials": unavailable,
            "surfaces_without_lightmap": no_lightmap, "source_pvs_sha256": hashlib.sha256(pvs).hexdigest(),
            "qualification": "LOSSY DIAGNOSTIC ONLY: 8x8 per-surface point samples of base RGB times lightmap; no detail/bump/reflection/fog/generic/water/sky/object passes; zero-only source-alpha cutouts",
            "camera_provenance": {"biped_datum": biped.datum, "eye_height": eye, "fov_radians": fov,
                                  "policy": "Source spawns 2 and 4 plus standing eye height; exact source collision leaf maps to render-leaf cluster; quantized camera preserves leaf; static source PVS row, no player simulation; diagnostic near setting 8"}}

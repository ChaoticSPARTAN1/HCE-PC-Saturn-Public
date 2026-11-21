"""Conservative source portal/frustum admission in an explicit rational frame.

This host reference does no shader substitution. Portal rectangles deliberately
overestimate polygon apertures. Growing rectangle unions are revisited until a
fixed point, including cycles and multiple apertures. Unknown portal flags are
retained and never used to reject traversal. Dynamic door state is not applied.
"""
from collections import deque
from dataclasses import dataclass
from fractions import Fraction
import math

from .cache_reader import Budget, SourceError
from .source_visibility import VisibilityCapacity, candidate_union, point_clusters


@dataclass(frozen=True)
class FrustumLimits:
    portal_steps: int = 100000
    surface_tests: int = 2000000
    geometry_vertices: int = 2000000
    seconds: float = 120.0

    def __post_init__(self):
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for v in (self.portal_steps, self.surface_tests, self.geometry_vertices)) or not isinstance(self.seconds, (int, float)) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid frustum limits")


@dataclass(frozen=True)
class Camera:
    eye: tuple
    right: tuple
    up: tuple
    forward: tuple
    rectangle: tuple


@dataclass(frozen=True)
class FrustumScene:
    table: object
    triangles: tuple
    surface_material: tuple
    clusters: tuple
    portals: tuple
    expanded_subcluster_bounds: int


@dataclass(frozen=True)
class FrustumResult:
    status: str
    reason: str
    surfaces: tuple
    pvs_surfaces: int
    visible_clusters: tuple
    portal_steps: int
    surface_tests: int
    maximum_queue: int
    dynamic_doors_applied: bool = False


def rational_vector(values):
    if len(values) != 3 or any(not isinstance(v, (int, float, Fraction)) or not math.isfinite(v) for v in values):
        raise SourceError("INTEGRITY", "A source vector requires three finite coordinates")
    return tuple(Fraction(v) for v in values)


def validate_camera(camera):
    for values in (camera.eye, camera.right, camera.up, camera.forward):
        rational_vector(values)
        if any(not isinstance(value, (int, Fraction)) or isinstance(value, bool) for value in values):
            raise SourceError("INVALID_ARGUMENT", "Projection frame requires explicit rational components")
    if len(camera.rectangle) != 4 or not all(isinstance(v, (int, float, Fraction)) and math.isfinite(v) for v in camera.rectangle):
        raise SourceError("INVALID_ARGUMENT", "Invalid projection rectangle")
    left, right, bottom, top = camera.rectangle
    if any(not isinstance(value, (int, Fraction)) or isinstance(value, bool) for value in camera.rectangle):
        raise SourceError("INVALID_ARGUMENT", "Projection rectangle requires explicit rational components")
    if not left < right or not bottom < top:
        raise SourceError("INVALID_ARGUMENT", "Empty projection rectangle")
    determinant = sum(camera.right[i] * (camera.up[(i + 1) % 3] * camera.forward[(i + 2) % 3] - camera.up[(i + 2) % 3] * camera.forward[(i + 1) % 3]) for i in range(3))
    if not determinant:
        raise SourceError("INVALID_ARGUMENT", "Projection frame is singular")


def local_point(camera, point):
    delta = tuple(point[i] - camera.eye[i] for i in range(3))
    return tuple(sum(axis[i] * delta[i] for i in range(3)) for axis in (camera.right, camera.up, camera.forward))


def intersect_rect(first, second):
    out = (max(first[0], second[0]), min(first[1], second[1]), max(first[2], second[2]), min(first[3], second[3]))
    return out if out[0] <= out[1] and out[2] <= out[3] else None


def union_rect(first, second):
    return (min(first[0], second[0]), max(first[1], second[1]), min(first[2], second[2]), max(first[3], second[3]))


def portal_rectangle(camera, vertices):
    """No positive near-plane clip: a portal can lie between eye and near."""
    if len(vertices) < 3:
        return camera.rectangle
    points = tuple(local_point(camera, p) for p in vertices)
    if all(p[2] < 0 for p in points):
        return None
    if any(p[2] <= 0 for p in points):
        return camera.rectangle
    xs, ys = zip(*((p[0] / p[2], p[1] / p[2]) for p in points))
    return intersect_rect(camera.rectangle, (min(xs), max(xs), min(ys), max(ys)))


def outside_frustum(points, rectangle):
    """Reject only if every point is strictly outside the same eye halfspace."""
    left, right, bottom, top = rectangle
    return any(all(value < 0 for value in distances) for distances in (
        [p[2] for p in points], [p[0] - left * p[2] for p in points],
        [right * p[2] - p[0] for p in points], [p[1] - bottom * p[2] for p in points],
        [top * p[2] - p[1] for p in points]))


def prepare_scene(bsp, metadata, table, *, limits, cancel=None, progress=None):
    if len(bsp["surfaces"]) != table.surface_count or metadata["surface_count"] != table.surface_count or len(metadata["clusters"]) != len(table.rows):
        raise SourceError("INTEGRITY", "Frustum inputs have incompatible source counts")
    budget = Budget(limits.seconds, cancel, progress)
    triangles = [None] * table.surface_count
    material_indices = [None] * table.surface_count
    vertex_count = 0
    for material in bsp["materials"]:
        vertices = tuple(rational_vector(v["position"]) for v in material["vertices"])
        vertex_count += len(vertices)
        if vertex_count > limits.geometry_vertices:
            raise SourceError("CAPACITY", "Frustum geometry vertex bound exceeded")
        first, count = material["first_surface"], material["surface_count"]
        if first < 0 or count < 0 or first + count > table.surface_count:
            raise SourceError("INTEGRITY", "Frustum material range exceeds source surfaces")
        for index in range(first, first + count):
            if index % 1024 == 0:
                budget.check()
            ids = bsp["surfaces"][index]
            if triangles[index] is not None or len(ids) != 3 or any(not 0 <= at < len(vertices) for at in ids):
                raise SourceError("INTEGRITY", "Invalid frustum triangle ownership or index")
            triangles[index] = tuple(vertices[at] for at in ids)
            material_indices[index] = material["index"]
    if any(t is None for t in triangles):
        raise SourceError("INTEGRITY", "Frustum source geometry has omitted surfaces")
    clusters, expansions = [], 0
    for cluster_index, cluster in enumerate(metadata["clusters"]):
        budget.check()
        inventory = set(cluster["direct_surface_indices"])
        inventory.update(index for sub in cluster["subclusters"] for index in sub["surface_indices"])
        if inventory != set(table.members[cluster_index]):
            raise SourceError("INTEGRITY", "Frustum membership differs from validated visibility table")
        subs = []
        for sub in cluster["subclusters"]:
            if any(not math.isfinite(value) for value in sub["bounds"]):
                raise SourceError("INTEGRITY", "Nonfinite retained source subcluster bounds")
            bounds = tuple(Fraction(v) for v in sub["bounds"])
            if len(bounds) != 6 or any(bounds[i * 2] > bounds[i * 2 + 1] for i in range(3)):
                raise SourceError("INTEGRITY", "Invalid retained source subcluster bounds")
            surfaces = tuple(sub["surface_indices"])
            points = [p for index in surfaces for p in triangles[index]]
            safe = tuple(value for axis in range(3) for value in (min([bounds[axis * 2]] + [p[axis] for p in points]), max([bounds[axis * 2 + 1]] + [p[axis] for p in points])))
            expansions += safe != bounds
            subs.append((safe, surfaces))
        clusters.append((tuple(cluster["direct_surface_indices"]), tuple(subs), tuple(cluster["portal_indices"])))
    portals = tuple((p["front"], p["back"], tuple(rational_vector(v) for v in p["vertices"]), p["flags"]) for p in metadata["portals"])
    for index, (_, _, indices) in enumerate(clusters):
        if any(not 0 <= portal < len(portals) or index not in portals[portal][:2] for portal in indices):
            raise SourceError("INTEGRITY", "Invalid frustum portal incidence")
    for portal, (front, back, _, _) in enumerate(portals):
        if any(cluster != 65535 and (not 0 <= cluster < len(clusters) or portal not in clusters[cluster][2]) for cluster in (front, back)):
            raise SourceError("INTEGRITY", "Frustum portal has an invalid or missing endpoint")
    return FrustumScene(table, tuple(triangles), tuple(material_indices), tuple(clusters), portals, expansions)


def query_frustum(scene, camera, *, visibility_limits, limits, capacity, cancel=None, progress=None):
    validate_camera(camera)
    budget = Budget(limits.seconds, cancel, progress)
    located = point_clusters(scene.table, camera.eye, limits=visibility_limits, cancel=cancel)
    if not located.clusters or located.status in ("SOLID", "UNASSIGNED"):
        raise SourceError("NOT_READY", "Camera has no qualified source cluster")
    pvs = candidate_union(scene.table, (located.clusters,), capacity=scene.table.surface_count, limits=visibility_limits, cancel=cancel)
    def finish(status, reason, surfaces, windows, steps, tests, maximum):
        if len(surfaces) > capacity:
            raise VisibilityCapacity(len(surfaces))
        return FrustumResult(status, reason, tuple(sorted(surfaces)), len(pvs), tuple(sorted(windows)), steps, tests, maximum)
    def fallback(reason, windows=(), steps=0, tests=0, maximum=0):
        return finish("CONSERVATIVE_PVS", reason, pvs, windows, steps, tests, maximum)
    if located.status == "AMBIGUOUS":
        return fallback("Camera lies on a source collision plane")
    allowed = 0
    for cluster in located.clusters:
        allowed |= scene.table.rows[cluster]
    windows = {cluster: camera.rectangle for cluster in located.clusters}
    queue = deque(located.clusters)
    queued = set(located.clusters)
    portal_bounds = {}
    steps = 0
    maximum = len(queue)
    while queue:
        budget.check()
        cluster = queue.popleft()
        queued.remove(cluster)
        for portal_index in scene.clusters[cluster][2]:
            steps += 1
            if steps > limits.portal_steps:
                return fallback("Portal work bound exceeded", windows, steps, 0, maximum)
            if portal_index not in portal_bounds:
                portal_bounds[portal_index] = portal_rectangle(camera, scene.portals[portal_index][2])
            bound = portal_bounds[portal_index]
            if bound is None:
                continue
            front, back, _, _ = scene.portals[portal_index]
            other = back if front == cluster else front
            if other == 65535 or not allowed & (1 << other):
                continue
            aperture = intersect_rect(windows[cluster], bound)
            if aperture is None:
                continue
            enlarged = union_rect(windows[other], aperture) if other in windows else aperture
            if windows.get(other) != enlarged:
                windows[other] = enlarged
                if other not in queued:
                    queue.append(other)
                    queued.add(other)
                    maximum = max(maximum, len(queue))
    candidates = set(scene.table.always_surfaces)
    tests = 0
    transformed = {}
    def consider(surface, window):
        nonlocal tests
        tests += 1
        if tests > limits.surface_tests:
            return False
        if surface not in transformed:
            transformed[surface] = tuple(local_point(camera, p) for p in scene.triangles[surface])
        if not outside_frustum(transformed[surface], window):
            candidates.add(surface)
        return True
    for cluster, window in windows.items():
        budget.check()
        direct, subs, _ = scene.clusters[cluster]
        for surface in direct:
            if not consider(surface, window):
                return fallback("Surface work bound exceeded", windows, steps, tests, maximum)
        for bounds, surfaces in subs:
            corners = tuple(local_point(camera, (x, y, z)) for x in bounds[:2] for y in bounds[2:4] for z in bounds[4:])
            if outside_frustum(corners, window):
                continue
            for surface in surfaces:
                if not consider(surface, window):
                    return fallback("Surface work bound exceeded", windows, steps, tests, maximum)
    if not candidates.issubset(pvs):
        raise SourceError("INTEGRITY", "Portal admission escaped the complete source PVS candidates")
    return finish("SOURCE_FRUSTUM", "Conservative aperture rectangles; static source portals only", candidates, windows, steps, tests, maximum)


def source_channel_tiles(pack, bsp, surfaces, *, tile_size=32, maximum_tiles=100000, cancel=None):
    """Lossless source-texel coverage preflight, not a VDP1 UV/shader renderer.

    Base-map UV triangle envelopes and lightmap UV envelopes include a one-texel
    sampling border. Other shader channels remain explicitly unsupported here.
    Tiles retain source resolution and alpha; transfer granularity is not a LOD.
    """
    if not isinstance(tile_size, int) or not 8 <= tile_size <= 256 or tile_size % 8 or not 0 < maximum_tiles <= 1000000:
        raise SourceError("INVALID_ARGUMENT", "Invalid source tile planning limits")
    budget = Budget(120, cancel)
    images = {(b["tag_datum"], b["descriptor"]["index"]): b for b in pack["bitmaps"]}
    shaders = {s["datum"]: s for s in pack["shaders"]}
    cells, unsupported = set(), set()
    def axis_tiles(values, extent, wrap):
        low = math.floor(min(values) * extent) - 1
        high = math.floor(max(values) * extent) + 1
        if not wrap:
            low, high = max(0, min(extent - 1, low)), max(0, min(extent - 1, high))
        if high - low + 1 >= extent:
            return range((extent + tile_size - 1) // tile_size)
        return sorted({(value % extent if wrap else value) // tile_size for value in range(low, high + 1)})
    def add(datum, image, uv, wrap):
        record = images.get((datum, image))
        if record is None or record["layout"]["faces"] != 1:
            raise SourceError("NOT_READY", "Source tile plane is absent or not a qualified 2D image")
        width, height = record["descriptor"]["width"], record["descriptor"]["height"]
        for x in axis_tiles([v[0] for v in uv], width, wrap):
            for y in axis_tiles([v[1] for v in uv], height, wrap):
                cells.add((datum, image, x, y))
                if len(cells) > maximum_tiles:
                    raise SourceError("CAPACITY", "Source tile admission exceeds supplied tile count")
    for surface in surfaces:
        budget.check()
        if not 0 <= surface < len(bsp["surfaces"]):
            raise SourceError("INTEGRITY", "Source tile surface index is invalid")
        material = bsp["materials"][bsp["surface_material"][surface]]
        shader = shaders[material["shader_datum"]]
        if shader["class"] != "senv":
            unsupported.add(material["shader_datum"])
            continue
        base = [d["tag_datum"] for d in shader["dependencies"] if d["field"] == "/base map"]
        if len(base) != 1:
            unsupported.add(material["shader_datum"])
            continue
        indices = bsp["surfaces"][surface]
        uv = [tuple(Fraction(v) for v in material["vertices"][index]["uv"]) for index in indices]
        add(base[0], 0, uv, True)
        page = bsp["lightmaps"][material["lightmap"]]["bitmap_index"]
        if page >= 0:
            if material.get("lightmap_vertices_packed"):
                luv = [tuple(Fraction(v, 32767) for v in material["lightmap_vertices_packed"][index][1:]) for index in indices]
            elif material.get("lightmap_vertices"):
                luv = [tuple(Fraction(v) for v in material["lightmap_vertices"][index]["uv"]) for index in indices]
            else:
                raise SourceError("NOT_READY", "Source lightmap UV channel is missing")
            add(bsp["lightmaps_bitmap_datum"], page, luv, False)
    records = []
    for datum, image, x, y in sorted(cells):
        bitmap = images[(datum, image)]
        plane = next(p for p in bitmap["planes"] if p["provenance"]["mip"] == 0 and p["provenance"]["source_face"] == 0)
        width = min(tile_size, bitmap["descriptor"]["width"] - x * tile_size)
        height = min(tile_size, bitmap["descriptor"]["height"] - y * tile_size)
        records.append({"tag": datum, "image": image, "x": x * tile_size, "y": y * tile_size,
                        "width": width, "height": height, "rgba_chunk": plane["chunk"], "rgba_sha256": plane["provenance"]["rgba_sha256"],
                        "rgba8_bytes": width * height * 4, "rgb16_aligned_bytes": ((width + 7) // 8 * 8) * height * 2})
    return {"schema": "source-channel-tile-preflight-v1", "tiles": records, "tile_size": tile_size,
            "rgba8_bytes": sum(r["rgba8_bytes"] for r in records), "rgb16_aligned_bytes": sum(r["rgb16_aligned_bytes"] for r in records),
            "unsupported_shader_datums": sorted(unsupported), "target_ready": False,
            "limitations": ["Only environment base and lightmap addressing qualified; other shader passes are not substituted.",
                            "UV envelopes are conservative; tile clipping/geometry command expansion, filtering, target UV reconstruction and streaming latency remain unimplemented."]}

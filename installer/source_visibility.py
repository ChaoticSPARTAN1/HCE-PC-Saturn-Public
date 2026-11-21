"""Bounded static source visibility with exact leaf/cluster point queries.

HCV1 stores source PVS words, leaf clusters and cluster/surface CSR in big endian
form. Cluster zero is bit zero of each row's first word. Its 64-byte header
holds version, BSP, counts, five aligned section offsets and total bytes; the
last section retains surfaces absent from all source cluster lists. Collision
planes/nodes remain a separate, hash-bound source asset. Tables are static PVS
candidates; they do not implement dynamic portal traversal or final visibility.
"""
from dataclasses import asdict, dataclass
from fractions import Fraction
import hashlib
import json
import math
import struct
from .cache_reader import Budget, SourceError
from .source_collision import CollisionLimits, decode_collision
from .source_world import _block, fields


@dataclass(frozen=True)
class VisibilityLimits:
    clusters: int = 4096
    leaves: int = 1_000_000
    surfaces: int = 2_000_000
    memberships: int = 8_000_000
    portal_vertices: int = 1_000_000
    visits: int = 8_000_000
    output_bytes: int = 128 << 20
    seconds: float = 120.0

    def __post_init__(self):
        if any(not isinstance(value, int) or isinstance(value, bool) or value <= 0 for key, value in asdict(self).items() if key != "seconds") or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid visibility limits")


@dataclass(frozen=True)
class VisibilityTable:
    bsp: int
    surface_count: int
    rows: tuple
    members: tuple
    leaf_clusters: tuple
    nodes: tuple
    planes: tuple
    always_surfaces: tuple = ()


@dataclass(frozen=True)
class VisibilitySnapshot:
    metadata: dict
    tables: tuple


@dataclass(frozen=True)
class PointClusters:
    status: str
    leaves: tuple
    clusters: tuple
    touches_solid: bool
    visits: int


class VisibilityCapacity(SourceError):
    def __init__(self, required):
        super().__init__("CAPACITY", "Visibility union requires %u surface indices" % required)
        self.required_count = required


def validate_leaf_references(raw_leaves, raw_references, *, surfaces, nodes, limits):
    """Validate retained source ranges without reassigning any source membership."""
    if len(raw_leaves) % 16 or len(raw_references) % 8 or len(raw_references) // 8 > limits.memberships:
        raise SourceError("INTEGRITY", "Invalid render leaf/reference storage")
    references = tuple(struct.iter_unpack("<2i", raw_references))
    if any(not 0 <= surface < surfaces or node != -1 and not 0 <= node < nodes for surface, node in references):
        raise SourceError("INTEGRITY", "Render leaf surface or render node index is invalid")
    covered = bytearray(len(references))
    ranges = []
    for offset in range(0, len(raw_leaves), 16):
        count, first = struct.unpack_from("<hi", raw_leaves, offset + 10)
        if count < 0 or first < 0 or first > len(references) or count > len(references) - first:
            raise SourceError("INTEGRITY", "Render leaf surface reference range is invalid")
        if any(raw_leaves[offset + axis * 2] > raw_leaves[offset + axis * 2 + 1] for axis in range(3)):
            raise SourceError("INTEGRITY", "Compressed render leaf bounds are inverted")
        covered[first:first + count] = b"\1" * count
        ranges.append((first, count))
    if not all(covered):
        raise SourceError("INTEGRITY", "Render leaf ranges omit source reference records")
    referenced = {surface for surface, _ in references}
    unreferenced = tuple(surface for surface in range(surfaces) if surface not in referenced)
    return tuple(ranges), references, unreferenced


def validate_table(table, *, limits):
    count = len(table.rows)
    if not isinstance(table.bsp, int) or not 0 <= table.bsp <= 0xffffffff or not 0 < count <= min(65535, limits.clusters) or len(table.members) != count or not 0 < table.surface_count <= limits.surfaces or not 0 < len(table.leaf_clusters) <= limits.leaves:
        raise SourceError("CAPACITY", "Visibility table counts exceed limits")
    mask = (1 << count) - 1
    covered = set()
    total = 0
    for index, (row, members) in enumerate(zip(table.rows, table.members)):
        if not isinstance(row, int) or row < 0 or row & ~mask or not row & (1 << index):
            raise SourceError("INTEGRITY", "Invalid PVS padding, row or self-visibility")
        if tuple(sorted(set(members))) != members or any(not isinstance(value, int) or not 0 <= value < table.surface_count for value in members):
            raise SourceError("INTEGRITY", "Invalid cluster surface membership")
        total += len(members)
        if total > limits.memberships:
            raise SourceError("CAPACITY", "Visibility membership limit exceeded")
        covered.update(members)
    if tuple(sorted(set(table.always_surfaces))) != table.always_surfaces or any(not isinstance(value, int) or not 0 <= value < table.surface_count for value in table.always_surfaces) or covered.intersection(table.always_surfaces):
        raise SourceError("INTEGRITY", "Invalid or redundant unowned surface set")
    if covered.union(table.always_surfaces) != set(range(table.surface_count)):
        raise SourceError("INTEGRITY", "Cluster and unowned inventories omit source surfaces")
    if any(not isinstance(cluster, int) or cluster != 65535 and not 0 <= cluster < count for cluster in table.leaf_clusters):
        raise SourceError("INTEGRITY", "Render leaf cluster index is invalid")
    if any(len(plane) != 4 or not all(math.isfinite(value) for value in plane) for plane in table.planes):
        raise SourceError("INTEGRITY", "Invalid source visibility plane")
    for plane, back, front in table.nodes:
        if not 0 <= plane < len(table.planes):
            raise SourceError("INTEGRITY", "Visibility node plane is invalid")
        for child in (back, front):
            if child != 0xffffffff and not 0 <= (child & 0x7fffffff) < (len(table.leaf_clusters) if child & 0x80000000 else len(table.nodes)):
                raise SourceError("INTEGRITY", "Visibility node child is invalid")


def extract_visibility(reader, definitions, world, *, limits, cancel=None, progress=None):
    if world.get("schema") not in ("source-world-v1", "source-world-pc-v1") or world.get("source_sha256") != reader.sha256:
        raise SourceError("INTEGRITY", "Canonical world does not match source reader")
    budget = Budget(limits.seconds, cancel, progress)
    sources = reader.load_bsps()
    if len(sources) != len(world["bsps"]):
        raise SourceError("INTEGRITY", "Canonical world omits source BSPs")
    tables, records = [], []
    retained = memberships = portal_vertex_count = 0
    for source, canonical in zip(sources, world["bsps"]):
        budget.check(stage="visibility", bsp=source["index"], bsp_count=len(sources))
        raw_bsp = reader.data[source["file_offset"]:source["file_offset"] + source["bytes"]]
        if canonical["tag_datum"] != source["tag"].datum or bytes.fromhex(canonical["raw_bsp"]) != raw_bsp:
            raise SourceError("INTEGRITY", "Canonical BSP differs from source bytes")
        base = source["address"]
        sc, sp, ss, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "surfaces")
        if not 0 < sc <= limits.surfaces or ss != 6 or len(canonical["surfaces"]) != sc or b"".join(struct.pack("<3H", *row) for row in canonical["surfaces"]) != reader.read(sp, sc * ss):
            raise SourceError("INTEGRITY", "Source surface inventory differs from canonical world")
        if len(canonical["collision"]) != 1:
            raise SourceError("UNSUPPORTED_FORMAT", "Visibility currently requires one collision BSP per structure BSP")
        cc, cp, cs, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "collision bsp")
        if cc != 1:
            raise SourceError("UNSUPPORTED_FORMAT", "Source has an unsupported collision BSP count")
        collision = canonical["collision"][0]
        for offset, field in definitions.fields("ModelCollisionGeometryBSP"):
            if field.kind != "TagReflexive":
                continue
            stride = definitions.size(field.struct)
            count, pointer = reader.block(cp + offset, stride)
            matching = [item for item in collision["arrays"] if item["name"] == field.name]
            if len(matching) != 1 or matching[0]["count"] != count or matching[0]["stride"] != stride or bytes.fromhex(matching[0]["bytes"]) != (reader.read(pointer, count * stride) if count else b""):
                raise SourceError("INTEGRITY", "Canonical collision arrays differ from source")
        decoded = decode_collision(collision, limits=CollisionLimits(visits=limits.visits, seconds=limits.seconds), cancel=cancel)
        arrays = decoded["arrays"]
        cluster_count, cluster_pointer, cluster_stride, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "clusters")
        if not 0 < cluster_count <= limits.clusters:
            raise SourceError("CAPACITY", "Source cluster count exceeds limit")
        words = (cluster_count + 31) // 32
        bo = fields(definitions, "ScenarioStructureBSP")
        descriptor = reader.read(base + bo["cluster data"][0], 20)
        size, _, _, pointer, _ = struct.unpack("<5I", descriptor)
        if size != cluster_count * words * 4 or size > limits.output_bytes:
            raise SourceError("INTEGRITY", "PVS payload is not a complete source row matrix")
        pvs = reader.read(pointer, size)
        rows = tuple(sum(struct.unpack_from("<I", pvs, (row * words + word) * 4)[0] << (word * 32) for word in range(words)) for row in range(cluster_count))
        leaf_count, leaf_pointer, leaf_stride, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "leaves")
        if leaf_count != len(arrays["leaves"]) or leaf_stride != 16 or leaf_count > limits.leaves:
            raise SourceError("INTEGRITY", "Collision/render leaf correspondence is invalid")
        raw_leaves = reader.read(leaf_pointer, leaf_count * leaf_stride)
        cluster_offset = fields(definitions, "ScenarioStructureBSPLeaf")["cluster"][0]
        leaf_clusters = tuple(struct.unpack_from("<H", raw_leaves, index * leaf_stride + cluster_offset)[0] for index in range(leaf_count))
        rc, rp, rs, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "leaf surfaces")
        nc, np, ns, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "nodes")
        if rs != 8 or rc > limits.memberships or nc > limits.visits or rc * rs + nc * ns > limits.output_bytes:
            raise SourceError("CAPACITY", "Render reference retention exceeds supplied limits")
        raw_references = reader.read(rp, rc * rs) if rc else b""
        raw_nodes = reader.read(np, nc * ns) if nc else b""
        leaf_ranges, leaf_references, leaf_unreferenced = validate_leaf_references(raw_leaves, raw_references, surfaces=sc, nodes=nc, limits=limits)
        portal_count, portal_pointer, portal_stride, _ = _block(reader, definitions, base, "ScenarioStructureBSP", "cluster portals")
        if portal_count > limits.memberships or portal_count * portal_stride > limits.output_bytes:
            raise SourceError("CAPACITY", "Portal retention exceeds supplied limits")
        portals = []
        po = fields(definitions, "ScenarioStructureBSPClusterPortal")
        for index in range(portal_count):
            budget.check()
            at = portal_pointer + index * portal_stride
            raw = reader.read(at, portal_stride)
            front, back = struct.unpack_from("<2H", raw)
            plane = struct.unpack_from("<i", raw, po["plane index"][0])[0]
            centroid = struct.unpack_from("<3f", raw, po["centroid"][0])
            radius = struct.unpack_from("<f", raw, po["bounding radius"][0])[0]
            flags = struct.unpack_from("<I", raw, po["flags"][0])[0]
            if any(value != 65535 and not 0 <= value < cluster_count for value in (front, back)) or not 0 <= plane < len(arrays["planes"]) or not all(math.isfinite(value) for value in (*centroid, radius)) or radius < 0:
                raise SourceError("INTEGRITY", "Invalid portal cluster, plane or bound")
            vc, vp, vs, _ = _block(reader, definitions, at, "ScenarioStructureBSPClusterPortal", "vertices")
            portal_vertex_count += vc
            if vc > 128 or vs != 12 or portal_vertex_count > limits.portal_vertices:
                raise SourceError("CAPACITY", "Portal vertex limit exceeded")
            vertices_raw = reader.read(vp, vc * vs) if vc else b""
            vertices = list(struct.iter_unpack("<3f", vertices_raw))
            if any(not all(math.isfinite(value) for value in vertex) for vertex in vertices):
                raise SourceError("INTEGRITY", "Nonfinite portal vertex")
            portals.append({"index": index, "front": front, "back": back, "plane": plane, "centroid": centroid,
                            "radius": radius, "flags": flags, "raw": raw.hex(), "vertices": vertices, "vertices_raw": vertices_raw.hex()})
        clusters, unique_members = [], []
        for index in range(cluster_count):
            budget.check()
            at = cluster_pointer + index * cluster_stride
            raw = reader.read(at, cluster_stride)
            def indices(address, kind, name, ceiling):
                nonlocal memberships, retained
                count, pointer, stride, _ = _block(reader, definitions, address, kind, name)
                memberships += count
                retained += count * (stride * 2 + 12)
                if memberships > limits.memberships or stride not in (2, 4):
                    raise SourceError("CAPACITY", "Visibility membership or index stride limit exceeded")
                if retained > limits.output_bytes:
                    raise SourceError("CAPACITY", "Visibility membership retention exceeds byte limit")
                values_raw = reader.read(pointer, count * stride) if count else b""
                values = list(struct.unpack("<%u%s" % (count, "H" if stride == 2 else "I"), values_raw)) if count else []
                if any(value >= ceiling for value in values):
                    raise SourceError("INTEGRITY", "Visibility membership index is out of range")
                return values, values_raw.hex()
            direct, direct_raw = indices(at, "ScenarioStructureBSPCluster", "surface indices", sc)
            members = set(direct)
            subclusters = []
            count, pointer, stride, _ = _block(reader, definitions, at, "ScenarioStructureBSPCluster", "subclusters")
            retained += len(raw) * 2 + count * stride * 2
            if count > limits.memberships or retained > limits.output_bytes:
                raise SourceError("CAPACITY", "Source cluster retention exceeds supplied limits")
            for sub in range(count):
                sub_at = pointer + sub * stride
                sub_raw = reader.read(sub_at, stride)
                bounds = struct.unpack_from("<6f", sub_raw)
                if not all(math.isfinite(value) for value in bounds) or any(bounds[axis * 2] > bounds[axis * 2 + 1] for axis in range(3)):
                    raise SourceError("INTEGRITY", "Invalid source subcluster bound")
                values, raw_indices = indices(sub_at, "ScenarioStructureBSPSubcluster", "surface indices", sc)
                members.update(values)
                subclusters.append({"bounds": bounds, "surface_indices": values, "indices_raw": raw_indices, "raw": sub_raw.hex()})
            portal_indices, portal_indices_raw = indices(at, "ScenarioStructureBSPCluster", "portals", portal_count)
            if any(index not in (portals[portal]["front"], portals[portal]["back"]) for portal in portal_indices):
                raise SourceError("INTEGRITY", "Cluster portal list is not incident to the cluster")
            clusters.append({"index": index, "raw": raw.hex(), "direct_surface_indices": direct, "direct_indices_raw": direct_raw,
                             "subclusters": subclusters, "portal_indices": portal_indices, "portal_indices_raw": portal_indices_raw})
            unique_members.append(tuple(sorted(members)))
        for portal in portals:
            if any(cluster != 65535 and portal["index"] not in clusters[cluster]["portal_indices"] for cluster in (portal["front"], portal["back"])):
                raise SourceError("INTEGRITY", "Portal endpoint lacks reciprocal source membership")
        owned = set().union(*(set(values) for values in unique_members))
        unowned = tuple(index for index in range(sc) if index not in owned)
        table = VisibilityTable(source["index"], sc, rows, tuple(unique_members), leaf_clusters,
                                tuple(tuple(row) for row in arrays["nodes_3d"]), tuple(tuple(row) for row in arrays["planes"]), unowned)
        validate_table(table, limits=limits)
        asymmetric_pairs = 0
        for first, row in enumerate(rows):
            budget.check()
            asymmetric_pairs += sum(bool(row & (1 << second)) != bool(rows[second] & (1 << first)) for second in range(first + 1, cluster_count))
        encoded = encode_visibility(table, limits=limits)
        retained += len(pvs) + len(raw_leaves) + len(encoded) + len(raw_references) * 2 + len(raw_nodes) * 2 + sum(len(item["raw"]) // 2 + len(item["vertices_raw"]) // 2 for item in portals)
        if retained > limits.output_bytes:
            raise SourceError("CAPACITY", "Visibility retention exceeds output limit")
        records.append({"bsp": source["index"], "source_bsp_sha256": source["sha256"], "surface_count": sc,
                        "cluster_count": cluster_count, "words_per_row": words, "pvs_raw": pvs.hex(), "pvs_sha256": hashlib.sha256(pvs).hexdigest(),
                        "pvs_asymmetric_pairs": asymmetric_pairs, "pvs_bit_order": "Source little-endian uint32 words; cluster zero is least significant bit of word zero",
                        "pvs_descriptor_raw": descriptor.hex(), "render_leaf_count": leaf_count, "render_leaves_raw": raw_leaves.hex(),
                        "leaf_cluster_offset": cluster_offset, "clusters": clusters, "portals": portals,
                        "leaf_reference_ranges": leaf_ranges, "leaf_surface_references": leaf_references,
                        "surfaces_absent_from_leaf_references": leaf_unreferenced,
                        "leaf_surface_references_raw": raw_references.hex(), "render_nodes_raw": raw_nodes.hex(),
                        "render_node_count": nc, "render_node_stride": ns,
                        "collision_topology_validated": True, "collision_render_leaves_match": True,
                        "unowned_surface_indices": unowned, "unowned_policy": "Always include surfaces absent from all source cluster lists; no invented cluster assignment or silent omission",
                        "runtime_table_bytes": len(encoded), "runtime_table_sha256": hashlib.sha256(encoded).hexdigest(),
                        "query_admission": {"candidate_bitset_bytes": (sc + 7) // 8, "two_view_bitsets_bytes": 2 * ((sc + 7) // 8),
                                            "maximum_union_u32_bytes": sc * 4, "point_traversal_stack_u32_bytes": (len(table.nodes) + 1) * 4}})
        tables.append(table)
    metadata = {"schema": "source-visibility-v1", "source_sha256": reader.sha256,
                               "layout_manifest_sha256": definitions.source_manifest_sha256, "bsps": records,
                               "qualified": "Static source PVS, full membership and exact point-to-leaf/render-cluster lookup only",
                               "limitations": ["Dynamic portal/door state, portal clipping, frustum/occlusion and streaming policy are not implemented.",
                                               "Source bounds are retained as metadata and never used to guess the camera cluster.",
                                               "This is not full scene completeness, renderer residency, hardware performance or fidelity acceptance."]}
    if len(json.dumps(metadata, separators=(",", ":")).encode("utf-8")) > limits.output_bytes:
        raise SourceError("CAPACITY", "Visibility metadata exceeds supplied output byte limit")
    return VisibilitySnapshot(metadata, tuple(tables))


def point_clusters(table, point, *, limits, cancel=None, progress=None):
    if not table.nodes or not table.planes:
        raise SourceError("NOT_READY", "Point lookup requires the separately bound source collision locator")
    if len(point) != 3 or any(not isinstance(value, (int, float, Fraction)) or not math.isfinite(value) for value in point):
        raise SourceError("INVALID_ARGUMENT", "Point requires three finite source coordinates")
    position = tuple(Fraction(value) for value in point)
    pending = [(0, False)]
    visited = set()
    active = set()
    leaves, clusters = set(), set()
    touches_solid = boundary = unassigned = False
    budget = Budget(limits.seconds, cancel, progress)
    while pending:
        budget.check()
        at, leaving = pending.pop()
        if leaving:
            active.remove(at)
            continue
        if at == 0xffffffff:
            touches_solid = True
            continue
        if at & 0x80000000:
            leaf = at & 0x7fffffff
            if leaf >= len(table.leaf_clusters):
                raise SourceError("INTEGRITY", "Point traversal leaf is out of range")
            leaves.add(leaf)
            cluster = table.leaf_clusters[leaf]
            if cluster == 65535:
                unassigned = True
            elif not 0 <= cluster < len(table.rows):
                raise SourceError("INTEGRITY", "Point traversal cluster is out of range")
            else:
                clusters.add(cluster)
            continue
        if at in active:
            raise SourceError("INTEGRITY", "Point traversal encountered a cyclic source node")
        if at in visited:
            continue
        if at >= len(table.nodes):
            raise SourceError("INTEGRITY", "Point traversal node is out of range")
        if len(visited) >= limits.visits:
            raise SourceError("CAPACITY", "Point traversal visit bound exceeded")
        visited.add(at)
        active.add(at)
        pending.append((at, True))
        plane, back, front = table.nodes[at]
        if not 0 <= plane < len(table.planes):
            raise SourceError("INTEGRITY", "Point traversal plane is out of range")
        values = table.planes[plane]
        if len(values) != 4 or not all(math.isfinite(value) for value in values):
            raise SourceError("INTEGRITY", "Point traversal plane is invalid")
        distance = sum(Fraction(values[axis]) * position[axis] for axis in range(3)) - Fraction(values[3])
        if distance:
            pending.append((front if distance > 0 else back, False))
        else:
            boundary = True
            pending.extend(((back, False), (front, False)))
    if not leaves and not touches_solid:
        raise SourceError("INTEGRITY", "Point traversal found no source terminal")
    status = "UNASSIGNED" if unassigned else "AMBIGUOUS" if boundary else "SOLID" if not leaves else "LOCATED"
    return PointClusters(status, tuple(sorted(leaves)), tuple(sorted(clusters)), touches_solid, len(visited))


def query_views(table, points, *, capacity, limits, allow_boundary_union=True, cancel=None):
    if not 1 <= len(points) <= 2:
        raise SourceError("INVALID_ARGUMENT", "Visibility queries require one or two source points")
    locations = tuple(point_clusters(table, point, limits=limits, cancel=cancel) for point in points)
    if any(location.status in ("SOLID", "UNASSIGNED") or not location.clusters for location in locations):
        raise SourceError("NOT_READY", "A view has no qualified source visibility cluster")
    ambiguous = any(location.status == "AMBIGUOUS" for location in locations)
    if ambiguous and not allow_boundary_union:
        raise SourceError("NOT_READY", "A view lies on an ambiguous source plane")
    surfaces = candidate_union(table, tuple(location.clusters for location in locations), capacity=capacity, limits=limits, cancel=cancel)
    return {"status": "AMBIGUOUS_UNION" if ambiguous else "READY", "locations": locations,
            "surfaces": surfaces, "required_count": len(surfaces), "dynamic_portals_applied": False}


def candidate_union(table, cluster_sets, *, capacity, limits, cancel=None):
    if not isinstance(capacity, int) or isinstance(capacity, bool) or capacity < 0 or not 1 <= len(cluster_sets) <= 2:
        raise SourceError("INVALID_ARGUMENT", "Candidate union requires one or two views and a nonnegative capacity")
    if table.surface_count > limits.surfaces:
        raise SourceError("CAPACITY", "Candidate bitset exceeds source surface limit")
    budget = Budget(limits.seconds, cancel)
    visible = 0
    for clusters in cluster_sets:
        if not clusters:
            raise SourceError("INVALID_ARGUMENT", "An active view needs at least one qualified cluster")
        for cluster in clusters:
            budget.check()
            if not isinstance(cluster, int) or not 0 <= cluster < len(table.rows):
                raise SourceError("INTEGRITY", "Candidate view cluster index is invalid")
            visible |= table.rows[cluster]
    bits = bytearray((table.surface_count + 7) // 8)
    for surface in table.always_surfaces:
        if not 0 <= surface < table.surface_count:
            raise SourceError("INTEGRITY", "Unowned surface index escapes source surfaces")
        bits[surface >> 3] |= 1 << (surface & 7)
    visits = 0
    for cluster, members in enumerate(table.members):
        if visible & (1 << cluster):
            for surface in members:
                visits += 1
                if visits > limits.visits:
                    raise SourceError("CAPACITY", "Candidate union visit limit exceeded")
                if not 0 <= surface < table.surface_count:
                    raise SourceError("INTEGRITY", "Candidate membership escapes source surfaces")
                bits[surface >> 3] |= 1 << (surface & 7)
            budget.check()
    required = sum(value.bit_count() for value in bits)
    if required > capacity:
        raise VisibilityCapacity(required)
    return tuple(index for index in range(table.surface_count) if bits[index >> 3] & (1 << (index & 7)))


def encode_visibility(table, *, limits, compact=False):
    validate_table(table, limits=limits)
    count = len(table.rows)
    words = (count + 31) // 32
    chunks = []
    pvs = b"".join(struct.pack(">I", (row >> (word * 32)) & 0xffffffff) for row in table.rows for word in range(words))
    compact = compact and count <= 255 and table.surface_count <= 65536
    magic, version = (b"HCV2", 2) if compact else (b"HCV1", 1)
    leaves = (bytes(255 if cluster == 65535 else cluster for cluster in table.leaf_clusters)
              if compact else b"".join(struct.pack(">H", cluster) for cluster in table.leaf_clusters))
    members, offsets = [], []
    for row in table.members:
        offsets.append((len(members), len(row)))
        members.extend(row)
    csr = b"".join(struct.pack(">2I", *pair) for pair in offsets)
    index_format = ">H" if compact else ">I"
    indices = b"".join(struct.pack(index_format, value) for value in members)
    always = b"".join(struct.pack(index_format, value) for value in table.always_surfaces)
    cursor = 64
    for payload in (pvs, leaves, csr, indices, always):
        cursor = (cursor + 15) // 16 * 16
        chunks.append((cursor, payload))
        cursor += len(payload)
    if cursor > limits.output_bytes:
        raise SourceError("CAPACITY", "Immutable visibility table exceeds byte budget")
    out = bytearray(cursor)
    struct.pack_into(">4s14I", out, 0, magic, version, table.bsp, count, table.surface_count, len(table.leaf_clusters), words,
                     len(members), *(offset for offset, _ in chunks[:4]), len(out), chunks[4][0], len(table.always_surfaces))
    for offset, payload in chunks:
        out[offset:offset + len(payload)] = payload
    return bytes(out)


def decode_visibility(data, *, limits):
    """Decode compact static indices; point queries also need the collision asset."""
    if not 64 <= len(data) <= limits.output_bytes:
        raise SourceError("CAPACITY", "Visibility asset exceeds supplied byte bounds")
    magic, version, bsp, clusters, surfaces, leaves, words, memberships, po, lo, co, mo, total, ao, always_count = struct.unpack_from(">4s14I", data)
    if (magic, version) not in ((b"HCV1", 1), (b"HCV2", 2)) or total != len(data) or not 0 < clusters <= limits.clusters or not 0 < surfaces <= limits.surfaces or not 0 < leaves <= limits.leaves or words != (clusters + 31) // 32 or memberships > limits.memberships or always_count > surfaces:
        raise SourceError("INTEGRITY", "Invalid compact visibility header")
    compact = version == 2
    if compact and (clusters > 255 or surfaces > 65536):
        raise SourceError("INTEGRITY", "Visibility indices exceed compact format")
    leaf_bytes, index_bytes = (1, 2) if compact else (2, 4)
    index_format = ">H" if compact else ">I"
    if any(data[60:64]):
        raise SourceError("INTEGRITY", "Nonzero visibility header padding")
    previous = 64
    for offset, size in [(po, clusters * words * 4), (lo, leaves * leaf_bytes), (co, clusters * 8),
                         (mo, memberships * index_bytes), (ao, always_count * index_bytes)]:
        if offset % 16 or offset < previous or offset > len(data) or size > len(data) - offset or any(data[previous:offset]):
            raise SourceError("INTEGRITY", "Invalid compact visibility section bounds or padding")
        previous = offset + size
    if previous != len(data):
        raise SourceError("INTEGRITY", "Unexpected visibility asset trailer")
    rows = tuple(sum(struct.unpack_from(">I", data, po + (cluster * words + word) * 4)[0] << (word * 32) for word in range(words)) for cluster in range(clusters))
    leaf_clusters = (tuple(65535 if cluster == 255 else cluster for cluster in data[lo:lo + leaves])
                     if compact else tuple(value[0] for value in struct.iter_unpack(">H", memoryview(data)[lo:lo + leaves * 2])))
    member_indices = tuple(value[0] for value in struct.iter_unpack(index_format, memoryview(data)[mo:mo + memberships * index_bytes]))
    members = []
    previous = 0
    for index in range(clusters):
        first, count = struct.unpack_from(">2I", data, co + index * 8)
        if first != previous or count > memberships - first:
            raise SourceError("INTEGRITY", "Invalid compact visibility CSR range")
        members.append(member_indices[first:first + count])
        previous = first + count
    if previous != memberships:
        raise SourceError("INTEGRITY", "Compact visibility memberships are not fully referenced")
    always = tuple(value[0] for value in struct.iter_unpack(index_format, memoryview(data)[ao:ao + always_count * index_bytes]))
    table = VisibilityTable(bsp, surfaces, rows, tuple(members), leaf_clusters, (), (), always)
    validate_table(table, limits=limits)
    return table

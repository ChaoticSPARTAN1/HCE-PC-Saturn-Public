"""Deterministic coplanar quad-merging and watertight micro-sliver pruning for Saturn BSPs.

Both map_runtime.py (HCGP v4 projection pages) and render_runtime.py (bilinear 16x8
quad patch baking) invoke plan_bsp_quads() on the exact same canonical BSP geometry,
page ranges, and static PVS cluster memberships so both banks stay 100% synchronized.
"""
from collections import defaultdict
from dataclasses import dataclass
import math

from .cache_reader import SourceError
from .source_pack import fixed


DEFAULT_MIN_NORMAL_DOT = 0.9999
DEFAULT_MAX_QUAD_EDGE = 4.0
DEFAULT_MAX_UV_SEAM_DELTA = 1e-3
DEFAULT_MIN_TWICE_AREA = 1e-4
DEFAULT_MIN_ALTITUDE = 2e-3


@dataclass(frozen=True)
class QuadPrimitive:
    """One emitted native Saturn primitive anchored at canonical surface `surface`."""
    surface: int
    material: int
    vertices: tuple
    absorbed: int | None = None

    @property
    def is_quad(self):
        return len(self.vertices) == 4


@dataclass(frozen=True)
class BspQuadPlan:
    """Per-page deterministic quad-merge plan for a single canonical BSP."""
    primitives_by_page: tuple
    by_surface: dict
    absorbed: frozenset
    pruned: frozenset
    source_triangles: int
    emitted_primitives: int
    merged_quads: int
    standalone_triangles: int
    pruned_slivers: int


def _sub3(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def _dot3(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _cross3(a, b):
    return (
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    )


def _len3(v):
    return math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])


def _cross2(a, b):
    return a[0] * b[1] - a[1] * b[0]


def _sub2(a, b):
    return (a[0] - b[0], a[1] - b[1])


def _position_key(position):
    """Exact Q16.16 Saturn-axis position key matching source_pack.encode_mesh()."""
    x, y, z = position
    return (fixed(x, 16), fixed(-z, 16), fixed(y, 16))


def _material_lightmap_uvs(material):
    if "lightmap_vertices_packed" in material and material["lightmap_vertices_packed"]:
        return [(row[1] / 32767.0, row[2] / 32767.0) for row in material["lightmap_vertices_packed"]]
    if "lightmap_vertices" in material and material["lightmap_vertices"]:
        return [(float(row["uv"][0]), float(row["uv"][1])) for row in material["lightmap_vertices"]]
    return None


def _build_cluster_masks(bsp, surface_count, visibility):
    masks = [0] * surface_count
    if visibility is not None:
        members_iter = visibility.members if hasattr(visibility, "members") else visibility
        for cid, members in enumerate(members_iter):
            bit = 1 << cid
            for surface in members:
                if 0 <= surface < surface_count:
                    masks[surface] |= bit
        return masks
    clusters = bsp.get("clusters")
    if clusters:
        for cid, cluster in enumerate(clusters):
            if isinstance(cluster, dict):
                members = cluster.get("surfaces")
                if members is None:
                    members = cluster.get("surface_indices", ())
            else:
                members = cluster
            bit = 1 << cid
            for surface in members:
                if 0 <= surface < surface_count:
                    masks[surface] |= bit
    return masks


def _uv_quad_valid(uv_a, uv_b, uv_c, uv_d, alpha, beta, *, abs_tol, rel_tol):
    """Verify bilinear UV continuity, non-folding winding, and UV convexity."""
    ab = _sub2(uv_b, uv_a)
    ac = _sub2(uv_c, uv_a)
    ad = _sub2(uv_d, uv_a)
    exp_u = uv_a[0] + alpha * ab[0] + beta * ac[0]
    exp_v = uv_a[1] + alpha * ab[1] + beta * ac[1]
    err = math.hypot(uv_d[0] - exp_u, uv_d[1] - exp_v)
    span = max(math.hypot(ab[0], ab[1]), math.hypot(ac[0], ac[1]), math.hypot(ad[0], ad[1]))
    if err > max(abs_tol, rel_tol * span):
        return False

    cr0 = _cross2(ab, ac)
    cr1 = _cross2(ac, ad)
    area_scale = max(1.0, span * span)
    area_eps = 1e-8 * area_scale
    sig_eps = 1e-5 * area_scale
    has0 = abs(cr0) > area_eps
    has1 = abs(cr1) > area_eps
    if has0 and has1:
        if cr0 * cr1 <= 0.0:
            return False
        sign = 1.0 if cr0 > 0.0 else -1.0
        tol = -1e-5 * max(abs(cr0), abs(cr1))
        bc = _sub2(uv_c, uv_b)
        cd = _sub2(uv_d, uv_c)
        da = _sub2(uv_a, uv_d)
        if _cross2(bc, cd) * sign < tol or _cross2(da, ab) * sign < tol:
            return False
        return True
    if (abs(cr0) > sig_eps) != (abs(cr1) > sig_eps):
        return False
    return True


def _quad_aspect_penalty(pa, pb, pc, pd):
    edges = (_sub3(pb, pa), _sub3(pc, pb), _sub3(pd, pc), _sub3(pa, pd))
    lengths = tuple(_len3(e) for e in edges)
    if any(length <= 1e-12 for length in lengths):
        return 1e6
    cos_sum = 0.0
    for k in range(4):
        nxt = (k + 1) & 3
        cos_sum += abs(_dot3(edges[k], edges[nxt]) / (lengths[k] * lengths[nxt]))
    opp0 = abs(lengths[0] - lengths[2]) / max(lengths[0], lengths[2], 1e-9)
    opp1 = abs(lengths[1] - lengths[3]) / max(lengths[1], lengths[3], 1e-9)
    return cos_sum + opp0 + opp1


def plan_bsp_quads(
    bsp,
    page_ranges,
    *,
    visibility=None,
    min_normal_dot=DEFAULT_MIN_NORMAL_DOT,
    max_edge_length=DEFAULT_MAX_QUAD_EDGE,
    max_uv_seam_delta=DEFAULT_MAX_UV_SEAM_DELTA,
    min_twice_area=DEFAULT_MIN_TWICE_AREA,
    min_altitude=DEFAULT_MIN_ALTITUDE,
    prune_slivers=True,
):
    """Plan deterministic native Saturn quads within each geometry page of one BSP.

    Parameters
    ----------
    bsp : dict
        Canonical BSP dict containing "surfaces", "surface_material", and "materials".
    page_ranges : sequence of (first, count)
        Contiguous page surface slices within this BSP. Merges never cross page bounds.
    visibility : VisibilityTable or sequence of cluster surface collections, optional
        Static PVS cluster memberships. When present (or when bsp["clusters"] exists),
        triangles only merge when their cluster membership sets are identical.
    """
    surfaces = bsp["surfaces"]
    surface_material = bsp["surface_material"]
    materials = bsp["materials"]
    total = len(surfaces)
    if len(surface_material) != total:
        raise SourceError("INTEGRITY", "BSP surface_material length disagrees with surfaces")

    expected = 0
    normalized_ranges = []
    for first, count in page_ranges:
        if first != expected or count <= 0 or first + count > total:
            raise SourceError("INTEGRITY", "Quad merge page ranges do not cover canonical BSP")
        normalized_ranges.append((first, count))
        expected += count
    if expected != total:
        raise SourceError("INTEGRITY", "Quad merge page ranges omit BSP surfaces")

    mat_pos = []
    mat_keys = []
    mat_uvs = []
    mat_lm_uvs = []
    for idx, material in enumerate(materials):
        verts = material["vertices"]
        pos = [tuple(float(c) for c in v["position"]) for v in verts]
        mat_pos.append(pos)
        mat_keys.append([_position_key(p) for p in pos])
        mat_uvs.append([tuple(float(c) for c in v["uv"]) for v in verts])
        lm = _material_lightmap_uvs(material)
        if lm is not None and len(lm) != len(verts):
            raise SourceError("INTEGRITY", "Lightmap UV count differs from material vertices")
        mat_lm_uvs.append(lm)

    cluster_masks = _build_cluster_masks(bsp, total, visibility)

    primitives_by_page = []
    by_surface = {}
    all_absorbed = set()
    all_pruned = set()
    merged_quads = 0
    standalone_triangles = 0

    for page_first, page_count in normalized_ranges:
        page_end = page_first + page_count
        tri_info = {}
        page_pruned = set()

        for s in range(page_first, page_end):
            mat_idx = surface_material[s]
            i0, i1, i2 = surfaces[s]
            pos = mat_pos[mat_idx]
            keys = mat_keys[mat_idx]
            p0, p1, p2 = pos[i0], pos[i1], pos[i2]
            k0, k1, k2 = keys[i0], keys[i1], keys[i2]
            e01 = _sub3(p1, p0)
            e02 = _sub3(p2, p0)
            e12 = _sub3(p2, p1)
            cr = _cross3(e01, e02)
            twice_area = _len3(cr)
            max_edge = max(_len3(e01), _len3(e02), _len3(e12))
            altitude = twice_area / max_edge if max_edge > 0.0 else 0.0
            degenerate = (
                k0 == k1 or k1 == k2 or k2 == k0
                or twice_area < min_twice_area
                or altitude < min_altitude
            )
            if twice_area > 0.0:
                inv = 1.0 / twice_area
                normal = (cr[0] * inv, cr[1] * inv, cr[2] * inv)
            else:
                normal = (0.0, 0.0, 0.0)
            tri_info[s] = (mat_idx, (i0, i1, i2), (k0, k1, k2), normal, twice_area)
            if prune_slivers and degenerate:
                page_pruned.add(s)

        if len(page_pruned) == page_count:
            # Never let a page drop to zero primitives; retain largest-area triangle.
            best_s = max(range(page_first, page_end), key=lambda idx: (tri_info[idx][4], -idx))
            page_pruned.remove(best_s)

        directed = defaultdict(list)
        undirected_count = defaultdict(int)
        for s in range(page_first, page_end):
            if s in page_pruned:
                continue
            mat_idx, _, tri_keys, _, _ = tri_info[s]
            cmask = cluster_masks[s]
            for e in range(3):
                ku = tri_keys[e]
                kv = tri_keys[(e + 1) % 3]
                directed[(mat_idx, cmask, ku, kv)].append((s, e))
                ukey = (ku, kv) if ku < kv else (kv, ku)
                undirected_count[ukey] += 1

        candidates = []
        seen_pairs = set()
        for s in range(page_first, page_end):
            if s in page_pruned:
                continue
            mat_idx, tri0, keys0, n0, _ = tri_info[s]
            cmask = cluster_masks[s]
            pos = mat_pos[mat_idx]
            keys = mat_keys[mat_idx]
            uvs = mat_uvs[mat_idx]
            lm_uvs = mat_lm_uvs[mat_idx]

            for e0 in range(3):
                ku = keys0[e0]
                kv = keys0[(e0 + 1) % 3]
                opposites = directed.get((mat_idx, cmask, kv, ku))
                if not opposites:
                    continue
                ukey = (ku, kv) if ku < kv else (kv, ku)
                non_manifold = undirected_count[ukey] > 2

                # Rotate t0 cyclically so shared edge (ku -> kv) becomes (c -> a):
                # triangle 0 is (a, b, c) with original CCW winding preserved.
                a = tri0[(e0 + 1) % 3]
                b = tri0[(e0 + 2) % 3]
                c = tri0[e0]
                pa, pb, pc = pos[a], pos[b], pos[c]
                kb = keys[b]
                ka, kc = keys[a], keys[c]

                for other, e1 in opposites:
                    if other <= s:
                        continue
                    pair = (s, other)
                    if pair in seen_pairs:
                        continue
                    seen_pairs.add(pair)

                    _, tri1, _, n1, _ = tri_info[other]
                    # Rotate t1 cyclically so opposite shared edge (kv -> ku) is (a1 -> c1):
                    # triangle 1 is (a1, c1, d) with original CCW winding preserved.
                    a1 = tri1[e1]
                    c1 = tri1[(e1 + 1) % 3]
                    d = tri1[(e1 + 2) % 3]
                    kd = keys[d]
                    if kd == kb or kd == ka or kd == kc:
                        continue

                    dot_n = _dot3(n0, n1)
                    if dot_n < min_normal_dot:
                        continue
                    if non_manifold and dot_n < 0.9999:
                        continue

                    nx = n0[0] + n1[0]
                    ny = n0[1] + n1[1]
                    nz = n0[2] + n1[2]
                    nlen = math.sqrt(nx * nx + ny * ny + nz * nz)
                    if nlen <= 1e-12:
                        continue
                    n_avg = (nx / nlen, ny / nlen, nz / nlen)

                    pd = pos[d]
                    if max_edge_length is not None and abs(n_avg[2]) < 0.5 and (
                        _len3(_sub3(pb, pa)) > max_edge_length
                        or _len3(_sub3(pc, pb)) > max_edge_length
                        or _len3(_sub3(pd, pc)) > max_edge_length
                        or _len3(_sub3(pa, pd)) > max_edge_length
                    ):
                        continue
                    c0 = _dot3(_cross3(_sub3(pb, pa), _sub3(pc, pb)), n_avg)
                    c1_val = _dot3(_cross3(_sub3(pc, pb), _sub3(pd, pc)), n_avg)
                    c2 = _dot3(_cross3(_sub3(pd, pc), _sub3(pa, pd)), n_avg)
                    c3 = _dot3(_cross3(_sub3(pa, pd), _sub3(pb, pa)), n_avg)
                    min_c = min(c0, c1_val, c2, c3)
                    max_c = max(c0, c1_val, c2, c3)
                    if min_c <= max(1e-5, 1e-4 * max_c):
                        continue

                    # Verify UV agreement across shared edge vertices.
                    uv_a, uv_b, uv_c, uv_d = uvs[a], uvs[b], uvs[c], uvs[d]
                    if a1 != a:
                        uv_a1 = uvs[a1]
                        if abs(uv_a[0] - uv_a1[0]) > max_uv_seam_delta or abs(uv_a[1] - uv_a1[1]) > max_uv_seam_delta:
                            continue
                    if c1 != c:
                        uv_c1 = uvs[c1]
                        if abs(uv_c[0] - uv_c1[0]) > max_uv_seam_delta or abs(uv_c[1] - uv_c1[1]) > max_uv_seam_delta:
                            continue
                    if lm_uvs is not None:
                        lm_a, lm_b, lm_c, lm_d = lm_uvs[a], lm_uvs[b], lm_uvs[c], lm_uvs[d]
                        if a1 != a:
                            lm_a1 = lm_uvs[a1]
                            if abs(lm_a[0] - lm_a1[0]) > max_uv_seam_delta or abs(lm_a[1] - lm_a1[1]) > max_uv_seam_delta:
                                continue
                        if c1 != c:
                            lm_c1 = lm_uvs[c1]
                            if abs(lm_c[0] - lm_c1[0]) > max_uv_seam_delta or abs(lm_c[1] - lm_c1[1]) > max_uv_seam_delta:
                                continue

                    # Solve 3D affine coordinates (alpha, beta) of pd in triangle (pa, pb, pc).
                    e1_v = _sub3(pb, pa)
                    e2_v = _sub3(pc, pa)
                    ed_v = _sub3(pd, pa)
                    g11 = _dot3(e1_v, e1_v)
                    g12 = _dot3(e1_v, e2_v)
                    g22 = _dot3(e2_v, e2_v)
                    det = g11 * g22 - g12 * g12
                    if det <= 1e-12:
                        continue
                    r1 = _dot3(ed_v, e1_v)
                    r2 = _dot3(ed_v, e2_v)
                    alpha = (r1 * g22 - r2 * g12) / det
                    beta = (g11 * r2 - g12 * r1) / det

                    if not _uv_quad_valid(uv_a, uv_b, uv_c, uv_d, alpha, beta, abs_tol=0.05, rel_tol=0.15):
                        continue
                    if lm_uvs is not None and not _uv_quad_valid(
                        lm_a, lm_b, lm_c, lm_d, alpha, beta, abs_tol=0.004, rel_tol=0.15
                    ):
                        continue

                    penalty = _quad_aspect_penalty(pa, pb, pc, pd)
                    sort_key = (-round(dot_n, 5), round(penalty, 4), s, other)
                    candidates.append((sort_key, (a, b, c, d), mat_idx))

        candidates.sort(key=lambda item: item[0])
        mate = {}
        adj = defaultdict(list)
        pair_data = {}
        for sort_key, quad_verts, mat_idx in candidates:
            keep, drop = sort_key[2], sort_key[3]
            pair_data[(keep, drop)] = (quad_verts, mat_idx)
            adj[keep].append(drop)
            adj[drop].append(keep)
            if keep not in mate and drop not in mate:
                mate[keep] = drop
                mate[drop] = keep

        # Deterministic 3-edge augmenting-path refinement: u(free)-a==b-v(free)
        # converts 1 quad + 2 stranded triangles into 2 valid quads.
        for u in sorted(adj):
            if u in mate:
                continue
            augmented = False
            for a_node in adj[u]:
                b_node = mate.get(a_node)
                if b_node is None:
                    continue
                for v in adj[b_node]:
                    if v != u and v not in mate:
                        del mate[a_node]
                        del mate[b_node]
                        mate[u] = a_node
                        mate[a_node] = u
                        mate[b_node] = v
                        mate[v] = b_node
                        augmented = True
                        break
                if augmented:
                    break

        merged = {}
        page_absorbed = set()
        for u, v in mate.items():
            if u < v:
                quad_verts, mat_idx = pair_data[(u, v)]
                merged[u] = (quad_verts, v, mat_idx)
                page_absorbed.add(v)

        page_primitives = []
        for s in range(page_first, page_end):
            if s in page_pruned or s in page_absorbed:
                continue
            if s in merged:
                quad_verts, drop, mat_idx = merged[s]
                prim = QuadPrimitive(surface=s, material=mat_idx, vertices=quad_verts, absorbed=drop)
                merged_quads += 1
            else:
                prim = QuadPrimitive(
                    surface=s,
                    material=surface_material[s],
                    vertices=tuple(surfaces[s]),
                    absorbed=None,
                )
                standalone_triangles += 1
            page_primitives.append(prim)
            by_surface[s] = prim

        primitives_by_page.append(tuple(page_primitives))
        all_absorbed.update(page_absorbed)
        all_pruned.update(page_pruned)

    return BspQuadPlan(
        primitives_by_page=tuple(primitives_by_page),
        by_surface=by_surface,
        absorbed=frozenset(all_absorbed),
        pruned=frozenset(all_pruned),
        source_triangles=total,
        emitted_primitives=merged_quads + standalone_triangles,
        merged_quads=merged_quads,
        standalone_triangles=standalone_triangles,
        pruned_slivers=len(all_pruned),
    )

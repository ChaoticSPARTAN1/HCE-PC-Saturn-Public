"""Exact rational static capsule checks against retained source surface loops."""

from fractions import Fraction


def _sub(a, b):
    return tuple(x - y for x, y in zip(a, b, strict=True))


def _along(a, delta, t):
    return tuple(x + d * t for x, d in zip(a, delta, strict=True))


def _dot(a, b):
    return sum(x * y for x, y in zip(a, b, strict=True))


def _cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def _point_segment_sq(point, start, end):
    delta = _sub(end, start)
    length = _dot(delta, delta)
    t = min(1, max(0, _dot(_sub(point, start), delta) / length)) if length else 0
    offset = _sub(point, _along(start, delta, t))
    return _dot(offset, offset)


def _edge_distance_sq(a, b, c, d):
    best = min(_point_segment_sq(a, c, d), _point_segment_sq(b, c, d),
               _point_segment_sq(c, a, b), _point_segment_sq(d, a, b))
    u, v, w = _sub(b, a), _sub(d, c), _sub(a, c)
    uu, uv, vv, uw, vw = _dot(u, u), _dot(u, v), _dot(v, v), _dot(u, w), _dot(v, w)
    determinant = uu * vv - uv * uv
    if determinant:
        s, t = (uv * vw - vv * uw) / determinant, (uu * vw - uv * uw) / determinant
        if 0 < s < 1 and 0 < t < 1:
            offset = _sub(_along(a, u, s), _along(c, v, t))
            best = min(best, _dot(offset, offset))
    return best


def _triangle_distance_sq(start, end, a, b, c):
    edges = ((a, b), (b, c), (c, a))
    normal = _cross(_sub(b, a), _sub(c, a))
    length = _dot(normal, normal)
    best = min(_edge_distance_sq(start, end, left, right) for left, right in edges)
    if not length:
        return best
    first, last = (_dot(_sub(point, a), normal) for point in (start, end))
    candidates = [(start, first), (end, last)]
    if first * last < 0:
        candidates.append((_along(start, _sub(end, start), first / (first - last)), 0))
    for point, signed in candidates:
        projected = _along(point, normal, -signed / length)
        if all(_dot(_cross(_sub(right, left), _sub(projected, left)), normal) >= 0 for left, right in edges):
            best = min(best, signed * signed / length)
    return best


class CapsuleFeatures:
    """Closed triangle fans over validated collision loops, with source surface IDs.

    Concave loops can contribute extra fan area. Both sides are checked. A
    contact is therefore evidence of a candidate obstruction, not retail
    collision-policy parity. A clear result covers this triangulated shell.
    """

    def __init__(self, decoded):
        vertices = [tuple(row[:3]) for row in decoded["arrays"]["vertices"]]
        self.polygons = []
        for loop in decoded["surface_vertices"]:
            polygon = tuple(vertices[index] for index in loop)
            self.polygons.append((polygon, tuple(map(min, zip(*polygon))), tuple(map(max, zip(*polygon)))))

    def contacts(self, origin_q16, radius_q16, height_q16, *, centered=False):
        """Return (surface index, squared distance) at or inside the shell radius."""
        x, y, z = (Fraction(value, 65536) for value in origin_q16)
        radius, height = Fraction(radius_q16, 65536), Fraction(height_q16, 65536)
        start = (x, y, z if centered else z + radius)
        end = (x, y, start[2] + height - 2 * radius)
        lower = tuple(float(value - radius) for value in start)
        upper = tuple(float(value + radius) for value in end)
        result = []
        for surface, (polygon, lo, hi) in enumerate(self.polygons):
            if any(lo[axis] > upper[axis] or hi[axis] < lower[axis] for axis in range(3)):
                continue
            a, *rest = (tuple(map(Fraction, vertex)) for vertex in polygon)
            distance = min(_triangle_distance_sq(start, end, a, b, c) for b, c in zip(rest, rest[1:]))
            if distance <= radius * radius:
                result.append((surface, distance))
        return result

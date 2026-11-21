"""Cook the original BSP's climbable faces into compact traversal records."""

import math
import struct

from .cache_reader import SourceError
from .source_collision import INDEX, SIGN, decode_collision
from .source_pack import fixed
from .source_world import fields


LADDER = struct.Struct(">I2i2h3i")


def cook_ladders(collision, definitions, budget, *, cancel=None):
    """Retain the source index, outward orientation, and projected extent of each face."""
    _, flag_field = fields(definitions, "ModelCollisionGeometryBSPSurface")["flags"]
    options = definitions.bitfields[flag_field.type]["fields"]
    climbable = 1 << options.index("climbable")
    decoded = decode_collision(collision, cancel=cancel)
    arrays = decoded["arrays"]
    rows = []
    for index, face in enumerate(arrays["surfaces"]):
        budget.check()
        if not face[2] & climbable:
            continue
        plane = face[0]
        sign = -1 if plane & SIGN else 1
        nx, ny, nz, _ = (component * sign for component in arrays["planes"][plane & INDEX])
        horizontal = math.hypot(nx, ny)
        if horizontal < 0.95 or abs(nz) > 0.05:
            raise SourceError("UNSUPPORTED_FORMAT", "Climbable source face requires a sloped traversal volume")
        nx, ny = nx / horizontal, ny / horizontal
        vertices = [arrays["vertices"][v] for v in decoded["surface_vertices"][index]]
        front = [(x * nx + y * ny) for x, y, _, _ in vertices]
        side = [(y * nx - x * ny) for x, y, _, _ in vertices]
        depth = (min(front) + max(front)) / 2
        middle = (min(side) + max(side)) / 2
        width = fixed((max(side) - min(side)) / 2)
        low = fixed(min(vertex[2] for vertex in vertices))
        high = fixed(max(vertex[2] for vertex in vertices))
        if width <= 0 or high <= low:
            raise SourceError("INTEGRITY", "Climbable source face has a degenerate extent")
        rows.append(LADDER.pack(index, fixed(nx * depth - ny * middle), fixed(ny * depth + nx * middle),
                                round(nx * 16384), round(ny * 16384), width, low, high))
    if len(rows) > 256:
        raise SourceError("CAPACITY", "Climbable source face count exceeds runtime bound")
    return struct.pack(">4s3I", b"HCLD", 1, len(rows), LADDER.size) + b"".join(rows), len(rows)

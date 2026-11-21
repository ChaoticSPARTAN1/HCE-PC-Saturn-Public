"""Decode and validate retained collision topology without changing source data."""
from dataclasses import dataclass
import math
import struct

from .cache_reader import Budget, SourceError

NULL = 0xffffffff
SIGN = 0x80000000
INDEX = 0x7fffffff
FORMATS = {"bsp3d nodes": ("nodes_3d", "<3I"), "planes": ("planes", "<4f"),
           "leaves": ("leaves", "<HHI"), "bsp2d references": ("references_2d", "<2I"),
           "bsp2d nodes": ("nodes_2d", "<3f2I"), "surfaces": ("surfaces", "<IIBbH"),
           "edges": ("edges", "<6I"), "vertices": ("vertices", "<3fI")}


@dataclass(frozen=True)
class CollisionLimits:
    elements: int = 4_000_000
    input_bytes: int = 128 << 20
    visits: int = 8_000_000
    seconds: float = 120.0

    def __post_init__(self):
        if any(not isinstance(value, int) or isinstance(value, bool) or value <= 0
               for value in (self.elements, self.input_bytes, self.visits)):
            raise SourceError("INVALID_ARGUMENT", "Collision limits must be positive integers")
        if not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid collision time limit")


def decode_collision(collision, *, limits=CollisionLimits(), cancel=None, progress=None):
    budget = Budget(limits.seconds, cancel, progress)
    decoded = {}
    retained = elements = visits = 0

    def visit():
        nonlocal visits
        visits += 1
        if visits > limits.visits:
            raise SourceError("CAPACITY", "Collision traversal exceeds limit")
        budget.check()

    for item in collision["arrays"]:
        visit()
        if item["name"] not in FORMATS:
            raise SourceError("UNSUPPORTED_EDITION", "Unsupported collision array")
        key, format_string = FORMATS[item["name"]]
        if key in decoded:
            raise SourceError("INTEGRITY", "Duplicate collision array")
        stride = struct.calcsize(format_string)
        count = item["count"]
        if not isinstance(count, int) or isinstance(count, bool) or count < 0 or item["stride"] != stride:
            raise SourceError("INTEGRITY", "Invalid collision count or stride")
        elements += count
        retained += count * stride
        if elements > limits.elements or retained > limits.input_bytes:
            raise SourceError("CAPACITY", "Collision source exceeds limit")
        if not isinstance(item["bytes"], str) or len(item["bytes"]) != count * stride * 2:
            raise SourceError("INTEGRITY", "Collision payload length differs from count")
        try:
            raw = bytes.fromhex(item["bytes"])
        except ValueError as error:
            raise SourceError("INTEGRITY", "Invalid collision payload encoding") from error
        if len(raw) != count * stride:
            raise SourceError("INTEGRITY", "Collision byte encoding differs from count")
        values = []
        for row in struct.iter_unpack(format_string, raw):
            visit()
            if not all(math.isfinite(value) for value in row if isinstance(value, float)):
                raise SourceError("INTEGRITY", "Nonfinite collision source value")
            values.append(list(row))
        decoded[key] = values
    if set(decoded) != {value[0] for value in FORMATS.values()}:
        raise SourceError("MISSING_SOURCE", "Collision array set is incomplete")

    def index(value, key, nullable=False):
        if not (nullable and value == NULL) and not 0 <= value < len(decoded[key]):
            raise SourceError("INTEGRITY", "Collision index escapes " + key)

    def child(value, nodes, terminals):
        if value != NULL:
            index(value & INDEX, terminals if value & SIGN else nodes)

    for plane, back, front in decoded["nodes_3d"]:
        visit()
        index(plane, "planes")
        child(back, "nodes_3d", "leaves")
        child(front, "nodes_3d", "leaves")
    for _, count, first in decoded["leaves"]:
        visit()
        if count and (first > len(decoded["references_2d"]) or count > len(decoded["references_2d"]) - first):
            raise SourceError("INTEGRITY", "Leaf reference range escapes the array")
    for plane, root in decoded["references_2d"]:
        visit()
        index(plane & INDEX, "planes")
        child(root, "nodes_2d", "surfaces")
    for _, _, _, left, right in decoded["nodes_2d"]:
        visit()
        child(left, "nodes_2d", "surfaces")
        child(right, "nodes_2d", "surfaces")
    for plane, edge, _, _, _ in decoded["surfaces"]:
        visit()
        index(plane & INDEX, "planes")
        index(edge, "edges")
    for start, end, forward, reverse, left, right in decoded["edges"]:
        visit()
        index(start, "vertices")
        index(end, "vertices")
        index(forward, "edges", nullable=True)
        index(reverse, "edges", nullable=True)
        index(left, "surfaces", nullable=True)
        index(right, "surfaces", nullable=True)
    for _, _, _, edge in decoded["vertices"]:
        visit()
        index(edge, "edges", nullable=True)

    for key, child_columns in (("nodes_3d", (1, 2)), ("nodes_2d", (3, 4))):
        colors = bytearray(len(decoded[key]))
        for root in range(len(colors)):
            if colors[root]:
                continue
            pending = [(root, False)]
            while pending:
                visit()
                at, leaving = pending.pop()
                if leaving:
                    colors[at] = 2
                    continue
                if colors[at] == 1:
                    raise SourceError("INTEGRITY", "Collision node graph contains a cycle")
                if colors[at] == 2:
                    continue
                colors[at] = 1
                pending.append((at, True))
                for column in child_columns:
                    value = decoded[key][at][column]
                    if value != NULL and not value & SIGN:
                        pending.append((value, False))

    polygons = []
    for surface, record in enumerate(decoded["surfaces"]):
        first = edge_index = record[1]
        visited, vertices, end_vertices = set(), [], []
        while edge_index not in visited:
            visit()
            index(edge_index, "edges")
            visited.add(edge_index)
            start, end, forward, reverse, left, right = decoded["edges"][edge_index]
            if left == surface:
                vertices.append(start)
                end_vertices.append(end)
                edge_index = forward
            elif right == surface:
                vertices.append(end)
                end_vertices.append(start)
                edge_index = reverse
            else:
                raise SourceError("INTEGRITY", "Surface edge does not reference its owner")
        if edge_index != first or len(vertices) < 3 or len(set(vertices)) != len(vertices):
            raise SourceError("INTEGRITY", "Surface edge loop is open, repeated or degenerate")
        if any(end_vertices[i] != vertices[(i + 1) % len(vertices)] for i in range(len(vertices))):
            raise SourceError("INTEGRITY", "Surface edge endpoints do not form a continuous loop")
        polygons.append(vertices)
    return {"schema": "source-collision-v1", "arrays": decoded, "surface_vertices": polygons,
            "topology_validated": True, "traversal_visits": visits,
            "limitations": ["Source float32 values and flags retained; no target quantization.",
                            "Topology validation is not swept actor collision, navigation or material behavior."]}

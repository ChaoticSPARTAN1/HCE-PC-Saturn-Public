"""Deterministic fixed-point collision point-location data and error bounds."""
from fractions import Fraction
import hashlib
import json
import math
from pathlib import Path
import struct

from .cache_reader import Budget, SourceError
from .source_collision import INDEX, NULL, SIGN, CollisionLimits, decode_collision

NORMAL_ONE = 1 << 30
POINT_ONE = 1 << 16
MAX_POINT = Fraction(1 << 31, POINT_ONE)


def _round(value, scale):
    value = Fraction(value) * scale
    numerator, denominator = value.numerator, value.denominator
    rounded = (abs(numerator) * 2 + denominator) // (denominator * 2)
    return -rounded if numerator < 0 else rounded


def quantize_plane(source):
    if not isinstance(source, (list, tuple)) or len(source) != 4 or any(
            not isinstance(value, (float, int)) or isinstance(value, bool) or not math.isfinite(value) for value in source):
        raise SourceError("INVALID_ARGUMENT", "Expected four finite source plane components")
    normal = [_round(value, NORMAL_ONE) for value in source[:3]]
    distance = _round(source[3], POINT_ONE)
    if any(abs(value) > NORMAL_ONE for value in normal) or not 0 < sum(map(abs, normal)) <= 2 * NORMAL_ONE:
        raise SourceError("CAPACITY", "Plane normal exceeds the fixed-point arithmetic envelope")
    if not -(1 << 31) <= distance < 1 << 31:
        raise SourceError("CAPACITY", "Plane distance exceeds Q16.16")
    normal_error = sum(abs(Fraction(value) - Fraction(fixed, NORMAL_ONE))
                       for value, fixed in zip(source[:3], normal))
    distance_error = abs(Fraction(source[3]) - Fraction(distance, POINT_ONE))
    error = (normal_error * MAX_POINT + distance_error) * (1 << 46)
    error_q46 = (error.numerator + error.denominator - 1) // error.denominator
    if error_q46 > (1 << 63) - 1:
        raise SourceError("CAPACITY", "Plane error exceeds the runtime arithmetic envelope")
    return {"normal": normal, "distance": distance, "error_q46": error_q46}


def _packed_locator(planes, nodes, leaves, compact_child, budget):
    if len(planes) > 16384:
        return None
    errors = {}
    plane_rows, node_rows, child_pairs = bytearray(), bytearray(), bytearray()
    for plane in planes:
        budget.check()
        error_index = errors.setdefault(plane["error_q46"], len(errors))
        plane_rows.extend(struct.pack(">4iH", *plane["normal"], plane["distance"], error_index))
    for index, (plane, back, front) in enumerate(nodes):
        budget.check()
        # Check raw child identities before folding leaves into the compact range.
        if back == index + 1:
            mode, value = 0, compact_child(front)
        elif front == index + 1:
            mode, value = 1, compact_child(back)
        elif back == NULL:
            mode, value = 2, compact_child(front)
        else:
            mode, value = 3, len(child_pairs) // 4
            if value >= 65536:
                return None
            child_pairs.extend(struct.pack(">2H", compact_child(back), compact_child(front)))
        node_rows.extend(struct.pack(">2H", plane | (mode << 14), value))
    node_offset = 40 + len(plane_rows) + len(errors) * 4
    size = node_offset + len(node_rows) + len(child_pairs)
    compact_size = 32 + 20 * len(planes) + 6 * len(nodes)
    if size >= compact_size:
        return None
    header = struct.pack(">4s9I", b"HCCL", 3, len(planes), len(nodes), leaves, 40, node_offset, size,
                         len(errors), len(child_pairs) // 4)
    return header + plane_rows + b"".join(struct.pack(">I", error) for error in errors) + node_rows + child_pairs


def encode_collision_locator(collision, *, compact=False, limits=CollisionLimits(), cancel=None, progress=None):
    budget = Budget(limits.seconds, cancel, progress)
    def stop_requested():
        budget.check()
        return False
    decoded = decode_collision(collision, limits=limits, cancel=stop_requested, progress=progress)
    arrays = decoded["arrays"]
    planes = []
    for plane in arrays["planes"]:
        budget.check()
        planes.append(quantize_plane(plane))
    nodes = arrays["nodes_3d"]
    leaves = len(arrays["leaves"])
    version = 2 if compact else 1
    if compact and (len(planes) > 65536 or len(nodes) + leaves > 65535 or
                    any(plane["error_q46"] >= 1 << 32 for plane in planes)):
        raise SourceError("CAPACITY", "Collision tree exceeds compact wire ranges")
    def compact_child(child):
        if child == NULL:
            return 65535
        if child & SIGN:
            return len(nodes) + (child & INDEX)
        return child

    payload = _packed_locator(planes, nodes, leaves, compact_child, budget) if compact else None
    if payload is not None:
        size = len(payload)
        version = 3
    else:
        plane_format, node_format = (">4iI", ">3H") if compact else (">4iQ", ">3I")
        node_offset = 32 + len(planes) * struct.calcsize(plane_format)
        size = node_offset + len(nodes) * struct.calcsize(node_format)
        if size > limits.input_bytes:
            raise SourceError("CAPACITY", "Collision locator output exceeds budget")
        payload = bytearray(struct.pack(">4s7I", b"HCCL", version, len(planes), len(nodes), leaves,
                                        32, node_offset, size))
        for plane in planes:
            budget.check()
            payload.extend(struct.pack(plane_format, *plane["normal"], plane["distance"], plane["error_q46"]))
        for plane, back, front in nodes:
            budget.check()
            if compact:
                back, front = compact_child(back), compact_child(front)
            payload.extend(struct.pack(node_format, plane, back, front))
    if size > limits.input_bytes:
        raise SourceError("CAPACITY", "Collision locator output exceeds budget")
    if len(payload) != size:
        raise SourceError("INTEGRITY", "Collision locator length differs from admission")
    source = json.dumps(collision, allow_nan=False, sort_keys=True, separators=(",", ":")).encode()
    manifest = {"schema": f"collision-locator-v{version}", "source_collision_sha256": hashlib.sha256(source).hexdigest(),
                "tool_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                "dependencies": {name: hashlib.sha256((Path(__file__).parent / name).read_bytes()).hexdigest()
                                 for name in ("source_collision.py", "cache_reader.py")},
                "payload_sha256": hashlib.sha256(payload).hexdigest(), "bytes": size,
                "planes": len(planes), "nodes": len(nodes), "leaves": leaves,
                "max_plane_error_q46": max((plane["error_q46"] for plane in planes), default=0),
                "recipe": "Source units/axes; Q1.30 normal and Q16.16 distance; ties away from zero; big-endian; conservative exact-rational error over full signed Q16.16 point domain.",
                "limitations": "Point location only. Original complete collision arrays remain in the source world; swept bodies, surface/material queries and gameplay are not implemented."}
    budget.check()
    return bytes(payload), manifest

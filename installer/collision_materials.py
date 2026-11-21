"""Compact material lookup from the original collision leaf and BSP2D trees."""

from fractions import Fraction
import struct

from .cache_reader import Budget, SourceError
from .collision_pack import NORMAL_ONE, POINT_ONE, _round
from .source_collision import INDEX, NULL, SIGN, CollisionLimits, decode_collision
from .source_world import _block, fields


MISSING = 0xffff
TERMINAL = 0x8000
MAX_COMPACT_CHILDREN = 256


def _material_types(reader, definitions, bsp_address):
    count, pointer, stride, kind = _block(reader, definitions, bsp_address,
                                          "ScenarioStructureBSP", "collision materials")
    if count > 65535:
        raise SourceError("CAPACITY", "Too many original collision materials")
    offset, field = fields(definitions, kind)["material"]
    enum = definitions.enums[field.type]["options"]
    result = [struct.unpack("<h", reader.read(pointer + i*stride + offset, 2))[0] for i in range(count)]
    if any(not 0 <= material < min(len(enum), 255) for material in result):
        raise SourceError("INTEGRITY", "Collision material enum is out of range")
    return result


def _split_plane(i, j, d):
    values = [_round(i, NORMAL_ONE), _round(j, NORMAL_ONE), _round(d, POINT_ONE)]
    if any(abs(value) > NORMAL_ONE for value in values[:2]) or not -(1 << 31) <= values[2] < 1 << 31:
        raise SourceError("CAPACITY", "Collision 2D plane exceeds arithmetic bounds")
    error = sum(abs(Fraction(src)*scale - fixed) * weight for src, scale, fixed, weight in
                zip((i, j, d), (NORMAL_ONE, NORMAL_ONE, POINT_ONE), values,
                    (1 << 31, 1 << 31, NORMAL_ONE), strict=True))
    error = (error.numerator + error.denominator - 1) // error.denominator
    if error >= 1 << 32:
        raise SourceError("CAPACITY", "Collision 2D plane error exceeds arithmetic bounds")
    return (*values, error)


def _compile(arrays, materials, budget):
    surfaces, nodes = arrays["surfaces"], arrays["nodes_2d"]
    compiled = []
    node_keys = {}
    memo = {}
    visiting = set()

    def compile_child(child, depth=0):
        budget.check()
        if child == NULL:
            return MISSING
        if child & SIGN:
            material = surfaces[child & INDEX][4]
            if material == MISSING:
                return MISSING
            if material >= len(materials):
                raise SourceError("INTEGRITY", "Collision face references an unknown material")
            return TERMINAL | materials[material]
        if child in memo:
            return memo[child]
        if child in visiting or depth >= 64:
            raise SourceError("INTEGRITY", "Collision 2D tree is cyclic or too deep")
        visiting.add(child)
        i, j, d, back, front = nodes[child]
        back = compile_child(back, depth + 1)
        front = compile_child(front, depth + 1)
        if back == front:
            result = back
        else:
            key = (*_split_plane(i, j, d), back, front)
            if key not in node_keys:
                if len(compiled) >= TERMINAL:
                    raise SourceError("CAPACITY", "Collision material tree exceeds index range")
                node_keys[key] = len(compiled)
                compiled.append(key)
            result = node_keys[key]
        visiting.remove(child)
        memo[child] = result
        return result

    planes = arrays["planes"]
    projections = []
    for plane in planes:
        axis = max(range(3), key=lambda axis: (abs(plane[axis]), axis))
        projections.append(axis | (4 if plane[axis] > 0 else 0))
    if len(planes) > TERMINAL or len(arrays["leaves"]) >= 65536:
        raise SourceError("CAPACITY", "Collision material plane or leaf count exceeds wire range")
    leaves, references = [], []
    runs = {}
    for _, count, first in arrays["leaves"]:
        run = tuple(((plane & INDEX) | (TERMINAL if plane & SIGN else 0), compile_child(root))
                    for plane, root in arrays["references_2d"][first:first+count])
        if run not in runs:
            if len(references) + len(run) >= 65536:
                raise SourceError("CAPACITY", "Collision material references exceed wire range")
            runs[run] = len(references)
            references.extend(run)
        leaves.append((runs[run], len(run)))
    return projections, leaves, references, compiled


def _pack_fields(values, width):
    result = bytearray()
    word = bits = 0
    for value in values:
        word |= value << bits
        bits += width
        while bits >= 8:
            result.append(word & 255)
            word >>= 8
            bits -= 8
    if bits:
        result.append(word)
    return result


def encode_contact_materials(reader, definitions, bsp, *, limits=CollisionLimits(), compact_indices=False, cancel=None):
    """Cook a resident-friendly lookup for point impact materials on one source BSP."""
    budget = Budget(limits.seconds, cancel)
    if len(bsp["collision"]) != 1:
        raise SourceError("UNSUPPORTED_FORMAT", "One collision tree is required for a contact bank")
    arrays = decode_collision(bsp["collision"][0], limits=limits, cancel=cancel)["arrays"]
    types = _material_types(reader, definitions, bsp["address"])
    projections, leaves, references, nodes = _compile(arrays, types, budget)
    children = dict.fromkeys(child for _, child in references)
    compact = len(children) <= MAX_COMPACT_CHILDREN and len(references) > 2 * len(children)
    leaves_wire = b"".join(struct.pack(">2H", *row) for row in leaves)
    version, descriptor = 1, 0
    if compact:
        version, descriptor = 2, len(children)
        child_indices = {child: index for index, child in enumerate(children)}
        child_wire = b"".join(struct.pack(">H", child) for child in children)
        references_wire = b"".join(struct.pack(">HB", plane, child_indices[child]) for plane, child in references) + child_wire
        projection_wire = bytearray()
        for first in range(0, len(projections), 8):
            word = sum(value << (3 * index) for index, value in enumerate(projections[first:first+8]))
            projection_wire.extend(word.to_bytes(3, "little"))
        projection_wire = projection_wire[:(3 * len(projections) + 7) // 8]
        start_bits = len(references).bit_length()
        count_bits = max(count for _, count in leaves).bit_length()
        plane_bits = max(1, (len(projections) - 1).bit_length())
        child_bits = max(1, (len(children) - 1).bit_length())
        leaf_width = start_bits + count_bits
        reference_width = plane_bits + 1 + child_bits
        if compact_indices and ((len(leaves) * leaf_width + 7) // 8 + (len(references) * reference_width + 7) // 8
                < 4 * len(leaves) + 3 * len(references)):
            version, descriptor = 3, len(children) | count_bits << 16
            leaves_wire = _pack_fields((start | count << start_bits for start, count in leaves), leaf_width)
            references_wire = _pack_fields(
                ((plane & 0x7fff) | ((plane >> 15) << plane_bits) | (child_indices[child] << (plane_bits + 1))
                 for plane, child in references), reference_width) + child_wire
    else:
        references_wire = b"".join(struct.pack(">2H", *row) for row in references)
        projection_wire = bytes(projections)
    size = 32 + len(projection_wire) + len(leaves_wire) + len(references_wire) + 20 * len(nodes)
    if size > limits.input_bytes:
        raise SourceError("CAPACITY", "Collision material output exceeds budget")
    header = struct.pack(">4s7I", b"HCCM", version, len(projections), len(leaves), len(references),
                         len(nodes), size, descriptor)
    payload = (header + projection_wire + leaves_wire + references_wire
               + b"".join(struct.pack(">3iI2H", *node) for node in nodes))
    return payload, {"planes": len(projections), "leaves": len(leaves), "references": len(references),
                     "nodes": len(nodes), "original_nodes": len(arrays["nodes_2d"]),
                     "material_types": sorted(set(types))}

"""Exact host arithmetic reference for a separately pinned SH-2 projection ABI.

Source positions remain rational; target integers are signed Q16.16. Arithmetic
outside the admitted signed ranges fails instead of inheriting wrapped geometry.
The actual compiled camera matrix is the culling authority. Matching an ideal
source camera/FOV or the polygon clipping/reconstruction path is a separate gate.
"""
from fractions import Fraction
from math import isqrt
import struct
from .cache_reader import SourceError

ONE = 65536


def checked32(value):
    if not -(1 << 31) <= value < 1 << 31:
        raise SourceError("CAPACITY", "Target projection signed32 envelope exceeded")
    return value


def trunc_div(numerator, denominator):
    if not denominator:
        raise SourceError("INTEGRITY", "Target division by zero")
    return (-1 if (numerator < 0) != (denominator < 0) else 1) * (abs(numerator) // abs(denominator))


def fixed_dot(first, second):
    value = sum(a * b for a, b in zip(first, second))
    if not -(1 << 63) <= value < 1 << 63:
        raise SourceError("CAPACITY", "Target MAC signed64 envelope exceeded")
    return checked32(value >> 16)


def normalize(vector):
    values = tuple(vector)
    raw_squared = sum(v * v for v in values)
    if raw_squared >= 1 << 63:
        raise SourceError("CAPACITY", "Target squared-length signed64 envelope exceeded")
    squared = raw_squared >> 16
    while squared > (1 << 31) - 1:
        values = tuple(v >> 8 for v in values)
        squared = sum(v * v for v in values) >> 16
    if squared <= 0:
        return values
    length = isqrt(squared << 16)
    if not length:
        return values
    if length < 256:
        return tuple(checked32(trunc_div(v * ONE, length)) for v in values)
    shift = 30 if length >= ONE else 22
    reciprocal = ((1 << (shift + 16)) + length - 1) // length
    return tuple(checked32(trunc_div(v * reciprocal, 1 << shift)) for v in values)


def sine(table, angle):
    if len(table) != 1025:
        raise SourceError("INTEGRITY", "A pinned quarter-turn trig table is required")
    index = (((angle & 65535) + 8) >> 4) & 4095
    quadrant, within = divmod(index, 1024)
    return (1 if quadrant < 2 else -1) * table[within if quadrant % 2 == 0 else 1024 - within]


def look_at(eye, target, roll, table):
    forward = normalize(tuple(checked32(target[i] - eye[i]) for i in range(3)))
    up = (0, -ONE, 0) if forward[0] or forward[2] else (0, 0, ONE)
    def cross(a, b):
        return tuple(((a[(i + 1) % 3] * b[(i + 2) % 3]) >> 16) - ((a[(i + 2) % 3] * b[(i + 1) % 3]) >> 16) for i in range(3))
    right = normalize(cross(forward, up))
    vertical = cross(forward, right)
    axes = tuple(value for i in range(3) for value in (right[i], vertical[i], forward[i]))
    matrix = axes + tuple(checked32(-fixed_dot(axis, eye)) for axis in (right, vertical, forward))
    if roll:
        sn, cs = sine(table, roll), sine(table, roll + 16384)
        rotation = ((cs, sn, 0), (-sn, cs, 0), (0, 0, ONE))
        columns = tuple(tuple(rotation[row][column] for row in range(3)) for column in range(3))
        matrix = tuple(fixed_dot(matrix[row * 3:row * 3 + 3], column) for row in range(4) for column in columns)
    return matrix


def perspective(table, degrees, display_level):
    if not 10 <= degrees <= 160 or not 0 <= display_level <= 16:
        raise SourceError("INVALID_ARGUMENT", "Projection angle or near setting exceeds admitted range")
    angle = degrees * 8192 // 45
    sn, cs = sine(table, angle >> 1), sine(table, (angle >> 1) + 16384)
    pd = checked32(trunc_div(160 * cs * ONE, max(1, sn)))
    return pd, pd >> (display_level or 1)


def transform(matrix, point):
    if len(matrix) != 12 or len(point) != 3:
        raise SourceError("INVALID_ARGUMENT", "Invalid target affine matrix/point")
    return tuple(checked32(fixed_dot(point, tuple(matrix[row * 3 + axis] for row in range(3))) + matrix[9 + axis]) for axis in range(3))


def project(view, *, pd, near, center, right, bottom, guard=512):
    x, y, z = view
    cx, cy = center
    code = 0
    stored = (0x6f6f6f6f, 0x6f6f6f6f)
    if z <= near:
        distances = (x * pd + z * cx * ONE, z * (right - cx) * ONE - x * pd,
                     y * pd + z * cy * ONE, z * (bottom - cy) * ONE - y * pd)
        code = 96 | sum(1 << i for i, d in enumerate(distances) if d < 0)
        sx = sy = 0
        stored = (x, y)
    else:
        quotient = checked32(trunc_div(pd * ONE, z))
        sx, sy = cx + ((x * quotient) >> 32), cy + ((y * quotient) >> 32)
        for coordinate, maximum, low_bit in ((sx, right, 1), (sy, bottom, 4)):
            if coordinate < 0:
                code |= low_bit | (16 if coordinate < -guard else 0)
            elif coordinate > maximum:
                code |= low_bit * 2 | (16 if coordinate > maximum + guard else 0)
        if code & 16 and (abs(sx) > 16384 or abs(sy) > 16384):
            code |= 64
            stored = (x, y)
    packed_xy = ((sx & 65535) << 16) | (sy & 65535)
    packed_z = ((z & 0xffffffff) & ~127) | code
    return packed_xy, packed_z, stored


def source_view(matrix, point, scale=16):
    native = (Fraction(point[0]) * scale, -Fraction(point[2]) * scale, Fraction(point[1]) * scale)
    return tuple(sum(Fraction(matrix[row * 3 + axis], ONE) * native[row] for row in range(3)) + Fraction(matrix[9 + axis], ONE) for axis in range(3))


def view_error_units(matrix):
    """Raw-Q16 bound: half-LSB source transform plus one MAC floor LSB."""
    return tuple(Fraction(sum(abs(matrix[row * 3 + axis]) for row in range(3)), 2 * ONE) + 1 for axis in range(3))


def vertex_screen_interval(matrix, source_point, *, pd, near, center, padding=2):
    """Bound initial projected vertices only; clipped polygons are not qualified."""
    exact = source_view(matrix, source_point)
    errors = tuple(value / ONE for value in view_error_units(matrix))
    if exact[2] - errors[2] <= Fraction(near, ONE):
        return None
    bounds = []
    for axis in range(2):
        quotients = [(exact[axis] + a * errors[axis]) / (exact[2] + b * errors[2]) * Fraction(pd, ONE) + center[axis] for a in (-1, 1) for b in (-1, 1)]
        bounds.append((min(quotients) - padding, max(quotients) + padding))
    return tuple(bounds)


def optical_center_guard(matrix, eye):
    """Independent rational inverse proof for the source-coordinate eye box."""
    a=tuple(tuple(matrix[j*3+i] for j in range(3)) for i in range(3))
    if any(abs(value)>2*ONE for row in a for value in row):
        raise SourceError("NOT_READY","Camera coefficient envelope exceeded")
    cof=tuple(tuple(a[(i+1)%3][(j+1)%3]*a[(i+2)%3][(j+2)%3]-a[(i+1)%3][(j+2)%3]*a[(i+2)%3][(j+1)%3] for j in range(3)) for i in range(3))
    determinant=sum(a[0][i]*cof[0][i] for i in range(3))
    if not determinant:raise SourceError("NOT_READY","Camera matrix is singular")
    inverse=tuple(tuple(Fraction(cof[j][i]*ONE,determinant) for j in range(3)) for i in range(3))
    norms=tuple(sum(abs(v) for v in row) for row in inverse)
    if max(norms)>2:raise SourceError("NOT_READY","Camera inverse bound exceeded")
    residual=max(abs(sum(a[i][j]*eye[j] for j in range(3))+matrix[9+i]*ONE) for i in range(3))
    radius=Fraction(2*residual,ONE*16)+Fraction(17,32)
    radius=(radius.numerator+radius.denominator-1)//radius.denominator
    center=tuple(-sum(inverse[i][j]*matrix[9+j] for j in range(3)) for i in range(3))
    return radius,residual,center,norms


def projection_domain(matrix,bounds,pd,near):
    if len(matrix)!=12 or len(bounds)!=6 or any(bounds[i*2]>bounds[i*2+1] for i in range(3)) or pd<=0 or near<0:
        raise SourceError("INVALID_ARGUMENT","Invalid source projection domain")
    if pd*ONE//(near+1)>(1<<31)-1:
        raise SourceError("NOT_READY","Perspective quotient can overflow signed32")
    result=[]
    for axis in range(3):
        low=high=0
        for component in range(3):
            coefficient=matrix[component*3+axis]
            if abs(coefficient)>2*ONE:raise SourceError("NOT_READY","Projection coefficient envelope exceeded")
            values=[coefficient*bounds[component*2+i] for i in range(2)]
            low+=min(values);high+=max(values)
        result.append((checked32(checked32(low>>16)+matrix[9+axis]),checked32(checked32(high>>16)+matrix[9+axis])))
    return tuple(result)


def high_ram_from_state(data, *, maximum_bytes=64 << 20):
    """Pinned YSS v2 little-host state: bounded OTHR/T2 HighWram extraction."""
    if not 20 <= len(data) <= maximum_bytes or data[:4] != b"YSS\x01" or struct.unpack_from("<I", data, 4)[0] != 2:
        raise SourceError("UNSUPPORTED_FORMAT", "Unexpected emulator state format")
    at = 20
    while at + 12 <= len(data):
        name, version, size = struct.unpack_from("<4sII", data, at)
        at += 12
        if size > len(data) - at:
            raise SourceError("INTEGRITY", "State chunk exceeds storage")
        if name == b"OTHR":
            if version != 1 or size < 0x210000:
                raise SourceError("INTEGRITY", "Unexpected state RAM chunk")
            raw = memoryview(data)[at + 0x10000:at + 0x110000]
            result = bytearray(len(raw))
            result[0::2], result[1::2] = raw[1::2], raw[0::2]
            return bytes(result)
        at += size
    raise SourceError("MISSING_SOURCE", "State does not contain the expected RAM chunk")

"""Measure resident Saturn viewmodel allocations from the exact staged banks."""
import struct
import zlib

from .cache_reader import SourceError
from .gameplay_runtime_sprites import BASE_POSES, HEIGHTS, PLASMA_POSES, ROW, SECTOR, SHOTGUN_POSES
from .gameplay_runtime_sprites import WEAPON_NAMES, WIDTH, _banded_pixels


PLASMA = WEAPON_NAMES.index("plasma pistol")
SHOTGUN = WEAPON_NAMES.index("shotgun")
POOL_ROW_BYTES = 320 * 2


def _round_up(size, unit):
    return (size + unit - 1) // unit * unit


def _packed_texture(payload, width, height):
    if len(payload) < 32:
        raise SourceError("INTEGRITY", "Packed viewmodel frame is truncated")
    count, reserved = struct.unpack_from(">2I", payload)
    start = 8 + 8 * count
    if not 1 <= count <= 10 or reserved or start > len(payload):
        raise SourceError("INTEGRITY", "Packed viewmodel bands are invalid")
    end, size = 0, 0
    for x, y, columns, rows in struct.iter_unpack(">4H", payload[8:start]):
        if not columns or columns % 8 or not 1 <= rows <= 24 or x + columns > width or y < end:
            raise SourceError("INTEGRITY", "Packed viewmodel band is outside its frame")
        end = y + rows
        size += columns * rows * 2
    if end > height or start + size != len(payload):
        raise SourceError("INTEGRITY", "Packed viewmodel payload differs from its bands")
    return payload[start:]


def _frames(data, *, packed=False):
    if len(data) < 2 * SECTOR or len(data) % SECTOR:
        raise SourceError("INTEGRITY", "Viewmodel bank sector extent is invalid")
    magic, version, stride, count, size = struct.unpack_from(">4s2H2I", data)
    index_bytes = _round_up(16 + ROW * count, SECTOR)
    max_rows = 2 * len(HEIGHTS) * (len(WEAPON_NAMES) * len(BASE_POSES) + len(PLASMA_POSES) + len(SHOTGUN_POSES))
    if (magic != (b"HCFB" if packed else b"HCFP") or stride != ROW or size != len(data) or
            not 0 < count <= max_rows or index_bytes >= size or
            (packed and (version != 1 or count != 24)) or
            (not packed and version not in (1, 2, 3)) or
            (version == 1 and index_bytes != SECTOR) or any(data[16 + ROW * count:index_bytes])):
        raise SourceError("INTEGRITY", "Viewmodel bank header is invalid")
    result = {}
    offset = index_bytes
    previous = (-1, 0, 0, 0)
    for row in struct.iter_unpack(">4B3I6HI", data[16:16 + ROW * count]):
        edition, layout, weapon, pose, start, length, crc, x, y, width, height, clip, _, reserved = row
        key = edition, layout, weapon, pose
        padded = _round_up(length, SECTOR)
        valid_poses = () if packed else BASE_POSES
        if weapon == SHOTGUN and version >= 3:
            valid_poses += tuple(SHOTGUN_POSES)
        if weapon == PLASMA and (packed or version >= 2):
            valid_poses += tuple(PLASMA_POSES)
        if (edition > 1 or layout >= len(HEIGHTS) or weapon >= len(WEAPON_NAMES) or pose not in valid_poses or
                key <= previous or reserved or clip == 65535 or start != offset or offset + padded > size or
                not width or width % 8 or x + width > WIDTH or not height or y + height > HEIGHTS[layout] or
                (not packed and length != width * height * 2)):
            raise SourceError("INTEGRITY", "Viewmodel frame index is invalid")
        payload = data[start:start + length]
        if zlib.crc32(payload) != crc or any(data[start + length:start + padded]):
            raise SourceError("INTEGRITY", "Viewmodel frame bytes differ from its index")
        if packed:
            payload = _packed_texture(payload, width, height)
        elif weapon == SHOTGUN:
            _, payload = _banded_pixels((x, y, width, height), payload)
        result[key] = payload, padded
        previous = key
        offset += padded
    if offset != size:
        raise SourceError("INTEGRITY", "Viewmodel bank contains unindexed payload")
    return result, zlib.crc32(data[:index_bytes])


def _measure(frames, edition, layout, weapon, poses, *, required, pool, upload=False):
    rows = {pose: frames[edition, layout, weapon, pose] for pose in poses
            if (edition, layout, weapon, pose) in frames}
    if not set(required).issubset(rows):
        return 0, 0, 0, 0
    lengths = [len(texture) for texture in {texture for texture, _ in rows.values()}]
    unit = POOL_ROW_BYTES if pool else 32
    scratch = max(padded for _, padded in rows.values())
    if upload:
        return _round_up(max(lengths), unit), 1, scratch, sum(lengths)
    return sum(_round_up(length, unit) for length in lengths), len(lengths), scratch, 0


def _initializer(values):
    return "{" + ", ".join(_initializer(value) if isinstance(value, list) else str(value) for value in values) + "}"


def reservation_header(normal, packed=None, *, resident_plasma=False):
    """Generate dimensions and index checks for the runtime's loadout preflight."""
    frames, normal_crc = _frames(normal)
    thermal_frames, thermal_crc = _frames(packed, packed=True) if packed is not None else ({}, 0)
    normal_table, thermal_table = [], []
    for edition in range(2):
        normal_table.append([])
        thermal_table.append([])
        for layout in range(len(HEIGHTS)):
            measures = []
            for weapon in range(len(WEAPON_NAMES)):
                poses, required = BASE_POSES, (0,)
                if weapon == SHOTGUN:
                    poses += tuple(SHOTGUN_POSES)
                    required = poses
                elif weapon == PLASMA:
                    poses = BASE_POSES[:2]
                measures.append(_measure(frames, edition, layout, weapon, poses,
                                         required=required, pool=weapon == SHOTGUN))
            normal_table[edition].append(measures)
            thermal_table[edition].append(_measure(thermal_frames, edition, layout, PLASMA, PLASMA_POSES,
                                                   required=PLASMA_POSES, pool=True, upload=layout == 0 and not resident_plasma))
    result = ["#ifndef HC_VIEWMODEL_RESERVE_H", "#define HC_VIEWMODEL_RESERVE_H", '#include "hc/core.h"',
              f"#define HC_VIEWMODEL_INDEX_CRC UINT32_C(0x{normal_crc:08x})",
              f"#define HC_PLASMA_INDEX_CRC UINT32_C(0x{thermal_crc:08x})", ""]
    for field, name in enumerate(("texture_bytes", "texture_slots", "scratch_bytes", "work_bytes")):
        kind = "uint16_t" if field == 1 else "uint32_t"
        if field < 3:
            values = [[[size[field] for size in layout] for layout in edition] for edition in normal_table]
            result.append(f"static const {kind} hc_viewmodel_{name}[2][2][HC_WEAPONS] = {_initializer(values)};")
        values = [[size[field] for size in edition] for edition in thermal_table]
        result.append(f"static const {kind} hc_plasma_{name}[2][2] = {_initializer(values)};")
    return ("\n".join(result + ["#endif"]) + "\n").encode("ascii")

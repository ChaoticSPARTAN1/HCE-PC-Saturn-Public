"""Pack sampled objective poses for direct VDP1 draw at match time."""

import hashlib
import math
import struct

import numpy as np
from PIL import Image

from .cache_reader import SourceError


def _texture(size, pixels, limit):
    """Box-filter only covered pixels and derive the CLUT from this source frame."""
    w, h = size
    words = np.frombuffer(pixels, dtype=">u2").reshape(h, w)
    scale = min(1., math.sqrt(limit / (w*h)), 160/w, 128/h)
    width = max(8, int(w*scale/8)*8)
    height = min(128, max(2, int(h*scale/2)*2))
    alpha = (words != 0).astype(np.uint8) * 255
    rgb = [((words >> s) & 31).astype(np.uint8)*8 for s in (0, 5, 10)]
    image = Image.fromarray(np.stack([*rgb, alpha], axis=2))
    rgba = np.asarray(image.resize((width, height), Image.Resampling.BOX))
    coverage = rgba[:, :, 3]
    if not coverage.any():
        raise SourceError("INTEGRITY", "Empty visible objective pose")
    mask = coverage >= min(80, int(coverage.max()))
    samples = np.ascontiguousarray(rgba[mask, :3]).reshape(1, -1, 3)
    colors = Image.fromarray(samples).quantize(15, method=Image.Quantize.MEDIANCUT,
                                               dither=Image.Dither.NONE)
    palette = (colors.getpalette() + [0] * 45)[:45]
    table = [0] + [0x8000 | sum((palette[i+j] >> 3) << (5*j) for j in range(3))
                   for i in range(0, 45, 3)]
    codes = np.zeros((height, width), dtype=np.uint8)
    codes[mask] = np.asarray(colors).reshape(-1) + 1
    packed = (codes[:, 0::2] << 4) | codes[:, 1::2]
    return width, height, struct.pack(">16H", *table) + packed.tobytes()


def motion_block(index, height, first, third):
    """One independently checked, sector-aligned block per game, mode and layout."""
    views, source = first
    actor = third["pixels"]
    if (len(actor) != 9600 or len(third["grips"]) != 100 or len(third["axes"]) != 200
            or any(tuple(size) != (24, 32) for size in third["pose_dims"])
            or len(third["frames"]) != 5 or len(views[height]) != 7
            or not 1 <= source["frame_count"] <= 64 or not 1 <= third["frame_count"] <= 64):
        raise SourceError("INTEGRITY", "Invalid objective melee pose inventory")
    header = bytearray(2048)
    data = bytearray(actor)
    hidden = 0
    for lo, hi in source["hidden_ranges"][height]:
        if not 0 <= lo <= hi < source["frame_count"]:
            raise SourceError("INTEGRITY", "Invalid source visibility interval")
        hidden |= ((1 << (hi-lo+1))-1) << lo
    struct.pack_into(">Q", header, 144, hidden)
    struct.pack_into(">5H", header, 160, *third["frames"])
    for i in range(25):
        offset = 176 + 12*i
        header[offset:offset+4] = third["grips"][4*i:4*i+4]
        header[offset+4:offset+12] = third["axes"][8*i:8*i+8]
    samples = []
    for i, (frame, rect, size, pixels) in enumerate(views[height]):
        w, h, tile = _texture(size, pixels, 5760 if height == 224 else 3456)
        if len(data) % 8 or len(tile) % 8:
            raise SourceError("INTEGRITY", "Objective frame alignment")
        struct.pack_into(">8H", header, 32+16*i, frame, len(data)//8, w, h, *rect)
        data.extend(tile)
        samples.append({"frame": frame, "rect": rect, "tile": [w, h],
                        "sha256": hashlib.sha256(tile).hexdigest()})
    if len(data) > 32768:
        raise SourceError("CAPACITY", "Objective animation exceeds available sprite storage")
    struct.pack_into(">4s14H", header, 0, b"SWG1", index, source["frame_count"],
                     source["key_frame"], 7, third["frame_count"], third["key_frame"],
                     5, 24, 32, 5, len(data), 0, 0, 0)
    data.extend(bytes(-len(data) % 2048))
    block = bytes(header + data)
    return block, {"viewport": height, "first_person": source, "samples": samples,
                   "third_person": third["evidence"], "resident_bytes": len(data),
                   "sha256": hashlib.sha256(block).hexdigest()}

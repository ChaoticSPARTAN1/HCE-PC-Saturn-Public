"""Bounded Xbox bitmap storage decoding with explicit source pixel lineage."""
from dataclasses import asdict, dataclass
import hashlib
import io
import math
import struct
from PIL import Image
from .cache_reader import Budget, SourceError, check_span, checked_path
from .source_world import fields

FORMATS = {0: "a8", 1: "y8", 2: "ay8", 3: "a8y8", 6: "r5g6b5", 8: "a1r5g5b5",
           9: "a4r4g4b4", 10: "x8r8g8b8", 11: "a8r8g8b8", 14: "dxt1", 15: "dxt3", 16: "dxt5", 17: "p8"}
BPP = {0: 1, 1: 1, 2: 1, 3: 2, 6: 2, 8: 2, 9: 2, 10: 4, 11: 4, 17: 1}
PALETTE_SHA256 = "b354ed859af71a229e4f77afcec5c0fb6c0680e76a34c3a8f695057bbf90f801"


@dataclass(frozen=True)
class PixelLimits:
    dimension: int = 4096
    pixels: int = 16 << 20
    encoded_bytes: int = 64 << 20
    decoded_bytes: int = 128 << 20
    images: int = 1024
    seconds: float = 120.0

    def __post_init__(self):
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for k, v in asdict(self).items() if k != "seconds") or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid pixel decoding limits")


@dataclass(frozen=True)
class BitmapRecord:
    index: int
    width: int
    height: int
    depth: int
    type: int
    format: int
    flags: int
    mipmaps: int
    offset: int
    size: int
    descriptor_address: int
    descriptor_sha256: str


@dataclass(frozen=True)
class DecodedImage:
    width: int
    height: int
    rgba: bytes
    provenance: dict


def load_palette(path):
    path = checked_path(path)
    if path.stat().st_size != 1024:
        raise SourceError("INTEGRITY", "P8 palette must contain 256 ARGB entries")
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != PALETTE_SHA256:
        raise SourceError("INTEGRITY", "P8 palette differs from the reviewed format palette")
    return data


def mip_size(fmt, width, height):
    if fmt in (14, 15, 16):
        return ((width + 3) // 4) * ((height + 3) // 4) * (8 if fmt == 14 else 16)
    if fmt not in BPP:
        raise SourceError("UNSUPPORTED_FORMAT", "Bitmap storage format is not implemented")
    return width * height * BPP[fmt]


def _dimensions(width, height, limits):
    if not isinstance(width, int) or isinstance(width, bool) or not isinstance(height, int) or isinstance(height, bool) or not 0 < width <= limits.dimension or not 0 < height <= limits.dimension or width * height > limits.pixels or width * height * 4 > limits.decoded_bytes:
        raise SourceError("CAPACITY", "Bitmap dimensions exceed supplied limits")


def bitmap_records(reader, definitions, tag, *, limits):
    if tag.group_name != "bitm" or tag.indexed:
        raise SourceError("UNSUPPORTED_FORMAT", "Expected an internal bitmap tag")
    offset = fields(definitions, "Bitmap")["bitmap data"][0]
    stride = definitions.size("BitmapData")
    if stride != 48:
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported bitmap descriptor layout")
    count, pointer = reader.block(tag.address + offset, stride, maximum=limits.images)
    if count == 0:
        raise SourceError("MISSING_SOURCE", "Referenced bitmap tag contains no image descriptors")
    records = []
    for index in range(count):
        raw = reader.read(pointer + index * stride, stride)
        signature, width, height, depth, kind, fmt, flags, _, _, mips, pixel_offset, size = struct.unpack_from("<4sHHHHHHhhHxxII", raw)
        if signature != b"mtib":
            raise SourceError("INTEGRITY", "Invalid bitmap image signature")
        _dimensions(width, height, limits)
        if depth != 1 or kind not in (0, 2) or (kind == 2 and width != height):
            raise SourceError("UNSUPPORTED_FORMAT", "Only 2D images and square cube faces are qualified")
        if mips > int(math.log2(max(width, height))) or fmt not in FORMATS:
            raise SourceError("UNSUPPORTED_FORMAT", "Invalid mip count or unsupported bitmap format")
        if flags & (1 << 8) or flags & (1 << 5):
            raise SourceError("UNSUPPORTED_FORMAT", "External or vector-storage bitmap requires a separate decoder")
        if flags & 8 and flags & 16:
            raise SourceError("INTEGRITY", "Bitmap cannot be both swizzled and linear")
        if not 0 < size <= limits.encoded_bytes or pixel_offset < 2048:
            raise SourceError("CAPACITY", "Bitmap storage exceeds supplied limits")
        check_span(pixel_offset, size, len(reader.data), "bitmap pixel payload")
        tag_start, tag_bytes = reader.header["tag_offset"], reader.header["tag_bytes"]
        if pixel_offset < tag_start + tag_bytes and tag_start < pixel_offset + size:
            raise SourceError("INTEGRITY", "Pixel payload overlaps tag structures")
        record = BitmapRecord(index, width, height, depth, kind, fmt, flags, mips, pixel_offset, size,
                              pointer + index * stride, hashlib.sha256(raw).hexdigest())
        image_layout(record, limits=limits)
        records.append(record)
    return records


def image_layout(record, *, limits):
    _dimensions(record.width, record.height, limits)
    if record.depth != 1 or record.type not in (0, 2) or record.format not in FORMATS:
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported image layout")
    if not isinstance(record.mipmaps, int) or not 0 <= record.mipmaps <= int(math.log2(max(record.width, record.height))) or not 0 < record.size <= limits.encoded_bytes or record.offset < 0:
        raise SourceError("INTEGRITY", "Invalid image mip count or storage bounds")
    if record.type == 2 and record.width != record.height:
        raise SourceError("INTEGRITY", "Cube faces must be square")
    levels = []
    cursor = 0
    invalid = []
    for mip in range(record.mipmaps + 1):
        width, height = max(1, record.width >> mip), max(1, record.height >> mip)
        if record.format in (14, 15, 16) and (width < 4 or height < 4):
            invalid.append(mip)
            continue
        size = mip_size(record.format, width, height)
        levels.append({"mip": mip, "width": width, "height": height, "relative_offset": cursor, "encoded_bytes": size})
        cursor += size
    if not levels:
        raise SourceError("UNSUPPORTED_FORMAT", "No qualified Xbox compressed mip level")
    stride = (cursor + 127) // 128 * 128
    faces = 6 if record.type == 2 else 1
    expected = stride * faces
    if record.size not in (expected, cursor if faces == 1 else expected) or record.size > limits.encoded_bytes:
        raise SourceError("INTEGRITY", "Bitmap payload size does not match its mip/face layout")
    return {"levels": levels, "faces": faces, "face_stride": stride,
            "invalid_declared_mips": invalid,
            "invalid_reason": "Xbox compressed levels smaller than 4 pixels in either dimension contain unqualified tail data",
            "cube_face_policy": "Xbox storage face order retained; mapping to PC convention swaps source faces 1 and 2"}


def unswizzle(data, width, height, bpp, *, limits, cancel=None, progress=None):
    _dimensions(width, height, limits)
    if width & (width - 1) or height & (height - 1) or bpp not in (1, 2, 4) or len(data) != width * height * bpp:
        raise SourceError("INTEGRITY", "Invalid Morton-order image dimensions or payload")
    budget = Budget(limits.seconds, cancel, progress)
    positions = []
    bit = 0
    for axis in range(max(width.bit_length(), height.bit_length()) - 1):
        if 1 << axis < width:
            positions.append((0, axis, bit))
            bit += 1
        if 1 << axis < height:
            positions.append((1, axis, bit))
            bit += 1
    xs = [sum(((x >> source) & 1) << dest for which, source, dest in positions if which == 0) for x in range(width)]
    ys = [sum(((y >> source) & 1) << dest for which, source, dest in positions if which == 1) for y in range(height)]
    out = bytearray(len(data))
    for y in range(height):
        budget.check(stage="unswizzle", rows_done=y, rows_total=height)
        for x in range(width):
            source = (xs[x] | ys[y]) * bpp
            check_span(source, bpp, len(data), "Morton pixel")
            dest = (y * width + x) * bpp
            out[dest:dest + bpp] = data[source:source + bpp]
    return bytes(out)


def decode_pixels(data, fmt, width, height, *, limits, swizzled=False, palette=None, cancel=None, progress=None):
    """Decode one qualified level to RGBA8 without scaling or alpha synthesis."""
    _dimensions(width, height, limits)
    if len(data) != mip_size(fmt, width, height) or len(data) > limits.encoded_bytes:
        raise SourceError("INTEGRITY", "Pixel payload length differs from format dimensions")
    budget = Budget(limits.seconds, cancel, progress)
    budget.check()
    if fmt in (14, 15, 16):
        if swizzled:
            raise SourceError("UNSUPPORTED_FORMAT", "Swizzled block compression is not qualified")
        fourcc = {14: b"DXT1", 15: b"DXT3", 16: b"DXT5"}[fmt]
        header = struct.pack("<4sIIIIIII44xII4sIIIIIIIIII", b"DDS ", 124, 0x1007, height, width, len(data), 0, 1,
                             32, 4, fourcc, 0, 0, 0, 0, 0, 0x1000, 0, 0, 0, 0)
        with Image.open(io.BytesIO(header + data)) as decoded:
            if decoded.size != (width, height):
                raise SourceError("INTEGRITY", "Block decoder returned unexpected dimensions")
            out = decoded.convert("RGBA").tobytes()
        budget.check()
        return out
    if swizzled:
        data = unswizzle(data, width, height, BPP[fmt], limits=limits, cancel=cancel, progress=progress)
    if fmt == 17 and (palette is None or len(palette) != 1024):
        raise SourceError("MISSING_SOURCE", "P8 requires its explicit ARGB palette")
    out = bytearray(width * height * 4)
    for index in range(width * height):
        if index % 4096 == 0:
            budget.check(stage="decode", pixels_done=index, pixels_total=width * height)
        if fmt in (0, 1, 2, 17):
            value = data[index]
            if fmt == 0:
                rgba = (255, 255, 255, value)
            elif fmt == 1:
                rgba = (value, value, value, 255)
            elif fmt == 2:
                rgba = (value, value, value, value)
            else:
                alpha, red, green, blue = palette[value * 4:value * 4 + 4]
                rgba = (red, green, blue, alpha)
        elif fmt in (10, 11):
            blue, green, red, alpha = data[index * 4:index * 4 + 4]
            rgba = (red, green, blue, alpha if fmt == 11 else 255)
        else:
            value = data[index * 2] | data[index * 2 + 1] << 8
            if fmt == 3:
                rgba = (value & 255,) * 3 + (value >> 8,)
            elif fmt == 6:
                rgba = (((value >> 11) & 31) * 255 // 31, ((value >> 5) & 63) * 255 // 63, (value & 31) * 255 // 31, 255)
            elif fmt == 8:
                rgba = (((value >> 10) & 31) * 255 // 31, ((value >> 5) & 31) * 255 // 31, (value & 31) * 255 // 31, 255 if value & 0x8000 else 0)
            elif fmt == 9:
                rgba = (((value >> 8) & 15) * 17, ((value >> 4) & 15) * 17, (value & 15) * 17, (value >> 12) * 17)
            else:
                raise SourceError("UNSUPPORTED_FORMAT", "Unsupported uncompressed pixel format")
        out[index * 4:index * 4 + 4] = bytes(rgba)
    return bytes(out)


def decode_image(reader, tag, record, *, limits, mip=0, face=0, palette=None, cancel=None, progress=None):
    if record.format == 17 and (palette is None or hashlib.sha256(palette).hexdigest() != PALETTE_SHA256):
        raise SourceError("INTEGRITY", "P8 source image requires the reviewed format palette")
    layout = image_layout(record, limits=limits)
    if not isinstance(face, int) or not 0 <= face < layout["faces"]:
        raise SourceError("INVALID_ARGUMENT", "Invalid source cube face")
    level = next((value for value in layout["levels"] if value["mip"] == mip), None)
    if level is None:
        raise SourceError("UNSUPPORTED_FORMAT", "Requested mip is absent or unqualified")
    offset = record.offset + face * layout["face_stride"] + level["relative_offset"]
    check_span(offset - record.offset, level["encoded_bytes"], record.size, "image subresource")
    check_span(offset, level["encoded_bytes"], len(reader.data), "image source")
    data = bytes(reader.data[offset:offset + level["encoded_bytes"]])
    rgba = decode_pixels(data, record.format, level["width"], level["height"], limits=limits,
                         swizzled=bool(record.flags & 8), palette=palette, cancel=cancel, progress=progress)
    provenance = {"cache_sha256": reader.sha256, "tag_datum": tag.datum, "tag_path": tag.name,
                  "image": record.index, "descriptor_address": record.descriptor_address,
                  "descriptor_sha256": record.descriptor_sha256, "source_offset": offset,
                  "source_bytes": len(data), "encoded_sha256": hashlib.sha256(data).hexdigest(),
                  "rgba_sha256": hashlib.sha256(rgba).hexdigest(), "format": FORMATS[record.format],
                  "mip": mip, "source_face": face, "swizzled": bool(record.flags & 8),
                  "palette_sha256": hashlib.sha256(palette).hexdigest() if record.format == 17 else None,
                  "recipe": "rgba8-v1; source-resolution; original alpha; floor UNORM expansion; native DXT decode; no resize/dither"}
    return DecodedImage(level["width"], level["height"], rgba, provenance)

"""Retail-PC bitmap/resource binding and complete native mip-chain decoding."""
from dataclasses import dataclass
import hashlib
import math
import re
import struct

from .cache_reader import Budget, ReadLimits, SourceError, check_span, checked_path, stamp
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import (BitmapRecord, DecodedImage, FORMATS, PALETTE_SHA256,
                             _dimensions, decode_pixels, mip_size)
from .source_world import fields


class PcBitmapResources:
    """Keep input open/read-only; acceptance requires successful context exit.

    Whole-file hashes and identity are checked before and after the batch. Reads
    bind descriptor offsets/sizes to the named resource index, not guessed paths.
    """
    def __init__(self, path, *, limits=ReadLimits(), metadata_bytes=16 << 20,
                 expected_sha256=None, cancel=None, progress=None):
        if not isinstance(metadata_bytes, int) or isinstance(metadata_bytes, bool) or not 0 < metadata_bytes <= 256 << 20:
            raise SourceError("INVALID_ARGUMENT", "Invalid PC resource metadata budget")
        if expected_sha256 is not None and (not isinstance(expected_sha256, str) or not re.fullmatch("[0-9a-f]{64}", expected_sha256)):
            raise SourceError("INVALID_ARGUMENT", "Expected resource hash must be lowercase SHA-256")
        self.path = checked_path(path)
        self.limits = limits
        self.budget = Budget(limits.seconds, cancel, progress)
        self.stream = self.path.open("rb")
        self.verified_complete = False
        try:
            self.before = stamp(self.stream)
            size = self.before[2]
            if not 16 <= size <= limits.input_bytes:
                raise SourceError("CAPACITY", "PC bitmap resource exceeds input limit")
            self.sha256 = self._hash()
            if expected_sha256 is not None and self.sha256 != expected_sha256:
                raise SourceError("INTEGRITY", "PC bitmap resource differs from expected source")
            self.stream.seek(0)
            kind, paths, index, count = struct.unpack("<4I", self.stream.read(16))
            if kind != 1 or not 0 < count <= limits.block_count or not 16 <= paths < index:
                raise SourceError("INTEGRITY", "Invalid retail-PC bitmap resource header")
            check_span(index, count * 12, size, "PC bitmap resource index")
            if index + count * 12 != size:
                raise SourceError("INTEGRITY", "Unexpected PC bitmap resource trailer")
            metadata_estimate = count * 1024
            if metadata_estimate > metadata_bytes:
                raise SourceError("CAPACITY", "PC resource metadata exceeds admission budget")
            self.stream.seek(index)
            records = self.stream.read(count * 12)
            self.entries = {}
            for name, length, offset in struct.iter_unpack("<3I", records):
                self.budget.check()
                check_span(offset, length, paths, "PC bitmap resource payload")
                if offset < 16 or not length:
                    raise SourceError("INTEGRITY", "PC bitmap resource overlaps its header or is empty")
                check_span(paths + name, 1, index, "PC bitmap resource name")
                self.stream.seek(paths + name)
                raw = self.stream.read(min(limits.string_bytes, index - paths - name))
                if b"\0" not in raw:
                    raise SourceError("INTEGRITY", "Unterminated PC bitmap resource name")
                raw = raw.split(b"\0", 1)[0]
                if not raw or any(value < 32 or value > 126 for value in raw):
                    raise SourceError("INTEGRITY", "Invalid PC bitmap resource name")
                text = raw.decode("ascii")
                metadata_estimate += len(raw) * 6
                if metadata_estimate > metadata_bytes:
                    raise SourceError("CAPACITY", "PC resource names exceed metadata budget")
                key = text.casefold()
                if key in self.entries:
                    raise SourceError("INTEGRITY", "Duplicate PC bitmap resource name")
                self.entries[key] = {"name": text, "offset": offset, "bytes": length}
            self._stable()
        except BaseException:
            self.stream.close()
            raise

    def _stable(self):
        if self.stream.closed:
            raise SourceError("NOT_READY", "PC bitmap resource is closed")
        if self.before != stamp(self.stream) or self.path.stat().st_ino != self.before[1]:
            raise SourceError("INPUT_CHANGED", "PC bitmap resource changed during decoding")

    def _hash(self):
        self.stream.seek(0)
        digest = hashlib.sha256()
        done = 0
        while block := self.stream.read(1 << 20):
            done += len(block)
            if done > self.limits.input_bytes:
                raise SourceError("CAPACITY", "PC bitmap resource grew beyond limit")
            digest.update(block)
            self.budget.check(stage="hash-pc-bitmaps", bytes_done=done, bytes_total=self.before[2])
        if done != self.before[2]:
            raise SourceError("INPUT_CHANGED", "PC bitmap resource length changed")
        self._stable()
        return digest.hexdigest()

    def binding(self, name, offset, size):
        self.budget.check()
        self._stable()
        record = self.entries.get(name.casefold())
        if not record or record["offset"] != offset or record["bytes"] != size:
            raise SourceError("INTEGRITY", "Bitmap descriptor does not match its named resource extent")
        return record

    def read(self, offset, size):
        self.budget.check()
        self._stable()
        check_span(offset, size, self.before[2], "PC bitmap resource read")
        self.stream.seek(offset)
        data = self.stream.read(size)
        if len(data) != size:
            raise SourceError("INTEGRITY", "PC bitmap resource read is truncated")
        self._stable()
        return data

    def close(self):
        if self.stream.closed:
            return
        try:
            if self._hash() != self.sha256:
                raise SourceError("INPUT_CHANGED", "PC bitmap resource hash changed")
            self.verified_complete = True
        finally:
            self.stream.close()

    def __enter__(self):
        return self

    def __exit__(self, kind, value, traceback):
        if kind is None:
            self.close()
        else:
            self.stream.close()


@dataclass(frozen=True)
class PcBitmapRecord(BitmapRecord):
    external: bool
    resource_name: str


def pc_image_layout(record, *, limits):
    _dimensions(record.width, record.height, limits)
    if record.depth != 1 or record.type not in (0, 2) or record.format not in FORMATS or record.type == 2 and record.width != record.height:
        raise SourceError("UNSUPPORTED_FORMAT", "Only reviewed PC 2D/cube bitmap layouts are supported")
    if not 0 <= record.mipmaps <= int(math.log2(max(record.width, record.height))):
        raise SourceError("INTEGRITY", "Invalid PC mip count")
    levels, cursor = [], 0
    for mip in range(record.mipmaps + 1):
        width, height = max(1, record.width >> mip), max(1, record.height >> mip)
        size = mip_size(record.format, width, height)
        levels.append({"mip": mip, "width": width, "height": height,
                       "relative_offset": cursor, "encoded_bytes": size})
        cursor += size
    faces = 6 if record.type == 2 else 1
    if record.size != cursor * faces or not 0 < record.size <= limits.encoded_bytes:
        raise SourceError("INTEGRITY", "PC payload differs from complete native mip/face chain")
    return {"levels": levels, "faces": faces, "face_stride": cursor,
            "policy": "Native PC storage; minimum compressed block retained for1x1/2x2 mips; no Xbox tail exclusion/padding or face remapping."}


def pc_bitmap_records(reader, definitions, tag, resources, *, limits):
    if not isinstance(reader, PcCacheReader) or tag.group_name != "bitm" or tag.indexed:
        raise SourceError("UNSUPPORTED_EDITION", "Expected an internal retail-PC bitmap tag")
    if definitions.size("BitmapData") != 48:
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported PC bitmap descriptor layout")
    count, pointer = reader.block(tag.address + fields(definitions, "Bitmap")["bitmap data"][0], 48, maximum=limits.images)
    if not count:
        raise SourceError("MISSING_SOURCE", "PC bitmap tag has no image descriptors")
    records = []
    for index in range(count):
        raw = reader.read(pointer + index * 48, 48)
        signature, width, height, depth, kind, fmt, flags, _, _, mips, offset, size = struct.unpack_from("<4sHHHHHHhhHxxII", raw)
        if signature != b"mtib":
            raise SourceError("INTEGRITY", "Invalid PC bitmap signature")
        if flags & (8 | 32):
            raise SourceError("UNSUPPORTED_FORMAT", "Swizzled/vector PC storage is not qualified")
        external = bool(flags & 256)
        name = tag.name + "_" + str(index)
        record = PcBitmapRecord(index, width, height, depth, kind, fmt, flags, mips, offset, size,
                                pointer + index * 48, hashlib.sha256(raw).hexdigest(), external, name)
        pc_image_layout(record, limits=limits)
        if external:
            if resources is None:
                raise SourceError("MISSING_SOURCE", "External bitmap requires the selected PC bitmap resource")
            resources.binding(name, offset, size)
        else:
            if offset < 2048:
                raise SourceError("INTEGRITY", "Inline bitmap overlaps cache header")
            check_span(offset, size, len(reader.data), "PC inline bitmap")
            start, length = reader.header["tag_offset"], reader.header["tag_bytes"]
            if offset < start + length and start < offset + size:
                raise SourceError("INTEGRITY", "Inline bitmap overlaps tag structures")
        records.append(record)
    return records


def decode_pc_image(reader, tag, record, resources, *, limits, mip=0, face=0, palette=None, cancel=None, progress=None):
    layout = pc_image_layout(record, limits=limits)
    if not isinstance(mip, int) or isinstance(mip, bool) or not isinstance(face, int) or isinstance(face, bool) or not 0 <= face < layout["faces"]:
        raise SourceError("INVALID_ARGUMENT", "Invalid PC image subresource")
    level = next((item for item in layout["levels"] if item["mip"] == mip), None)
    if level is None:
        raise SourceError("INVALID_ARGUMENT", "PC mip is outside the source chain")
    if record.format == 17 and (palette is None or hashlib.sha256(palette).hexdigest() != PALETTE_SHA256):
        raise SourceError("INTEGRITY", "P8 requires the reviewed source palette")
    relative = face * layout["face_stride"] + level["relative_offset"]
    check_span(relative, level["encoded_bytes"], record.size, "PC image subresource")
    offset = record.offset + relative
    if record.external:
        if resources is None:
            raise SourceError("MISSING_SOURCE", "External PC bitmap resource is unavailable")
        resources.binding(record.resource_name, record.offset, record.size)
        data = resources.read(offset, level["encoded_bytes"])
    else:
        check_span(offset, level["encoded_bytes"], len(reader.data), "PC image payload")
        data = reader.data[offset:offset + level["encoded_bytes"]]
    rgba = decode_pixels(data, record.format, level["width"], level["height"], limits=limits,
                         palette=palette, cancel=cancel, progress=progress)
    provenance = {"cache_sha256": reader.sha256, "tag_datum": tag.datum, "tag_path": tag.name,
                  "image": record.index, "descriptor_address": record.descriptor_address,
                  "descriptor_sha256": record.descriptor_sha256, "source_offset": offset,
                  "source_bytes": len(data), "encoded_sha256": hashlib.sha256(data).hexdigest(),
                  "rgba_sha256": hashlib.sha256(rgba).hexdigest(), "format": FORMATS[record.format],
                  "mip": mip, "source_face": face, "storage": "pc-resource" if record.external else "pc-cache",
                  "resource_sha256": resources.sha256 if record.external else None,
                  "resource_name": record.resource_name if record.external else None,
                  "palette_sha256": hashlib.sha256(palette).hexdigest() if record.format == 17 else None,
                  "recipe": "rgba8-pc-v1; full native mip chain/source face order; original alpha; no resize or Xbox remap"}
    return DecodedImage(level["width"], level["height"], rgba, provenance)

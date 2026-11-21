"""Bounded, read-only cache identification and Xbox tag-address access."""
from dataclasses import asdict, dataclass
import hashlib
import os
from pathlib import Path
import re
import stat
import struct
import time
import zlib


class SourceError(ValueError):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code


class Cancelled(SourceError):
    def __init__(self):
        super().__init__("CANCELLED", "Operation cancelled")


@dataclass(frozen=True)
class ReadLimits:
    input_bytes: int = 512 << 20
    expanded_bytes: int = 512 << 20
    tag_count: int = 65535
    block_count: int = 1 << 20
    string_bytes: int = 1024
    seconds: float = 120.0

    def __post_init__(self):
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for k, v in asdict(self).items() if k != "seconds") or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Limits must be positive and finite")
        if self.expanded_bytes > 2 << 30 or self.input_bytes > 16 << 30:
            raise SourceError("CAPACITY", "Limits exceed supported parser address space")


class Budget:
    def __init__(self, seconds, cancel=None, progress=None):
        self.deadline = time.monotonic() + seconds
        self.cancel = cancel
        self.progress = progress

    def check(self, **event):
        if self.cancel and self.cancel():
            raise Cancelled()
        if time.monotonic() > self.deadline:
            raise SourceError("CAPACITY", "Operation exceeded its time limit")
        if event and self.progress:
            self.progress(event)


def checked_path(path):
    """Reject symlinks/reparse components before resolving a supplied input."""
    path = Path(os.path.abspath(path))
    try:
        for part in (path, *path.parents):
            value = part.lstat()
            if stat.S_ISLNK(value.st_mode) or getattr(value, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400):
                raise SourceError("UNSAFE_PATH", "Symlink or reparse input is unsupported")
        if not path.is_file():
            raise SourceError("MISSING_SOURCE", "Input is not a regular file")
    except OSError as error:
        raise SourceError("MISSING_SOURCE", "Input path could not be opened") from error
    return path


def stamp(stream):
    value = os.fstat(stream.fileno())
    return (value.st_dev, value.st_ino, value.st_size, value.st_mtime_ns, value.st_ctime_ns)


def check_span(offset, size, total, label="range"):
    if offset < 0 or size < 0 or offset > total or size > total - offset:
        raise SourceError("INTEGRITY", "Invalid " + label + " bounds")


def _text(raw, label, identifier=False):
    if b"\0" not in raw:
        raise SourceError("INTEGRITY", "Unterminated " + label)
    value = raw.split(b"\0", 1)[0]
    if not value or any(x < 32 or x > 126 for x in value):
        raise SourceError("INTEGRITY", "Invalid " + label)
    if identifier and (not re.fullmatch(rb"[a-zA-Z0-9][a-zA-Z0-9_-]{0,30}", value) or re.fullmatch(rb"(?i:CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])", value)):
        raise SourceError("INTEGRITY", "Unsafe cache identifier")
    return value.decode("ascii")


def cache_header(data, file_size, limits):
    if len(data) != 2048 or data[:4] != b"daeh" or data[-4:] != b"toof":
        raise SourceError("INTEGRITY", "Invalid cache header/footer")
    version, declared, padding, tag_offset, tag_bytes = struct.unpack_from("<5I", data, 4)
    if version not in (5, 7):
        raise SourceError("UNSUPPORTED_VERSION", "Unsupported cache version")
    if not 2048 < file_size <= limits.input_bytes or not 2048 < declared <= limits.expanded_bytes:
        raise SourceError("CAPACITY", "Cache size exceeds supplied limits")
    minimum = 36 if version == 5 else 40
    if tag_offset < 2048 or tag_bytes < minimum:
        raise SourceError("INTEGRITY", "Invalid tag data range")
    check_span(tag_offset, tag_bytes, declared, "tag data")
    if (version == 5 and padding > 4095) or (version == 7 and (padding != 0 or declared != file_size)):
        raise SourceError("INTEGRITY", "Inconsistent cache size/padding")
    kind = struct.unpack_from("<H", data, 96)[0]
    if kind not in (0, 1, 2):
        raise SourceError("INTEGRITY", "Unknown cache type")
    return {"version": version, "declared_bytes": declared, "padding_bytes": padding,
            "tag_offset": tag_offset, "tag_bytes": tag_bytes, "name": _text(data[32:64], "cache name", True),
            "build": _text(data[64:96], "build string"), "kind": kind}


def inspect_source(path, *, limits, resource_kind=None, cancel=None, progress=None):
    """Hash and identify one file without decoding retail payloads."""
    path = checked_path(path)
    budget = Budget(limits.seconds, cancel, progress)
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        before = stamp(stream)
        size = before[2]
        if not 16 <= size <= limits.input_bytes:
            raise SourceError("CAPACITY", "Source file size exceeds supplied limits")
        header = stream.read(min(2048, size))
        if resource_kind is None:
            identity = cache_header(header, size, limits)
        else:
            expected = {"bitmaps": 1, "sounds": 2}.get(resource_kind)
            kind, paths, index, count = struct.unpack_from("<4I", header)
            if kind != expected or not 0 < count <= limits.block_count or not 16 <= paths < index:
                raise SourceError("INTEGRITY", "Invalid resource map header")
            check_span(index, count * 12, size, "resource index")
            if index + count * 12 != size:
                raise SourceError("INTEGRITY", "Unexpected resource index trailer")
            stream.seek(index)
            for number in range(count):
                budget.check()
                raw = stream.read(12)
                name, length, offset = struct.unpack("<3I", raw)
                check_span(offset, length, paths, "resource payload")
                check_span(paths + name, 1, index, "resource name")
                position = stream.tell()
                stream.seek(paths + name)
                raw_name = stream.read(min(limits.string_bytes, index - paths - name))
                _text(raw_name, "resource path")
                stream.seek(position)
            identity = {"resource_kind": resource_kind, "resource_count": count,
                        "paths_offset": paths, "index_offset": index}
        stream.seek(0)
        done = 0
        while block := stream.read(1 << 20):
            done += len(block)
            if done > limits.input_bytes:
                raise SourceError("CAPACITY", "Source grew beyond input limit")
            digest.update(block)
            budget.check(stage="hash", name=path.name, bytes_done=done, bytes_total=size)
        if before != stamp(stream) or path.stat().st_ino != before[1] or done != size:
            raise SourceError("INPUT_CHANGED", "Source changed while being read")
    return {"path": str(path), "bytes": size, "sha256": digest.hexdigest(), "identity": identity}


@dataclass(frozen=True)
class Tag:
    index: int
    datum: int
    group: int
    parents: tuple
    name: str
    address: int
    indexed: int

    @property
    def group_name(self):
        return self.group.to_bytes(4, "big").decode("ascii")


class CacheReader:
    """One bounded in-memory Xbox cache; all source opens remain read-only."""
    TAG_BASE = 0x803A6000

    def __init__(self, path, *, limits, cancel=None, progress=None):
        self.path = checked_path(path)
        self.limits = limits
        self.budget = Budget(limits.seconds, cancel, progress)
        digest = hashlib.sha256()
        with self.path.open("rb") as stream:
            before = stamp(stream)
            header = stream.read(2048)
            digest.update(header)
            self.header = cache_header(header, before[2], limits)
            if self.header["version"] != 5:
                raise SourceError("UNSUPPORTED_VERSION", "Tag decoding currently supports Xbox v5 only")
            data = bytearray(header)
            decoder = zlib.decompressobj()
            trailing = 0
            input_bytes = len(header)
            try:
                while block := stream.read(1 << 20):
                    input_bytes += len(block)
                    if input_bytes > limits.input_bytes:
                        raise SourceError("CAPACITY", "Compressed input exceeds byte limit")
                    digest.update(block)
                    self.budget.check(stage="inflate", name=self.path.name, expanded_bytes=len(data))
                    if not decoder.eof:
                        while block and not decoder.eof:
                            chunk = decoder.decompress(block, min(1 << 20, self.header["declared_bytes"] - len(data) + 1))
                            data.extend(chunk)
                            if len(data) > self.header["declared_bytes"]:
                                raise SourceError("CAPACITY", "Inflation exceeds declared cache size")
                            block = decoder.unused_data if decoder.eof else decoder.unconsumed_tail
                            self.budget.check()
                    if decoder.eof:
                        trailing += len(block)
                        if trailing > self.header["padding_bytes"] or any(block):
                            raise SourceError("INTEGRITY", "Unexpected compressed stream trailer")
            except zlib.error as error:
                raise SourceError("INTEGRITY", "Invalid compressed cache stream") from error
            if before != stamp(stream) or self.path.stat().st_ino != before[1]:
                raise SourceError("INPUT_CHANGED", "Cache changed while being decoded")
        if not decoder.eof or len(data) != self.header["declared_bytes"] or trailing != self.header["padding_bytes"]:
            raise SourceError("INTEGRITY", "Incomplete compressed cache stream")
        self.sha256 = digest.hexdigest()
        self.data = bytes(data)
        start, length = self.header["tag_offset"], self.header["tag_bytes"]
        self.regions = [(self.TAG_BASE, start, length)]
        table, scenario, _, count = struct.unpack_from("<4I", data, start)
        if data[start + 32:start + 36] != b"sgat" or not 0 < count <= min(65535, limits.tag_count):
            raise SourceError("INTEGRITY", "Invalid tag table header")
        raw_table = self.read(table, count * 32)
        if table < self.TAG_BASE + 36:
            raise SourceError("INTEGRITY", "Tag table overlaps its header")
        tags = []
        for index in range(count):
            self.budget.check()
            group, p1, p2, datum, name, address, indexed, _ = struct.unpack_from("<8I", raw_table, index * 32)
            if datum & 65535 != index or indexed not in (0, 1):
                raise SourceError("INTEGRITY", "Invalid tag identity/indexed flag")
            try:
                raw_group = group.to_bytes(4, "big")
                raw_group.decode("ascii")
                if any(value < 32 or value > 126 for value in raw_group):
                    raise UnicodeDecodeError("ascii", raw_group, 0, 4, "nonprinting class")
            except UnicodeDecodeError as error:
                raise SourceError("INTEGRITY", "Invalid tag class") from error
            tags.append(Tag(index, datum, group, (p1, p2), self.cstring(name), address, indexed))
        self.tags = tuple(tags)
        self._bsps = None
        self.scenario = self.tag(scenario)
        if self.scenario is None or self.scenario.group_name != "scnr":
            raise SourceError("INTEGRITY", "Scenario tag identity is invalid")

    def read(self, address, size):
        if size < 0 or address < 0 or address > 0xffffffff:
            raise SourceError("INTEGRITY", "Invalid virtual address")
        for base, offset, length in self.regions:
            relative = address - base
            if 0 <= relative <= length and size <= length - relative:
                return bytes(self.data[offset + relative:offset + relative + size])
        raise SourceError("INTEGRITY", "Virtual address escapes loaded source regions")

    def cstring(self, address):
        for base, offset, length in self.regions:
            relative = address - base
            if 0 <= relative < length:
                raw = self.data[offset + relative:offset + min(length, relative + self.limits.string_bytes)]
                return _text(raw, "tag path")
        raise SourceError("INTEGRITY", "Tag name address escapes loaded regions")

    def tag(self, datum):
        if datum == 0xffffffff:
            return None
        index = datum & 65535
        if index >= len(self.tags) or self.tags[index].datum != datum:
            raise SourceError("INTEGRITY", "Stale or invalid tag datum")
        return self.tags[index]

    def block(self, address, stride, *, maximum=None):
        count, pointer = struct.unpack("<iI", self.read(address, 8))
        ceiling = self.limits.block_count if maximum is None else min(maximum, self.limits.block_count)
        if stride <= 0 or not 0 <= count <= ceiling:
            raise SourceError("CAPACITY", "Reflexive exceeds element limit")
        if count:
            self.read(pointer, count * stride)
        return count, pointer

    def load_bsps(self):
        if self._bsps is not None:
            return list(self._bsps)
        count, pointer = self.block(self.scenario.address + 0x5a4, 32, maximum=64)
        loaded = []
        for index in range(count):
            self.budget.check()
            offset, size, base, _, group, _, _, datum = struct.unpack("<8I", self.read(pointer + index * 32, 32))
            check_span(offset, size, len(self.data), "BSP payload")
            if size < 24 or base + size > 0x100000000:
                raise SourceError("INTEGRITY", "Invalid BSP region")
            if any(base < b + n and b < base + size for b, _, n in self.regions):
                raise SourceError("INTEGRITY", "Overlapping source memory regions")
            if offset < 2048 or any(offset < o + n and o < offset + size for _, o, n in self.regions):
                raise SourceError("INTEGRITY", "Overlapping source file regions")
            tag = self.tag(datum)
            if tag is None or tag.group_name != "sbsp" or group != tag.group:
                raise SourceError("INTEGRITY", "Invalid BSP tag reference")
            self.regions.append((base, offset, size))
            address = struct.unpack_from("<I", self.data, offset)[0]
            self.read(address, 648)
            if self.data[offset + 20:offset + 24] != b"psbs":
                raise SourceError("INTEGRITY", "Invalid BSP compiled signature")
            loaded.append({"index": index, "tag": tag, "address": address, "base": base,
                           "file_offset": offset, "bytes": size,
                           "sha256": hashlib.sha256(self.data[offset:offset + size]).hexdigest()})
        self._bsps = tuple(loaded)
        return loaded

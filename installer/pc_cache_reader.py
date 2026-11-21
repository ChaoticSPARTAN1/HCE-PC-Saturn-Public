"""Bounded read-only retail-PC cache and virtual tag access."""
import hashlib
import struct

from .cache_reader import (Budget, CacheReader, SourceError, Tag, cache_header,
                           checked_path, stamp)


class PcCacheReader(CacheReader):
    """Reviewed v7 retail layout; no Custom Edition or Anniversary inference."""
    TAG_BASE = 0x40440000

    def __init__(self, path, *, limits, cancel=None, progress=None):
        self.path = checked_path(path)
        self.limits = limits
        self.budget = Budget(limits.seconds, cancel, progress)
        digest = hashlib.sha256()
        with self.path.open("rb") as stream:
            before = stamp(stream)
            header = stream.read(2048)
            self.header = cache_header(header, before[2], limits)
            if self.header["version"] != 7 or self.header["build"] != "01.00.00.0564":
                raise SourceError("UNSUPPORTED_EDITION", "Expected the reviewed retail PC cache build")
            data = bytearray(header)
            digest.update(header)
            while block := stream.read(1 << 20):
                self.budget.check(stage="read-pc-cache", bytes_done=len(data), bytes_total=before[2])
                if len(data) + len(block) > before[2]:
                    raise SourceError("INPUT_CHANGED", "Cache grew while being read")
                data.extend(block)
                digest.update(block)
            if len(data) != before[2] or before != stamp(stream) or self.path.stat().st_ino != before[1]:
                raise SourceError("INPUT_CHANGED", "Cache changed while being read")
        self.data = bytes(data)
        self.sha256 = digest.hexdigest()
        start, length = self.header["tag_offset"], self.header["tag_bytes"]
        self.regions = [(self.TAG_BASE, start, length)]
        table, scenario, _, count = struct.unpack_from("<4I", self.data, start)
        if self.data[start + 36:start + 40] != b"sgat" or not 0 < count <= min(65535, limits.tag_count):
            raise SourceError("INTEGRITY", "Invalid PC tag table header")
        if table < self.TAG_BASE + 40:
            raise SourceError("INTEGRITY", "PC tag table overlaps its header")
        raw = self.read(table, count * 32)
        tags = []
        for index in range(count):
            self.budget.check()
            group, p1, p2, datum, name, address, indexed, _ = struct.unpack_from("<8I", raw, index * 32)
            if datum & 65535 != index or indexed != 0:
                raise SourceError("INTEGRITY", "Unsupported PC tag identity or external-tag flag")
            if any(value < 32 or value > 126 for value in group.to_bytes(4, "big")):
                raise SourceError("INTEGRITY", "Invalid PC tag class")
            tags.append(Tag(index, datum, group, (p1, p2), self.cstring(name), address, indexed))
        self.tags = tuple(tags)
        self._bsps = None
        self.scenario = self.tag(scenario)
        if self.scenario is None or self.scenario.group_name != "scnr":
            raise SourceError("INTEGRITY", "Invalid PC scenario identity")

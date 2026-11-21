"""Bounded read-only disc inventory and private selected-file extraction."""
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct

from .cache_reader import Budget, ReadLimits, SourceError, checked_path, inspect_source
from .source_catalog import MAPS

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"
XBOX_CACHES = tuple(name + ".map" for name, edition in MAPS if edition == "xbox") + ("ui.map",)


@dataclass(frozen=True)
class DiscLimits:
    image_bytes: int = 16 << 30
    directory_bytes: int = 1 << 20
    entries: int = 100000
    depth: int = 32
    file_bytes: int = 512 << 20
    output_bytes: int = 2 << 30
    seconds: float = 600.0

    def __post_init__(self):
        integers = (self.image_bytes, self.directory_bytes, self.entries, self.depth,
                    self.file_bytes, self.output_bytes)
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for v in integers):
            raise SourceError("INVALID_ARGUMENT", "Disc limits must be positive integers")
        if self.image_bytes > 64 << 30 or self.directory_bytes > 16 << 20 or self.entries > 1000000 or self.depth > 128 or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("CAPACITY", "Disc limits exceed the supported bounds")


def _regular(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or path.is_symlink() or getattr(info, "st_file_attributes", 0) & 0x400:
        raise SourceError("INVALID_ARGUMENT", "Image must be a regular non-reparse file")
    return info


def _stable(before, after):
    return (before.st_size, before.st_mtime_ns, before.st_ino, before.st_dev) == (
        after.st_size, after.st_mtime_ns, after.st_ino, after.st_dev)


def _hash(stream, size, budget):
    stream.seek(0)
    hasher = hashlib.sha256()
    done = 0
    while done < size:
        budget.check(stage="hash-disc", bytes_done=done, bytes_total=size)
        block = stream.read(min(1 << 20, size - done))
        if not block:
            raise SourceError("INTEGRITY", "Image ended during hashing")
        hasher.update(block)
        done += len(block)
    return hasher.hexdigest()


def _extent(stream, image_size, offset, count):
    if offset < 0 or count < 0 or offset > image_size or count > image_size - offset:
        raise SourceError("INTEGRITY", "Disc extent is outside the image")
    stream.seek(offset)
    data = stream.read(count)
    if len(data) != count:
        raise SourceError("INTEGRITY", "Disc extent is truncated")
    return data


def _inventory(stream, image_size, limits, budget):
    volume = _extent(stream, image_size, 32 * SECTOR, SECTOR)
    if volume[:20] != MAGIC or volume[-20:] != MAGIC:
        raise SourceError("UNSUPPORTED_EDITION", "Expected an XDVDFS game-partition image")
    root_sector, root_bytes = struct.unpack_from("<II", volume, 20)
    pending = [("", root_sector * SECTOR, root_bytes, 0)]
    directories = set()
    paths = set()
    files = {}
    count = 0
    while pending:
        prefix, offset, length, depth = pending.pop()
        budget.check(stage="inventory-disc", entries=count)
        if depth > limits.depth or length <= 0 or length > limits.directory_bytes:
            raise SourceError("CAPACITY", "Directory exceeds depth or size limits")
        if (offset, length) in directories:
            raise SourceError("INTEGRITY", "Directory graph contains a cycle or alias")
        directories.add((offset, length))
        data = _extent(stream, image_size, offset, length)
        nodes, visited, occupied = [0], set(), []
        while nodes:
            at = nodes.pop()
            budget.check(stage="inventory-disc", entries=count)
            if at in visited or at & 3 or at + 14 > len(data):
                raise SourceError("INTEGRITY", "Invalid directory-tree pointer")
            visited.add(at)
            left, right, sector, size, attributes, name_size = struct.unpack_from("<HHIIBB", data, at)
            end = at + 14 + name_size
            if not name_size or end > len(data) or any(at < b and end > a for a, b in occupied):
                raise SourceError("INTEGRITY", "Directory entry is truncated or overlaps")
            occupied.append((at, end))
            try:
                name = data[at + 14:end].decode("ascii")
            except UnicodeDecodeError as error:
                raise SourceError("UNSUPPORTED_EDITION", "Non-ASCII disc names are not supported") from error
            if name in (".", "..") or name[-1] in (" ", ".") or re.search(r'[\x00-\x1f<>:"/\\|?*]', name):
                raise SourceError("INTEGRITY", "Unsafe disc filename")
            relative = prefix + name
            key = relative.casefold()
            if key in paths:
                raise SourceError("INTEGRITY", "Duplicate or case-colliding disc path")
            paths.add(key)
            count += 1
            if count > limits.entries:
                raise SourceError("CAPACITY", "Disc entry count exceeds limit")
            start = sector * SECTOR
            if start > image_size or size > image_size - start:
                raise SourceError("INTEGRITY", "File or directory extent escapes the image")
            if attributes & 0x10:
                if size:
                    pending.append((relative + "/", start, size, depth + 1))
            else:
                files[key] = {"path": relative, "offset": start, "bytes": size}
            if right:
                nodes.append(right * 4)
            if left:
                nodes.append(left * 4)
    return files


def inventory_disc(image, *, limits=DiscLimits(), cancel=None, progress=None):
    image = Path(image)
    before = _regular(image)
    if before.st_size > limits.image_bytes:
        raise SourceError("CAPACITY", "Image exceeds input-size limit")
    budget = Budget(limits.seconds, cancel, progress)
    with image.open("rb") as stream:
        files = _inventory(stream, before.st_size, limits, budget)
    if not _stable(before, _regular(image)):
        raise SourceError("INTEGRITY", "Image changed during inventory")
    return files


def _private_output(output):
    root = Path(__file__).resolve().parents[1]
    target = Path(output).absolute()
    if not target.is_relative_to(root):
        raise SourceError("INVALID_ARGUMENT", "Extraction output must be inside the project")
    resolved = target.resolve()
    if not any(resolved.is_relative_to(root / folder) for folder in (".private", "build")):
        raise SourceError("INVALID_ARGUMENT", "Extraction output must stay in private project output")
    cursor = target
    while cursor != root:
        if cursor.exists() and (cursor.is_symlink() or getattr(cursor.stat(), "st_file_attributes", 0) & 0x400):
            raise SourceError("INVALID_ARGUMENT", "Output reparse points are not accepted")
        cursor = cursor.parent
    if target.exists():
        raise SourceError("INTEGRITY", "Extraction output already exists")
    return target


def extract_xbox_executable(image, output, *, expected_image_sha256, limits=DiscLimits(),
                            cancel=None, progress=None):
    """Extract root default.xbe from the same verified image used for map selection."""
    if not isinstance(expected_image_sha256, str) or not re.fullmatch("[0-9a-f]{64}", expected_image_sha256):
        raise SourceError("INVALID_ARGUMENT", "The checked Xbox image hash is required")
    image = checked_path(image)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    before = _regular(image)
    if before.st_size > limits.image_bytes:
        raise SourceError("CAPACITY", "Image exceeds input-size limit")
    budget = Budget(limits.seconds, cancel, progress)
    with image.open("rb") as stream:
        if _hash(stream, before.st_size, budget) != expected_image_sha256:
            raise SourceError("INTEGRITY", "Original image differs from the checked Xbox backup")
        entry = _inventory(stream, before.st_size, limits, budget).get("default.xbe")
        if entry is None:
            raise SourceError("MISSING_SOURCE", "Original image has no root default.xbe")
        if not 0x178 <= entry["bytes"] <= min(limits.file_bytes, limits.output_bytes, 32 << 20):
            raise SourceError("CAPACITY", "Executable exceeds private extraction bounds")
        payload = _extent(stream, before.st_size, entry["offset"], entry["bytes"])
        if payload[:4] != b"XBEH":
            raise SourceError("UNSUPPORTED_EDITION", "Original executable header is unsupported")
        if _hash(stream, before.st_size, budget) != expected_image_sha256 or not _stable(before, _regular(image)):
            raise SourceError("INTEGRITY", "Original image changed during executable extraction")
    target.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256(payload).hexdigest()
    with staging.open("xb") as stream:
        stream.write(payload)
        stream.flush()
        os.fsync(stream.fileno())
    if staging.stat().st_size != entry["bytes"] or hashlib.sha256(staging.read_bytes()).hexdigest() != digest:
        raise SourceError("INTEGRITY", "Executable extraction readback differs")
    budget.check(stage="verify-executable")
    _private_output(target)
    staging.rename(target)
    return {"image_sha256": expected_image_sha256, "bytes": entry["bytes"],
            "offset": entry["offset"], "sha256": digest}


def extract_xbox_maps(image, output, *, limits=DiscLimits(), expected_image_sha256=None,
                      expected_map_hashes=None, cancel=None, progress=None):
    image = Path(image)
    target = _private_output(output)
    before = _regular(image)
    if before.st_size > limits.image_bytes:
        raise SourceError("CAPACITY", "Image exceeds input-size limit")
    expected_map_hashes = expected_map_hashes or {}
    supplied = list(expected_map_hashes.values()) + ([expected_image_sha256] if expected_image_sha256 else [])
    if any(not isinstance(value, str) or not re.fullmatch("[0-9a-f]{64}", value) for value in supplied):
        raise SourceError("INVALID_ARGUMENT", "Expected hashes must be lowercase SHA-256")
    budget = Budget(limits.seconds, cancel, progress)
    records = []
    with image.open("rb") as stream:
        image_hash = _hash(stream, before.st_size, budget)
        if expected_image_sha256 and image_hash != expected_image_sha256:
            raise SourceError("INTEGRITY", "Original image hash does not match")
        files = _inventory(stream, before.st_size, limits, budget)
        selected = []
        total = 0
        for name in XBOX_CACHES:
            key = "maps/" + name
            if key not in files:
                raise SourceError("MISSING_SOURCE", "Original image is missing " + key)
            record = files[key]
            total += record["bytes"]
            if not 0 < record["bytes"] <= limits.file_bytes or total > limits.output_bytes:
                raise SourceError("CAPACITY", "Selected caches exceed extraction limits")
            selected.append((name, record))
        target.mkdir(parents=True, exist_ok=False)
        for number, (name, record) in enumerate(selected):
            budget.check(stage="extract-disc", source=name, files_done=number, files_total=len(selected))
            stream.seek(record["offset"])
            remaining = record["bytes"]
            destination = target / name
            with destination.open("xb") as result:
                while remaining:
                    budget.check(stage="extract-disc", source=name)
                    block = stream.read(min(1 << 20, remaining))
                    if not block:
                        raise SourceError("INTEGRITY", "Selected cache is truncated")
                    result.write(block)
                    remaining -= len(block)
            checked = inspect_source(destination,
                                     limits=ReadLimits(input_bytes=limits.file_bytes,
                                                       seconds=min(limits.seconds, 120.0)),
                                     cancel=cancel, progress=lambda event: budget.check(**event))
            identity = checked["identity"]
            if identity["version"] != 5 or identity["name"] + ".map" != name or identity["build"] != "01.10.12.2276" or identity["kind"] != (2 if name == "ui.map" else 1):
                raise SourceError("UNSUPPORTED_EDITION", "Extracted cache identity is unsupported")
            if name in expected_map_hashes and checked["sha256"] != expected_map_hashes[name]:
                raise SourceError("INTEGRITY", "Extracted cache differs from expected hash")
            records.append({**record, "output": name, "sha256": checked["sha256"]})
        if _hash(stream, before.st_size, budget) != image_hash or not _stable(before, _regular(image)):
            raise SourceError("INTEGRITY", "Original image changed during extraction")
    manifest = {"schema": "owned-xbox-extraction-v1", "status": "VERIFIED_EXTRACTION",
                "image_sha256": image_hash, "image_bytes": before.st_size,
                "partition_offset": 0, "files": records,
                "extractor_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                "scope": "13 multiplayer caches plus UI only; no executables or campaign caches"}
    budget.check(stage="complete-extraction", files_done=len(records), files_total=len(records))
    temporary = target / "EXTRACTION.partial.json"
    with temporary.open("x", encoding="utf-8", newline="\n") as result:
        json.dump(manifest, result, indent=2, sort_keys=True)
        result.write("\n")
        result.flush()
        os.fsync(result.fileno())
    temporary.replace(target / "EXTRACTION.json")
    return manifest

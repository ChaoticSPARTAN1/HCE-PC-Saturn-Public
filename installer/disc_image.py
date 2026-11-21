"""Build a deterministic private Saturn data track from hash-bound inputs."""

from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

from .cache_reader import Budget, SourceError, checked_path, stamp
from .xiso import _private_output

SECTOR = 2048
ISO_NAME = re.compile(r"[A-Z0-9_]{1,8}\.[A-Z0-9_]{1,3}")
EPOCH = 1794268800
SHORT_DATE = bytes((126, 11, 10, 0, 0, 0, 0))
LONG_DATE = b"2026111000000000\0"


@dataclass(frozen=True)
class DiscFile:
    path: Path
    sha256: str
    bytes: int


def _copy_file(record, destination, budget):
    source = checked_path(record.path)
    digest = hashlib.sha256()
    with source.open("rb") as incoming, destination.open("xb") as output:
        initial = stamp(incoming)
        if initial[2] != record.bytes:
            raise SourceError("INTEGRITY", "Disc source file length changed")
        remaining = record.bytes
        while remaining:
            budget.check()
            chunk = incoming.read(min(remaining, 1 << 20))
            if not chunk:
                raise SourceError("INTEGRITY", "Disc source file ended early")
            remaining -= len(chunk)
            digest.update(chunk)
            output.write(chunk)
        output.flush()
        os.fsync(output.fileno())
        if stamp(incoming) != initial or digest.hexdigest() != record.sha256:
            raise SourceError("INTEGRITY", "Disc source file identity changed")
    os.utime(destination, (EPOCH, EPOCH))


def _both32(data, offset):
    little = int.from_bytes(data[offset:offset + 4], "little")
    big = int.from_bytes(data[offset + 4:offset + 8], "big")
    if little != big:
        raise SourceError("INTEGRITY", "ISO duplicate-endian field differs")
    return little


def _normalize_and_verify(path, files, product, limit, budget):
    image_bytes = path.stat().st_size
    if image_bytes < 20 * SECTOR or image_bytes > limit or image_bytes % SECTOR:
        raise SourceError("CAPACITY", "ISO data track exceeds its bound or sector layout")
    with path.open("r+b") as image:
        boot = image.read(48)
        if boot[:16] != b"SEGA SEGASATURN " or boot[32:42].rstrip() != product:
            raise SourceError("INTEGRITY", "Saturn boot identity differs from the recipe")
        image.seek(16 * SECTOR)
        pvd = bytearray(image.read(SECTOR))
        if pvd[:7] != b"\x01CD001\x01" or _both32(pvd, 80) * SECTOR != image_bytes:
            raise SourceError("INTEGRITY", "Unexpected ISO primary volume descriptor")
        root = _both32(pvd, 158) * SECTOR
        root_bytes = _both32(pvd, 166)
        if root < 19 * SECTOR or not 0 < root_bytes <= 1 << 20 or root + root_bytes > image_bytes:
            raise SourceError("INTEGRITY", "ISO root directory escaped the data track")
        image.seek(root)
        directory = bytearray(image.read(root_bytes))
        positions = {}
        cursor = 0
        while cursor < root_bytes:
            length = directory[cursor]
            if not length:
                cursor = ((cursor // SECTOR) + 1) * SECTOR
                continue
            if length < 34 or cursor + length > root_bytes or cursor % SECTOR + length > SECTOR:
                raise SourceError("INTEGRITY", "Invalid ISO root entry")
            record = directory[cursor:cursor + length]
            name_length = record[32]
            if not 0 < name_length <= length - 33:
                raise SourceError("INTEGRITY", "Invalid ISO root name length")
            name = bytes(record[33:33 + name_length])
            directory[cursor + 18:cursor + 25] = SHORT_DATE
            cursor += length
            if name in (b"\0", b"\1"):
                continue
            try:
                name = name.decode("ascii").removesuffix(";1")
            except UnicodeDecodeError as error:
                raise SourceError("INTEGRITY", "Invalid ISO filename") from error
            if name not in files or name in positions or record[25] & 0x82:
                raise SourceError("INTEGRITY", "Unexpected, duplicate or non-contiguous disc file")
            offset, count = _both32(record, 2) * SECTOR, _both32(record, 10)
            if count != files[name].bytes or offset < root + root_bytes or offset + count > image_bytes:
                raise SourceError("INTEGRITY", "ISO file extent differs from its recipe")
            positions[name] = (offset, count)
        if set(positions) != set(files):
            raise SourceError("INTEGRITY", "ISO file inventory is incomplete")
        ranges = sorted(positions.values())
        if any(a + count > b for (a, count), (b, _) in zip(ranges, ranges[1:])):
            raise SourceError("INTEGRITY", "ISO payload extents overlap")
        for name, (offset, count) in positions.items():
            budget.check(stage="verify-disc-file", source=name)
            image.seek(offset)
            digest = hashlib.sha256()
            remaining = count
            while remaining:
                budget.check()
                block = image.read(min(remaining, 1 << 20))
                if not block:
                    raise SourceError("INTEGRITY", "ISO payload ended early")
                remaining -= len(block)
                digest.update(block)
            if digest.hexdigest() != files[name].sha256:
                raise SourceError("INTEGRITY", "ISO payload readback differs")
        image.seek(18 * SECTOR)
        if image.read(4) != b"MKI ":
            raise SourceError("INTEGRITY", "Unexpected image-builder metadata layout")
        image.seek(18 * SECTOR)
        image.write(bytes(SECTOR))
        for offset in (813, 830, 864):
            pvd[offset:offset + 17] = LONG_DATE
        pvd[847:864] = b"0000000000000000\0"
        pvd[174:181] = SHORT_DATE
        image.seek(16 * SECTOR)
        image.write(pvd)
        image.seek(root)
        image.write(directory)
        image.flush()
        os.fsync(image.fileno())
    return image_bytes


def build_saturn_data_track(*, output, mkisofs, boot_template, files, product, title,
                            limit, cancel=None, progress=None):
    """Promote a CUE/BIN pair only after exact ISO extent and payload verification."""
    if (not isinstance(files, dict) or "0.BIN" not in files or "NOTICES.TXT" not in files or
        len(files) > 128 or not 20 * SECTOR <= limit <= 0x7ffff800):
        raise SourceError("INVALID_ARGUMENT", "Invalid Saturn data-track recipe")
    if not re.fullmatch(r"[A-Z0-9]{1,10}", product) or not re.fullmatch(r"[A-Z0-9 +_-]{1,64}", title):
        raise SourceError("INVALID_ARGUMENT", "Invalid Saturn product or title")
    for name, record in files.items():
        if (not ISO_NAME.fullmatch(name) or not isinstance(record, DiscFile) or
            not 0 < record.bytes <= limit or not re.fullmatch(r"[0-9a-f]{64}", record.sha256)):
            raise SourceError("INVALID_ARGUMENT", "Invalid hash-bound disc file")
    if sum(((f.bytes + SECTOR - 1) // SECTOR) * SECTOR for f in files.values()) > limit:
        raise SourceError("CAPACITY", "Disc payloads exceed the data-track limit")

    mkisofs = checked_path(mkisofs)
    template = checked_path(boot_template)
    if not 0x100 <= template.stat().st_size <= 16 * SECTOR:
        raise SourceError("INTEGRITY", "Invalid Saturn boot template length")
    boot = bytearray(template.read_bytes())
    for offset, length, value in ((0x10, 16, b"HOMEBREW"), (0x20, 10, product.encode()),
                                  (0x2a, 6, b"V0.001"), (0x30, 8, b"20261110"),
                                  (0x60, 112, title.encode())):
        boot[offset:offset + length] = value.ljust(length, b" ")

    budget = Budget(900, cancel, progress)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    data = staging / "cd"
    staging.mkdir(parents=True, exist_ok=False)
    data.mkdir()
    for name in sorted(files):
        budget.check(stage="stage-disc-file", source=name)
        _copy_file(files[name], data / name, budget)
    os.utime(data, (EPOCH, EPOCH))
    (staging / "IP.BIN").write_bytes(boot)
    image = staging / "game.bin"
    args = [mkisofs, "-quiet", "-sysid", "SEGA SATURN", "-volid", product,
            "-volset", product, "-publisher", "HOMEBREW", "-preparer", "HOMEBREW",
            "-appid", title, "-sectype", "data", "-generic-boot", staging / "IP.BIN", "-o", image, data]
    with (staging / "mkisofs.log").open("xb") as log:
        with subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT) as worker:
            try:
                while True:
                    budget.check(stage="assemble-disc")
                    try:
                        code = worker.wait(timeout=0.25)
                        break
                    except subprocess.TimeoutExpired:
                        continue
            except BaseException:
                worker.kill()
                raise
    if code:
        raise SourceError("INTEGRITY", "The Saturn image builder failed")
    size = _normalize_and_verify(image, files, product.encode(), limit, budget)
    cue = staging / "game.cue"
    cue.write_bytes(b'FILE "game.bin" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n')
    digest = hashlib.sha256()
    with image.open("rb") as stream:
        while block := stream.read(1 << 20):
            budget.check()
            digest.update(block)
    result = {"schema": "saturn-data-track-v1", "product": product, "bytes": size,
              "bin_sha256": digest.hexdigest(), "cue_sha256": hashlib.sha256(cue.read_bytes()).hexdigest(),
              "files": {name: {"sha256": record.sha256, "bytes": record.bytes} for name, record in sorted(files.items())}}
    (staging / "DISC_BUILD.json").write_text(json.dumps(result, sort_keys=True, indent=2) + "\n", encoding="utf-8")
    budget.check()
    _private_output(target)
    staging.rename(target)
    return result

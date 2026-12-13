"""Prepare a private, deterministic source-only installer and developer export archive."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import sys
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from installer.cache_reader import SourceError, checked_path
from installer.xiso import _private_output


EXACT_FILES = (
    ".gitignore",
    "CMakeLists.txt",
    "IMPLEMENTATION-STATUS.md",
    "OPEN-CE-QUALITY-GOAL.md",
    "INSTALLER.cmd",
    "INSTALLER-README.md",
    "INSTALLER-SETUP.md",
    "NOTICES.md",
    "README.md",
    "STUB-COVERAGE.md",
    "WINDOWS-TESTING.md",
    "requirements-installer-win-x64.txt",
    "installer/layout-manifest.json",
    "target/saturn/THIRD-PARTY-NOTICES.txt",
    "tools/audit_owned_inputs.py",
    "tools/build_saturn_proof.py",
    "tools/build_saturn_render_scene.py",
    "tools/build_saturn_retail_menu.py",
    "tools/deploy_sd.py",
    "tools/measure_source_residency.py",
    "tools/package_installer_source.py",
    "tools/render_controller_diagrams.py",
)
BINARY_FILES = (
    "assets/ui/controller-mk80116-standard-pad.png",
    "assets/ui/controller-mk80117-3d-pad.png",
    "assets/ui/saturn-monogram.png",
)
SOURCE_FOLDERS = (
    ("installer", "*.py"),
    ("include/hc", "*.h"),
    ("src", "*.c"),
    ("src", "*.h"),
    ("target/saturn", "*.c"),
    ("target/saturn", "*.h"),
    ("tests", "*.c"),
    ("tests", "*.h"),
    ("tests", "*.py"),
)
DIAGNOSTIC_ONLY = {
    "target/saturn/clip_diagnostic.c",
    "target/saturn/geometry_benchmark.c",
    "target/saturn/mesh_diagnostic.c",
    "target/saturn/vehicle_lod_probe.c",
    "target/saturn/triangle_winding_probe.c",
    "target/saturn/vdp1_diagnostic.c",
}
_FORBIDDEN_WORDS = (
    b"Clau" + b"de",
    b"Code" + b"x",
    b"Chat" + b"GPT",
    b"Anth" + b"ropic",
    b"Open" + b"AI",
    b"Gemi" + b"ni",
    b"Anti" + b"gravity",
    b"Copi" + b"lot",
    b"Kev" + b"in",
    b"Bog" + b"gs",
    b"weekly " + b"allowance",
    b"private " + b"handoff",
)
_SECRET_PATTERNS = (
    b"sk-[A-Za-z0-9]{16,}",
    b"gh[po]_[A-Za-z0-9]{20,}",
    b"github_" + b"pat_[A-Za-z0-9_]{20,}",
    b"AIza[0-9A-Za-z_-]{20,}",
    b"AKIA[0-9A-Z]{16}",
    b"BEGIN [A-Z ]*PRIVATE KEY",
)
PATH_OR_PROVENANCE = re.compile(
    b"(?:[A-Za-z]:[\\\\/](?:Users|" + b"Clau" + b"deProjects)[\\\\/]|"
    b"/(?:home|Users)/[^/\\s]+/|"
    b"[Kk]:[\\\\/]SA" + b"ROO|"
    b"d5c8" + b"f588|"
    + b"|".join(b"\\b" + w + b"\\b" for w in _FORBIDDEN_WORDS)
    + b"|"
    + b"|".join(_SECRET_PATTERNS)
    + b")",
    re.IGNORECASE,
)
_PNG_SIG = b"\x89PNG\r\n\x1a\n"
_PNG_SAFE_CHUNKS = frozenset((b"IHDR", b"IDAT", b"IEND", b"PLTE", b"tRNS", b"sRGB", b"gAMA", b"pHYs", b"cHRM"))


def _validate_binary_png(name: str, data: bytes) -> None:
    if not data.startswith(_PNG_SIG) or len(data) > 2 << 20:
        raise SourceError("INTEGRITY", f"Binary asset fails PNG signature or size limit: {name}")
    pos = len(_PNG_SIG)
    while pos + 8 <= len(data):
        length = struct.unpack_from(">I", data, pos)[0]
        ctype = data[pos + 4 : pos + 8]
        payload = data[pos + 8 : pos + 8 + length]
        if ctype not in _PNG_SAFE_CHUNKS:
            raise SourceError("INTEGRITY", f"PNG contains unexpected ancillary chunk {ctype!r}: {name}")
        if PATH_OR_PROVENANCE.search(payload):
            raise SourceError("INTEGRITY", f"PNG payload matches privacy filter: {name}")
        pos += 12 + length


def collect_sources():
    names = set(EXACT_FILES)
    for folder, pattern in SOURCE_FOLDERS:
        names.update(path.relative_to(ROOT).as_posix() for path in (ROOT / folder).glob(pattern))
    files = {}
    for name in sorted(names - DIAGNOSTIC_ONLY):
        source = "INSTALLER-README.md" if name == "README.md" else name
        path = checked_path(ROOT / source)
        if not 0 < path.stat().st_size <= 1 << 20:
            raise SourceError("CAPACITY", f"Installer source size is out of bounds: {name}")
        with path.open("rb") as stream:
            data = stream.read((1 << 20) + 1)
        if len(data) > 1 << 20 or b"\0" in data or PATH_OR_PROVENANCE.search(data):
            raise SourceError("INTEGRITY", f"Installer source contains unexpected bytes: {name}")
        try:
            data.decode("utf-8")
        except UnicodeDecodeError as error:
            raise SourceError("INTEGRITY", f"Installer source is not UTF-8: {name}") from error
        files[name] = data
    for name in sorted(BINARY_FILES):
        path = checked_path(ROOT / name)
        data = path.read_bytes()
        _validate_binary_png(name, data)
        files[name] = data
    return files


def package_installer_source(output):
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name + ".partial"))
    if target.suffix.lower() != ".zip":
        raise SourceError("INVALID_ARGUMENT", "Choose a new private ZIP path.")
    files = collect_sources()
    manifest = {name: {"sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data)}
                for name, data in files.items()}
    files["SOURCE-MANIFEST.json"] = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode()
    stage.parent.mkdir(parents=True, exist_ok=True)
    with ZipFile(stage, "x") as archive:
        for name, data in files.items():
            member = ZipInfo(name, (2026, 11, 26, 0, 0, 0))
            member.external_attr = 0o100644 << 16
            archive.writestr(member, data, compress_type=ZIP_DEFLATED, compresslevel=9)
    with ZipFile(stage) as archive:
        if archive.namelist() != list(files) or any(archive.read(name) != data for name, data in files.items()):
            raise SourceError("INTEGRITY", "Installer source archive readback differs.")
    _private_output(target)
    stage.rename(target)
    return hashlib.sha256(target.read_bytes()).hexdigest()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    try:
        print(package_installer_source(parser.parse_args().output))
    except SourceError as error:
        sys.exit(f"{error.code}: {error}")

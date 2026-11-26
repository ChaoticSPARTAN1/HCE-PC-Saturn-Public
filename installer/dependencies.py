"""Load and verify locally selected build dependencies."""

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
from uuid import uuid4

from .cache_reader import SourceError, checked_path
from tools.build_saturn_proof import PIN


WORLD_PATHS = ("definitions_root", "layout_manifest", "palette")
SETUP_PATHS = (*WORLD_PATHS, "decoder_receipt", "saturn_toolchain")


def _blender_version(path):
    return tuple(int(part) for part in re.findall(r"\d+", path.parent.name))


def _verify_blender(path):
    try:
        checked = checked_path(path)
    except SourceError as error:
        if error.code == "MISSING_SOURCE":
            raise SourceError("MISSING_DEPENDENCY", "The selected Blender executable is missing. Open Build setup.") from error
        raise
    if (os.name == "nt" and checked.suffix.lower() != ".exe") or not os.access(checked, os.X_OK):
        raise SourceError("MISSING_DEPENDENCY", "The selected Blender path is not a valid executable. Open Build setup.")
    return checked


def find_blender():
    """Return a verified local Blender executable from PATH or standard install folders."""
    candidates = []
    from_path = shutil.which("blender")
    if from_path:
        candidates.append(Path(from_path))
    roots = []
    for env_key in ("ProgramFiles", "ProgramW6432"):
        value = os.environ.get(env_key)
        if value:
            root = Path(value) / "Blender Foundation"
            if root not in roots:
                roots.append(root)
    for root in roots:
        if not root.is_dir():
            continue
        try:
            matches = sorted(
                root.glob("Blender */blender.exe"),
                key=lambda item: (_blender_version(item), item.parent.name),
                reverse=True,
            )
        except OSError:
            continue
        candidates.extend(matches)
    for candidate in candidates:
        try:
            return str(_verify_blender(candidate))
        except SourceError:
            continue
    return None


def _configuration(path, description):
    try:
        path = checked_path(path)
        with path.open("rb") as stream:
            payload = stream.read(65537)
        if len(payload) > 65536:
            raise ValueError()
        result = json.loads(payload)
        if not isinstance(result, dict):
            raise ValueError()
        return result
    except SourceError as error:
        if error.code == "MISSING_SOURCE":
            raise SourceError("MISSING_DEPENDENCY", f"{description} is missing. Open Build setup.") from error
        raise
    except (OSError, ValueError) as error:
        raise SourceError("INTEGRITY", f"{description} could not be read.") from error


def world_dependencies(project):
    result = _configuration(project / ".private/installer/dependencies.json", "World converter setup")
    if result.get("schema") != 1 or not all(isinstance(result.get(key), str) and result[key] for key in WORLD_PATHS):
        raise SourceError("INTEGRITY", "World converter setup is incomplete. Open Build setup.")
    reader = result.setdefault("layout_reader", None)
    if reader is not None and not isinstance(reader, str):
        raise SourceError("INTEGRITY", "The layout reader selection could not be read.")
    blender = result.setdefault("blender", None)
    if blender is not None and not isinstance(blender, str):
        raise SourceError("INTEGRITY", "The Blender executable selection could not be read.")
    return result


def blender_executable(project, config=None):
    """Return the verified optional Blender executable path, or None if not available."""
    if config is None:
        config_path = project / ".private/installer/dependencies.json"
        config = world_dependencies(project) if config_path.is_file() else {}
    configured = config.get("blender")
    if configured:
        return _verify_blender(configured)
    detected = find_blender()
    return Path(detected) if detected else None


def decoder_tools(project, config):
    receipt = config.get("decoder_receipt", project / ".private/toolchain/audio-decoder-tools.json")
    return _configuration(receipt, "Audio decoder receipt")


def saturn_toolchain(project):
    config_path = project / ".private/installer/dependencies.json"
    config = world_dependencies(project) if config_path.is_file() else {}
    path = Path(config.get("saturn_toolchain", project / ".private/deps/joengine"))
    return _verify_saturn_toolchain(path, PIN)


def _verify_saturn_toolchain(path, pin):
    compiler = path / "Compiler/WINDOWS/bin/sh-elf-gcc.exe"
    if not path.is_dir() or not compiler.is_file():
        raise SourceError("MISSING_DEPENDENCY", "The Windows Saturn toolchain is missing. Open Build setup.")
    path = path.resolve(strict=True)
    flags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}

    def git(*args):
        try:
            return subprocess.run(["git", "--no-replace-objects", "-C", path, *args], check=False,
                                  capture_output=True, timeout=30, creationflags=flags, env=env)
        except (OSError, subprocess.TimeoutExpired) as error:
            raise SourceError("MISSING_DEPENDENCY", "Git could not verify the Saturn toolchain.") from error

    revision = git("rev-parse", "--verify", "HEAD")
    if revision.returncode or revision.stdout.strip() != pin.encode("ascii"):
        raise SourceError("INTEGRITY", "The Saturn toolchain revision differs from the reviewed pin.")
    scope = ("jo_engine", "Compiler/COMMON", "Compiler/WINDOWS")
    tree = git("ls-tree", "-r", "-z", pin, "--", *scope)
    if tree.returncode or not tree.stdout:
        raise SourceError("INTEGRITY", "The reviewed Saturn toolchain file list could not be read.")
    expected = {}
    for record in tree.stdout.rstrip(b"\0").split(b"\0"):
        metadata, name = record.split(b"\t", 1)
        mode, kind, digest = metadata.split()
        if mode not in (b"100644", b"100755") or kind != b"blob":
            raise SourceError("INTEGRITY", "The reviewed Saturn toolchain contains an unsupported input.")
        expected[name.decode("utf-8")] = digest.decode("ascii")

    def blob_hash(data):
        framed = hashlib.sha1(b"blob " + str(len(data)).encode("ascii") + b"\0", usedforsecurity=False)
        framed.update(data)
        return framed.hexdigest()

    seen = set()
    for directory in scope:
        for base, dirs, files in os.walk(path / directory):
            for name in (*dirs, *files):
                entry = Path(base) / name
                info = entry.lstat()
                if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                    raise SourceError("UNSAFE_PATH", "The Saturn toolchain contains a redirected path.")
            for name in files:
                entry = checked_path(Path(base) / name)
                relative = entry.relative_to(path).as_posix()
                if relative not in expected:
                    raise SourceError("INTEGRITY", "The Saturn toolchain contains an unexpected file.")
                with entry.open("rb") as stream:
                    data = stream.read((64 << 20) + 1)
                if len(data) > 64 << 20:
                    raise SourceError("CAPACITY", "A Saturn toolchain input exceeds the verification limit.")
                digest = expected[relative]
                if blob_hash(data) != digest and (b"\0" in data or blob_hash(data.replace(b"\r\n", b"\n")) != digest):
                    raise SourceError("INTEGRITY", "A Saturn toolchain file differs from its reviewed contents.")
                seen.add(relative)
    if seen != expected.keys():
        raise SourceError("INTEGRITY", "The Saturn toolchain is missing a reviewed file.")
    return path


def save_dependencies(project, selection):
    """Verify the selections before atomically replacing the private setup."""
    from .audio_decode import AudioDecoder
    from .source_bitmaps import load_palette
    from .source_world import load_layouts

    if not all(selection.get(key) for key in SETUP_PATHS):
        raise SourceError("MISSING_DEPENDENCY", "Choose each build dependency.")
    config = {"schema": 1, **{key: str(Path(selection[key]).absolute()) for key in SETUP_PATHS}}
    reader = selection.get("layout_reader")
    config["layout_reader"] = str(Path(reader).absolute()) if reader else None
    blender = selection.get("blender")
    if isinstance(blender, str):
        blender = blender.strip()
    elif blender is not None:
        raise SourceError("INTEGRITY", "The Blender executable selection could not be read.")
    config["blender"] = str(_verify_blender(blender)) if blender else None
    load_layouts(reader_path=config["layout_reader"], definition_root=config["definitions_root"],
                 manifest_path=config["layout_manifest"])
    load_palette(config["palette"])
    with AudioDecoder(decoder_tools(project, config), work_root=project / ".private/build/audio-decode"):
        pass
    _verify_saturn_toolchain(Path(config["saturn_toolchain"]), PIN)

    project = project.resolve(strict=True)
    target = project / ".private/installer/dependencies.json"
    for path in (target, target.parent, target.parent.parent):
        try:
            info = path.lstat()
        except FileNotFoundError:
            continue
        if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise SourceError("UNSAFE_PATH", "Build setup must stay inside the private project directory.")
    target.parent.mkdir(parents=True, exist_ok=True)
    pending = target.with_name(f".{target.name}.{uuid4().hex}.partial")
    try:
        with pending.open("x", encoding="utf-8", newline="\n") as stream:
            json.dump(config, stream, indent=2, sort_keys=True)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        pending.replace(target)
    finally:
        pending.unlink(missing_ok=True)

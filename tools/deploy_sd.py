"""Stage verified project disc images without changing system files."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

PROJECT = "halo-ce-saturn"
FOLDER = "HALO_CE_SATURN"
MARKER = "BUILD.json"
BUILDS = {"main": {"project": PROJECT, "folder": FOLDER, "product": b"HCESAT01"},
          "input": {"project": "halo-ce-saturn-input", "folder": "HALO_CE_SATURN_INPUT", "product": b"HCESAT02"},
          "audio": {"project": "hce-pc-saturn-audio", "folder": "HCE_PC_SATURN_AUDIO", "product": b"HCESAT03"},
          "menu": {"project": "hce-pc-saturn-menu", "folder": "HCE_PC_SATURN_MENU", "product": b"HCESAT04"},
          "interaction": {"project": "hce-pc-saturn-interaction", "folder": "HCE_PC_SATURN_INTERACTION", "product": b"HCESAT05"},
          "navigation": {"project": "hce-pc-saturn-navigation", "folder": "HCE_PC_SATURN_NAVIGATION", "product": b"HCESAT06"}}
BUILDS.update({
    "vdp1-diagnostic": {"project": "saturn-vdp1-diagnostic", "folder": "SATURN_VDP1_DIAGNOSTIC", "product": b"VDP1DIAG"},
    "geometry-benchmark": {"project": "saturn-geometry-benchmark", "folder": "SATURN_GEOMETRY_BENCHMARK", "product": b"SH2GEOBM"},
    "triangle-winding": {"project": "saturn-triangle-winding", "folder": "SATURN_TRIANGLE_WINDING", "product": b"TRIWIND1"},
    "clip-diagnostic": {"project": "saturn-clip-diagnostic", "folder": "SATURN_TEXTURE_CLIP", "product": b"CLIPDIAG"},
    "combined": {"project": "hce-pc-saturn-combined", "folder": "HCE_TEST_00_COMBINED", "product": b"HCRNDP07", "cdda": True},
    "retail-menu": {"project": "hce-pc-saturn-retail-menu", "folder": "HCE_TEST_01_MENU_AUDIO", "product": b"HCMENU01", "cdda": True},
    "battle-creek": {"project": "hce-pc-saturn-battle-creek", "folder": "HCE_TEST_02_BATTLE_CREEK_2P", "product": b"HCRNDP07"},
    "longest": {"project": "hce-pc-saturn-longest", "folder": "HCE_TEST_03_LONGEST_SOLO", "product": b"HCRNDP07"},
    "rat-race": {"project": "hce-pc-saturn-rat-race", "folder": "HCE_TEST_04_RAT_RACE_2P", "product": b"HCRNDP07"},
    "battle-creek-plasma": {"project": "hce-pc-saturn-battle-creek-plasma", "folder": "HCE_TEST_05_BATTLE_CREEK_PLASMA", "product": b"HCRNDP07"},
})
GUARDS = ("saroocfg.txt", "mcuapp.bin", "ssfirm.bin",
          "update/ssmaster.bin", "SS_SAVE.BIN", "SS_MEMS.BIN")


def digest(path):
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(block)
    return hasher.hexdigest()


def confined(root, relative):
    root = root.resolve(strict=True)
    path = root / relative
    path.resolve().relative_to(root)
    cursor = path
    while cursor != root:
        if cursor.exists() and (cursor.is_symlink() or
                getattr(cursor.stat(), "st_file_attributes", 0) & 0x400):
            raise ValueError("Reparse points are not accepted")
        cursor = cursor.parent
    return path


def verify_volume(expected):
    if os.name != "nt":
        raise ValueError("Live deployment requires the qualified Windows volume probe")
    command = ("Get-CimInstance Win32_Volume | Select-Object "
               "DriveLetter,Label,FileSystem,Capacity,DeviceID | ConvertTo-Json -Compress")
    result = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive",
                             "-Command", command], check=True, capture_output=True,
                            text=True, encoding="utf-8-sig")
    volumes = json.loads(result.stdout)
    if isinstance(volumes, dict):
        volumes = [volumes]
    matches = [v for v in volumes if
               str(v.get("DeviceID", "")).lower() == expected["DeviceID"].lower()]
    if len(matches) != 1:
        raise ValueError("Expected volume identity is absent or ambiguous")
    actual = matches[0]
    for key in ("DriveLetter", "Label", "FileSystem"):
        if str(actual.get(key, "")).upper() != str(expected[key]).upper():
            raise ValueError("Volume field mismatch: " + key)
    if int(actual.get("Capacity", 0)) != int(expected["CapacityBytes"]):
        raise ValueError("Volume capacity mismatch")
    if actual["FileSystem"].upper() != "FAT32" or actual["Label"] != "SATURN":
        raise ValueError("Unexpected target filesystem or label")
    return Path(actual["DriveLetter"] + "/"), actual


def package(cue, binary, variant="main"):
    if variant not in BUILDS:
        raise ValueError("Unknown project build variant")
    build = BUILDS[variant]
    cue, binary = cue.resolve(strict=True), binary.resolve(strict=True)
    if cue.parent != binary.parent or cue.suffix.lower() != ".cue" or binary.suffix.lower() != ".bin":
        raise ValueError("A sibling CUE/BIN pair is required")
    for path in (cue, binary):
        if not re.fullmatch(r"[A-Za-z0-9_.-]+", path.name):
            raise ValueError("Unsafe image filename")
    text = cue.read_text(encoding="ascii")
    sources = (cue, binary)
    allowed_line = re.compile(r'(FILE\s+"[A-Za-z0-9_.-]+"\s+BINARY|TRACK\s+01\s+MODE1/2048|INDEX\s+01\s+00:00:00)', re.I)
    references = re.findall(r'^\s*FILE\s+"([^"]+)"\s+BINARY\s*$', text, re.M | re.I)
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    if build.get("cdda"):
        if len(references) != 2 or references[0] != binary.name or references[1] == binary.name or not re.fullmatch(r"[A-Za-z0-9_-]+\.bin", references[1]):
            raise ValueError("The menu requires one sibling audio binary")
        audio = confined(cue.parent, references[1])
        audio_bytes = audio.stat().st_size
        if audio_bytes == 0 or audio_bytes % 2352:
            raise ValueError("Menu audio must contain complete CDDA sectors")
        if lines[:4] != [f'FILE "{binary.name}" BINARY', 'TRACK 01 MODE1/2048',
                        'INDEX 01 00:00:00', f'FILE "{audio.name}" BINARY'] or len(lines) != 12:
            raise ValueError("Unexpected menu disc layout")
        previous = -1
        for track, offset in enumerate(range(4, len(lines), 2), 2):
            stamp = re.fullmatch(r'INDEX 01 (\d\d):([0-5]\d):([0-7]\d)', lines[offset + 1])
            if lines[offset] != f'TRACK {track:02d} AUDIO' or not stamp:
                raise ValueError("Unexpected menu audio track")
            minutes, seconds, frames = map(int, stamp.groups())
            sector = (minutes * 60 + seconds) * 75 + frames
            if frames >= 75 or sector <= previous or sector >= audio_bytes // 2352 or (track == 2 and sector):
                raise ValueError("Invalid menu audio index")
            previous = sector
        sources += (audio,)
    else:
        if any(not allowed_line.fullmatch(line) for line in lines):
            raise ValueError("Unexpected CUE directive")
        if references != [binary.name] or len(re.findall(r'^\s*TRACK\s', text, re.M | re.I)) != 1:
            raise ValueError("Exactly one local binary track is required")
    if not re.search(r'^\s*TRACK\s+01\s+MODE1/2048\s*$', text, re.M | re.I):
        raise ValueError("Only the qualified MODE1/2048 layout is accepted")
    if not re.search(r'^\s*INDEX\s+01\s+00:00:00\s*$', text, re.M | re.I):
        raise ValueError("Unexpected track start")
    if binary.stat().st_size % 2048:
        raise ValueError("Binary length is not sector aligned")
    with binary.open("rb") as stream:
        header = stream.read(48)
        if header[:16] != b"SEGA SEGASATURN ":
            raise ValueError("Missing Saturn image header")
        if header[32:40] != build["product"]:
            raise ValueError("Unexpected project product identity")
    return {"project": build["project"], "schema": 1, "files": [
        {"name": p.name, "bytes": p.stat().st_size, "sha256": digest(p)}
        for p in sources]}


def check_files(directory, manifest):
    for item in manifest["files"]:
        if not re.fullmatch(r"[A-Za-z0-9_.-]+", item["name"]):
            raise ValueError("Unsafe manifest entry")
        path = confined(directory, item["name"])
        if not path.is_file() or path.stat().st_size != item["bytes"] or digest(path) != item["sha256"]:
            raise ValueError("Build readback mismatch")


def guard_hashes(volume):
    result = {}
    for relative in GUARDS:
        path = confined(volume, "SAROO/" + relative)
        result[relative] = digest(path) if path.is_file() else None
    return result


def stage_build(volume, cue, binary, manifest, stamp):
    """Caller must revalidate live volume immediately before this transaction."""
    builds = [(variant, build) for variant, build in BUILDS.items() if build["project"] == manifest.get("project")]
    if len(builds) != 1 or manifest.get("schema") != 1:
        raise ValueError("Unknown project deployment manifest")
    variant, build = builds[0]
    if package(cue, binary, variant) != manifest:
        raise ValueError("Source image differs from its deployment manifest")
    folder = build["folder"]
    target = confined(volume, "SAROO/ISO/" + folder)
    backups = confined(volume, "SAROO/BUILD_BACKUPS/" + folder)
    staging = confined(volume, "SAROO/BUILD_STAGING/" + folder + "/" + stamp)
    older = backups / stamp
    if target.exists():
        marker = confined(target, MARKER)
        if not marker.is_file():
            raise ValueError("Existing target has no recognized project receipt")
        previous = json.loads(marker.read_text(encoding="utf-8"))
        if previous.get("project") != manifest["project"] or previous.get("schema") != 1:
            raise ValueError("Existing target belongs to another build")
        check_files(target, previous)
        allowed = {v["name"] for v in previous["files"]} | {MARKER}
        if {p.name for p in target.iterdir()} != allowed:
            raise ValueError("Existing target contains unrecognized files")
    if older.exists() or staging.exists():
        raise ValueError("Deployment generation already exists")
    free = shutil.disk_usage(volume).free
    if free < sum(v["bytes"] for v in manifest["files"]) + 1024 * 1024:
        raise ValueError("Insufficient free space for staging")
    backups.mkdir(parents=True, exist_ok=True)
    staging.mkdir(parents=True, exist_ok=False)
    for item in manifest["files"]:
        path = confined(cue.parent, item["name"])
        with path.open("rb") as src, (staging / path.name).open("xb") as dst:
            shutil.copyfileobj(src, dst, 1024 * 1024)
            dst.flush()
            os.fsync(dst.fileno())
    check_files(staging, manifest)
    with (staging / MARKER).open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(manifest, stream, indent=2, sort_keys=True)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    moved = False
    if target.exists():
        confined(volume, "SAROO/BUILD_BACKUPS/" + folder + "/" + stamp)
        target.rename(older)
        moved = True
    try:
        staging.rename(target)
    except OSError:
        if moved and not target.exists():
            older.rename(target)
        raise
    check_files(target, manifest)
    return {"target": "SAROO/ISO/" + folder,
            "backup": "SAROO/BUILD_BACKUPS/" + folder + "/" + stamp if moved else None,
            "older_builds": moved, "manifest": manifest}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cue", type=Path, required=True)
    parser.add_argument("--bin", type=Path, required=True)
    parser.add_argument("--identity", type=Path, default=Path("local-audit/CARD-IDENTITY.json"))
    parser.add_argument("--apply", action="store_true")
    parser.add_argument("--variant", choices=BUILDS, default="main")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    expected = json.loads(args.identity.read_text(encoding="utf-8-sig"))
    volume, actual = verify_volume(expected)
    manifest = package(args.cue, args.bin, args.variant)
    folder = BUILDS[args.variant]["folder"]
    before = guard_hashes(volume)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
    receipt = {"stage": "dry-run", "time_utc": stamp, "volume": actual,
               "guard_hashes_before": before, "manifest": manifest,
               "planned_target": "SAROO/ISO/" + folder,
               "planned_backups": "SAROO/BUILD_BACKUPS/" + folder}
    if args.apply:
        current, _ = verify_volume(expected)
        if current != volume:
            raise ValueError("Volume changed before transaction")
        receipt.update(stage_build(volume, args.cue, args.bin, manifest, stamp))
        verify_volume(expected)
        receipt["guard_hashes_after"] = guard_hashes(volume)
        if receipt["guard_hashes_after"] != before:
            raise ValueError("System/save guard files changed; investigate without further writes")
        receipt["stage"] = "copied-and-readback-verified"
    out = root / ".private" / "deployment" / "receipts"
    out.mkdir(parents=True, exist_ok=True)
    (out / (stamp + ".json")).write_text(json.dumps(receipt, indent=2), encoding="utf-8")
    print(json.dumps({"stage": receipt["stage"], "target": receipt["planned_target"],
                      "backups": receipt["planned_backups"], "files": manifest["files"]}, indent=2))


if __name__ == "__main__":
    main()

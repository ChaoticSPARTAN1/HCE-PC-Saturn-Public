"""Build an isolated display fixture with the reviewed private dependency pin."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import subprocess
import struct

ROOT = Path(__file__).resolve().parents[1]
PIN = "0da145db6181111cd4aa7ac033ff5c9d1b26b3de"


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--dependency", type=Path, default=ROOT / ".private/deps/joengine")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--vdp1-diagnostic", action="store_true")
    modes.add_argument("--geometry-benchmark", action="store_true")
    modes.add_argument("--clip-diagnostic", action="store_true")
    modes.add_argument("--mesh-diagnostic", action="store_true")
    modes.add_argument("--vehicle-lod-probe", type=Path)
    args = parser.parse_args()
    dep = args.dependency.resolve()
    revision = subprocess.check_output(["git", "-C", str(dep), "rev-parse", "HEAD"], text=True).strip()
    if revision != PIN:
        raise SystemExit("Dependency revision does not match the reviewed pin")
    subprocess.run(["git", "-C", str(dep), "diff", "--exit-code", "HEAD", "--", "jo_engine", "Compiler"], check=True, stdout=subprocess.DEVNULL)
    diagnostic = args.vdp1_diagnostic
    if diagnostic:
        fixture, source = "vdp1-diagnostic", "vdp1_diagnostic.c"
        product, title, volume_id, regions = "VDP1DIAG", "SATURN VDP1 DIAGNOSTIC", "VDP1DIAG", "JU"
    elif args.clip_diagnostic:
        fixture, source = "clip-diagnostic", "clip_diagnostic.c"
        product, title, volume_id, regions = "CLIPDIAG", "SATURN TEXTURE CLIP DIAGNOSTIC", "CLIPDIAG", "JU"
    elif args.mesh_diagnostic:
        fixture, source = "mesh-diagnostic", "mesh_diagnostic.c"
        product, title, volume_id, regions = "MESHDIAG", "SATURN LOW POLY TEST", "MESHDIAG", "JU"
    elif args.vehicle_lod_probe:
        fixture, source = "vehicle-lod-probe", "vehicle_lod_probe.c"
        product, title, volume_id, regions = "LODPROBE", "SATURN VEHICLE RENDER TEST", "LODPROBE", "JU"
        asset = args.vehicle_lod_probe.resolve(strict=True)
        if (not asset.is_relative_to(ROOT / ".private") or asset.name != "vehicle_probe_source.h"
                or asset.stat().st_size > 2 << 20):
            parser.error("Select the generated vehicle probe header from the private workspace")
    elif args.geometry_benchmark:
        fixture, source = "geometry-benchmark", "geometry_benchmark.c"
        product, title, volume_id, regions = "SH2GEOBM", "SATURN SH2 GEOMETRY BENCHMARK", "SH2GEOBM", "JU"
    else:
        fixture, source = "proof", "proof.c"
        product, title, volume_id, regions = "HCESAT01", "SATURN DISPLAY PROOF", "SATURN_PROOF", "JE"
    out = ROOT / ("build/saturn-" + fixture)
    out.mkdir(parents=True, exist_ok=True)
    engine = dep / "jo_engine"
    cc = dep / "Compiler/WINDOWS/bin/sh-elf-gcc.exe"
    objcopy = cc.with_name("sh-elf-objcopy.exe")
    commands = []
    def run(command):
        commands.append([str(x) for x in command])
        env = os.environ.copy()
        env["PATH"] = str(cc.parent) + os.pathsep + env.get("PATH", "")
        result = subprocess.run(command, cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        with (out / "build.log").open("ab") as log:
            log.write(result.stdout)
        if result.returncode:
            print(result.stdout.decode(errors="replace"))
            raise SystemExit(result.returncode)
        return result.stdout.decode(errors="replace")
    (out / "build.log").write_bytes(b"")
    flags = ["-m2", "-mb", "-O2", "-flto", "-std=gnu99", "-fms-extensions", "-fno-common", "-ffast-math",
             "-fno-ident", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
             "-fno-isolate-erroneous-paths-dereference", "-fno-builtin", "-Wall", "-Wextra",
             "-Werror=incompatible-pointer-types", "-DJO_NTSC_VERSION", "-DJO_FRAMERATE=1",
             "-DJO_COMPILE_WITH_3D_SUPPORT", "-DJO_COMPILE_WITH_PRINTF_SUPPORT", "-DJO_DEBUG",
             "-DJO_GLOBAL_MEMORY_SIZE_FOR_MALLOC=32768", "-DJO_VDP1_MAX_COMMANDS=64",
             "-DJO_MAX_SPRITE=" + ("512" if args.vehicle_lod_probe else "8"), "-DJO_MAX_FILE_IN_IMAGE_PACK=1", "-DJO_MAP_MAX_LAYER=1",
             "-DJO_MAX_SPRITE_ANIM=1", "-DJO_MAX_FS_BACKGROUND_JOBS=1", "-I" + str(engine),
             "-Iinclude", "-ffile-prefix-map=" + str(ROOT) + "=."]
    names = "font input physics core math malloc tools palette sprites map list sprite_animator image vdp2 time vdp1_command_pipeline vdp2_malloc smpc dsp 3d model light glow".split()
    sources = [ROOT / "target/saturn" / source] + [engine / (name + ".c") for name in names]
    scene = diagnostic or args.clip_diagnostic or args.mesh_diagnostic or args.vehicle_lod_probe
    if scene:
        sources += [ROOT / ("target/saturn/" + name + ".c") for name in ("scene_transaction", "scene_order")]
    if args.vehicle_lod_probe:
        flags.append("-I" + str(asset.parent))
    if diagnostic:
        flags.append("-DHC_SCENE_DIAGNOSTIC_END_TEST")
    if args.clip_diagnostic:
        sources.append(ROOT / "target/saturn/world_clip.c")
    if args.geometry_benchmark:
        flags.append("-DJO_COMPILE_WITH_DUAL_CPU_SUPPORT")
        sources.append(engine / "slave.c")
    objects = []
    for index, source in enumerate(sources):
        obj = out / (str(index) + ".o")
        redirects = []
        if scene and source == engine / "core.c":
            redirects = ["-D__jo_vdp1_end_frame=hc_saturn_scene_core_end",
                         "-D__jo_vdp1_vblank=hc_saturn_scene_core_vblank"]
        if (args.mesh_diagnostic or args.vehicle_lod_probe) and source == engine / "3d.c":
            redirects = ["-D__jo_vdp1_reserve_commands=hc_saturn_scene_reserve",
                         "-D__jo_vdp1_commit_commands=hc_saturn_scene_commit",
                         "-D__jo_vdp1_add_command=hc_saturn_scene_add"]
        run([cc, *flags, *redirects, "-c", source, "-o", obj])
        objects.append(obj)
    start = out / "start.o"
    run([cc, "-m2", "-mb", "-c", engine / "start.S", "-o", start])
    elf = out / "proof.elf"
    run([cc, "-m2", "-mb", "-flto", "-nostartfiles", "-Wl,-T," + str(dep / "Compiler/COMMON/jo.linker"),
         "-Wl,-Map," + str(out / "proof.map"), "-Wl,-e,___Start", start, *objects, "-o", elf])
    raw = out / "0.BIN"
    run([objcopy, "-O", "binary", elf, raw])
    ip = bytearray((dep / "Compiler/COMMON/IP.BIN").read_bytes())
    for offset, size, value in [(0x10, 16, "HOMEBREW"), (0x20, 10, product),
                                (0x2a, 6, "V0.001"), (0x30, 8, "20261103"),
                                (0x50, 16, regions), (0x60, 112, title)]:
        ip[offset:offset + size] = value.encode().ljust(size, b" ")
    (out / "IP.BIN").write_bytes(ip)
    cd = out / "cd"
    cd.mkdir(exist_ok=True)
    if any(p.name not in {"0.BIN", "NOTICES.TXT"} or not p.is_file() or p.is_symlink() for p in cd.iterdir()):
        raise SystemExit("Unexpected input in fixture disc directory")
    (cd / "0.BIN").write_bytes(raw.read_bytes())
    (cd / "NOTICES.TXT").write_bytes((ROOT / "target/saturn/THIRD-PARTY-NOTICES.txt").read_bytes())
    os.utime(cd / "0.BIN", (1793664000, 1793664000))
    os.utime(cd / "NOTICES.TXT", (1793664000, 1793664000))
    os.utime(cd, (1793664000, 1793664000))
    iso = out / "proof.iso"
    run([dep / "Compiler/WINDOWS/Other Utilities/mkisofs.exe", "-quiet", "-sysid", "SEGA SATURN",
         "-volid", volume_id, "-volset", volume_id, "-publisher", "HOMEBREW",
         "-preparer", "HOMEBREW", "-appid", title, "-sectype", "data",
         "-generic-boot", out / "IP.BIN", "-o", iso, cd])
    disc = bytearray(iso.read_bytes())
    if len(disc) % 2048 or disc[32768:32775] != b"\x01CD001\x01":
        raise SystemExit("Unexpected ISO sector layout")
    pvd = 16 * 2048
    # This pinned image builder adds its invocation in an unreferenced sector.
    # It includes host paths and wall time, so exclude that private build detail.
    if disc[18 * 2048:18 * 2048 + 4] != b"MKI ":
        raise SystemExit("Unexpected image-builder metadata sector")
    disc[18 * 2048:19 * 2048] = bytes(2048)
    date = bytes([126, 11, 3, 0, 0, 0, 0])
    for offset in (813, 830, 864):
        disc[pvd + offset:pvd + offset + 17] = b"2026110300000000\x00"
    disc[pvd + 847:pvd + 864] = b"0000000000000000\x00"
    disc[pvd + 156 + 18:pvd + 156 + 25] = date
    extent = struct.unpack_from("<I", disc, pvd + 158)[0]
    directory_bytes = struct.unpack_from("<I", disc, pvd + 166)[0]
    cursor, end = extent * 2048, extent * 2048 + directory_bytes
    while cursor < end:
        size = disc[cursor]
        if not size:
            cursor = (cursor // 2048 + 1) * 2048
            continue
        if size < 34 or cursor + size > end:
            raise SystemExit("Invalid root directory")
        disc[cursor + 18:cursor + 25] = date
        cursor += size
    iso.write_bytes(disc)
    for forbidden in (str(ROOT).encode(), str(ROOT).replace("\\", "/").encode(), b"/cygdrive/"):
        if forbidden.lower() in disc.lower():
            raise SystemExit("Private build metadata found in disc image")
    (out / "proof.bin").write_bytes(disc)
    (out / "proof.cue").write_text('FILE "proof.bin" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n', encoding="ascii")
    result = {"revision": revision, "commands": commands, "compiler": run([cc, "--version"]),
              "size": run([dep / "Compiler/WINDOWS/sh-elf/bin/objdump.exe", "-h", elf]),
              "elf_header": run([dep / "Compiler/WINDOWS/sh-elf/bin/readelf.exe", "-h", elf]), "hashes": {}}
    for path in [cc, dep / "Compiler/COMMON/IP.BIN", ROOT / "target/saturn/THIRD-PARTY-NOTICES.txt", *sources, elf, raw, out / "proof.bin", out / "proof.cue"]:
        result["hashes"][str(path.relative_to(ROOT))] = hashlib.sha256(path.read_bytes()).hexdigest()
    if args.vehicle_lod_probe:
        result["hashes"]["vehicle_probe_source.h"] = hashlib.sha256(asset.read_bytes()).hexdigest()
    (out / "build-receipt.json").write_text(json.dumps(result, indent=2) + "\n")
    print(result["size"].strip())
    print("Display fixture built; execution has not been validated.")


if __name__ == "__main__":
    main()

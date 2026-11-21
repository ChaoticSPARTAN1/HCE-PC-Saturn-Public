"""Build a local mixed-mode proof for the cooked source UI art and audio."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from installer.menu_runtime import bind_menu_runtime
from installer.xiso import _private_output

PIN = "0da145db6181111cd4aa7ac033ff5c9d1b26b3de"


def cue_time(sector):
    return "%02d:%02d:%02d" % (sector // 4500, sector // 75 % 60, sector % 75)


def normalize_iso(raw):
    disc = bytearray(raw)
    pvd = 16 * 2048
    if len(disc) % 2048 or disc[pvd:pvd+7] != b"\x01CD001\x01" or disc[18*2048:18*2048+4] != b"MKI ":
        raise SystemExit("Unexpected pinned image-builder metadata or sector geometry")
    disc[18*2048:19*2048] = bytes(2048)
    date = bytes([126, 11, 3, 0, 0, 0, 0])
    for offset in (813, 830, 864):
        disc[pvd+offset:pvd+offset+17] = b"2026110300000000\x00"
    disc[pvd+847:pvd+864] = b"0000000000000000\x00"
    disc[pvd+174:pvd+181] = date
    extent = struct.unpack_from("<I", disc, pvd+158)[0] * 2048
    directory_bytes = struct.unpack_from("<I", disc, pvd+166)[0]
    cursor, end = extent, extent + directory_bytes
    while cursor < end:
        size = disc[cursor]
        if not size:
            cursor = (cursor // 2048 + 1) * 2048
            continue
        if size < 34 or cursor + size > end:
            raise SystemExit("Invalid root directory")
        disc[cursor+18:cursor+25] = date
        cursor += size
    for private in (str(ROOT).encode(), str(ROOT).replace("\\", "/").encode(), b"/cygdrive/"):
        if private.lower() in disc.lower():
            raise SystemExit("Private metadata present in image")
    return disc


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--assets", type=Path, required=True)
    parser.add_argument("--manifest-sha256", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cards", type=Path)
    parser.add_argument("--cards-sha256")
    parser.add_argument("--actor-colors", type=Path)
    parser.add_argument("--actor-colors-sha256")
    parser.add_argument("--dependency", type=Path, default=ROOT / ".private/deps/joengine")
    args = parser.parse_args()
    binding = bind_menu_runtime(args.assets, expected_manifest_sha256=args.manifest_sha256)
    if "MENUDATA.BIN" not in binding["paths"]:
        raise SystemExit("A disc-loadable menu asset bank is required")
    if bool(args.cards) != bool(args.cards_sha256):
        raise SystemExit("Supply both a cooked map-card bank and its trusted SHA-256")
    if bool(args.actor_colors) != bool(args.actor_colors_sha256):
        raise SystemExit("Supply both a cooked actor-color bank and its trusted SHA-256")
    actor_bytes = None
    if args.actor_colors:
        if args.actor_colors.stat().st_size > 448 << 10:
            raise SystemExit("Actor-color bank exceeds the menu residency budget")
        actor_bytes = args.actor_colors.read_bytes()
        if hashlib.sha256(actor_bytes).hexdigest() != args.actor_colors_sha256:
            raise SystemExit("Actor-color bank differs from its trusted cook")
    card_bytes = None
    if args.cards:
        if args.cards.stat().st_size not in (108544,157696):
            raise SystemExit("Menu map-card bank size differs from the reviewed layout")
        card_bytes = args.cards.read_bytes()
        if hashlib.sha256(card_bytes).hexdigest() != args.cards_sha256:
            raise SystemExit("Menu map-card bank differs from its trusted cook")
    output = _private_output(args.output)
    dep = args.dependency.resolve(strict=True)
    revision = subprocess.check_output(["git", "-C", str(dep), "rev-parse", "HEAD"], text=True).strip()
    if revision != PIN:
        raise SystemExit("Dependency revision does not match the reviewed pin")
    subprocess.run(["git", "-C", str(dep), "diff", "--exit-code", "HEAD", "--", "jo_engine", "Compiler"],
                   check=True, stdout=subprocess.DEVNULL)
    output.mkdir(parents=True)
    engine = dep / "jo_engine"
    compiler = dep / "Compiler/WINDOWS/bin/sh-elf-gcc.exe"
    command_env = os.environ.copy()
    command_env["PATH"] = str(compiler.parent) + os.pathsep + command_env["PATH"]
    commands = []

    def run(*command):
        command = list(map(str, command))
        commands.append(command)
        result = subprocess.run(command, cwd=ROOT, env=command_env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        with (output / "build.log").open("ab") as log:
            log.write(result.stdout)
        if result.returncode:
            print(result.stdout.decode(errors="replace"))
            raise SystemExit(result.returncode)
        return result.stdout.decode(errors="replace")

    flags = ["-m2", "-mb", "-O2", "-flto", "-std=gnu99", "-fms-extensions", "-fno-common",
             "-ffast-math", "-fno-ident", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
             "-fno-isolate-erroneous-paths-dereference", "-fno-builtin", "-Wall", "-Wextra",
             "-Werror=incompatible-pointer-types", "-DJO_NTSC_VERSION", "-DJO_FRAMERATE=1",
             "-DJO_COMPILE_WITH_3D_SUPPORT", "-DJO_COMPILE_WITH_PRINTF_SUPPORT", "-DJO_COMPILE_WITH_AUDIO_SUPPORT",
             "-DJO_COMPILE_WITH_FS_SUPPORT", "-DJO_GLOBAL_MEMORY_SIZE_FOR_MALLOC=32768", "-DJO_VDP1_MAX_COMMANDS=64",
             "-DJO_MAX_SPRITE=8", "-DJO_MAX_FILE_IN_IMAGE_PACK=1", "-DJO_MAP_MAX_LAYER=1", "-DJO_MAX_SPRITE_ANIM=1",
             "-DJO_MAX_FS_BACKGROUND_JOBS=1", "-I"+str(engine), "-Iinclude", "-Itarget/saturn",
             "-ffile-prefix-map="+str(ROOT)+"=."]
    names = "font input physics core math malloc tools palette sprites map list sprite_animator image vdp2 time vdp1_command_pipeline vdp2_malloc smpc dsp 3d model light glow audio fs".split()
    project = ("target/saturn/menu_retail_proof.c", "target/saturn/menu_runtime.c", "target/saturn/pad_capture.c",
               "target/saturn/game_input.c", "src/audio_pcm.c", "src/core.c", "src/registry.c", "src/input.c",
               "src/input_capture.c", "src/input_calibration.c", "src/menu.c", "src/session.c")
    ring = binding["paths"].get("MENURING.BIN")
    if ring or card_bytes or actor_bytes:
        project += ("target/saturn/disc_io.c",)
    if actor_bytes:
        flags.append("-DHC_MENU_ACTOR_PREVIEW")
        project += ("src/actor_color_sprite.c",)
    if card_bytes:
        flags.append("-DHC_MENU_CARDS_PROOF")
        project += ("target/saturn/menu_mapcards.c", "src/map_bank.c")
    if ring:
        flags.append("-DHC_MENU_RING_PROOF")
    sources = [ROOT / name for name in project] + [engine / (name+".c") for name in names]
    objects = []
    for index, source in enumerate(sources):
        obj = output / f"{index}.o"
        run(compiler, *flags, "-c", source, "-o", obj)
        objects.append(obj)
    start = output / "start.o"
    run(compiler, "-m2", "-mb", "-c", engine / "start.S", "-o", start)
    elf = output / "menu.elf"
    run(compiler, "-m2", "-mb", "-flto", "-nostartfiles", "-Wl,-T,"+str(dep / "Compiler/COMMON/jo.linker"),
        "-Wl,-Map,"+str(output / "menu.map"), "-Wl,-e,___Start", start, *objects, "-o", elf)
    cd = output / "disc"
    cd.mkdir()
    run(compiler.with_name("sh-elf-objcopy.exe"), "-O", "binary", elf, cd / "0.BIN")
    (cd / "NOTICES.TXT").write_bytes((ROOT / "target/saturn/THIRD-PARTY-NOTICES.txt").read_bytes())
    (cd / "MENUDATA.BIN").write_bytes(binding["paths"]["MENUDATA.BIN"].read_bytes())
    if card_bytes:
        (cd / "MENUCARD.BIN").write_bytes(card_bytes)
    if actor_bytes:
        (cd / "ACTORCOL.HCC").write_bytes(actor_bytes)
    if ring:
        (cd / "MENURING.BIN").write_bytes(ring.read_bytes())
    for path in (*cd.iterdir(), cd):
        os.utime(path, (1793664000, 1793664000))
    ip = bytearray((dep / "Compiler/COMMON/IP.BIN").read_bytes())
    for offset, size, value in [(0x10, 16, "HOMEBREW"), (0x20, 10, "HCMENU01"), (0x2a, 6, "V0.001"),
                                (0x30, 8, "20261103"), (0x50, 16, "JE"), (0x60, 112, "RETAIL UI RESOURCE PROOF")]:
        ip[offset:offset+size] = value.encode().ljust(size, b" ")
    (output / "IP.BIN").write_bytes(ip)
    iso = output / "menu.bin"
    run(dep / "Compiler/WINDOWS/Other Utilities/mkisofs.exe", "-quiet", "-sysid", "SEGA SATURN", "-volid", "SATURN_UI",
        "-volset", "SATURN_UI", "-publisher", "HOMEBREW", "-preparer", "HOMEBREW", "-appid", "RETAIL UI RESOURCE PROOF",
        "-sectype", "data", "-generic-boot", output / "IP.BIN", "-o", iso, cd)
    iso.write_bytes(normalize_iso(iso.read_bytes()))
    # Second FILE keeps the data track's 2048-byte sector width distinct from CDDA.
    music = output / "title.bin"
    music.write_bytes(binding["paths"]["TITLE.RAW"].read_bytes())
    cue = output / "menu.cue"
    cue_lines = ['FILE "menu.bin" BINARY', "  TRACK 01 MODE1/2048", "    INDEX 01 00:00:00", 'FILE "title.bin" BINARY']
    for track in binding["manifest"]["title_music"]["tracks"]:
        cue_lines.extend((f"  TRACK {track['track']:02d} AUDIO", f"    INDEX 01 {cue_time(track['start_sector'])}"))
    cue.write_text("\n".join(cue_lines)+"\n", encoding="ascii", newline="\n")
    bind_menu_runtime(args.assets, expected_manifest_sha256=args.manifest_sha256)
    receipts = {"status": "RETAIL_UI_PROOF_BUILT", "revision": revision, "asset_manifest_sha256": args.manifest_sha256,
                "actor_color_sha256": args.actor_colors_sha256, "map_cards_sha256": args.cards_sha256,
                "commands": commands, "hashes": {path.name: hashlib.sha256(path.read_bytes()).hexdigest()
                                                 for path in (elf, iso, music, cue)},
                "map": run(dep / "Compiler/WINDOWS/sh-elf/bin/objdump.exe", "-h", elf)}
    (output / "build-receipt.json").write_text(json.dumps(receipts, indent=2)+"\n", encoding="utf-8")
    print(json.dumps({key: receipts[key] for key in ("status", "hashes", "map")}, indent=2))


if __name__ == "__main__":
    main()

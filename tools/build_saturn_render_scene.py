"""Build a separate, reproducible source-world scene transaction probe."""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from installer.cache_reader import Budget, Cancelled, SourceError, checked_path
from installer.dependencies import PIN, saturn_toolchain, world_dependencies
from installer.disc_image import DiscFile, _normalize_and_verify
from installer.gameplay_effects import MAX_WEAPON_EFFECT_PACK
from installer.gameplay_teleporter_fx import verify_teleporter_pack
from installer.render_runtime import death_island_water_trim
from installer.menu_runtime import bind_menu_runtime
from installer.plasma_meter_runtime import meter_header
from installer.saturn_winding import winding_fix
from installer.source_pack import inspect_pack
from installer.source_catalog import MAPS
from installer.source_world import fields, load_layouts, matches_layout_receipt
from installer.viewmodel_reservation import reservation_header
from installer.weapon_impact_runtime import impact_header
from installer.xiso import _private_output
from tools.build_saturn_retail_menu import cue_time

INPUTS = {
    "world_clut_assets.h": ("build/saturn-world-clut",
                            "61872b1be683ffafaa699eb0ccace6d2674b5505650c94e4613a0ad97d860103"),
    "navigation_geometry.h": ("build/saturn-navigation",
                             "3bdabf9d05ef516309711a97515750a51fb1e5936c68b87b90efbd78d87b1414"),
}
STREAM_INPUTS = {
    "WORLD.HCM": (".private/installer/runtime-map-builds/qualify-v1/BEAVERCREEK.HCM",
                  "11a8249f95ba43954eafab50be63d266205474d2ecb6f684bc269b90088d8755"),
    "WORLD.HCR": (".private/installer/render-builds/qualify-v1/BEAVERCREEK.HCR",
                  "3b557b42830d0cdf0979476cdd4d0b7ce5adc457dba9873ab7c47f61db2529d6"),
}
LIVE_INPUTS = {
    "WORLD.HCM": (".private/installer/game-builds/grenade-effects-v3/worlds/saturn-maps/MAP00.HCM",
                  "60a2e8934fa9dfafe5dc37cb7111fcd1eb725586d5a3dc9d45cf405b8652d734"),
    "WORLD.HCR": (".private/installer/game-builds/grenade-effects-v3/render/MAP00.HCR",
                  "cf5d15b2319bc5651cb4c91c8c59b29ccaa6a33d10c9ddd1da9b98d5f031a45d"),
}
LIVE_RULES = (".private/installer/game-builds/grenade-effects-v3/gameplay/gameplay_rules.h",
              "dc08291eab8b50a91c18a11257d2d8869fe9be7b730e6e8daa1421c90b706c46")

REDIRECTS = {
    "core.c": ["-D__jo_vdp1_end_frame=hc_saturn_scene_core_end",
               "-D__jo_vdp1_vblank=hc_saturn_scene_core_vblank"],
    "3d.c": ["-D__jo_vdp1_reserve_commands=hc_saturn_scene_reserve",
             "-D__jo_vdp1_commit_commands=hc_saturn_scene_commit",
             "-D__jo_vdp1_add_command=hc_saturn_scene_add"],
}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def tracer_fixture(pack, expected, destination, selected_maps=None):
    if pack.stat().st_size > MAX_WEAPON_EFFECT_PACK or sha(pack) != expected:
        raise SourceError("INTEGRITY", "Tracer pack differs from the verified cook")
    raw = pack.read_bytes()
    metadata = inspect_pack(raw, limit=MAX_WEAPON_EFFECT_PACK)
    if metadata.get("content") != "weapon-firing-sprites-v1":
        raise SourceError("INTEGRITY", "Expected the original weapon effects pack")
    chunks = {entry["name"]: entry for entry in metadata["chunks"]}
    start = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) & ~15

    def chunk(name):
        row = chunks[name]
        offset = start + row["payload_offset"]
        return raw[offset:offset + row["bytes"]]

    selections = None if selected_maps is None else {(m["map"], m["edition"]): m for m in selected_maps}
    textures, shared = {}, None
    sniper_textures, sniper_states, sniper_missing = {}, None, set()
    for page in metadata["maps"]:
        key = page["map"], page["edition"]
        if selections is not None:
            selected = selections.get(key)
            if selected is None:
                continue
            if (page["source_sha256"] != selected["source_sha256"] or
                    page["rules_sha256"] != selected["rules_record_sha256"]):
                raise SourceError("INTEGRITY", "Tracer source differs from the selected map")
        values, pixels = tracer_frame(page, chunk)
        if shared is not None and shared != values:
            raise SourceError("UNSUPPORTED_FORMAT", "Rifle trail geometry differs between selected maps")
        if page["edition"] in textures and textures[page["edition"]] != pixels:
            raise SourceError("UNSUPPORTED_FORMAT", "Rifle trail texture differs within a selected edition")
        shared = values
        textures[page["edition"]] = pixels
        sniper = sniper_trail_frame(page, chunk)
        if sniper is None:
            sniper_missing.add(page["edition"])
        else:
            states, repeats, sniper_pixels = sniper
            if sniper_states is not None and sniper_states != (states, repeats):
                raise SourceError("UNSUPPORTED_FORMAT", "Sniper trail timing differs between selected maps")
            if page["edition"] in sniper_textures and sniper_textures[page["edition"]] != sniper_pixels:
                raise SourceError("UNSUPPORTED_FORMAT", "Sniper trail texture differs within a selected edition")
            sniper_states = (states, repeats)
            sniper_textures[page["edition"]] = sniper_pixels
        if selections is not None:
            del selections[key]
    if sniper_missing.intersection(sniper_textures):
        raise SourceError("MISSING_SOURCE", "A selected edition has incomplete original sniper trails")
    if not textures or selections:
        raise SourceError("MISSING_SOURCE", "A selected map has no verified rifle trail")
    lines = [f"#define TRACER_{key} {value}" for key, value in shared.items()]
    for edition, pixels in sorted(textures.items()):
        lines += [f"static const uint8_t tracer_{edition}[] = {{"]
        lines += ["    " + ",".join(str(v) for v in pixels[i:i+32]) + "," for i in range(0,len(pixels),32)]
        lines += ["};"]
    sources = [f"tracer_{edition}" if edition in textures else "NULL" for edition in ("xbox", "pc")]
    lines += ["static const uint8_t *const tracer_textures[] = {" + ",".join(sources) + "};"]
    states, repeats = sniper_states if sniper_states is not None else ((), 1)
    lines += [f"#define SNIPER_TRAIL_REPEATS {repeats}", "static const SniperState sniper_states[] = {"]
    for hold, transition, width, color in states:
        lines.append(f"    {{{hold},{transition},{width},{{{','.join(map(str,color))}}}}},")
    if not states:
        lines.append("    {0},")
    lines += ["};"]
    for edition, pixels in sorted(sniper_textures.items()):
        texels = [pixels[i:i+4] for i in range(0,len(pixels),4)]
        palette = tuple(sorted(set(texels)))
        if len(palette) > 16:
            raise SourceError("UNSUPPORTED_FORMAT", "Sniper trail texture exceeds its lossless palette")
        indices = [palette.index(p) for p in texels]
        packed = bytes(indices[i] << 4 | indices[i+1] for i in range(0,len(indices),2))
        lines.append(f"static const uint8_t sniper_indices_{edition}[] = {{")
        lines += ["    " + ",".join(map(str,packed[i:i+32])) + "," for i in range(0,len(packed),32)]
        lines.append("};")
        lines.append(f"static const uint8_t sniper_palette_{edition}[64] = {{" + ",".join(map(str,b"".join(palette))) + "};")
    lines.append("static const IndexedTrail sniper_textures[] = {")
    for edition in ("xbox", "pc"):
        lines.append(f"    {{sniper_indices_{edition},sniper_palette_{edition}}}," if edition in sniper_textures else "    {0},")
    lines += ["};", ""]
    destination.write_text("\n".join(lines), encoding="ascii")


def tracer_frame(page, chunk):
    data = json.loads(chunk(page["chunk"]))
    rifle, = (row for row in data["weapons"] if row["weapon"] == 1)
    trigger, = rifle["triggers"]
    trail, = (row["contrail"] for row in trigger["attachments"] if "contrail" in row)
    sequence, = trail["sequences"]
    frame, = data["sequences"][sequence]["frames"]
    head, tail = trail["states"]
    if (trail["render_type"] != 4 or trail["blend"] != 3 or trail["flags"] != 1 or
        trail["texture_repeats"] != [1,1] or trail["animation_rate"] != 0 or
        trail["point_generation_rate"] != 60 or trail["secondary_bitmap"] is not None or
        head["width"] != tail["width"] or head["color_lower"] != head["color_upper"] or
        tail["color_lower"][1:] != [0,0,0] or head["duration"] != [0,0] or
        tail["duration"] != [0,0] or frame["uv"] is not None or frame["rect"][:2] != [0,0]):
        raise SourceError("UNSUPPORTED_FORMAT", "Rifle trail needs another native material path")
    pixels = bytearray(chunk(frame["chunk"]))
    width,height = frame["rect"][2:]
    alpha,*rgb = head["color_lower"]
    if (width,height) != (32,32) or len(pixels) != width*height*4 or not all(0 <= c <= 1 for c in (alpha,*rgb)):
        raise SourceError("INTEGRITY", "Invalid rifle trail texture or vertex color")
    for i in range(0,len(pixels),4):
        for j in range(3):
            pixels[i+j] = round(pixels[i+j]*rgb[j])
    values = {"WIDTH":width, "HEIGHT":height, "ALPHA":round(alpha*255),
              "HALF_WIDTH_NATIVE":round(head["width"]*16*65536),
              "POINTS_PER_TICK":round(trail["point_generation_rate"]/30),
              "LIFETIME_US":round(sum(head["transition"])*500000)}
    return values, bytes(pixels)


def sniper_trail_frame(page, chunk):
    data = json.loads(chunk(page["chunk"]))
    weapon, = (row for row in data["weapons"] if row["weapon"] == 2)
    trigger, = weapon["triggers"]
    trail, = (row["contrail"] for row in trigger["attachments"] if "contrail" in row)
    if not trail["sequences"]:
        # Older cooks retained the reference before decoding zero-count source selections.
        return None
    sequence, = trail["sequences"]
    frame, = data["sequences"][sequence]["frames"]
    states = trail["states"]
    if (trail["render_type"] != 4 or trail["blend"] != 0 or trail["flags"] or
        trail["texture_repeats"] != [8,1] or trail["animation_rate"] != 0 or
        trail["point_generation_rate"] != 250 or trail["secondary_bitmap"] is not None or
        len(states) != 3 or states[-1]["color_lower"][0] != 0 or frame["uv"] is not None or
        frame["rect"] != [0,0,32,32]):
        raise SourceError("UNSUPPORTED_FORMAT", "Sniper trail needs another native material path")
    pixels = chunk(frame["chunk"])
    if len(pixels) != 4096:
        raise SourceError("INTEGRITY", "Invalid sniper trail texture size")
    out = []
    for state in states:
        if (state["color_lower"] != state["color_upper"] or
                not all(0 <= c <= 1 for c in state["color_lower"]) or not 0 < state["width"] <= 1 or
                not all(0 <= a <= b <= 2 for a,b in (state["duration"],state["transition"]))):
            raise SourceError("UNSUPPORTED_FORMAT", "Sniper trail point state differs")
        alpha,*rgb = state["color_lower"]
        out.append((round(sum(state["duration"])*500000),round(sum(state["transition"])*500000),
                    round(state["width"]*16*65536),tuple(round(c*255) for c in (*rgb,alpha))))
    return tuple(out), int(trail["texture_repeats"][0]), pixels


def muzzle_fixture(path, expected, destination, folder, *, solo_height=96):
    if path.stat().st_size > 2 << 20 or sha(path) != expected:
        raise SourceError("INTEGRITY", "Muzzle bank differs from the verified cook")
    raw = path.read_bytes()
    doc = inspect_pack(raw, limit=2 << 20)
    if doc.get("content") != "muzzle-viewport-spans-v1":
        raise SourceError("INTEGRITY", "Expected the source-derived muzzle bank")
    start = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) & ~15
    chunks = {row["name"]: row for row in doc["chunks"]}
    rows = doc["rows"]
    if not rows or any(r["edition"] not in (0, 1) or r["layout"] not in (0, 1) for r in rows):
        raise SourceError("MISSING_SOURCE", "Muzzle bank lacks Xbox and PC viewport spans")
    weapons = {r["weapon"] for r in rows}
    if weapons not in ({0, 1}, {0, 1, 6}):
        raise SourceError("INTEGRITY", "Muzzle bank contains unsupported weapon groups")
    variants = 1 + max(r["variant"] for r in rows)
    ages = 1 + max(r["age"] for r in rows)
    if variants > 4 or ages > 12:
        raise SourceError("CAPACITY", "Muzzle bank exceeds native playback bounds")
    tables, sizes = [], []
    for layout, (height, visible) in enumerate(((224, solo_height), (112, 80))):
        edition_rows = [[{key: value for key, value in row.items() if key != "edition"} for row in rows
                         if row["edition"] == edition and row["layout"] == layout] for edition in (0, 1)]
        ballistic = [[row for row in edition if row["weapon"] < 2] for edition in edition_rows]
        if not ballistic[0] or ballistic[0] != ballistic[1]:
            raise SourceError("UNSUPPORTED_FORMAT", "Muzzle spans differ between editions for this viewport")
        profiles = [((0, 1), ballistic[0])]
        if 6 in weapons:
            profiles.extend(((6,), [r for r in edition if r["weapon"] == 6]) for edition in edition_rows)
        payload = bytearray()
        banks, existing = [], {}
        for ids, profile in profiles:
            data, poses, patches = muzzle_layout(raw, start, chunks, profile, height, visible, set(ids))
            if data not in existing:
                padding = (-len(payload)) % 2048
                payload.extend(bytes(padding))
                existing[data] = len(payload)
                payload.extend(data)
            banks.append((existing[data], len(data), zlib.crc32(data), ids, poses, patches))
        (folder / f"MUZZLE{layout}.BIN").write_bytes(payload)
        sizes.append(len(payload))
        tables.append(banks)
    lines = ["#define MUZZLE_WEAPONS 2", f"#define MUZZLE_VARIANTS {variants}", f"#define MUZZLE_AGES {ages}",
             f"#define MUZZLE_BANKS {len(tables[0])}",
             "static const unsigned muzzle_heights[] = {224,112};",
             "static const unsigned muzzle_file_bytes[] = {" + ",".join(map(str, sizes)) + "};",
             "typedef struct {",
             "    uint32_t offset, bytes, crc;",
             "    uint16_t weapons;",
             "    uint8_t poses[MUZZLE_WEAPONS];",
             "    MuzzlePatch patches[MUZZLE_WEAPONS][MUZZLE_VARIANTS][MUZZLE_AGES];",
             "} MuzzleBank;",
             "static const MuzzleBank muzzle_banks[2][MUZZLE_BANKS] = {"]
    for banks in tables:
        lines.append("    {")
        for offset, size, crc, ids, poses, patches in banks:
            mask = sum(1 << weapon for weapon in ids)
            pose_values = ",".join(str(poses[weapon]) for weapon in ids)
            lines.append(f"        {{{offset},{size},UINT32_C(0x{crc:08x}),{mask},{{{pose_values}}},{{")
            for weapon in ids:
                lines.append("            {")
                for variant in range(variants):
                    row = [patches.get((weapon, variant, age), (0, 0)) for age in range(ages)]
                    entries = ",".join(f"{{{off},{words}}}" for off, words in row)
                    lines.append(f"                {{{entries}}},")
                lines.append("            },")
            lines.append("        }},")
        lines.append("    },")
    destination.write_text("\n".join(lines + ["};", ""]), encoding="ascii")


def muzzle_layout(raw, start, chunks, rows, height, visible_height, weapons):
    payload, poses, patches, lookup = [], {}, {}, {}
    for row in rows:
        weapon, variant, age, pose = (row[key] for key in ("weapon", "variant", "age", "pose"))
        key = weapon, variant, age
        if (weapon not in weapons or pose not in (0, 2) or variant < 0 or age < 0 or
                key in patches or poses.get(weapon, pose) != pose):
            raise SourceError("INTEGRITY", "Invalid muzzle bank state")
        poses[weapon] = pose
        name = row["chunk"]
        if name not in lookup:
            part = chunks[name]
            offset = start + part["payload_offset"]
            words = [v for v, in struct.iter_unpack(">H", raw[offset:offset + part["bytes"]])]
            position, selected, pixels = 0, [], 0
            while position < len(words):
                if len(words) - position < 3:
                    raise SourceError("INTEGRITY", "Truncated muzzle span")
                y, x, n = words[position:position + 3]
                end = position + 3 + n
                if not n or y >= height or x + n > 320 or end > len(words):
                    raise SourceError("INTEGRITY", "Invalid muzzle span")
                if y >= height - visible_height:
                    selected.extend(words[position:end])
                position = end
                pixels += n
            if pixels != row["pixels"]:
                raise SourceError("INTEGRITY", "Muzzle span coverage differs")
            lookup[name] = len(payload), len(selected)
            payload.extend(selected)
        patches[key] = lookup[name]
    if set(poses) != weapons or not payload or len(payload) > 160000:
        raise SourceError("CAPACITY", "Muzzle spans exceed native image budget")
    return struct.pack(f">{len(payload)}H", *payload), poses, patches


def vent_fixture(path, expected, destination, payload_path, views, *, visible_rows):
    if path.stat().st_size > 2 << 20 or sha(path) != expected:
        raise SourceError("INTEGRITY", "Plasma vent bank differs from the verified cook")
    raw = path.read_bytes()
    doc = inspect_pack(raw, limit=2<<20)
    if doc["content"] not in ("plasma-vent-viewport-spans-v1", "plasma-vent-viewport-spans-v2"):
        raise SourceError("INTEGRITY", "Expected the source-derived plasma vent bank")
    start = (16+struct.unpack_from(">I",raw,8)[0]+15)&~15
    chunks = {r["name"]:r for r in doc["chunks"]}
    height = 224 if views == 1 else 112
    left, right = 8, 312
    if not 0 < visible_rows <= min(height,128):
        raise SourceError("INVALID_ARGUMENT", "Vent viewport height exceeds the packed span format")
    top = height-visible_rows
    offsets, spans, usage = {}, {}, Counter()
    rows = [r for r in doc["rows"] if r["edition"] == 0 and r["layout"] == views-1]
    if not rows or any(r["variant"] not in (0,1) or not 0 <= r["age"] < 32 for r in rows):
        raise SourceError("INTEGRITY", "Plasma vent row index differs")
    ages = 1+max(r["age"] for r in rows)
    if len(rows) != 2*ages:
        raise SourceError("INTEGRITY", "Plasma vent bank has incomplete timing coverage")
    for row in rows:
        name = row["chunk"]
        if name not in spans:
            part = chunks[name]
            at = start+part["payload_offset"]
            words = [value for value, in struct.iter_unpack(">H",raw[at:at+part["bytes"]])]
            lines = []
            cursor, pixels = 0, 0
            while cursor < len(words):
                if len(words)-cursor < 3:
                    raise SourceError("INTEGRITY", "Truncated plasma vent span")
                y,x,n = words[cursor:cursor+3]
                end = cursor+3+n
                values = words[cursor+3:end]
                if not n or x+n > 320 or y >= height or end > len(words):
                    raise SourceError("INTEGRITY", "Invalid plasma vent span")
                if any(not 0 < value <= 0x7fff for value in values):
                    raise SourceError("INTEGRITY", "Invalid plasma vent RGB555 color")
                if y >= top and x < right and x+n > left:
                    clipped_x = max(left,x)
                    values = values[clipped_x-x:min(x+n,right)-x]
                    runs = []
                    first = 0
                    while first < len(values):
                        last = first+1
                        while last < len(values) and last-first < 128 and values[first] == values[last]:
                            last += 1
                        value = values[first]
                        length = last-first
                        runs.append((length,value))
                        if length > 1:
                            usage[value] += length-1
                        first = last
                    lines.append((y,clipped_x,len(values),runs))
                pixels += n
                cursor = end
            if pixels != row["pixels"]:
                raise SourceError("INTEGRITY", "Plasma vent span coverage differs")
            spans[name] = lines

    # A plain RGB555 word covers one pixel. A high-bit word covers a run
    # of one palette color. The palette changes storage, never the colors.
    palette = [value for value,_ in sorted(usage.items(), key=lambda item:(-item[1],item[0]))[:256]]
    indices = {value:i for i,value in enumerate(palette)}
    payload, lookup = [], {}
    for row in rows:
        name = row["chunk"]
        if name not in lookup:
            begin = len(payload)
            for y,x,n,runs in spans[name]:
                payload.extend(((y-top)<<9|x,n))
                for length,value in runs:
                    if length > 1 and value in indices:
                        payload.append(0x8000|(length-1)<<8|indices[value])
                    else:
                        payload.extend([value]*length)
            lookup[name] = begin,len(payload)-begin
        key = row["variant"],row["age"]
        if key in offsets:
            raise SourceError("INTEGRITY", "Duplicate plasma vent age")
        offsets[key] = lookup[name]
    if not payload or len(payload)*2 > 400000:
        raise SourceError("CAPACITY", "Plasma vent spans exceed the native Work RAM limit")
    payload_path.write_bytes(struct.pack(f">{len(payload)}H",*payload))
    # Expand RGB555 into independent lanes once, including room for
    # overlapping bursts, so repeated colors are ready for accumulation.
    lanes = [(rgb&31)|((rgb>>5)&31)<<10|(rgb>>10)<<20 for rgb in palette]
    lines = [f"#define VENT_AGES {ages}",f"#define VENT_ROWS {visible_rows}",
             f"#define VENT_PAYLOAD_BYTES {len(payload)*2}",f"#define VENT_PALETTE_COLORS {len(palette)}",
             f"#define VENT_LEFT {left}",f"#define VENT_RIGHT {right}",
             "static const uint32_t vent_palette[] = {"+",".join(map(str,lanes or [0]))+"};",
             "static const VentPatch vent_patches[2][VENT_AGES] = {"]
    for variant in range(2):
        lines.append("    {"+",".join(f"{{{at},{n}}}" for at,n in
                     (offsets[variant,age] for age in range(ages)))+"},")
    destination.write_text("\n".join(lines+["};",""]),encoding="ascii")


def installed_map(root, expected, index):
    receipt = installed_report(root / "GAME_DATA.json", expected, "saturn-game-data-v1")
    if receipt.get("map_count") != len(MAPS) or receipt.get("status") != "RUNTIME_INPUTS_PREPARED":
        raise SourceError("INTEGRITY", "Installer receipt lacks the multiplayer map inventory")
    reports = receipt["reports"]
    def component(name, schema):
        return installed_report(root / name, reports.get(name), schema)

    maps = component("worlds/saturn-maps/MAP_BUILD.json", "saturn-map-runtime-v1")
    render = component("render/RENDER_BUILD.json", "saturn-render-runtime-v1")
    gameplay = component("gameplay/MANIFEST.json", "saturn-gameplay-bundle-v1")
    effects = component("grenade-effects/MANIFEST.json", "saturn-grenade-effect-source-v1")
    for report in (maps,render,gameplay):
        if [(row["map"],row["edition"]) for row in report["maps"]] != list(MAPS):
            raise SourceError("INTEGRITY", "Installer map inventory order differs")
    m, r, g = (report["maps"][index] for report in (maps,render,gameplay))
    stem = f"MAP{index:02d}"
    if (m["map_file"] != stem+".HCM" or r["file"] != stem+".HCR" or
        m["map_sha256"] != r["map_sha256"] or m["source_sha256"] != r["source_sha256"] or
        m["source_sha256"] != g["source_sha256"] or gameplay["header"] != "gameplay_rules.h" or
        effects["map_count"] != len(MAPS) or effects["file"] != "GRENADE-FX.hsp"):
        raise SourceError("INTEGRITY", "Installer map assets disagree on source identity")
    water_trim = None
    if m["map"] == "deathisland":
        world = installed_report(root / "worlds/canonical/deathisland.json", m["canonical_sha256"],
                                 "source-world-pc-v1", limit=128 << 20)
        water_trim = death_island_water_trim(world)
        if (world["source_sha256"] != m["source_sha256"] or not water_trim or
                r.get("water_trim", water_trim) != water_trim):
            raise SourceError("INTEGRITY", "Death Island shoreline policy differs from the original map")
    return {
        "index": index, "map": m["map"], "edition": m["edition"],
        "source_sha256": m["source_sha256"], "rules_record_sha256": g["sha256"],
        "receipt_sha256": expected, "water_trim": water_trim,
        "inputs": {"WORLD.HCM": (root / "worlds/saturn-maps" / m["map_file"], m["map_sha256"]),
                   "WORLD.HCR": (root / "render" / r["file"], r["sha256"])},
        "rules": (root / "gameplay/gameplay_rules.h", gameplay["header_sha256"]),
        "effects": (root / "grenade-effects/GRENADE-FX.hsp", effects["sha256"]),
    }


def installed_report(path, expected, schema, *, limit=16 << 20):
    path = checked_path(path)
    if path.stat().st_size > limit:
        raise SourceError("CAPACITY", "Installer report exceeds its size bound")
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != expected:
        raise SourceError("INTEGRITY", "Installer report differs from its receipt")
    report = json.loads(data)
    schemas = (schema,) if isinstance(schema, str) else schema
    if not isinstance(report, dict) or (schema is not None and report.get("schema") not in schemas):
        raise SourceError("INTEGRITY", "Installer report schema differs")
    return report


def _verify_render_receipts(root, reports):
    """Verify shared render inputs once per disc, including older indirect receipts."""
    map_name = "worlds/saturn-maps/MAP_BUILD.json"
    render_name = "render/RENDER_BUILD.json"
    maps = installed_report(root / map_name, reports.get(map_name), "saturn-map-runtime-v1")
    render = installed_report(root / render_name, reports.get(render_name), "saturn-render-runtime-v1")
    if render.get("map_build_sha256", reports[map_name]) != reports[map_name]:
        raise SourceError("INTEGRITY", "The render and map receipts disagree.")

    # Older cooks bind SOURCE_BUILD only through the map and render receipts.
    # Every declared link must agree, even when the outer inventory omits it.
    for name, schema, key, parents in (
        ("worlds/SOURCE_BUILD.json", "world-source-build-v1", "source_build_sha256", (maps, render)),
        ("render/MATERIAL_INPUTS.json", "saturn-environment-material-inputs-v1", "material_inputs_sha256", (render,)),
    ):
        hashes = [parent[key] for parent in parents if key in parent]
        if name in reports:
            hashes.append(reports[name])
        if not hashes:
            continue
        if any(digest != hashes[0] for digest in hashes):
            raise SourceError("INTEGRITY", f"Conflicting render input receipts for {name}.")
        installed_report(root / name, hashes[0], schema)


def installed_frontend(root, expected, indices):
    report = installed_report(root / "GAME_DATA.json", expected, "saturn-game-data-v1")
    reports = report["reports"]
    _verify_render_receipts(root, reports)
    combined = bind_menu_runtime(root / "menu", expected_manifest_sha256=reports["menu/MENU-RUNTIME.json"])
    if "MENURING.BIN" not in combined["paths"]:
        raise SourceError("MISSING_SOURCE", "The combined menu requires the source title scene")
    combined["maps"] = [installed_map(root, expected, i) for i in indices]
    render = installed_report(root / "render/RENDER_BUILD.json", reports["render/RENDER_BUILD.json"],
                              "saturn-render-runtime-v1")
    for key in ("source_mips", "baked_only", "near32", "terrain_detail", "placement_priority", "filter_lightmaps"):
        if type(report.get(key, False)) is not bool:
            raise SourceError("INTEGRITY", "Invalid map rendering options")
        combined[key] = report.get(key, False)
    if (combined["source_mips"] != render.get("source_mips", False)
            or (combined["baked_only"] and "relief/MANIFEST.json" not in reports)):
        raise SourceError("INTEGRITY", "Rendering options differ from the prepared assets")
    if combined["filter_lightmaps"] and not combined["near32"]:
        raise SourceError("INTEGRITY", "Lightmap filtering requires adaptive textures.")
    if combined["placement_priority"] and not combined["near32"]:
        raise SourceError("INTEGRITY", "Placement priority requires adaptive textures.")
    if combined["terrain_detail"] and not combined["near32"]:
        raise SourceError("INTEGRITY", "Terrain detail requires adaptive textures.")
    if combined["near32"] and (not combined["source_mips"] or combined["baked_only"] or "relief/MANIFEST.json" not in reports):
        raise SourceError("INTEGRITY", "Missing live lighting or mipmaps for 32x32 materials")
    if "relief/MANIFEST.json" in reports:
        extra = installed_report(root / "relief/MANIFEST.json", reports["relief/MANIFEST.json"], "saturn-relief-v1")
        if (extra.get("filter_lightmaps", False) is not combined["filter_lightmaps"] or
                (combined["filter_lightmaps"] and (type(extra.get("lightmap_filter_version")) is not int or
                                                  extra["lightmap_filter_version"] not in (1, 2, 3, 4, 5, 6, 7, 8, 9)))):
            raise SourceError("INTEGRITY", "Lightmap filtering changed. Prepare game assets again.")
        if (extra.get("placement_priority", False) is not combined["placement_priority"] or
                (combined["placement_priority"] and (type(extra.get("priority_version")) is not int or
                                                     extra["priority_version"] != 1))):
            raise SourceError("INTEGRITY", "Placement priority changed. Prepare game assets again.")
        if combined["terrain_detail"] and extra.get("terrain_version") != 1:
            raise SourceError("INTEGRITY", "Unsupported terrain data. Prepare game assets again.")
        if extra.get("lightmap_filter_version") in (6, 7, 8, 9) and extra.get("albedo_filter_version") != 1:
            raise SourceError("INTEGRITY", "Missing texture filter data. Prepare game assets again.")
        if extra.get("lightmap_filter_version") in (5, 6, 7, 8, 9) and extra.get("attachment_version") != 1:
            raise SourceError("INTEGRITY", "Missing effect lighting data. Prepare game assets again.")
        if extra.get("lightmap_filter_version") in (8, 9) and (
                type(extra.get("diffuse_response_version")) is not int or extra["diffuse_response_version"] != 1):
            raise SourceError("INTEGRITY", "Missing material response data. Prepare game assets again.")
        if extra.get("lightmap_filter_version") == 9 and (
                type(extra.get("fallback_light_version")) is not int or extra["fallback_light_version"] != 2):
            raise SourceError("INTEGRITY", "Missing adaptive light mappings. Prepare game assets again.")
        if extra.get("lightmap_filter_version") in (7, 8) and (
                type(extra.get("fallback_light_version")) is not int or extra["fallback_light_version"] != 1):
            raise SourceError("INTEGRITY", "Missing fallback light data. Prepare game assets again.")
        if extra.get("terrain_detail", False) is not combined["terrain_detail"]:
            raise SourceError("INTEGRITY", "Terrain layers changed. Prepare game assets again.")
        if extra.get("near32", False) is not combined["near32"]:
            raise SourceError("INTEGRITY", "Incompatible near texture bank. Prepare game assets again.")
        if combined["near32"] and (extra.get("close_source") != 64 or extra.get("light_corners") != 24
                                   or extra.get("light_scale") is not True):
            raise SourceError("INTEGRITY", "Close texture data changed. Prepare game assets again.")
        if not combined["baked_only"] and extra.get("light_version") != 2:
            raise SourceError("INTEGRITY", "Live lighting changed. Prepare game assets again.")
        if extra["render"] != reports["render/RENDER_BUILD.json"] or len(extra["maps"]) != len(MAPS):
            raise SourceError("INTEGRITY", "Unbound lighting inventory")
        for item in combined["maps"]:
            index = item["index"]
            r = extra["maps"][index]
            if (r["map"] != item["map"] or r["edition"] != item["edition"] or
                r["source"] != item["source_sha256"] or r["base"] != item["inputs"]["WORLD.HCR"][1]):
                raise SourceError("INTEGRITY", "Lighting differs from installed map")
            item["inputs"]["WORLD.HCR"] = (root / "relief" / f"MAP{index:02d}.HCR", r["render"])
            if not combined["baked_only"]:
                item["inputs"]["WORLD.HBL"] = (root / "relief" / f"MAP{index:02d}.HBL", r["bank"])
        combined["relief"] = not combined["baked_only"]
    cards_dir = root / "menu-cards"
    card_report = installed_report(cards_dir / "MENU-CARDS.json", reports["menu-cards/MENU-CARDS.json"],
                                   "saturn-menu-map-cards-v2")
    cards = checked_path(cards_dir / "MENUCARD.BIN")
    card_bytes = 2048 + len(MAPS) * 8192
    if cards.stat().st_size != card_bytes or card_report["bytes"] != card_bytes:
        raise SourceError("INTEGRITY", "Combined map cards lack the full preview inventory")
    combined["cards"] = cards.read_bytes()
    if hashlib.sha256(combined["cards"]).hexdigest() != card_report["sha256"]:
        raise SourceError("INTEGRITY", "Map card data differs from the installer")
    return combined


def read_menu_payload(binding, name):
    record = binding["manifest"]["files"][name]
    path = checked_path(binding["paths"][name])
    with path.open("rb") as stream:
        data = stream.read(record["bytes"] + 1)
    if len(data) != record["bytes"] or hashlib.sha256(data).hexdigest() != record["sha256"]:
        raise SourceError("INTEGRITY", "Menu payload differs from the installer receipt")
    return data


def effect_fixture(pack, expected, world=False, timed=False, selected=None):
    if pack.stat().st_size > 32 << 20:
        raise SourceError("CAPACITY", "Effect source pack exceeds the fixture budget")
    raw = pack.read_bytes()
    if hashlib.sha256(raw).hexdigest() != expected:
        raise SourceError("INTEGRITY", "Effect source pack differs from the qualified cook")
    metadata = inspect_pack(raw, limit=32 << 20)
    if metadata.get("content") != "grenade-detonation-sprites-v1":
        raise SourceError("INTEGRITY", "Expected the original grenade source pack")
    deps = world_dependencies(ROOT)
    layouts = load_layouts(reader_path=deps["layout_reader"], definition_root=deps["definitions_root"],
                           manifest_path=deps["layout_manifest"])
    if not matches_layout_receipt(layouts, metadata["layout_sha256"], metadata["layout_reader_sha256"]):
        raise SourceError("INTEGRITY", "Effect fixture tag definitions differ from the cook")
    state_fields = fields(layouts, "ParticleSystemTypeParticleState")
    chunks = {row["name"]: row for row in metadata["chunks"]}
    payload = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) // 16 * 16
    name = selected["map"] if selected else "beavercreek"
    rows = [row for row in metadata["maps"] if row["map"] == name]
    if len(rows) != 1:
        raise SourceError("INTEGRITY", "Selected map lacks a unique original effect binding")
    page = rows[0]
    if selected and (page["source_sha256"] != selected["source_sha256"] or
                     page["rules_sha256"] != selected["rules_record_sha256"]):
        raise SourceError("INTEGRITY", "Selected map effect and gameplay provenance differs")
    states = [row["events"][0]["systems"][0]["types"][0]["particle_states"] for row in page["detonations"]]
    sprites = (states[0][0], states[0][1], states[1][0])
    lines, frames, extents = [], [], []
    def q16(value):
        return round(65536 * value)
    for i, state in enumerate(sprites):
        key, = state["sequences"]
        frame = page["sequences"][key]["frames"][0]
        left, top, right, bottom = frame["rect"]
        width, height = right - left, bottom - top
        part = chunks[frame["chunk"]]
        data = bytearray(raw[payload + part["payload_offset"]:payload + part["payload_offset"] + part["bytes"]])
        state_bytes = bytes.fromhex(state["raw"])
        alpha, red, green, blue = struct.unpack_from("<4f", state_bytes, state_fields["color 1"][0])
        if len(data) != width * height * 4 or not all(0 <= value <= 1 for value in (alpha, red, green, blue)):
            raise SourceError("INTEGRITY", "Invalid effect fixture frame or modulation")
        if not timed:
            for offset in range(0, len(data), 4):
                for channel, tint in enumerate((red, green, blue, alpha)):
                    data[offset+channel] = round(data[offset+channel] * tint)
        lines.append(f"static const uint8_t effect_{i}[] = {{")
        lines.extend("    " + ",".join(str(x) for x in data[j:j+32]) + "," for j in range(0, len(data), 32))
        lines.append("};")
        frames.append(f"    {{effect_{i}, sizeof(effect_{i}), {width}, {height}, {state['blend']}}},")
        if world:
            scale = struct.unpack_from("<2f", state_bytes, state_fields["scale"][0])[1]
            u0, v0, u1, v1 = frame["uv"]
            rx, ry = frame["registration"]
            if timed:
                scale = 1
            extent = tuple(q16(scale*p) for p in (width, height, width*rx/(u1-u0), height*ry/(v1-v0)))
            if not 0 < extent[2] <= extent[0] or not 0 < extent[3] <= extent[1]:
                raise SourceError("INTEGRITY", "Invalid authored billboard extent")
            extents.append("    {" + ", ".join(map(str,extent)) + "},")
    lines += ["static const HcEffectFrame effect_frames[] = {", *frames, "};", ""]
    if world:
        lines += ["static const HcBillboardExtent effect_extents[] = {", *extents, "};"]
        if timed:
            lifetimes = []
            for name, row, mapping in zip(("frag", "plasma"), states, ((0,1,1), (2,2,2))):
                duration = 0
                lines.append(f"static const HcGrenadeVisualStage {name}_stages[] = {{")
                if len(row) != len(mapping):
                    raise SourceError("INTEGRITY", "Unexpected grenade sprite state chain")
                for i, (state, frame_index) in enumerate(zip(row,mapping)):
                    if (state["sequences"],state["blend"]) != (sprites[frame_index]["sequences"],
                                                               sprites[frame_index]["blend"]):
                        raise SourceError("INTEGRITY", "Grenade state cannot reuse the selected sprite sequence")
                    raw_state = bytes.fromhex(state["raw"])
                    alpha, red, green, blue = struct.unpack_from("<4f", raw_state, state_fields["color 1"][0])
                    scale = q16(struct.unpack_from("<2f", raw_state, state_fields["scale"][0])[1])
                    hold, transition = (round(30*state[key][1]) for key in ("duration", "transition"))
                    if not (0 < scale < 65536 and min(hold,transition) >= 0 and
                            all(0 <= x <= 1 for x in (red,green,blue,alpha))) or (i == len(row)-1 and transition):
                        raise SourceError("INTEGRITY", "Unsupported authored grenade phase")
                    duration += hold + transition
                    tint = ", ".join(str(round(255*x)) for x in (red,green,blue,alpha))
                    lines.append(f"    {{{hold}, {transition}, {scale}, {frame_index}, {{{tint}}}}},")
                lines.append("};")
                lifetimes.append(duration)
        else:
            lifetimes = [round(30 * (row[0]["duration"][1] or row[0]["transition"][1])) for row in states]
        lines += ["static const uint16_t effect_lifetimes[HC_GRENADES] = {" +
                  ", ".join(map(str,lifetimes)) + "};", ""]
    return "\n".join(lines)


def validate_hill_bank(data, hill_sha):
    """Validate both animation tables, including the zero-filled sector tails."""
    if (len(data) != 22528 or hashlib.sha256(data).hexdigest() != hill_sha or data[:8] != struct.pack(">4sI", b"HHL1", 9984)
            or any(data[16:2048])):
        raise SourceError("INTEGRITY", "Invalid hill texture bank")
    for edition in range(2):
        start = 2048 + edition * 10240
        if (zlib.crc32(data[start:start+9984]) != struct.unpack_from(">I", data, 8+4*edition)[0]
                or any(data[start+9984:start+10240])):
            raise SourceError("INTEGRITY", "Invalid hill edition checksum")
        for frame in range(24):
            pos = start + frame*416
            palette = struct.unpack_from(">16H", data, pos)
            if (palette[0] or palette[15] or any(c and c < 0x8000 for c in palette) or
                    not any(data[pos+32:pos+416])):
                raise SourceError("INTEGRITY", "Invalid hill palette or empty frame")


def validate_objective_bank(data):
    """Check both editions and every sprite before placing them on disc."""
    if (len(data) < 2048 or len(data) > 768 * 1024 or
            data[:16] != struct.pack(">4sIII", b"HCFL", 4, 24, len(data))):
        raise SourceError("INTEGRITY", "Expected the current held objective bank")
    row = struct.Struct(">4H4i3I")
    if any(data[16 + 24 * row.size:1024]) or any(data[1832 + 8 * 16:2048]):
        raise SourceError("INTEGRITY", "Unexpected objective metadata")
    for edition in range(2):
        begin = 1024 + edition * 400
        expected, = struct.unpack_from(">I", data, 1824 + 4 * edition)
        if zlib.crc32(data[begin:begin + 400]) != expected:
            raise SourceError("INTEGRITY", "Invalid objective grip checksum")
    offset = 2048
    for i in range(24):
        edition, slot, w, h, width, height, x, y, start, size, crc = row.unpack_from(data, 16 + i * row.size)
        first_person = slot >= 6
        if slot in (6, 7):
            max_width, max_size = 160, 35840
        else:
            max_width, max_size = 128, (17408 if first_person else 9216)
        if first_person:
            viewport = 112 if slot >= 9 else 224
            valid = (width > 0 and height > 0 and 0 <= x <= 320 - width and 0 <= y <= viewport - height)
        else:
            valid = (0 < width <= 131072 and 0 < height <= 131072 and 0 <= x <= width and 0 <= y <= height)
        if ((edition, slot) != divmod(i, 12) or w % 8 or not 8 <= w <= max_width or not 1 <= h <= 128
                or not valid or size > max_size
                or start != offset or size != w * h * 2 or start + size > len(data)
                or zlib.crc32(data[start:start + size]) != crc):
            raise SourceError("INTEGRITY", "Invalid objective sprite or checksum")
        shared = {3: 0, 4: 1, 5: 2, 7: 6, 10: 9}.get(slot)
        if shared is not None:
            other = row.unpack_from(data, 16 + (12 * edition + shared) * row.size)
            if (other[2:4] != (w, h) or data[other[8]:other[8] + size] != data[start:start + size]
                    or (first_person and other[4:8] != (width, height, x, y))):
                raise SourceError("INTEGRITY", "Shared objective textures differ")
        offset += (size + 2047) & ~2047
    # Each edition has flag and skull swings in both viewport layouts.
    for index in range(8):
        start, length, meta_crc, payload_crc = struct.unpack_from(">4I", data, 1832 + 16 * index)
        if (start != offset or length % 2048 or not 4096 <= length <= 17 * 2048 or
                start + length > len(data)):
            raise SourceError("INTEGRITY", "Invalid objective swing block bounds")
        meta = data[start:start + 2048]
        payload = data[start + 2048:start + length]
        if zlib.crc32(meta) != meta_crc or zlib.crc32(payload) != payload_crc:
            raise SourceError("INTEGRITY", "Invalid objective swing checksum")
        fields = struct.unpack_from(">4s14H", meta)
        magic, slot, fp_count, fp_key, fp_samples, tp_count, tp_key = fields[:7]
        used = fields[11]
        if (magic != b"SWG1" or slot != index or fp_samples != 7 or fields[7:11] != (5, 24, 32, 5)
                or not 7 <= fp_count <= 64 or fp_key >= fp_count
                or not 5 <= tp_count <= 64 or tp_key >= tp_count or any(fields[12:])
                or any(meta[152:160]) or any(meta[170:176]) or any(meta[476:])):
            raise SourceError("INTEGRITY", "Invalid objective swing metadata")
        hidden, = struct.unpack_from(">Q", meta, 144)
        if hidden >> fp_count:
            raise SourceError("INTEGRITY", "Hidden objective frame outside source animation")
        actor_frames = struct.unpack_from(">5H", meta, 160)
        if actor_frames[-1] >= tp_count or any(a >= b for a, b in zip(actor_frames, actor_frames[1:])):
            raise SourceError("INTEGRITY", "Invalid third-person swing frame order")
        for gx, gy, rx, ry, dx, dy in struct.iter_unpack(">6h", meta[176:476]):
            if (not -512 <= gx <= 768 or not -512 <= gy <= 768
                    or any(abs(axis) > 256 for axis in (rx, ry, dx, dy))):
                raise SourceError("INTEGRITY", "Invalid objective swing hand projection")

        # The first 25 tiles use the actor palette. Each first-person crop
        # follows immediately with its own 16-color palette and packed pixels.
        cursor = 5 * 5 * 24 * 32 // 2
        viewport = 112 if index & 1 else 224
        previous = -1
        for frame, units, tw, th, x, y, w, h in struct.iter_unpack(">8H", meta[32:144]):
            end = cursor + 32 + tw * th // 2
            if (not previous < frame < fp_count or units * 8 != cursor or end > len(payload)
                    or tw % 8 or not 8 <= tw <= 160 or th % 2 or not 2 <= th <= 128
                    or not w or not h or x + w > 320 or y + h > viewport):
                raise SourceError("INTEGRITY", "Invalid first-person swing frame")
            palette = struct.unpack_from(">16H", payload, cursor)
            if palette[0] or min(palette[1:]) < 0x8000 or not any(payload[cursor + 32:end]):
                raise SourceError("INTEGRITY", "Invalid swing palette or empty first-person frame")
            previous, cursor = frame, end
        if cursor != used or (used + 2047) // 2048 * 2048 != len(payload) or any(payload[used:]):
            raise SourceError("INTEGRITY", "Unexpected objective swing payload or sector padding")
        offset += length
    if offset != len(data):
        raise SourceError("INTEGRITY", "Unexpected objective bank length")


def build(views, *, stream=False, resident=False, map_geometry=False, dual_turn=False,
          test_list_limit=None, fail_second=False, effect_pack=None, effect_sha=None, effect_control=False,
          effect_prepared=False, effect_live=False, effect_timed=False, interactive=False,
          actor_pack=None, actor_sha=None, actor_death_pack=None, actor_death_sha=None,
          actor_framing=False, span_cull=False,
          viewmodel_pack=None, viewmodel_sha=None, sound_pack=None, sound_sha=None,
          reticle_pack=None, reticle_sha=None, ammo_pack=None, ammo_sha=None,
          rifle_pack=None, rifle_sha=None, rifle_control=False, player_hud_pack=None, player_hud_sha=None,
          tracer_rules=None, tracer_rules_sha=None, tracer_pack=None, tracer_sha=None, tracer_control=False,
          muzzle_pack=None, muzzle_sha=None, muzzle_control=False, plasma_pack=None, plasma_sha=None,
          charge_audio=False, vent_clock=None, vent_clock_sha=None,
          vent_pack=None, vent_pack_sha=None, profile=False, voice_pack=None, voice_sha=None, pvs_cache=False, selected=None, sandbox_cycle=False,
          combined_menu=None, shotgun_fixture=False, combined_shotgun=False, combined_sniper=False,
          output_dir=None, cancel=None,
          announcer_pack=None, announcer_sha=None, ctf_flags_pack=None, ctf_flags_sha=None, hill_pack=None, hill_sha=None,
          sequential_views=False, static_view_cache=False, impact_pack=None, impact_sha=None,
          meter_pack=None, meter_sha=None, meter_control=False, compact_rifle_display=False, vehicle_assets=None,
          vehicle_drive_report=None, teleporter_pack=None, teleporter_sha=None,
          proj_fx_pack=None, proj_fx_sha=None, shield_fx_pack=None, shield_fx_sha=None,
          pickups_pack=None, pickups_sha=None,
          fp_arm_mask_pack=None, fp_arm_mask_sha=None,
          feedback_audio_pack=None, feedback_audio_sha=None,
          powerup_audio_pack=None, powerup_audio_sha=None,
          vehicle_hybrid_disc=None, vehicle_hybrid_sha=None, skybox_pack=None, skybox_sha=None,
          all_weapons=False):
    has_plasma = bool(plasma_pack or (viewmodel_pack and viewmodel_pack.name == "MATCHFP.HCB"))
    if vehicle_assets and not (combined_menu and interactive and actor_pack and viewmodel_pack and map_geometry):
        raise SourceError("INVALID_ARGUMENT", "Placed vehicles require the combined match renderer")
    if (bool(meter_pack) != bool(meter_sha) or (meter_pack and not has_plasma) or
            (meter_control and not meter_pack)):
        raise SourceError("INVALID_ARGUMENT", "Weapon meter playback requires its verified plasma pose and source banks")
    if bool(impact_pack) != bool(impact_sha) or (impact_pack and not (selected and interactive and effect_live)):
        raise SourceError("INVALID_ARGUMENT", "Weapon impact playback requires a verified installed interactive map")
    if sequential_views and views != 2:
        raise SourceError("INVALID_ARGUMENT", "Sequential viewport submission requires split-screen support")
    if static_view_cache and not (views == 2 and stream and selected and map_geometry):
        raise SourceError("INVALID_ARGUMENT", "Static view cache requires a streamed installed split-screen map")
    if compact_rifle_display and not (stream and selected and map_geometry and rifle_pack):
        raise SourceError("INVALID_ARGUMENT", "Compact rifle display requires a streamed map and verified rifle bank")
    if bool(actor_death_pack) != bool(actor_death_sha) or (actor_death_pack and not actor_pack):
        raise SourceError("INVALID_ARGUMENT", "Settled death poses require the verified actor banks")
    if combined_sniper and not combined_shotgun:
        raise SourceError("INVALID_ARGUMENT", "The combined sniper loadout requires the expanded weapon banks")
    if combined_shotgun and (not combined_menu or not viewmodel_pack or not sound_pack):
        raise SourceError("INVALID_ARGUMENT", "Combined shotgun requires a source-built menu and weapon banks")
    if bool(player_hud_pack) != bool(player_hud_sha) or (player_hud_pack and not (interactive and map_geometry)):
        raise SourceError("INVALID_ARGUMENT", "Player HUD requires an interactive map and its verified bank")
    if shotgun_fixture and (not selected or not interactive or not viewmodel_pack or not sound_pack or
                            combined_menu or sandbox_cycle or plasma_pack):
        raise SourceError("INVALID_ARGUMENT", "The shotgun fixture requires an installed match and its weapon banks")
    if sandbox_cycle and (views != 1 or not interactive or not viewmodel_pack or plasma_pack):
        raise SourceError("INVALID_ARGUMENT", "The solo sandbox probe requires rifle and pistol presentation")
    if pvs_cache and not map_geometry:
        raise SourceError("INVALID_ARGUMENT", "PVS caching requires prepared map geometry")
    if (vent_clock is None) != (vent_clock_sha is None) or (vent_clock and not has_plasma):
        raise SourceError("INVALID_ARGUMENT", "Vent timing requires the verified clock and plasma preview")
    if (vent_pack is None) != (vent_pack_sha is None) or (vent_pack and not vent_clock):
        raise SourceError("INVALID_ARGUMENT", "Vent presentation requires the verified clock and spans")
    if (voice_pack is None) != (voice_sha is None) or (voice_pack and not sound_pack):
        raise SourceError("INVALID_ARGUMENT", "Resident match voice requires the verified match sound bank")
    if bool(announcer_pack) != bool(announcer_sha) or (announcer_pack and not (voice_pack and map_geometry and interactive)):
        raise SourceError("INVALID_ARGUMENT", "Streamed announcements require a verified voice bank and interactive map")
    if bool(ctf_flags_pack) != bool(ctf_flags_sha) or (ctf_flags_pack and not (
            combined_menu and not resident and interactive and announcer_pack and actor_pack and viewmodel_pack and player_hud_pack)):
        raise SourceError("INVALID_ARGUMENT", "CTF development requires a streamed menu build and verified flag, voice, actor, weapon and HUD banks")
    if charge_audio and not (has_plasma and sound_pack):
        raise SourceError("INVALID_ARGUMENT", "Charge audio requires the plasma preview and sound bank")
    if (tracer_rules is None) != (tracer_rules_sha is None) or (tracer_rules and not (interactive and effect_live)):
        raise SourceError("INVALID_ARGUMENT", "Tracer rules require a verified interactive match")
    if (tracer_pack is None) != (tracer_sha is None) or (tracer_pack and not tracer_rules) or (tracer_control and not tracer_pack):
        raise SourceError("INVALID_ARGUMENT", "Tracer drawing requires its verified pack and gameplay rules")
    if (muzzle_pack is None) != (muzzle_sha is None) or (muzzle_pack and not (interactive and viewmodel_pack)) or (muzzle_control and not muzzle_pack):
        raise SourceError("INVALID_ARGUMENT", "Muzzle playback requires the source bank and live viewmodels")
    if (plasma_pack is None) != (plasma_sha is None) or (plasma_pack and not (interactive and viewmodel_pack and tracer_rules)):
        raise SourceError("INVALID_ARGUMENT", "Plasma playback requires verified live rules and both viewmodel banks")
    dep = saturn_toolchain(ROOT)
    suffix = ("-resident" if resident else "-stream" if stream else "") + (f"-list{test_list_limit}" if test_list_limit else "")
    if map_geometry:
        suffix += "-map"
    if selected:
        suffix += f"-{selected['index']:02d}"
    if combined_menu:
        suffix += "-combined-" + "-".join(f"{row['index']:02d}" for row in combined_menu["maps"])
    if dual_turn:
        suffix += "-dual-turn"
    if effect_pack:
        suffix += "-match" if interactive else "-fx-timed" if effect_timed else "-fx-live" if effect_live else "-fx-prepared" if effect_prepared else "-fx"
        if effect_control:
            suffix += "-control"
    if actor_pack:
        suffix += "-actors"
    if actor_framing:
        suffix += "-framing"
    if span_cull:
        suffix += "-span-cull"
    if pvs_cache:
        suffix += "-pvs-cache"
    if sequential_views:
        suffix += "-sequential"
    if static_view_cache:
        suffix += "-static-view"
    if sandbox_cycle:
        suffix += "-sandbox-cycle"
    if shotgun_fixture:
        suffix += "-shotgun"
    if combined_shotgun:
        suffix += "-combined-shotgun"
    if combined_sniper:
        suffix += "-combined-sniper"
    if viewmodel_pack:
        suffix += "-viewmodels"
    if plasma_pack:
        suffix += "-plasma"
    if sound_pack:
        suffix += "-sound"
    if voice_pack:
        suffix += "-voice"
    if announcer_pack:
        suffix += "-announcer"
    if ctf_flags_pack:
        suffix += "-ctf-dev"
    if charge_audio:
        suffix += "-charge"
    if vent_clock:
        suffix += "-vent-clock"
    if vent_pack:
        suffix += "-vent-spans"
    if reticle_pack:
        suffix += "-reticles"
    if ammo_pack:
        suffix += "-ammo"
    if rifle_pack:
        suffix += "-rifle-display-control" if rifle_control else "-rifle-display"
    if compact_rifle_display:
        suffix += "-compact"
    if player_hud_pack:
        suffix += "-player-hud"
    if tracer_rules:
        suffix += "-tracers"
    if tracer_pack:
        suffix += "-visual-control" if tracer_control else "-visual"
    if muzzle_pack:
        suffix += "-muzzle-control" if muzzle_control else "-muzzle"
    if impact_pack:
        suffix += "-impacts"
    if meter_pack:
        suffix += "-meter-control" if meter_control else "-meter"
    if profile:
        suffix += "-profile"
    if output_dir is not None:
        out = _private_output(output_dir)
        out.mkdir(parents=True, exist_ok=False)
    else:
        out = ROOT / ("build/saturn-render-scene-" + str(views) + suffix + ("-fault" if fail_second else ""))
        if not out.parent.is_dir() or out.resolve().parent != (ROOT / "build").resolve():
            raise SourceError("UNSAFE_PATH", "Probe output escapes build directory")
        out.mkdir(exist_ok=True)
    cd = out / "cd"
    cd.mkdir(exist_ok=True)
    inventory = {}

    def stage_disc_file(name, data):
        path = cd / name
        inventory[name] = DiscFile(path, hashlib.sha256(data).hexdigest(), len(data))
        path.write_bytes(data)

    def record_generated_member(name):
        path = cd / name
        inventory[name] = DiscFile(path, sha(path), path.stat().st_size)
    stream_inputs = selected["inputs"] if selected else (LIVE_INPUTS if effect_live else STREAM_INPUTS)
    if combined_menu:
        stream_inputs = {path.name: (path, expected) for row in combined_menu["maps"]
                         for path, expected in row["inputs"].values()}
    selective_map = selected is not None and map_geometry and not resident
    map_member = f"MAP{selected['index']:02d}.HCM" if selective_map else "WORLD.HCM"
    if selective_map:
        stream_inputs = {map_member if name == "WORLD.HCM" else name: value
                         for name, value in stream_inputs.items()}
    allowed = {"0.BIN", "NOTICES.TXT"} | (stream_inputs.keys() if stream else set())
    if combined_menu:
        allowed.update(("MENUDATA.BIN", "MENUCARD.BIN", "MENURING.BIN"))
    if actor_pack:
        allowed.add("ACTORCOL.HCC")
    if actor_death_pack:
        allowed.add("ACTORDED.HCC")
    if vehicle_assets:
        allowed.add("VEHICLES.HCS")
    is_banded_vm = bool(viewmodel_pack and viewmodel_pack.name == "MATCHFP.HCB")
    is_weapfx_muzzle = bool(muzzle_pack and muzzle_pack.name == "WEAPFX.HCS")
    if viewmodel_pack:
        allowed.add("MATCHFP.HCB" if is_banded_vm else "MATCHFP.HCF")
    if plasma_pack:
        allowed.add("PLASMAFP.HCB")
    if meter_pack and combined_menu:
        allowed.update(f"METER{i}.BIN" for i in range(4))
    if sound_pack:
        allowed.add("MATCHSFX.HCA")
    if voice_pack:
        allowed.add("MATCHVOX.HCV")
    if announcer_pack:
        allowed.add("MATCHANN.HVA")
    if ctf_flags_pack:
        allowed.add("CTFFLAG.HCF")
    if bool(hill_pack) != bool(hill_sha) or (hill_pack and not ctf_flags_pack):
        raise SourceError("INTEGRITY", "Hill effects require the checked objective bundle")
    if hill_pack:
        allowed.add("HILL.HFX")
    if reticle_pack:
        allowed.add("RETICLE.HUD")
    if ammo_pack:
        allowed.add("AMMO.HUD")
    if rifle_pack:
        allowed.add("RIFLE.HUD")
    if player_hud_pack:
        allowed.add("PLAYER.HUD")
    if muzzle_pack:
        if is_weapfx_muzzle:
            allowed.add("WEAPFX.HCS")
        else:
            allowed.update(("MUZZLE0.BIN", "MUZZLE1.BIN"))
    if vent_pack:
        allowed.add("PLASVENT.BIN")
    if teleporter_pack:
        allowed.add("TELEPORT.HCT")
    if skybox_pack:
        allowed.add("SKYBOX.HCB")
    if proj_fx_pack:
        allowed.add("PROJFX.HCP")
    if shield_fx_pack:
        allowed.add("SHIELDFX.HCS")
    if pickups_pack:
        allowed.add("PICKUPS.HCP")
    if fp_arm_mask_pack:
        allowed.add("FPARMS.HCM")
    if feedback_audio_pack:
        allowed.add("SHIELD.HCA")
    if powerup_audio_pack:
        allowed.add("POWERUP.HCA")
    if vehicle_hybrid_disc:
        allowed.add("VEHHYBR.HCB")
    if any(p.name not in allowed or not p.is_file() or p.is_symlink() for p in cd.iterdir()):
        raise SourceError("UNSAFE_PATH", "Unexpected probe disc input")
    fixture_inputs = {} if combined_menu else INPUTS
    for name, (folder, expected) in fixture_inputs.items():
        data = (ROOT / folder / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != expected:
            raise SourceError("INTEGRITY", "Frozen render asset differs from pin")
        (out / name).write_bytes(data)
    if effect_pack:
        effects_header = effect_fixture(effect_pack, effect_sha, world=effect_live, timed=effect_timed, selected=selected)
        if combined_menu:
            for row in combined_menu["maps"]:
                if row != selected and effects_header != effect_fixture(
                        effect_pack, effect_sha, world=effect_live, timed=effect_timed, selected=row):
                    raise SourceError("INTEGRITY", "Combined maps require distinct grenade presentation data")
        (out / "effect_probe_inputs.h").write_text(effects_header, encoding="ascii")
    cc = dep / "Compiler/WINDOWS/bin/sh-elf-gcc.exe"
    env = os.environ.copy()
    env["PATH"] = str(cc.parent) + os.pathsep + env.get("PATH", "")
    (out / "build.log").write_bytes(b"")

    def run(*argv):
        if cancel and cancel():
            raise Cancelled()
        proc = subprocess.run(argv, cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        with (out / "build.log").open("ab") as stream:
            stream.write(proc.stdout)
        if proc.returncode:
            raise SourceError("BUILD_FAILED", "The Saturn build tool failed. See the private build log.")

    target = ROOT / "target/saturn"
    src = ROOT / "src"
    engine = dep / "jo_engine"
    sources = [
        target / "render_scene_probe.c", target / "scene_transaction.c", target / "scene_order.c", target / "source_camera_guard.c",
        target / "map_render.c", src / "map_bank.c", src / "visibility.c",
        src / "collision_loader.c", src / "collision.c",
        target / "render_patch_cache.c", target / "world_clip.c", src / "render_patch_bank.c",
        target / "input_action_bridge.c", target / "pad_capture.c", src / "input.c",
        src / "input_capture.c", src / "input_calibration.c",
    ]
    sources.extend(engine / (name + ".c") for name in (
        "font", "input", "physics", "core", "math", "malloc", "tools", "palette", "sprites", "map", "list",
        "sprite_animator", "image", "vdp2", "time", "vdp1_command_pipeline", "vdp2_malloc",
        "smpc", "dsp", "3d", "model", "light", "glow", "slave",
    ))
    flags = [
        "-m2", "-mb", "-O2", "-flto", "-std=gnu99", "-fms-extensions", "-fno-common", "-ffast-math",
        "-fno-ident", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
        "-fno-isolate-erroneous-paths-dereference", "-fno-builtin", "-Wall", "-Wextra",
        "-Werror=incompatible-pointer-types", "-DJO_NTSC_VERSION", "-DJO_FRAMERATE=1",
        "-DJO_COMPILE_WITH_3D_SUPPORT", "-DJO_COMPILE_WITH_DUAL_CPU_SUPPORT",
        "-DJO_COMPILE_WITH_PRINTF_SUPPORT", "-DHC_RENDER_WORLD_CLIP",
        f"-DJO_VDP1_MAX_COMMANDS={96 if combined_menu else 1000}",
        "-DJO_GLOBAL_MEMORY_SIZE_FOR_MALLOC=32768", f"-DJO_MAX_SPRITE={(960 if (plasma_pack or is_banded_vm) else 2400) if combined_menu and (muzzle_pack or tracer_pack or plasma_pack or is_banded_vm) else 3204}", "-DJO_MAX_FILE_IN_IMAGE_PACK=1",
        "-DJO_MAP_MAX_LAYER=1", "-DJO_MAX_SPRITE_ANIM=1",
        "-DJO_MAX_FS_BACKGROUND_JOBS=" + ("5" if selective_map else "1"),
        "-DHC_RENDER_PROBE_VIEWS=" + str(views), "-I" + str(engine), "-I" + str(out), "-Iinclude",
        "-ffile-prefix-map=" + str(ROOT) + "=.",
    ]
    if profile:
        flags.append("-DHC_RENDER_PROFILE")
        sources.append(target / "render_profile.c")
    if stream:
        sources.extend([target / "disc_io.c", engine / "fs.c"])
        flags.extend(["-DHC_RENDER_PROBE_STREAM", "-DJO_COMPILE_WITH_FS_SUPPORT"])
        for name, (path, expected) in stream_inputs.items():
            path = checked_path(ROOT / path)
            if path.stat().st_size > 16 << 20:
                raise SourceError("CAPACITY", "Scene input bank exceeds its bound")
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() != expected:
                raise SourceError("INTEGRITY", "Source stream fixture differs from pin")
            stage_disc_file(name, data)
        def c_hash(digest):
            return ", ".join(f"0x{v:02x}" for v in bytes.fromhex(digest))

        stream_definition = ""
        if combined_menu:
            stream_definition = (
                "static const struct {\n"
                "    const char *map, *patch;\n"
                "    HcHash hash, source_hash;\n"
                "    uint32_t hidden_first, hidden_count;\n"
                "} combined_maps[HC_MAPS] = {\n"
                + "".join(
                    f'    [{row["index"]}] = {{"{row["inputs"]["WORLD.HCM"][0].name}", '
                    f'"{row["inputs"]["WORLD.HCR"][0].name}", '
                    f'{{{{{c_hash(row["inputs"]["WORLD.HCM"][1])}}}}}, '
                    f'{{{{{c_hash(row["source_sha256"])}}}}}, '
                    f'{(row["water_trim"] or {}).get("first", 0)}u, {(row["water_trim"] or {}).get("count", 0)}u}},\n'
                    for row in combined_menu["maps"]) + "};\n")
        else:
            stream_definition = "static const HcHash stream_map_sha = {{" + c_hash(stream_inputs[map_member][1]) + "}};\n"
        source_hash = ""
        if selective_map:
            if not combined_menu:
                source_hash = c_hash(selected["source_sha256"])
            sources.append(target / "runtime_map.c")
            flags.append("-DHC_RENDER_PROBE_SELECTIVE_MAP")
        trim = selected["water_trim"] if selected else None
        trim_definitions = (f"#define HC_HIDDEN_SURFACE_FIRST {trim['first']}u\n"
                            f"#define HC_HIDDEN_SURFACE_COUNT {trim['count']}u\n" if trim else "")
        (out / "render_stream_inputs.h").write_text(
            stream_definition +
            ("static const HcHash stream_map_source_sha = {{" + source_hash + "}};\n" if source_hash else "") +
            (f"#define HC_SELECTED_MAP {selected['index']}\n" if selected else "") + trim_definitions, encoding="ascii")
    if test_list_limit:
        flags.append("-DHC_SCENE_TEST_LIST_LIMIT=" + str(test_list_limit))
    if resident:
        flags.append("-DHC_RENDER_PROBE_RESIDENT")
    if map_geometry:
        flags.append("-DHC_RENDER_PROBE_MAP")
    if span_cull:
        flags.append("-DHC_RENDER_PROBE_SPAN_CULL")
    if pvs_cache:
        flags.append("-DHC_RENDER_PROBE_PVS_CACHE")
    if sequential_views:
        flags.append("-DHC_RENDER_PROBE_SEQUENTIAL_VIEWS")
    if static_view_cache:
        flags.append("-DHC_RENDER_PROBE_STATIC_VIEW")
    if sandbox_cycle:
        flags.append("-DHC_RENDER_PROBE_SANDBOX_CYCLE")
    if shotgun_fixture:
        flags.append("-DHC_RENDER_PROBE_SHOTGUN")
    if combined_shotgun:
        flags.append("-DHC_RENDER_PROBE_COMBINED_SHOTGUN")
    if combined_sniper:
        flags.append("-DHC_RENDER_PROBE_COMBINED_SNIPER")
    if dual_turn:
        flags.append("-DHC_RENDER_PROBE_DUAL_TURN")
    if fail_second:
        flags.append("-DHC_SCENE_TEST_FAIL_SECOND")
    if effect_pack and (not effect_control or effect_live):
        flags.append("-DHC_RENDER_PROBE_EFFECTS")
        sources.append(src / "effect_blend.c")
        if effect_prepared:
            flags.append("-DHC_RENDER_PROBE_EFFECTS_PREPARED")
    if effect_live:
        flags.append("-DHC_RENDER_PROBE_EFFECTS_LIVE")
        if effect_timed:
            flags.append("-DHC_RENDER_PROBE_EFFECTS_TIMED")
        if effect_control:
            flags.append("-DHC_RENDER_PROBE_EFFECTS_LIVE_CONTROL")
        sources.extend(src / (name + ".c") for name in
                       ("grenade_vfx", "sim", "collision_sweep", "collision_materials", "core", "registry"))
        default_path, default_sha = selected["rules"] if selected else (ROOT / LIVE_RULES[0], LIVE_RULES[1])
        rules_path = tracer_rules or default_path
        rules_sha = tracer_rules_sha or default_sha
        if selected and rules_sha != default_sha:
            raise SourceError("INTEGRITY", "Selected map requires its installed gameplay rules")
        if rules_path.stat().st_size > 1 << 20:
            raise SourceError("CAPACITY", "Probe gameplay rules exceed the header limit")
        rules = rules_path.read_bytes()
        if hashlib.sha256(rules).hexdigest() != rules_sha:
            raise SourceError("INTEGRITY", "Probe gameplay rules differ from the verified cook")
        if tracer_rules:
            flags.append("-DHC_RENDER_PROBE_TRACERS")
        if tracer_pack:
            tracer_maps = combined_menu["maps"] if combined_menu else (selected,) if selected else None
            tracer_fixture(tracer_pack,tracer_sha,out / "tracer_source.h",tracer_maps)
            flags.append("-DHC_RENDER_PROBE_TRACER_VISUAL")
            if tracer_control:
                flags.append("-DHC_RENDER_PROBE_TRACER_CONTROL")
            sources.append(target / "tracer_layer.c")
        (out / "gameplay_rules.h").write_bytes(rules)
    if interactive:
        flags.append("-DHC_RENDER_PROBE_INTERACTIVE")
        sources.extend(target / (name + ".c") for name in ("match_driver", "game_runtime", "game_input"))
        sources.extend(src / (name + ".c") for name in ("session", "menu", "timing"))
    if combined_menu:
        flags.append("-DHC_RENDER_PROBE_COMBINED")
        if combined_menu.get("relief"):
            flags.append("-DHC_RELIEF")
            if combined_menu.get("near32"):
                flags.append("-DHC_NEAR32")
            sources.append(target / "relief.c")
        sources.extend(target / name for name in ("menu_frontend.c", "menu_runtime.c", "menu_mapcards.c"))
        for name in ("MENUDATA.BIN", "MENURING.BIN"):
            stage_disc_file(name, read_menu_payload(combined_menu, name))
        stage_disc_file("MENUCARD.BIN", combined_menu["cards"])
    if actor_pack:
        if actor_pack.stat().st_size > 448 << 10:
            raise SourceError("INTEGRITY", "Actor sprite bank exceeds the match proof limit")
        data = actor_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != actor_sha:
            raise SourceError("INTEGRITY", "Actor sprite bank differs from the cook")
        if ctf_flags_pack and data[:8] not in (struct.pack(">4sHH",b"HCCS",2,18), struct.pack(">4sHH",b"HCCS",3,18), struct.pack(">4sHH",b"HCCS",4,18)):
            raise SourceError("MISSING_SOURCE", "The CTF development build requires original team-color sprite frames")
        stage_disc_file("ACTORCOL.HCC", data)
        flags.append("-DHC_RENDER_PROBE_ACTORS")
        sources.extend((target / "actor_layer.c", src / "actor_color_sprite.c"))
    if actor_death_pack:
        if actor_death_pack.stat().st_size > 448 << 10:
            raise SourceError("INTEGRITY", "Death-pose bank exceeds the match proof limit")
        data = actor_death_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != actor_death_sha:
            raise SourceError("INTEGRITY", "Death-pose bank differs from the cook")
        stage_disc_file("ACTORDED.HCC", data)
        flags.append("-DHC_SATURN_ACTOR_DEATH_POSE")
    if vehicle_assets:
        from installer.vehicle_runtime import vehicle_source_header
        path, expected, policy = vehicle_assets
        if path.stat().st_size > 256 << 10:
            raise SourceError("CAPACITY", "Vehicle atlas exceeds the native disc budget")
        data = path.read_bytes()
        header = vehicle_source_header(data, expected, policy, combined_menu["maps"])
        (out / "vehicle_source.h").write_bytes(header)
        stage_disc_file("VEHICLES.HCS", data)
        flags.append("-DHC_RENDER_PROBE_VEHICLES")
        sources.append(target / "vehicle_layer.c")
        if vehicle_drive_report:
            from installer.vehicle_runtime import chassis_supports, warthog_drive_header
            supports = {}
            if vehicle_hybrid_disc:
                if not vehicle_hybrid_sha or vehicle_hybrid_disc.stat().st_size > 2 << 20:
                    raise SourceError("INTEGRITY", "Hybrid vehicle source exceeds its limit")
                bank = vehicle_hybrid_disc.read_bytes()
                if hashlib.sha256(bank).hexdigest() != vehicle_hybrid_sha:
                    raise SourceError("INTEGRITY", "Hybrid vehicle source changed")
                supports = chassis_supports(bank)
            (out / "vehicle_drive_source.h").write_bytes(warthog_drive_header(vehicle_drive_report[0],combined_menu["maps"],supports))
            flags.append("-DHC_MATCH_WARTHOGS")
            sources.extend(src / (name + ".c") for name in ("match_warthog", "vehicle_motion"))
    elif vehicle_drive_report:
        raise SourceError("INVALID_ARGUMENT", "Warthog driving requires original vehicle presentation")
    if actor_framing:
        flags.append("-DHC_RENDER_PROBE_ACTOR_FRAMING")
    viewmodel_bytes = None
    plasma_bytes = None
    if viewmodel_pack:
        vm_limit = (12 << 20) if is_banded_vm else (8 << 20)
        if viewmodel_pack.stat().st_size > vm_limit:
            raise SourceError("INTEGRITY", "Viewmodel bank exceeds the match proof limit")
        viewmodel_bytes = viewmodel_pack.read_bytes()
        if hashlib.sha256(viewmodel_bytes).hexdigest() != viewmodel_sha:
            raise SourceError("INTEGRITY", "Viewmodel bank differs from the cook")
        if is_banded_vm:
            stage_disc_file("MATCHFP.HCB", viewmodel_bytes)
            flags.extend(("-DHC_RENDER_PROBE_VIEWMODELS", "-DHC_RENDER_PROBE_VIEWMODEL_BANDED",
                          "-DHC_RENDER_PROBE_PLASMA"))
        else:
            stage_disc_file("MATCHFP.HCF", viewmodel_bytes)
            flags.extend(("-DHC_RENDER_PROBE_VIEWMODELS", "-DHC_RENDER_VIEWMODEL_RESERVE"))
        sources.extend((target / "viewmodel_layer.c", src / "fp_sprite.c"))
    if plasma_pack and not is_banded_vm:
        if plasma_pack.stat().st_size > 2 << 20:
            raise SourceError("CAPACITY", "Packed plasma poses exceed the match proof limit")
        plasma_bytes = plasma_pack.read_bytes()
        if hashlib.sha256(plasma_bytes).hexdigest() != plasma_sha:
            raise SourceError("INTEGRITY", "Packed plasma poses differ from the cook")
        stage_disc_file("PLASMAFP.HCB", plasma_bytes)
        flags.append("-DHC_RENDER_PROBE_PLASMA")
    if viewmodel_bytes is not None and not is_banded_vm:
        (out / "viewmodel_reserve.h").write_bytes(
            reservation_header(viewmodel_bytes, plasma_bytes, resident_plasma=bool(combined_menu)))
    if meter_pack:
        deps = world_dependencies(ROOT)
        definitions = load_layouts(reader_path=deps["layout_reader"], definition_root=deps["definitions_root"],
                                   manifest_path=deps["layout_manifest"])
        meter_members = {} if combined_menu else None
        (out / "plasma_meter_source.h").write_bytes(
            meter_header(meter_pack, meter_sha, definitions, viewmodel_bytes, disc_members=meter_members))
        if meter_members is not None:
            flags.append("-DHC_SATURN_PLASMA_METER_DISC")
            for name, data in meter_members.items():
                stage_disc_file(name, data)
        flags.append("-DHC_RENDER_PROBE_PLASMA_METER")
        if meter_control:
            flags.append("-DHC_RENDER_PROBE_PLASMA_METER_CONTROL")
        sources.append(target / "plasma_meter_layer.c")
    if vent_clock:
        if vent_clock.stat().st_size > 4096:
            raise SourceError("CAPACITY", "Source vent clock exceeds its table limit")
        clock = vent_clock.read_bytes()
        if hashlib.sha256(clock).hexdigest() != vent_clock_sha:
            raise SourceError("INTEGRITY", "Source vent clock differs from the verified cook")
        (out / "overheat_clock.h").write_bytes(clock)
        flags.append("-DHC_SATURN_WEAPON_VENT")
        sources.append(src / "weapon_vent.c")
    if vent_pack:
        vent_fixture(vent_pack,vent_pack_sha,out / "plasma_vent_source.h",cd / "PLASVENT.BIN",views,
                     visible_rows=96 if rifle_pack and views == 1 else 80)
        record_generated_member("PLASVENT.BIN")
        flags.append("-DHC_RENDER_PROBE_VENT_SPANS")
        sources.append(target / "plasma_vent_layer.c")
    if charge_audio:
        flags.append("-DHC_SATURN_CHARGE_AUDIO")
        sources.append(target / "charge_audio.c")
    if muzzle_pack:
        if is_weapfx_muzzle:
            from installer.gameplay_muzzle import validate_weap_fx_bank
            if muzzle_pack.stat().st_size > 64 << 10:
                raise SourceError("CAPACITY", "Unified WEAPFX.HCS exceeds its disc limit")
            weapfx_data = muzzle_pack.read_bytes()
            if hashlib.sha256(weapfx_data).hexdigest() != muzzle_sha:
                raise SourceError("INTEGRITY", "Unified WEAPFX.HCS differs from the cook")
            validate_weap_fx_bank(weapfx_data)
            stage_disc_file("WEAPFX.HCS", weapfx_data)
        else:
            muzzle_fixture(muzzle_pack,muzzle_sha,out / "muzzle_source.h",cd,
                           solo_height=184 if combined_menu else 96 if rifle_pack else 80)
            for layout in range(2):
                record_generated_member(f"MUZZLE{layout}.BIN")
        flags.append("-DHC_RENDER_PROBE_MUZZLE")
        if muzzle_control:
            flags.append("-DHC_RENDER_PROBE_MUZZLE_CONTROL")
        sources.append(target / "muzzle_layer.c")
    if impact_pack:
        deps = world_dependencies(ROOT)
        definitions = load_layouts(reader_path=deps["layout_reader"], definition_root=deps["definitions_root"],
                                   manifest_path=deps["layout_manifest"])
        maps = combined_menu["maps"] if combined_menu else (selected,)
        (out / "weapon_impact_source.h").write_bytes(impact_header(impact_pack, impact_sha, maps, definitions))
        flags.append("-DHC_RENDER_PROBE_WEAPON_IMPACTS")
        sources.append(target / "weapon_impact_layer.c")
    if sound_pack:
        if sound_pack.stat().st_size > 16 << 20:
            raise SourceError("INTEGRITY", "Match sound bank exceeds the proof limit")
        data = sound_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != sound_sha:
            raise SourceError("INTEGRITY", "Match sound bank differs from the cook")
        stage_disc_file("MATCHSFX.HCA", data)
        flags.extend(("-DHC_RENDER_PROBE_MATCH_AUDIO","-DJO_COMPILE_WITH_AUDIO_SUPPORT"))
        sources.extend((target / "game_sfx_player.c",src / "game_sfx.c",src / "audio_pcm.c",engine / "audio.c"))
    if voice_pack:
        if voice_pack.stat().st_size > 4 << 20:
            raise SourceError("CAPACITY", "Resident match voice bank exceeds the proof limit")
        data = voice_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != voice_sha:
            raise SourceError("INTEGRITY", "Resident match voice bank differs from the cook")
        stage_disc_file("MATCHVOX.HCV", data)
        flags.append("-DHC_SATURN_MATCH_VOICE")
        sources.extend((target / "match_voice_audio.c",src / "match_voice.c"))
    if announcer_pack:
        if announcer_pack.stat().st_size > 16 << 20:
            raise SourceError("CAPACITY", "Announcer bank exceeds the build limit")
        data = announcer_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != announcer_sha:
            raise SourceError("INTEGRITY", "Announcer bank differs from the cook")
        if data[:16] != struct.pack(">4sIII", b"HCVA", 1, 19, 38):
            raise SourceError("MISSING_SOURCE", "Prepare game assets again for objective score audio.")
        stage_disc_file("MATCHANN.HVA",data)
        flags.append("-DHC_SATURN_MATCH_VOICE_STREAM")
    if ctf_flags_pack:
        if ctf_flags_pack.stat().st_size > 768 << 10:
            raise SourceError("CAPACITY", "CTF flag bank exceeds the build limit")
        data = ctf_flags_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != ctf_flags_sha:
            raise SourceError("INTEGRITY", "CTF flag bank differs from the cook")
        validate_objective_bank(data)
        stage_disc_file("CTFFLAG.HCF",data)
        flags.append("-DHC_RENDER_PROBE_CTF_FLAGS")
    if hill_pack:
        if hill_pack.stat().st_size != 22528:
            raise SourceError("INTEGRITY", "Incorrect hill bank size")
        data = hill_pack.read_bytes()
        validate_hill_bank(data, hill_sha)
        stage_disc_file("HILL.HFX", data)
        flags.append("-DHC_RENDER_HILL")
        sources.append(target / "ctf_flag_layer.c")
    if reticle_pack:
        if reticle_pack.stat().st_size > 64 << 10:
            raise SourceError("INTEGRITY", "Reticle bank exceeds the overlay limit")
        data = reticle_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != reticle_sha:
            raise SourceError("INTEGRITY", "Reticle bank differs from the cook")
        stage_disc_file("RETICLE.HUD", data)
        flags.append("-DHC_RENDER_PROBE_RETICLES")
        sources.append(target / "reticle_layer.c")
    if ammo_pack:
        if ammo_pack.stat().st_size > 32 << 10:
            raise SourceError("INTEGRITY", "Ammo counter bank exceeds the overlay limit")
        data = ammo_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != ammo_sha:
            raise SourceError("INTEGRITY", "Ammo counter bank differs from the cook")
        stage_disc_file("AMMO.HUD", data)
        flags.append("-DHC_RENDER_PROBE_AMMO")
        sources.append(target / "ammo_hud.c")
    if rifle_pack:
        if rifle_pack.stat().st_size > 96 << 10:
            raise SourceError("INTEGRITY", "Rifle display bank exceeds the overlay limit")
        data = rifle_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != rifle_sha:
            raise SourceError("INTEGRITY", "Rifle display bank differs from the cook")
        stage_disc_file("RIFLE.HUD", data)
        flags.append("-DHC_RENDER_PROBE_RIFLE_DISPLAY")
        if compact_rifle_display:
            flags.append("-DHC_RENDER_PROBE_RIFLE_COMPACT")
        if rifle_control:
            flags.append("-DHC_RENDER_PROBE_RIFLE_DISPLAY_CONTROL")
        sources.append(target / "rifle_display.c")
    if player_hud_pack:
        if player_hud_pack.stat().st_size > 56 << 10:
            raise SourceError("CAPACITY", "Player HUD exceeds the overlay limit")
        data = player_hud_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != player_hud_sha:
            raise SourceError("INTEGRITY", "Player HUD differs from the verified cook")
        stage_disc_file("PLAYER.HUD", data)
        flags.append("-DHC_RENDER_PROBE_PLAYER_HUD")
        sources.append(target / "player_hud.c")
    if all_weapons:
        flags.append("-DHC_RENDER_PROBE_ALL_WEAPONS")
    if teleporter_pack:
        if bool(teleporter_pack) != bool(teleporter_sha) or teleporter_pack.stat().st_size > 512 << 10:
            raise SourceError("INTEGRITY", "Teleporter shader pack is invalid")
        data = teleporter_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != teleporter_sha:
            raise SourceError("INTEGRITY", "Teleporter shader pack differs from the verified cook")
        verify_teleporter_pack(data)
        stage_disc_file("TELEPORT.HCT", data)
        flags.append("-DHC_RENDER_PROBE_TELEPORTERS")
        sources.append(target / "teleporter_layer.c")
    if skybox_pack:
        if bool(skybox_pack) != bool(skybox_sha) or skybox_pack.stat().st_size > 4 << 20:
            raise SourceError("INTEGRITY", "Skybox panorama pack is invalid")
        data = skybox_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != skybox_sha:
            raise SourceError("INTEGRITY", "Skybox panorama pack differs from the verified cook")
        stage_disc_file("SKYBOX.HCB", data)
        flags.append("-DHC_RENDER_PROBE_SKYBOX")
        sources.append(target / "skybox_layer.c")
    if proj_fx_pack:
        if bool(proj_fx_pack) != bool(proj_fx_sha) or proj_fx_pack.stat().st_size > 2 << 20:
            raise SourceError("INTEGRITY", "Projectile FX pack is invalid")
        data = proj_fx_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != proj_fx_sha:
            raise SourceError("INTEGRITY", "Projectile FX pack differs from the verified cook")
        stage_disc_file("PROJFX.HCP", data)
        flags.append("-DHC_RENDER_PROBE_PROJ_FX")
        if target / "tracer_layer.c" not in sources:
            sources.append(target / "tracer_layer.c")
    if shield_fx_pack:
        if bool(shield_fx_pack) != bool(shield_fx_sha) or shield_fx_pack.stat().st_size > 1 << 20:
            raise SourceError("INTEGRITY", "Shield FX pack is invalid")
        data = shield_fx_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != shield_fx_sha:
            raise SourceError("INTEGRITY", "Shield FX pack differs from the verified cook")
        stage_disc_file("SHIELDFX.HCS", data)
        flags.append("-DHC_RENDER_PROBE_SHIELD_FX")
        sources.append(target / "shield_fx_layer.c")
    if pickups_pack:
        if bool(pickups_pack) != bool(pickups_sha) or pickups_pack.stat().st_size > 32 << 10:
            raise SourceError("INTEGRITY", "Pickup sprite pack is invalid")
        data = pickups_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != pickups_sha:
            raise SourceError("INTEGRITY", "Pickup sprite pack differs from the verified cook")
        stage_disc_file("PICKUPS.HCP", data)
        flags.append("-DHC_RENDER_PROBE_PICKUPS")
        sources.append(target / "pickup_layer.c")
    if fp_arm_mask_pack:
        if bool(fp_arm_mask_pack) != bool(fp_arm_mask_sha) or fp_arm_mask_pack.stat().st_size > 32 << 10:
            raise SourceError("INTEGRITY", "First-person arm mask bank is invalid")
        data = fp_arm_mask_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != fp_arm_mask_sha:
            raise SourceError("INTEGRITY", "First-person arm mask bank differs from the verified cook")
        stage_disc_file("FPARMS.HCM", data)
        flags.append("-DHC_RENDER_PROBE_FP_ARM_MASK")
    if feedback_audio_pack:
        if bool(feedback_audio_pack) != bool(feedback_audio_sha) or feedback_audio_pack.stat().st_size > 512 << 10:
            raise SourceError("INTEGRITY", "Shield feedback audio bank is invalid")
        data = feedback_audio_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != feedback_audio_sha:
            raise SourceError("INTEGRITY", "Shield feedback audio bank differs from the verified cook")
        stage_disc_file("SHIELD.HCA", data)
        flags.append("-DHC_SATURN_FEEDBACK_AUDIO")
    if powerup_audio_pack:
        if bool(powerup_audio_pack) != bool(powerup_audio_sha) or powerup_audio_pack.stat().st_size > 512 << 10:
            raise SourceError("INTEGRITY", "Powerup audio bank is invalid")
        data = powerup_audio_pack.read_bytes()
        if hashlib.sha256(data).hexdigest() != powerup_audio_sha:
            raise SourceError("INTEGRITY", "Powerup audio bank differs from the verified cook")
        stage_disc_file("POWERUP.HCA", data)
    if vehicle_hybrid_disc:
        if not vehicle_assets or bool(vehicle_hybrid_disc) != bool(vehicle_hybrid_sha) or vehicle_hybrid_disc.stat().st_size > 2 << 20:
            raise SourceError("INTEGRITY", "Hybrid vehicle disc bank is invalid")
        data = vehicle_hybrid_disc.read_bytes()
        if hashlib.sha256(data).hexdigest() != vehicle_hybrid_sha:
            raise SourceError("INTEGRITY", "Hybrid vehicle disc bank differs from the verified cook")
        stage_disc_file("VEHHYBR.HCB", data)
        flags.append("-DHC_RENDER_PROBE_VEHICLE_HYBRID_DISC")
    objects = []
    build_inputs = tuple(sources) + tuple(
        path for directory in (ROOT / "include/hc", src, target) for path in sorted(directory.glob("*.h")))
    source_hashes = {path: sha(path) for path in build_inputs}
    try:
        renderer = winding_fix(engine / "3d.c", out / "jo_3d_winding.c")
    except ValueError as error:
        raise SourceError("INTEGRITY", str(error)) from error
    renderer_hash = sha(renderer)
    hot_sources = {"scene_order.c", "collision_sweep.c",
                   "portal_visibility.c", "math.c", "slave.c"}
    for index, source in enumerate(sources):
        obj = out / ("%u.o" % index)
        fixture_flags = ["-Wno-unused-variable", "-Wno-unused-const-variable"] if map_geometry and source.name == "render_scene_probe.c" else []
        opt_flags = ["-Os", "-fno-inline-small-functions", "-fno-ipa-cp-clone"] if combined_menu and source.name not in hot_sources else []
        compile_source = renderer if source == engine / "3d.c" else source
        run(cc, *flags, *opt_flags, *(REDIRECTS.get(source.name, ()) if source.parent == engine else ()),
            *fixture_flags, "-c", compile_source, "-o", obj)
        objects.append(obj)
    run(cc, "-m2", "-mb", "-c", engine / "start.S", "-o", out / "start.o")
    elf = out / "scene.elf"
    link_opt = ["-Os", "-fno-inline-small-functions", "-fno-ipa-cp-clone"] if combined_menu else []
    run(cc, "-m2", "-mb", "-flto", *link_opt, "-nostartfiles",
        "-Wl,-T," + str(dep / "Compiler/COMMON/jo.linker"),
        "-Wl,-Map," + str(out / "scene.map"), "-Wl,-e,___Start", out / "start.o", *objects, "-o", elf)
    if sha(renderer) != renderer_hash or any(sha(path) != expected for path, expected in source_hashes.items()):
        raise SourceError("INPUT_CHANGED", "Runtime source changed during compilation. Build again from a stable source tree.")
    boot = bytearray((dep / "Compiler/COMMON/IP.BIN").read_bytes())
    title = "HCE COMBINED PLAYTEST" if combined_menu else "SOURCE SCENE PROBE"
    for offset, size, value in [(0x10, 16, "HOMEBREW"), (0x20, 10, "HCRNDP07"), (0x2a, 6, "V0.001"),
                                (0x30, 8, "20261110"), (0x50, 16, "JE"), (0x60, 112, title)]:
        boot[offset:offset + size] = value.encode().ljust(size, b" ")
    (out / "IP.BIN").write_bytes(boot)
    run(cc.with_name("sh-elf-objcopy.exe"), "-O", "binary", elf, cd / "0.BIN")
    record_generated_member("0.BIN")
    notices = target / "THIRD-PARTY-NOTICES.txt"
    # Checkout line endings must not change the disc image.
    stage_disc_file("NOTICES.TXT", notices.read_bytes().replace(b"\r\n", b"\n"))
    for path in (*cd.iterdir(), cd):
        os.utime(path, (1794268800, 1794268800))
    if set(inventory) != allowed or {path.name for path in cd.iterdir()} != allowed:
        raise SourceError("INTEGRITY", "Disc staging inventory differs from the build recipe")
    image = out / "scene.bin"
    run(dep / "Compiler/WINDOWS/Other Utilities/mkisofs.exe", "-quiet", "-sysid", "SEGA SATURN",
        "-volid", "SOURCE_SCENE_PROBE", "-volset", "SOURCE_SCENE_PROBE", "-publisher", "HOMEBREW",
        "-preparer", "HOMEBREW", "-appid", "SOURCE SCENE PROBE", "-sectype", "data",
        "-generic-boot", out / "IP.BIN", "-o", image, cd)
    _normalize_and_verify(image, inventory, b"HCRNDP07", 256 << 20, Budget(180, cancel))
    disc = image.read_bytes().lower()
    for machine_path in (str(ROOT), ROOT.as_posix()):
        if machine_path.encode().lower() in disc:
            raise SourceError("INTEGRITY", "Machine path present in probe disc")
    cue = out / "scene.cue"
    cue_lines = ['FILE "scene.bin" BINARY', '  TRACK 01 MODE1/2048', '    INDEX 01 00:00:00']
    if combined_menu:
        (out / "title.bin").write_bytes(read_menu_payload(combined_menu, "TITLE.RAW"))
        cue_lines.append('FILE "title.bin" BINARY')
        for track in combined_menu["manifest"]["title_music"]["tracks"]:
            cue_lines.extend((f"  TRACK {track['track']:02d} AUDIO", f"    INDEX 01 {cue_time(track['start_sector'])}"))
    cue.write_text("\n".join(cue_lines)+"\n", encoding="ascii")
    receipt = {
        "schema": "saturn-render-scene-build-v2", "views": views, "jo_revision": PIN,
        "jo_renderer_sha256": renderer_hash,
        "sequential_views": sequential_views,
        "static_view_cache": static_view_cache,
        "stream": stream, "resident": resident, "map_geometry": map_geometry, "dual_turn": dual_turn,
        "installed_map": ({key:selected[key] for key in ("index","map","edition","source_sha256","receipt_sha256","water_trim")}
                          if selected else None),
        "combined_maps": ([row["index"] for row in combined_menu["maps"]] if combined_menu else None),
        "map_cards_sha256": (hashlib.sha256(combined_menu["cards"]).hexdigest() if combined_menu else None),
        "player_hud_sha256": player_hud_sha,
        "title_music_sha256": (combined_menu["manifest"]["files"]["TITLE.RAW"]["sha256"] if combined_menu else None),
        "test_list_limit": test_list_limit, "injected_batch_failure": fail_second,
        "effect_pack_sha256": effect_sha, "effect_control": effect_control,
        "effect_prepared": effect_prepared,
        "effect_live": effect_live, "effect_timed": effect_timed, "live_rules_sha256": rules_sha if effect_live else None,
        "interactive_match": interactive, "tracer_source_sha256": tracer_sha, "tracer_control": tracer_control,
        "vehicle_atlas_sha256": vehicle_assets[1] if vehicle_assets else None,
        "vehicle_drive_source_sha256": vehicle_drive_report[1] if vehicle_drive_report else None,
        "muzzle_sha256": muzzle_sha, "muzzle_control": muzzle_control, "impact_source_sha256": impact_sha,
        "actor_color_sha256": actor_sha,
        "actor_framing_replay": actor_framing,
        "span_culling": span_cull, "pvs_cache": pvs_cache, "sandbox_cycle": sandbox_cycle,
        "shotgun_fixture": shotgun_fixture, "combined_shotgun": combined_shotgun, "combined_sniper": combined_sniper,
        "viewmodel_sha256": viewmodel_sha, "plasma_sha256": plasma_sha,
        "viewmodel_reservation_sha256": sha(out / "viewmodel_reserve.h") if (viewmodel_pack and not is_banded_vm) else None,
        "plasma_meter_sha256": meter_sha, "plasma_meter_control": meter_control,
        "sound_sha256": sound_sha, "voice_sha256": voice_sha, "charge_audio": charge_audio, "vent_clock_sha256": vent_clock_sha, "vent_pack_sha256": vent_pack_sha, "phase_profile": profile,
        "reticle_sha256": reticle_sha,
        "ammo_hud_sha256": ammo_sha,
        "announcer_sha256": announcer_sha,
        "ctf_flags_sha256": ctf_flags_sha,
        "hill_sha256": hill_sha,
        "rifle_display_sha256": rifle_sha,
        "rifle_display_control": rifle_control,
        "compact_rifle_display": compact_rifle_display,
        "bin_sha256": sha(image), "elf_sha256": sha(elf), "cue_sha256": sha(cue),
        "render_sources": {path.relative_to(ROOT).as_posix(): expected for path, expected in source_hashes.items()
                           if path.parent != engine},
        "inputs": {name: expected for name, (_, expected) in (fixture_inputs | (stream_inputs if stream else {})).items()},
        "disc_members": {name: {"bytes": f.bytes, "sha256": f.sha256} for name, f in sorted(inventory.items())},
        "notices_sha256": sha(notices),
    }
    (out / "RECEIPT.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    return receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--views", type=int, choices=(1, 2), required=True)
    parser.add_argument("--stream-patches", action="store_true")
    parser.add_argument("--resident-patches", action="store_true")
    parser.add_argument("--stream-map", action="store_true")
    parser.add_argument("--sequential-views", action="store_true")
    parser.add_argument("--static-view-cache", action="store_true")
    parser.add_argument("--combined-menu", action="store_true")
    parser.add_argument("--combined-maps", nargs="+", type=int, choices=range(len(MAPS)))
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--map-geometry", action="store_true")
    parser.add_argument("--installed-data", type=Path)
    parser.add_argument("--installed-sha256")
    parser.add_argument("--map-index", type=int, choices=range(len(MAPS)))
    parser.add_argument("--dual-turn", action="store_true")
    parser.add_argument("--test-list-limit", type=int, choices=(12,))
    parser.add_argument("--fail-second", action="store_true")
    parser.add_argument("--effect-pack", type=Path)
    parser.add_argument("--effect-sha256")
    parser.add_argument("--effect-control", action="store_true")
    parser.add_argument("--effect-prepared", action="store_true")
    parser.add_argument("--effect-live", action="store_true")
    parser.add_argument("--effect-timed", action="store_true")
    parser.add_argument("--interactive-match", action="store_true")
    parser.add_argument("--actor-colors", type=Path)
    parser.add_argument("--actor-colors-sha256")
    parser.add_argument("--actor-framing", action="store_true")
    parser.add_argument("--span-cull", action="store_true")
    parser.add_argument("--pvs-cache", action="store_true")
    parser.add_argument("--sandbox-cycle", action="store_true")
    parser.add_argument("--shotgun-fixture", action="store_true")
    parser.add_argument("--combined-shotgun", action="store_true")
    parser.add_argument("--viewmodel-bank", type=Path)
    parser.add_argument("--viewmodel-sha256")
    parser.add_argument("--plasma-bank", type=Path)
    parser.add_argument("--plasma-sha256")
    parser.add_argument("--plasma-meter-pack", type=Path)
    parser.add_argument("--plasma-meter-sha256")
    parser.add_argument("--plasma-meter-control", action="store_true")
    parser.add_argument("--sound-bank", type=Path)
    parser.add_argument("--sound-sha256")
    parser.add_argument("--voice-bank", type=Path)
    parser.add_argument("--voice-sha256")
    parser.add_argument("--announcer-bank", type=Path)
    parser.add_argument("--announcer-sha256")
    parser.add_argument("--ctf-dev-bank", type=Path)
    parser.add_argument("--ctf-dev-sha256")
    parser.add_argument("--charge-audio", action="store_true")
    parser.add_argument("--vent-clock", type=Path)
    parser.add_argument("--vent-clock-sha256")
    parser.add_argument("--vent-pack", type=Path)
    parser.add_argument("--vent-pack-sha256")
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--reticle-bank", type=Path)
    parser.add_argument("--reticle-sha256")
    parser.add_argument("--ammo-hud-bank", type=Path)
    parser.add_argument("--ammo-hud-sha256")
    parser.add_argument("--rifle-display-bank", type=Path)
    parser.add_argument("--rifle-display-sha256")
    parser.add_argument("--player-hud-bank", type=Path)
    parser.add_argument("--player-hud-sha256")
    parser.add_argument("--rifle-display-control",action="store_true")
    parser.add_argument("--compact-rifle-display", action="store_true")
    parser.add_argument("--tracer-rules", type=Path)
    parser.add_argument("--tracer-rules-sha256")
    parser.add_argument("--tracer-pack", type=Path)
    parser.add_argument("--tracer-pack-sha256")
    parser.add_argument("--tracer-control", action="store_true")
    parser.add_argument("--muzzle-pack", type=Path)
    parser.add_argument("--muzzle-pack-sha256")
    parser.add_argument("--muzzle-control", action="store_true")
    parser.add_argument("--impact-pack", type=Path)
    parser.add_argument("--impact-pack-sha256")
    args = parser.parse_args()
    selected = None
    if any((args.installed_data,args.installed_sha256,args.map_index is not None)):
        if (not args.installed_data or not args.installed_sha256 or args.map_index is None or
            not args.interactive_match or args.effect_pack or args.effect_sha256 or args.actor_framing):
            parser.error("Installed map selection requires a verified installer receipt and an interactive match")
        selected = installed_map(args.installed_data.resolve(strict=True),args.installed_sha256,args.map_index)
        args.effect_pack,args.effect_sha256 = selected["effects"]
    if bool(args.tracer_rules) != bool(args.tracer_rules_sha256) or (args.tracer_rules and not args.interactive_match):
        parser.error("Tracer rules require the interactive match and a verified header hash")
    if args.interactive_match:
        if not args.map_geometry or not args.effect_pack or args.effect_control or args.effect_prepared or args.dual_turn:
            parser.error("--interactive-match requires the source map and effect pack")
        args.effect_live = args.effect_timed = True
    if args.stream_map and (not selected or not args.map_geometry or args.resident_patches or args.vent_pack):
        parser.error("--stream-map requires installed map geometry and streamed patches")
    resident = args.resident_patches or (args.map_geometry and not args.stream_map)
    stream = args.stream_patches or resident or args.stream_map
    combined = None
    if args.combined_maps and not args.combined_menu:
        parser.error("--combined-maps requires --combined-menu")
    if args.combined_menu:
        if not selected or not args.interactive_match or not args.viewmodel_bank or not args.sound_bank or args.plasma_bank:
            parser.error("The combined menu fixture requires an installed rifle and pistol match with audio")
        indices = sorted(set(args.combined_maps or [selected["index"]]))
        if selected["index"] not in indices:
            parser.error("The starting map must appear in --combined-maps")
        combined = installed_frontend(args.installed_data.resolve(strict=True), args.installed_sha256, indices)
    if args.fail_second and (stream or not args.test_list_limit):
        parser.error("--fail-second requires the non-stream test list")
    if args.dual_turn and (args.views != 2 or not args.map_geometry):
        parser.error("--dual-turn requires a two-view map probe")
    if bool(args.effect_pack) != bool(args.effect_sha256) or (args.effect_control and not args.effect_pack):
        parser.error("Effect fixtures require a source pack and its verified hash")
    if args.effect_prepared and (not args.effect_pack or args.effect_control):
        parser.error("--effect-prepared requires the enabled effect fixture")
    if args.effect_live and (not args.map_geometry or not args.effect_pack or args.effect_prepared):
        parser.error("--effect-live requires the map and direct effect fixture")
    if args.effect_timed and not args.effect_live:
        parser.error("--effect-timed requires the source-world grenade fixture")
    if bool(args.actor_colors) != bool(args.actor_colors_sha256) or (args.actor_colors and not args.interactive_match):
        parser.error("Actor colors require the interactive match and a verified bank hash")
    if args.actor_framing and (not args.interactive_match or args.views != 2):
        parser.error("Actor framing requires a two-player interactive match")
    if args.span_cull and not args.map_geometry:
        parser.error("Span culling requires prepared source map geometry")
    if bool(args.viewmodel_bank) != bool(args.viewmodel_sha256) or (args.viewmodel_bank and not args.interactive_match):
        parser.error("Viewmodels require the interactive match and a verified bank hash")
    if bool(args.sound_bank) != bool(args.sound_sha256) or (args.sound_bank and not args.interactive_match):
        parser.error("Match sound requires the interactive match and a verified bank hash")
    if bool(args.voice_bank) != bool(args.voice_sha256) or (args.voice_bank and not args.sound_bank):
        parser.error("Resident voice requires the match sound bank and a verified voice hash")
    if bool(args.reticle_bank) != bool(args.reticle_sha256) or (args.reticle_bank and not args.interactive_match):
        parser.error("Reticles require the interactive match and a verified bank hash")
    if bool(args.ammo_hud_bank) != bool(args.ammo_hud_sha256) or (args.ammo_hud_bank and not args.reticle_bank):
        parser.error("Ammo HUD requires the reticle layer and a verified counter bank hash")
    if bool(args.rifle_display_bank) != bool(args.rifle_display_sha256) or (args.rifle_display_bank and not args.viewmodel_bank):
        parser.error("Rifle display requires the viewmodel layer and a verified display bank hash")
    if args.rifle_display_control and not args.rifle_display_bank:
        parser.error("Rifle display control requires the same display bank")
    print(json.dumps(build(args.views, stream=stream, resident=resident, map_geometry=args.map_geometry,
                           dual_turn=args.dual_turn, test_list_limit=args.test_list_limit,
                           fail_second=args.fail_second, effect_pack=args.effect_pack,
                           effect_sha=args.effect_sha256, effect_control=args.effect_control,
                           effect_prepared=args.effect_prepared, effect_live=args.effect_live,
                           effect_timed=args.effect_timed, interactive=args.interactive_match,
                           actor_pack=args.actor_colors, actor_sha=args.actor_colors_sha256,
                           actor_framing=args.actor_framing, span_cull=args.span_cull, pvs_cache=args.pvs_cache,
                           viewmodel_pack=args.viewmodel_bank, viewmodel_sha=args.viewmodel_sha256,
                           sound_pack=args.sound_bank,sound_sha=args.sound_sha256,
                           voice_pack=args.voice_bank,voice_sha=args.voice_sha256,
                           reticle_pack=args.reticle_bank,reticle_sha=args.reticle_sha256,
                           ammo_pack=args.ammo_hud_bank,ammo_sha=args.ammo_hud_sha256,
                           rifle_pack=args.rifle_display_bank,rifle_sha=args.rifle_display_sha256,
                           player_hud_pack=args.player_hud_bank,player_hud_sha=args.player_hud_sha256,
                           rifle_control=args.rifle_display_control, compact_rifle_display=args.compact_rifle_display,
                           tracer_rules=args.tracer_rules,tracer_rules_sha=args.tracer_rules_sha256,
                           tracer_pack=args.tracer_pack,tracer_sha=args.tracer_pack_sha256,
                           tracer_control=args.tracer_control,muzzle_pack=args.muzzle_pack,
                           muzzle_sha=args.muzzle_pack_sha256,muzzle_control=args.muzzle_control,
                           impact_pack=args.impact_pack,impact_sha=args.impact_pack_sha256,
                           plasma_pack=args.plasma_bank,plasma_sha=args.plasma_sha256,
                           meter_pack=args.plasma_meter_pack,meter_sha=args.plasma_meter_sha256,
                           meter_control=args.plasma_meter_control,
                           charge_audio=args.charge_audio, vent_clock=args.vent_clock,
                           vent_clock_sha=args.vent_clock_sha256, vent_pack=args.vent_pack,
                           vent_pack_sha=args.vent_pack_sha256, profile=args.profile, selected=selected, sandbox_cycle=args.sandbox_cycle,
                           combined_menu=combined, shotgun_fixture=args.shotgun_fixture,
                           sequential_views=args.sequential_views, static_view_cache=args.static_view_cache,
                           combined_shotgun=args.combined_shotgun, output_dir=args.output_dir,
                           announcer_pack=args.announcer_bank, announcer_sha=args.announcer_sha256,
                           ctf_flags_pack=args.ctf_dev_bank, ctf_flags_sha=args.ctf_dev_sha256), indent=2))


if __name__ == "__main__":
    try:
        main()
    except SourceError as error:
        sys.exit(f"{error.code}: {error}")

"""Cook owned retail UI art, font coverage and audio for the Saturn menu."""

from io import BytesIO
import hashlib
import json
import os
from pathlib import Path
import re
import struct

from PIL import Image

from .audio_decode import AudioDecoder
from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .scsp_pcm import encode_scsp_pcm
from .source_audio import prepare_audio_pack
from .source_bitmaps import PixelLimits, bitmap_records, decode_image, load_palette
from .source_ui_assets import retain_ui
from .source_world import _block, fields, load_layouts
from .xiso import _private_output


MENU_ROOT = "ui\\shell\\main_menu\\"
MENU_EVENTS = ("cursor", "forward", "back", "flag_failure")
BITMAP_WIDGETS = (
    ("logo", "halo_logo"),
    ("campaign", "main_menu_item_load_camp"),
    ("multiplayer", "main_menu_item_multiplayer"),
    ("settings", "main_menu_item_settings"),
    ("demos", "main_menu_item_game_demos"),
)


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _tag(reader, group, name):
    matches = [tag for tag in reader.tags if tag.group_name == group and tag.name == name]
    if len(matches) != 1 or matches[0].indexed:
        raise SourceError("MISSING_SOURCE", "Expected unique internal UI tag: " + name)
    return matches[0]


def _field(reader, definitions, address, kind, name):
    offset, field = fields(definitions, kind)[name]
    return reader.read(address + offset, field.size)


def _dependency(reader, definitions, address, kind, name, group):
    raw = _field(reader, definitions, address, kind, name)
    target = reader.tag(struct.unpack_from("<I", raw, 12)[0])
    if target is None or target.group_name != group or target.indexed:
        raise SourceError("INTEGRITY", "Invalid original UI dependency: " + name)
    return target


def _child_offsets(reader, definitions, tag):
    count, pointer, stride, kind = _block(reader, definitions, tag.address, "UIWidgetDefinition", "child widgets")
    if count > 32:
        raise SourceError("CAPACITY", "Menu widget child count exceeds runtime bound")
    result = {}
    for index in range(count):
        at = pointer + index * stride
        child = _dependency(reader, definitions, at, kind, "widget tag", "DeLa")
        if child.datum in result:
            raise SourceError("INTEGRITY", "Duplicate original menu child")
        result[child.datum] = tuple(struct.unpack("<h", _field(reader, definitions, at, kind, axis))[0]
                                    for axis in ("horizontal offset", "vertical offset"))
    return result


def _scaled(value, extent, source_extent):
    return (value * extent + source_extent // 2) // source_extent


def _artwork(reader, definitions, palette, budget):
    root = _tag(reader, "DeLa", MENU_ROOT + "main_menu")
    listing = _tag(reader, "DeLa", MENU_ROOT + "main_menu_select_list")
    parent_offsets = _child_offsets(reader, definitions, root)
    list_offsets = _child_offsets(reader, definitions, listing)
    if listing.datum not in parent_offsets:
        raise SourceError("INTEGRITY", "Menu list is absent from original root")
    source_bounds = struct.unpack("<4h", _field(reader, definitions, root.address, "UIWidgetDefinition", "bounds"))
    if source_bounds != (0, 0, 480, 640):
        raise SourceError("UNSUPPORTED_FORMAT", "Unexpected source menu viewport")
    layers = []
    for symbol, name in BITMAP_WIDGETS:
        budget.check(stage="menu-bitmap", asset=symbol)
        widget = _tag(reader, "DeLa", MENU_ROOT + name)
        tag = _dependency(reader, definitions, widget.address, "UIWidgetDefinition", "background bitmap", "bitm")
        bounds = struct.unpack("<4h", _field(reader, definitions, widget.address, "UIWidgetDefinition", "bounds"))
        top, left, bottom, right = bounds
        offsets = parent_offsets if symbol == "logo" else list_offsets
        if widget.datum not in offsets:
            raise SourceError("INTEGRITY", "Artwork widget is absent from its original parent")
        x, y = offsets[widget.datum]
        if symbol != "logo":
            parent_x, parent_y = parent_offsets[listing.datum]
            x, y = x + parent_x, y + parent_y
        x, y = x + left, y + top
        records = bitmap_records(reader, definitions, tag, limits=PixelLimits())
        if len(records) != (1 if symbol == "logo" else 2):
            raise SourceError("UNSUPPORTED_FORMAT", "Unexpected source menu bitmap variants")
        for record in records:
            if not (0 < right-left <= record.width and 0 < bottom-top <= record.height):
                raise SourceError("INTEGRITY", "Widget crop exceeds source bitmap")
            image = decode_image(reader, tag, record, limits=PixelLimits(), palette=palette,
                                 cancel=lambda: (budget.check(), False)[1])
            width = _scaled(x + right-left, 320, 640) - _scaled(x, 320, 640)
            height = _scaled(y + bottom-top, 224, 480) - _scaled(y, 224, 480)
            rgba = Image.frombytes("RGBA", (image.width, image.height), image.rgba)
            rgba = rgba.crop((0, 0, right-left, bottom-top)).resize((width, height), Image.Resampling.BOX).tobytes()
            layers.append(({"name": symbol, "variant": record.index, "widget": widget.name,
                            "widget_datum": widget.datum, "bitmap": tag.name, "bitmap_datum": tag.datum,
                            "source_bounds": bounds, "source_origin": [x, y], "source": image.provenance,
                            "x": _scaled(x, 320, 640), "y": _scaled(y, 224, 480),
                            "width": width, "height": height, "rgba_sha256": _sha(rgba)}, rgba))
    return layers


def _font(reader, definitions):
    metadata, chunks = retain_ui(reader, definitions)
    font = next((row for row in metadata["fonts"] if row["name"] == "ui\\small_ui"), None)
    if font is None or font["metrics"]["encoding"] != 0:
        raise SourceError("MISSING_SOURCE", "Original menu font is missing or unsupported")
    pixels = dict(chunks)[font["pixels"]["chunk"]]
    by_character = {row["character"]: row for row in font["glyphs"]}
    if len(by_character) != len(font["glyphs"]) or not set(range(32, 127)) <= by_character.keys():
        raise SourceError("INTEGRITY", "Original menu font lacks unique printable ASCII glyphs")
    glyphs, coverage = [], bytearray()
    for code in range(32, 127):
        glyph = dict(by_character[code], coverage_offset=len(coverage))
        first = glyph["pixel_offset"]
        raw = pixels[first:first+glyph["pixel_bytes"]]
        if _sha(raw) != glyph["pixel_sha256"]:
            raise SourceError("INTEGRITY", "Original font coverage hash differs")
        coverage.extend(raw)
        glyphs.append(glyph)
    return {"datum": font["datum"], "name": font["name"], "metrics": font["metrics"],
            "source_pixels_sha256": font["pixels"]["sha256"], "selected_glyphs": glyphs,
            "coverage_sha256": _sha(coverage)}, bytes(coverage)


def _chains(sound):
    ranges = sound["pitch_ranges"]
    if len(ranges) != 1:
        raise SourceError("UNSUPPORTED_FORMAT", "Menu sound needs one original pitch range")
    chain = ranges[0]["chains"]
    permutations = ranges[0]["permutations"]
    for start in range(chain["actual_count"]):
        indices = []
        index = start
        while index != 65535:
            indices.append(index)
            index = chain["next_indices"][index]
        yield [permutations[index] for index in indices]


def _title_dependencies(tags):
    loop = tags["sound\\music\\title1\\title1"]
    row = {field["name"]: field["values"][0] for field in loop["data"]["fields"]}
    tracks = row["tracks"]["items"]
    if len(tracks) != 1 or row["detail sounds"]["count"]:
        raise SourceError("UNSUPPORTED_FORMAT", "Unexpected original title music topology")
    fields_by_name = {field["name"]: field["values"][0] for field in tracks[0]["fields"]}
    for name in ("end", "alternate loop", "alternate end"):
        if fields_by_name[name]["datum"] != 0xffffffff:
            raise SourceError("UNSUPPORTED_FORMAT", "Unqualified title music branch")
    if fields_by_name["gain"]["value"] != 1 or fields_by_name["fade in duration"]["value"] != 0:
        raise SourceError("UNSUPPORTED_FORMAT", "Unqualified original title music gain")
    sounds = [tags[fields_by_name[name]["path"]] for name in ("start", "loop")]
    for sound, name in zip(sounds, ("start", "loop")):
        if sound["datum"] != fields_by_name[name]["datum"] or sound["class"] != "snd!":
            raise SourceError("INTEGRITY", "Title music dependency does not resolve exactly")
    return loop, tracks[0], sounds


def _audio(reader, definitions, tools, budget):
    def stopped():
        budget.check()
        return False

    pack = prepare_audio_pack(reader, definitions, cancel=stopped)
    tags = {row["name"]: row for row in pack.metadata["tags"]}
    payloads = dict(pack.chunks)
    loop, track, title_sounds = _title_dependencies(tags)
    decoder = AudioDecoder(tools)
    decoded = {}
    events, tracks = [], []
    music = bytearray()
    compressed = bytearray()

    def decode(sound, chain):
        out = bytearray()
        segments = []
        for permutation in chain:
            budget.check(stage="menu-audio", tag=sound["name"], permutation=permutation["index"])
            source = permutation["payloads"]["samples"]
            encoded = payloads[source["chunk"]]
            key = (source["sha256"], permutation["format"], sound["sample_rate_hz"], sound["channels"])
            if key not in decoded:
                decoded[key] = decoder.decode(encoded, format=key[1], rate=key[2], channels=key[3], cancel=stopped)
            value = decoded[key]
            out.extend(value["pcm_s16le"])
            segments.append({"permutation": permutation["index"], "source_sha256": key[0],
                             "pcm_sha256": value["pcm_sha256"], "frames": value["frames"]})
        return bytes(out), {"tag": sound["name"], "datum": sound["datum"],
                            "channels": sound["channels"], "rate": sound["sample_rate_hz"],
                            "pcm_sha256": _sha(out), "segments": segments,
                            "frames": len(out)//(2*sound["channels"])}

    with decoder:
        for name in MENU_EVENTS:
            sound = tags["sound\\sfx\\ui\\" + name]
            chains = tuple(_chains(sound))
            if len(chains) != 1:
                raise SourceError("UNSUPPORTED_FORMAT", "Unqualified menu event permutation choice")
            pcm, row = decode(sound, chains[0])
            if len(pcm) % 32:
                raise SourceError("CAPACITY", "Menu event exceeds exact SCSP DMA alignment")
            native = encode_scsp_pcm(pcm, rate=row["rate"], channels=row["channels"])
            events.append((dict(row, name=name, scsp_sha256=_sha(native)), native))
        for role, sound in zip(("intro", "loop"), title_sounds):
            if (sound["sample_rate_hz"], sound["channels"]) != (44100, 2):
                raise SourceError("UNSUPPORTED_FORMAT", "Title music requires its original stereo CD rate")
            chains = tuple(_chains(sound))
            if len(chains) != (1 if role == "intro" else 3):
                raise SourceError("INTEGRITY", "Original title permutation count differs")
            for chain in chains:
                pcm, row = decode(sound, chain)
                padding = (-len(pcm)) % 2352
                source_start = len(compressed)
                for permutation in chain:
                    if permutation["format"] != 1:
                        raise SourceError("UNSUPPORTED_FORMAT", "Expected original Xbox title ADPCM")
                    compressed.extend(payloads[permutation["payloads"]["samples"]["chunk"]])
                tracks.append(dict(row, role=role, track=len(tracks)+2, start_sector=len(music)//2352,
                                   sectors=(len(pcm)+padding)//2352, tail_zero_bytes=padding,
                                   adpcm_offset=source_start, adpcm_bytes=len(compressed)-source_start,
                                   adpcm_sha256=_sha(compressed[source_start:])))
                music.extend(pcm)
                music.extend(bytes(padding))
    if not decoder.verified_complete:
        raise SourceError("INTEGRITY", "Original audio decoder batch did not verify")
    return events, bytes(music), bytes(compressed), {"loop_tag": loop["name"], "loop_datum": loop["datum"],
                                   "track_structure": track, "tracks": tracks, "sha256": _sha(music),
                                   "encoding": "interleaved-s16le-cdda", "tools": {k: v["sha256"] for k,v in tools.items()}}


def _encode_artwork(raw, width, height):
    spans = bytearray()
    count = 0
    for y in range(height):
        x = 0
        while x < width:
            if not raw[(y*width+x)*4+3]:
                x += 1
                continue
            begin = x
            run = bytearray()
            while x < width:
                r,g,b,alpha = raw[(y*width+x)*4:(y*width+x+1)*4]
                if not alpha:
                    break
                run.extend(struct.pack(">HB", (r>>3) | (g>>3)<<5 | (b>>3)<<10, alpha))
                x += 1
            spans.extend(struct.pack(">HHH", begin, y, x-begin))
            spans.extend(run)
            count += 1
    return count, bytes(spans)


def _saturn_badge(path):
    path = checked_path(path)
    if path.stat().st_size > 8 << 20:
        raise SourceError("CAPACITY", "Menu badge PNG exceeds the input budget")
    raw = path.read_bytes()
    with Image.open(BytesIO(raw)) as image:
        if image.format != "PNG" or image.mode != "RGBA" or max(image.size) > 2048:
            raise SourceError("UNSUPPORTED_FORMAT", "Menu badge requires a bounded RGBA PNG")
        alpha = image.getchannel("A")
        bounds = alpha.point(lambda value: 255 if value >= 16 else 0).getbbox()
        if bounds is None or alpha.getextrema() != (0, 255):
            raise SourceError("INTEGRITY", "Menu badge needs transparent and opaque pixels")
        width = 34
        height = (width*(bounds[3]-bounds[1]) + (bounds[2]-bounds[0])//2)//(bounds[2]-bounds[0])
        if not 1 <= height <= 66:
            raise SourceError("CAPACITY", "Menu badge height exceeds the title layout")
        pixels = image.crop(bounds).resize((width, height), Image.Resampling.LANCZOS).tobytes()
    return {"name": "saturn_badge", "x": 262, "y": 95, "width": width, "height": height,
            "source_sha256": _sha(raw), "rgba_sha256": _sha(pixels)}, pixels


def _asset_packet(layers, font, coverage, events, badge=None):
    # The immutable table is read bytewise on SH-2. Only aligned sample payloads
    # are exposed to the DMA sound adapter.
    art_offset = 32
    glyph_offset = art_offset + len(layers)*20
    event_offset = glyph_offset + len(font["selected_glyphs"])*12
    packet = bytearray(event_offset + len(events)*8)
    packet.extend(coverage)
    if len(coverage) > 65535 or len(layers) != 9 or len(events) != 4 or len(font["selected_glyphs"]) != 95:
        raise SourceError("CAPACITY", "Unexpected menu asset table extent")
    for index, (row, pixels) in enumerate(layers):
        count, spans = _encode_artwork(pixels, row["width"], row["height"])
        struct.pack_into(">IIhhhhI", packet, art_offset+index*20, len(packet), len(spans),
                         row["x"], row["y"], row["width"], row["height"], count)
        packet.extend(spans)
    for index, row in enumerate(font["selected_glyphs"]):
        struct.pack_into(">H5h", packet, glyph_offset+index*12, row["coverage_offset"], row["advance"],
                         max(row["width"], 0), row["height"], row["origin_x"], row["origin_y"])
    for index, (_, pcm) in enumerate(events):
        packet.extend(bytes((-len(packet)) % 32))
        struct.pack_into(">II", packet, event_offset+index*8, len(packet), len(pcm))
        packet.extend(pcm)
    badge_offset = 0
    if badge:
        row, pixels = badge
        count, spans = _encode_artwork(pixels, row["width"], row["height"])
        badge_offset = len(packet)
        packet.extend(struct.pack(">IIhhhhI", badge_offset+20, len(spans), row["x"], row["y"],
                                  row["width"], row["height"], count))
        packet.extend(spans)
    if len(packet) > 256 << 10:
        raise SourceError("CAPACITY", "Menu asset bank exceeds RAM bound")
    metrics = font["metrics"]
    struct.pack_into(">8sIiiIII", packet, 0, b"HCMNUI01", len(packet), metrics["leading_width"],
                     metrics["ascending_height"]-metrics["leading_height"], len(coverage), badge_offset, 0)
    return bytes(packet)


def cook_menu_runtime(*, catalogue, output, layout_reader, definitions_root, layout_manifest,
                      palette_path, decoder_tools, cancel=None, progress=None):
    """Read owned inputs and publish deterministic assets into a new private directory."""
    try:
        from .menu_title_scene import bake_title_scene
    except ImportError as error:
        raise SourceError("MISSING_TOOL", "The title scene baker requires NumPy") from error
    selected = _catalogue(catalogue)["xbox:ui"]
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name + ".partial"))
    budget = Budget(300, cancel, progress)

    def stopped():
        budget.check()
        return False

    modules = ("menu_runtime.py", "source_bitmaps.py", "source_ui_assets.py", "audio_decode.py",
               "source_audio.py", "scsp_pcm.py", "source_world.py", "cache_reader.py",
               "menu_title_scene.py", "source_models.py")
    directory = Path(__file__).parent
    before = {name: _sha((directory / name).read_bytes()) for name in modules}
    reader = CacheReader(selected["path"], limits=ReadLimits(), cancel=stopped)
    if reader.sha256 != selected["sha256"] or reader.header["name"] != "ui" or reader.header["kind"] != 2:
        raise SourceError("INTEGRITY", "Original UI cache does not match catalogue")
    definitions = load_layouts(reader_path=layout_reader, definition_root=definitions_root, manifest_path=layout_manifest)
    palette = load_palette(palette_path)
    layers = _artwork(reader, definitions, palette, budget)
    font, coverage = _font(reader, definitions)
    events, music, compressed, title = _audio(reader, definitions, decoder_tools, budget)
    badge_path = directory.parent / "assets/ui/saturn-monogram.png"
    badge = _saturn_badge(badge_path) if badge_path.is_file() else None
    packet = _asset_packet(layers, font, coverage, events, badge)
    ring, scene = bake_title_scene(reader, definitions, palette, budget)
    output_files = {"MENUDATA.BIN": packet, "TITLE.RAW": music, "TITLE.XAD": compressed, "MENURING.BIN": ring}
    if before != {name: _sha((directory / name).read_bytes()) for name in modules}:
        raise SourceError("INPUT_CHANGED", "Menu conversion code changed during cooking")
    manifest = {"schema": "saturn-menu-runtime-assets-v3", "status": "MENU_ASSETS_COOKED",
                "source_sha256": reader.sha256, "layout_reader_sha256": definitions.reader_sha256,
                "layout_manifest_sha256": definitions.source_manifest_sha256,
                "cooker_sha256": before,
                "artwork": [row for row,_ in layers], "font": font, "events": [row for row,_ in events],
                "title_music": title, "title_scene": scene,
                "saturn_badge": badge[0] if badge else None,
                "files": {name: {"bytes": len(data), "sha256": _sha(data)} for name,data in output_files.items()},
                "limits": ["The ring scene uses baked source geometry and base textures.",
                           "Exact retail camera interpolation, shader effects, UI blends and loop selection remain open.",
                           "CDDA stores complete original samples with only final sector padding per track.",
                           "The exact original ADPCM chains are available for a future streaming backend."]}
    budget.check(stage="write-menu-runtime")
    stage.mkdir(parents=True, exist_ok=False)
    for name, data in output_files.items():
        with (stage / name).open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha((stage / name).read_bytes()) != manifest["files"][name]["sha256"]:
            raise SourceError("INTEGRITY", "Menu payload failed readback")
    with (stage / "MENU-RUNTIME.json").open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(manifest, stream, sort_keys=True, indent=2, allow_nan=False)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    budget.check()
    stage.rename(target)
    return manifest


def bind_menu_runtime(directory, *, expected_manifest_sha256):
    """Check a trusted cook digest and every immutable runtime product before compilation."""
    if not isinstance(expected_manifest_sha256, str) or not re.fullmatch("[0-9a-f]{64}", expected_manifest_sha256):
        raise SourceError("INVALID_ARGUMENT", "Trusted menu cook manifest SHA-256 is required")
    manifest_path = checked_path(Path(directory) / "MENU-RUNTIME.json")
    if manifest_path.stat().st_size > 2 << 20:
        raise SourceError("CAPACITY", "Menu cook manifest exceeds size bound")
    raw = manifest_path.read_bytes()
    if _sha(raw) != expected_manifest_sha256:
        raise SourceError("INTEGRITY", "Menu cook manifest differs from expected bytes")
    try:
        manifest = json.loads(raw)
        files = manifest["files"]
        tracks = manifest["title_music"]["tracks"]
    except (ValueError, KeyError, TypeError) as error:
        raise SourceError("INTEGRITY", "Invalid menu cook manifest") from error
    limits = {"TITLE.RAW": 96 << 20, "TITLE.XAD": 24 << 20}
    if manifest.get("status") != "MENU_ASSETS_COOKED":
        raise SourceError("UNSUPPORTED_FORMAT", "Menu cook manifest format differs")
    if manifest.get("schema") == "saturn-menu-runtime-assets-v1":
        limits["menu_assets.h"] = 4 << 20
    elif manifest.get("schema") in ("saturn-menu-runtime-assets-v2", "saturn-menu-runtime-assets-v3"):
        limits["MENUDATA.BIN"] = 256 << 10
        if manifest["schema"].endswith("-v3"):
            limits["MENURING.BIN"] = 1 << 20
    else:
        raise SourceError("UNSUPPORTED_FORMAT", "Menu cook manifest format differs")
    if not isinstance(files, dict) or files.keys() != limits.keys() or not isinstance(tracks, list) or len(tracks) != 4:
        raise SourceError("INTEGRITY", "Unexpected menu payload inventory")
    paths = {}
    for name, limit in limits.items():
        path = checked_path(manifest_path.parent / name)
        length = path.stat().st_size
        if not isinstance(files[name], dict) or not 0 < length <= limit or length != files[name].get("bytes"):
            raise SourceError("INTEGRITY", "Menu runtime payload extent differs")
        if _sha(path.read_bytes()) != files[name].get("sha256"):
            raise SourceError("INTEGRITY", "Menu runtime payload digest differs")
        paths[name] = path
    sector = offset = 0
    with paths["TITLE.RAW"].open("rb") as pcm_stream, paths["TITLE.XAD"].open("rb") as adpcm_stream:
        for number, row in enumerate(tracks, 2):
            if not isinstance(row, dict) or any(type(row.get(key)) is not int for key in
                    ("track", "start_sector", "frames", "channels", "rate", "sectors", "tail_zero_bytes",
                     "adpcm_offset", "adpcm_bytes")):
                raise SourceError("INTEGRITY", "Invalid menu audio extent")
            length, pcm_bytes, padding = row["adpcm_bytes"], row["frames"] * 4, row["tail_zero_bytes"]
            if (row["track"], row["start_sector"], row["adpcm_offset"], row["rate"], row["channels"], row.get("role")) != (
                    number, sector, offset, 44100, 2, "intro" if number == 2 else "loop"):
                raise SourceError("INTEGRITY", "Menu track sequence differs")
            if (not 0 < length <= limits["TITLE.XAD"] - offset or length % 72 or length // 72 * 64 != row["frames"] or
                    not 0 <= padding < 2352 or pcm_bytes + padding != row["sectors"] * 2352 or
                    not 0 < pcm_bytes <= limits["TITLE.RAW"] - sector * 2352 - padding):
                raise SourceError("INTEGRITY", "Menu track frame geometry differs")
            if (_sha(pcm_stream.read(pcm_bytes)) != row.get("pcm_sha256") or pcm_stream.read(padding) != bytes(padding) or
                    _sha(adpcm_stream.read(length)) != row.get("adpcm_sha256")):
                raise SourceError("INTEGRITY", "Menu track digest or sector padding differs")
            sector += row["sectors"]
            offset += length
        if pcm_stream.read(1) or adpcm_stream.read(1):
            raise SourceError("INTEGRITY", "Unexpected menu music trailer")
    return {"manifest": manifest, "manifest_sha256": expected_manifest_sha256, "paths": paths}

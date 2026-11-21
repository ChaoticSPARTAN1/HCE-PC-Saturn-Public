"""Cook map cards from the original Xbox and retail-PC menu artwork."""

import hashlib
import json
import os
from pathlib import Path
import struct
import zlib

from PIL import Image

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError, checked_path
from .gameplay_runtime import XBE_SHA256
from .menu_runtime import _dependency, _field, _tag
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import PixelLimits, bitmap_records, decode_image
from .source_catalog import MAPS
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_world import _block
from .xiso import _private_output


SECTOR = 2048
CARD_WIDTH, CARD_HEIGHT = 70, 53
CARD_BYTES = 2 * CARD_WIDTH * CARD_HEIGHT
CARD_SECTORS = (CARD_BYTES + SECTOR - 1) // SECTOR
BRANCH_OFFSET, BRANCH_END = 0xB79EF, 0xB7B55
BRANCH_SHA256 = "3dbddad29a20f0891cbfa635c6ffd85cdb99ee63b98539a9b0fa362375f6ec51"
XBOX_MAP_COUNT = 13
PC_FRAME_COUNT = 21
FILENAME = "MENUCARD.BIN"
MANIFEST = "MENU-CARDS.json"


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _retail_frames(path):
    original = checked_path(path)
    if original.stat().st_size != 2535424:
        raise SourceError("UNSUPPORTED_EDITION", "Retail map-card executable size differs")
    data = original.read_bytes()
    branch = data[BRANCH_OFFSET:BRANCH_END]
    if _sha(data) != XBE_SHA256 or _sha(branch) != BRANCH_SHA256:
        raise SourceError("UNSUPPORTED_EDITION", "Retail map-card executable identity differs")
    # The verified branch stores the card frame following each successful map
    # substring lookup. Its strings resolve in the executable's .data section.
    base = struct.unpack_from("<I", data, 0x104)[0]
    count, table = struct.unpack_from("<2I", data, 0x11c)
    regions = []
    for index in range(count):
        _, address, _, start, size, label = struct.unpack_from("<6I", data, table - base + index * 56)
        if data[label - base:label - base + 6] == b".data\0":
            regions.append((address, start, size))
    if len(regions) != 1:
        raise SourceError("INTEGRITY", "Retail map-card strings lack a unique source section")
    address, start, size = regions[0]
    frames = {}
    for index in range(XBOX_MAP_COUNT):
        at = 27 * index
        pointer = struct.unpack_from("<I", branch, at + 1)[0]
        frame = struct.unpack_from("<H", branch, at + 23)[0]
        end = data.find(b"\0", start + pointer - address, start + size)
        if (branch[at] != 0x68 or branch[at + 19:at + 23] != bytes.fromhex("66c74740") or
                not 0 <= pointer - address < size or end < 0 or frame != index):
            raise SourceError("INTEGRITY", "Unexpected map-to-card instruction record")
        name = data[start + pointer - address:end].decode("ascii")
        frames[name] = (frame, BRANCH_OFFSET + at)
    if frames.keys() != {name for name, edition in MAPS if edition == "xbox"}:
        raise SourceError("INTEGRITY", "Retail map-card assignments differ from the Xbox inventory")
    return frames


def _image(reader, definitions, frame_count):
    widget = _tag(reader, "DeLa",
        "ui\\shell\\main_menu\\multiplayer_type_select\\mp_map_select\\mp_map_right_pic")
    tag = _dependency(reader, definitions, widget.address, "UIWidgetDefinition", "background bitmap", "bitm")
    if tag.name != "ui\\shell\\bitmaps\\mp_map_grafix":
        raise SourceError("INTEGRITY", "Retail map card widget differs from the source artwork")
    bounds = struct.unpack("<4h", _field(reader, definitions, widget.address, "UIWidgetDefinition", "bounds"))
    top, left, bottom, right = bounds
    n, at, _, kind = _block(reader, definitions, tag.address, "Bitmap", "bitmap group sequence")
    if (n != 1 or (right-left, bottom-top) != (140, 114) or
            _field(reader, definitions, at, kind, "first bitmap index") != b"\0\0" or
            _field(reader, definitions, at, kind, "bitmap count") != struct.pack("<H",frame_count) or
            _block(reader, definitions, at, kind, "sprites")[0]):
        raise SourceError("INTEGRITY", "Retail map-card widget or source frame layout differs")
    return tag, bounds


def _pc_frames(reader, definitions):
    # The map-select title list and its neighboring bitmap sequence share the
    # retail menu's selected-map index.
    widget = _tag(reader, "DeLa",
        "ui\\shell\\main_menu\\multiplayer_type_select\\mp_map_select\\mp_map_right_name")
    labels = _dependency(reader, definitions, widget.address, "UIWidgetDefinition",
                         "text label unicode strings list", "ustr")
    if labels.name != "ui\\shell\\main_menu\\mp_map_list":
        raise SourceError("INTEGRITY", "Retail PC map selector label list differs")
    count, block, stride, kind = _block(reader, definitions, labels.address, "UnicodeStringList", "strings")
    if count != PC_FRAME_COUNT or stride != 20:
        raise SourceError("INTEGRITY", "Retail PC map selector label inventory differs")
    wanted = {name for name, edition in MAPS if edition == "pc"}
    frames = {}
    for index in range(len(MAPS)):
        size, _, _, address, _ = struct.unpack("<5I", _field(reader, definitions, block+index*stride, kind, "string"))
        if not 4 <= size <= 128 or size % 2 or not address:
            raise SourceError("INTEGRITY", "Retail PC map selector string has an invalid extent")
        try:
            label = reader.read(address,size).decode("utf-16-le")
        except UnicodeError as error:
            raise SourceError("INTEGRITY", "Retail PC map selector string is invalid") from error
        if not label.endswith("\0") or "\0" in label[:-1]:
            raise SourceError("INTEGRITY", "Retail PC map selector string has an invalid terminator")
        label = label[:-1]
        name = "".join(letter.lower() for letter in label if letter.isascii() and letter.isalnum())
        if name in wanted:
            if name in frames:
                raise SourceError("INTEGRITY", "Duplicate retail PC map selector label")
            frames[name] = index,label
    if frames.keys() != wanted:
        raise SourceError("MISSING_SOURCE", "Retail PC map card labels do not cover the PC map inventory")
    return frames, labels.name


def _pixels(decoded):
    source = Image.frombytes("RGBA", (decoded.width, decoded.height), decoded.rgba)
    source = source.crop((0, 0, 140, 114)).resize((CARD_WIDTH, CARD_HEIGHT), Image.Resampling.BOX)
    if source.getchannel("A").getextrema() != (255, 255):
        raise SourceError("UNSUPPORTED_FORMAT", "Opaque retail map cards changed alpha encoding")
    return struct.pack(f">{CARD_WIDTH * CARD_HEIGHT}H", *(
        0x8000 | (b >> 3) << 10 | (g >> 3) << 5 | (r >> 3) for r, g, b, _ in source.getdata()
    ))


def cook_menu_mapcards(*, catalogue, xbox_executable, definitions, output, cancel=None, progress=None):
    """Publish a sector-aligned index and a separately readable card for every map."""
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    budget = Budget(120, cancel, progress)
    xbox_frames = _retail_frames(xbox_executable)
    sources = _catalogue(catalogue)
    xbox = CacheReader(sources["xbox:ui"]["path"], limits=ReadLimits(), cancel=cancel)
    pc = PcCacheReader(sources["pc:ui"]["path"], limits=ReadLimits(), cancel=cancel)
    for edition, reader in (("xbox",xbox),("pc",pc)):
        if reader.sha256 != sources[edition+":ui"]["sha256"] or reader.header["kind"] != 2 or reader.header["name"] != "ui":
            raise SourceError("INTEGRITY", "Retail map-card cache does not match the owned catalogue")
    xbox_tag, xbox_bounds = _image(xbox, definitions, XBOX_MAP_COUNT+1)
    pc_tag, pc_bounds = _image(pc, definitions, PC_FRAME_COUNT)
    pc_frames, pc_labels = _pc_frames(pc, definitions)
    limits = PixelLimits()
    xbox_records = bitmap_records(xbox, definitions, xbox_tag, limits=limits)
    bank = bytearray(SECTOR)
    rows = []
    total_sectors = 1 + len(MAPS) * CARD_SECTORS
    struct.pack_into(">8s6I", bank, 0, b"HCMCARD2", len(MAPS), CARD_WIDTH, CARD_HEIGHT,
                     CARD_SECTORS, len(MAPS), total_sectors * SECTOR)
    with PcBitmapResources(sources["pc:bitmaps"]["path"], expected_sha256=sources["pc:bitmaps"]["sha256"],
                           cancel=cancel) as resources:
        pc_records = pc_bitmap_records(pc, definitions, pc_tag, resources, limits=limits)
        if len(xbox_records) != XBOX_MAP_COUNT+1 or len(pc_records) != PC_FRAME_COUNT:
            raise SourceError("INTEGRITY", "Unexpected retail map-card frame inventory")
        for map_index, (name, edition) in enumerate(MAPS):
            budget.check(stage="cook-menu-map-card", map=name)
            row = {"map": name, "edition": edition}
            if edition == "xbox":
                frame, branch = xbox_frames[name]
                record = xbox_records[frame]
                row["original_branch_offset"] = branch
            else:
                frame, label = pc_frames[name]
                record = pc_records[frame]
                row["original_label"] = label
            if (record.width, record.height, record.format, record.mipmaps) != (256, 128, 14, 0):
                raise SourceError("UNSUPPORTED_FORMAT", "Unexpected original map-card image format")
            if edition == "xbox":
                decoded = decode_image(xbox, xbox_tag, record, limits=limits, cancel=cancel)
            else:
                decoded = decode_pc_image(pc, pc_tag, record, resources, limits=limits, cancel=cancel)
            pixels = _pixels(decoded)
            sector = len(bank) // SECTOR
            crc = zlib.crc32(pixels)
            struct.pack_into(">2I", bank, 32 + 8 * map_index, sector, crc)
            bank.extend(pixels)
            bank.extend(bytes(CARD_SECTORS * SECTOR - len(pixels)))
            row.update(status="AUTHORED", source_frame=frame,
                       sector=sector, crc32=crc, rgb555_sha256=_sha(pixels), source=decoded.provenance)
            rows.append(row)
    if len(bank) != total_sectors * SECTOR:
        raise SourceError("INTEGRITY", "Menu map-card bank has an unexpected sector count")
    manifest = {"schema": "saturn-menu-map-cards-v2", "filename": FILENAME, "bytes": len(bank),
                "sha256": _sha(bank), "source_sha256": xbox.sha256, "pc_ui_sha256": pc.sha256,
                "pc_label_list": pc_labels, "pc_bitmap_resource_sha256": resources.sha256,
                "layout_sha256": definitions.source_manifest_sha256, "source_bitmap": xbox_tag.name,
                "source_widget_bounds": xbox_bounds, "pc_widget_bounds": pc_bounds, "source_crop": [0, 0, 140, 114],
                "source_executable_sha256": XBE_SHA256, "source_branch_sha256": BRANCH_SHA256,
                "width": CARD_WIDTH, "height": CARD_HEIGHT, "card_sectors": CARD_SECTORS, "maps": rows}
    staging.mkdir(parents=True, exist_ok=False)
    payloads = {FILENAME: bank, MANIFEST: (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode()}
    for filename, payload in payloads.items():
        with (staging / filename).open("xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
    budget.check(stage="publish-menu-map-cards")
    staging.rename(target)
    return manifest

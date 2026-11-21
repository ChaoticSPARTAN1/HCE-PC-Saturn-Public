"""Cook original weapon prompt icons from checked Xbox and PC HUD tags."""

from contextlib import nullcontext
import hashlib
import json
import os
import struct

from PIL import Image

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_reticles import _Hud
from .gameplay_runtime import WEAPON_NAMES
from .gameplay_runtime_sprites import SOURCES
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import load_palette
from .source_pc_bitmaps import PcBitmapResources
from .xiso import _private_output


FILE_NAME = "WEAPICON.HUD"
HEADER = struct.Struct(">4sHHI")
ROW = struct.Struct(">4B2H2h2H2I")
MAX_BYTES = 96 << 10


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _weapon_icons(hud, count):
    globals_ = [tag for tag in hud.reader.tags if tag.group_name == "hudg" and tag.name == r"ui\hud\default"]
    if len(globals_) != 1:
        raise SourceError("MISSING_SOURCE", "Original default HUD globals missing or ambiguous")
    globals_ = globals_[0]
    atlas = hud.dependency(globals_.address, "HUDGlobals", "icon bitmap", "bitm")
    if atlas is None:
        raise SourceError("MISSING_SOURCE", "Original weapon icon atlas missing")
    tint = hud.value(globals_.address, "HUDGlobals", "icon color", "<4f")
    if not all(0 <= value <= 1 for value in tint):
        raise SourceError("INTEGRITY", "Original HUD icon tint is outside the color domain")
    for weapon_id, weapon in enumerate(WEAPON_NAMES[:count]):
        definition = next(hud.weapon_huds(weapon), None)
        if definition is None:
            raise SourceError("MISSING_SOURCE", "Original weapon HUD icon binding missing")

        def value(name, format_):
            return hud.value(definition.address, "WeaponHUDInterface", "messaging information " + name, format_)

        sequence = value("sequence index", "<h")
        width_offset = value("width offset", "<h")
        offset = value("offset from reference corner", "<2h")
        flags = value("flags", "<B")
        if (sequence < 0 or width_offset < 0 or value("override icon color", "<I") or
                value("frame rate", "<b") or flags):
            raise SourceError("UNSUPPORTED_FORMAT", "Original weapon icon requires another message state")
        image, evidence = hud.crop(atlas, sequence)
        frame = {"weapon": weapon, "weapon_id": weapon_id, "hud": definition.name, "hud_globals": globals_.name,
                 "source_size": image.size, "source_argb": tint, "source_offset": offset,
                 "source_width_offset": width_offset, "source_rgba_sha256": _sha(image.tobytes()), **evidence}
        yield image, frame


def build_weapon_icon_bundle(*, catalogue, definitions, output, palette, cancel=None, progress=None):
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR", "Weapon icon output or staging already exists")
    budget = Budget(180, cancel, progress)

    def check():
        budget.check()
        return False

    palette = load_palette(palette)
    rows, evidence = [], []
    for edition_id, (name, edition, count) in enumerate(SOURCES):
        budget.check(stage="gameplay-weapon-icons", map=name)
        source = sources[f"{edition}:{name}"]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(source["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != source["sha256"] or reader.header["name"] != name:
            raise SourceError("INTEGRITY", "Original weapon icon cache changed")
        resource = sources["pc:bitmaps"]
        context = PcBitmapResources(resource["path"], expected_sha256=resource["sha256"], cancel=check) if edition_id else nullcontext()
        with context as resources:
            hud = _Hud(reader, definitions, resources, palette, check)
            for image, trace in _weapon_icons(hud, count):
                evidence.append({"edition": edition, "map": name, "cache_sha256": reader.sha256, **trace})
                alpha, red, green, blue = [round(value * 255) for value in trace["source_argb"]]
                tint = (alpha << 24) | (red << 16) | (green << 8) | blue
                for layout, divisor in enumerate((2, 4)):
                    width, height = (max(1, round(size / divisor)) for size in image.size)
                    rgba = image.resize((width, height), Image.Resampling.BILINEAR).tobytes()
                    rows.append(((edition_id, layout, trace["weapon_id"]), width, height,
                                 tuple(round(value / divisor) for value in trace["source_offset"]),
                                 round(trace["source_width_offset"] / divisor), tint, rgba))
    index, payload, offsets = bytearray(), bytearray(), {}
    start = HEADER.size + len(rows) * ROW.size
    for key, width, height, (x, y), width_offset, tint, rgba in sorted(rows):
        if rgba not in offsets:
            offsets[rgba] = start + len(payload)
            payload.extend(rgba)
        index.extend(ROW.pack(*key, 0, width, height, x, y, width_offset, 0, offsets[rgba], tint))
    size = HEADER.size + len(index) + len(payload)
    if size > MAX_BYTES:
        raise SourceError("CAPACITY", "Cooked weapon icon bank exceeds the overlay budget")
    data = HEADER.pack(b"HCWI", 1, len(rows), size) + index + payload
    receipt = {"schema": "saturn-weapon-icons-v1", "file": FILE_NAME, "sha256": _sha(data),
               "bytes": len(data), "entries": len(rows), "sources": evidence}
    stage.mkdir(parents=True)
    for name, content in ((FILE_NAME, data), ("MANIFEST.json", (json.dumps(receipt, indent=2, sort_keys=True) + "\n").encode())):
        path = stage / name
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY", "Weapon icon bank readback differs")
    budget.check()
    stage.rename(target)
    return receipt

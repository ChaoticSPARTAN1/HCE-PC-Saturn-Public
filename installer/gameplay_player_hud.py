"""Cook the original multiplayer unit HUD for Saturn viewports."""

from contextlib import nullcontext
import json
import math
import os
import struct

from PIL import Image

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_ammo_hud import _digit_source
from .gameplay_reticles import LIMITS, _Hud, _sha
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import bitmap_records, decode_image, load_palette
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .xiso import _private_output


HEADER = struct.Struct(">4sHHI")
LAYOUT = struct.Struct(">IHHIhh")
ROW = struct.Struct(">B3x2h2HI4Ihbb4B")
SPRITES = (
    ("shield panel meter", "meter bitmap", 1),
    ("shield panel background", "interface bitmap", 1),
    ("health panel meter", "meter bitmap", 1),
    ("motion sensor background", "interface bitmap", 2),
    ("motion sensor foreground", "interface bitmap", 2),
)
MAX_BYTES = 56 << 10
GRENADE_LAYERS = 4
GRENADE_DIGITS = 10
WAYPOINTS = (("default", "default_red"), ("flag_blue", "flag_red"),
             ("ball_blue", "ball_red"), ("crown_blue", "crown_red"))
WAYPOINT_STATES = ("on screen", "off screen", "occluded")


def _tag(hud, group, path):
    found = [tag for tag in hud.reader.tags if tag.group_name == group and tag.name == path]
    if len(found) != 1:
        raise SourceError("MISSING_SOURCE", "Original multiplayer HUD tag is missing or ambiguous")
    return found[0]


def _image(hud, tag, sequence):
    bitmap_type = hud.value(tag.address, "Bitmap", "type", "<H")
    if bitmap_type == 3:
        return hud.crop(tag, sequence)
    rows = hud.rows(tag.address, "Bitmap", "bitmap group sequence", 256)
    if bitmap_type != 0 or not 0 <= sequence < len(rows):
        raise SourceError("UNSUPPORTED_FORMAT", "Original HUD bitmap has an unsupported sequence")
    index = hud.value(*rows[sequence], "first bitmap index", "<h")
    count = hud.value(*rows[sequence], "bitmap count", "<h")
    if count != 1:
        raise SourceError("UNSUPPORTED_FORMAT", "Expected one original static HUD image")
    options = {"limits": LIMITS, "palette": hud.palette, "cancel": hud.check}
    if hud.resources is None:
        records = bitmap_records(hud.reader, hud.definitions, tag, limits=LIMITS)
        decode = lambda record: decode_image(hud.reader, tag, record, **options)
    else:
        records = pc_bitmap_records(hud.reader, hud.definitions, tag, hud.resources, limits=LIMITS)
        decode = lambda record: decode_pc_image(hud.reader, tag, record, hud.resources, **options)
    if not 0 <= index < len(records) or records[index].type != 0:
        raise SourceError("INTEGRITY", "Original HUD sequence points outside the bitmap")
    key = tag.datum, index
    if key not in hud.images:
        hud.images[key] = decode(records[index])
    decoded = hud.images[key]
    image = Image.frombytes("RGBA", (decoded.width, decoded.height), decoded.rgba)
    return image, {"bitmap": tag.name, "bitmap_datum": tag.datum, "sequence": sequence,
                   "image": index, "atlas_sha256": _sha(decoded.rgba)}


def _meter(hud, unit, field, shield):
    def value(suffix, fmt):
        return hud.value(unit.address, "UnitHUDInterface", field + " " + suffix, fmt)

    scale = value("value scale", "<h") or (255 if shield else 8)
    multiplier = value("alpha multiplier", "<b")
    bias = value("alpha bias", "<b")
    minimum = value("minimum meter value", "<b")
    opacity = value("opacity", "<f")
    translucency = value("translucency", "<f")
    flags = value("flags", "<B")
    if (not 0 < scale <= 255 or multiplier <= 0 or minimum < 0 or flags != (0 if shield else 1) or
            not 0 <= opacity <= 1 or not 0 <= translucency <= 1):
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original HUD meter behavior")
    middle, high, low = 0, 0, 0
    if not shield:
        middle = value("medium health left color", "<I")
        high = round(255 * value("max color health fraction cutoff", "<f"))
        low = round(255 * value("min color health fraction cutoff", "<f"))
        if not 0 < low < high < 255:
            raise SourceError("INTEGRITY", "Original health color cutoffs are invalid")
    return (value("color at meter minimum", "<I"), value("color at meter maximum", "<I"),
            value("flash color", "<I") if shield else middle, value("empty color", "<I"),
            scale, multiplier, bias, minimum, round(255 * translucency), low, high)


def _grenade_placement(hud, at, kind, prefix):
    def value(field, fmt):
        return hud.value(at, kind, prefix + field, fmt)

    ox, oy = value("anchor offset", "<2h")
    sx, sy = value("width scale", "<f"), value("height scale", "<f")
    flags = value("scaling flags", "<H")
    if flags & ~3 or any(not math.isfinite(v) or not 0 < v <= 4 for v in (sx, sy)):
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original grenade HUD placement")
    period, length, delay = (value("flash " + field, "<f") for field in ("period", "length", "delay"))
    flashes = value("number of flashes", "<h")
    if (not all(math.isfinite(v) for v in (period, length, delay)) or not 0 < period <= 4 or
            not 0 <= length <= 4 or not 0 <= delay <= 4 or not 0 <= flashes <= 16 or value("flash flags", "<H")):
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original grenade HUD flash")
    colors = tuple(value(field + " color", "<I") for field in ("default", "flashing", "disabled"))
    style = (*colors, 0, round(period * 30), round(length * 30), round(delay * 30), flashes, 0, 0, 0)
    return (ox, oy, sx, sy, flags), style


def _grenade_layout(hud):
    globals_tag = _tag(hud, "matg", "globals\\globals")
    grenades = hud.rows(globals_tag.address, "Globals", "grenades", 2)
    if len(grenades) != 2:
        raise SourceError("MISSING_SOURCE", "Both original grenade HUD definitions are required")
    sources = []
    digits, atlas, advance = _digit_source(hud)
    number_layout = None
    for index, (at, kind) in enumerate(grenades):
        hud_tag = hud.dependency(at, kind, "hud interface", "grhi")
        if hud_tag is None:
            raise SourceError("MISSING_SOURCE", "Original grenade HUD has no interface")
        at, kind = hud_tag.address, "GrenadeHUDInterface"
        cutoff = hud.value(at, kind, "flash cutoff", "<h")
        if hud.value(at, kind, "anchor", "<H") != 0 or cutoff != 1:
            raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original grenade HUD anchor or flash cutoff")

        def layer(name, bitmap, sequence, placement, style):
            if bitmap is None:
                raise SourceError("MISSING_SOURCE", "Original grenade HUD layer is missing")
            image, provenance = _image(hud, bitmap, sequence)
            sources.append((name, 0, image, *placement, False, style,
                            {**provenance, "hud": hud_tag.name, "hud_datum": hud_tag.datum,
                             "grenade": index, "flash_cutoff": cutoff}))

        for name in ("background", "total grenades background"):
            placement, style = _grenade_placement(hud, at, kind, name + " ")
            bitmap = hud.dependency(at, kind, name + " interface bitmap", "bitm")
            sequence = hud.value(at, kind, name + " sequence index", "<h")
            layer(name, bitmap, sequence, placement, style)

        bitmap = hud.dependency(at, kind, "total grenades overlay bitmap", "bitm")
        overlays = hud.rows(at, kind, "total grenades overlays", 8)
        types = [hud.value(item, child, "type", "<H") for item, child in overlays]
        if types != [1, 4] or len(overlays) + 2 != GRENADE_LAYERS:
            raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original grenade HUD overlay states")
        for state, (item, child) in zip(("flashing", "default"), overlays):
            if hud.value(item, child, "flags", "<I"):
                raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original grenade HUD overlay flags")
            placement, style = _grenade_placement(hud, item, child, "")
            sequence = hud.value(item, child, "sequence index", "<h")
            layer("grenade icon " + state, bitmap, sequence, placement, style)

        name = "total grenades numbers "
        if (hud.value(at, kind, name + "maximum number of digits", "<b") != 1 or
                hud.value(at, kind, name + "number of fractional digits", "<b") or
                hud.value(at, kind, name + "flags", "<B") != 1):
            raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original grenade count format")
        placement, style = _grenade_placement(hud, at, kind, name)
        if number_layout is not None and number_layout != (placement, style):
            raise SourceError("UNSUPPORTED_FORMAT", "Original grenade count layouts differ")
        number_layout = placement, style

    (ox, oy, sx, sy, flags), style = number_layout
    for digit in range(GRENADE_DIGITS):
        image, provenance = hud.crop(atlas, 0, digit)
        sources.append(("grenade count " + str(digit), 0, image, ox - advance, oy, sx, sy, flags,
                        False, style, {**provenance, "hud_number": digits.name, "hud_number_datum": digits.datum}))
    return sources


def _place(image, ox, oy, sx, sy, flags, anchor, insets, split, multiplayer_scale):
    scale = .5 * (multiplayer_scale if split else 1.0)
    offset_scale = .5 if flags & 1 else scale
    size_scale = .5 if flags & 2 else scale
    width = max(1, round(image.width * sx * size_scale))
    height = max(1, round(image.height * sy * size_scale))
    if width > 80 or height > 48:
        raise SourceError("CAPACITY", "Original HUD element exceeds Saturn sprite bounds")
    image = image.resize((width, height), Image.Resampling.BILINEAR)
    x = insets[0] + round(ox * offset_scale) if anchor != 1 else -insets[1] - round(ox * offset_scale) - width
    y = insets[2] + round(oy * offset_scale) if anchor != 2 else -insets[3] - round(oy * offset_scale) - height
    return x, y, image


def _source_layout(hud):
    unit = _tag(hud, "unhi", "ui\\hud\\cyborg_mp")
    globals_tag = _tag(hud, "hudg", "ui\\hud\\default")

    def scalar(field):
        return hud.value(globals_tag.address, "HUDGlobals", field, "<f")

    unit_anchor = hud.value(unit.address, "UnitHUDInterface", "anchor", "<H")
    multiplayer_scale = scalar("hud scale in multiplayer")
    motion_range = scalar("motion sensor range")
    motion_velocity = scalar("motion sensor velocity sensitivity")
    motion_radius = scalar("motion sensor scale")
    insets = tuple(round(scalar(field + " offset") / 2) for field in ("left", "right", "top", "bottom"))
    if (unit_anchor != 1 or not .25 <= multiplayer_scale <= 1 or
            not 0 < motion_range <= 64 or not 0 < motion_velocity < 1 or not 0 < motion_radius <= 64 or
            any(not 0 <= value <= 32 for value in insets)):
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original multiplayer HUD layout")
    return unit, globals_tag, multiplayer_scale, motion_range, motion_velocity, motion_radius, insets


def _waypoints(hud, globals_tag, split, multiplayer_scale):
    bitmap = hud.dependency(globals_tag.address, "HUDGlobals", "arrow bitmap", "bitm")
    if bitmap is None:
        raise SourceError("MISSING_SOURCE", "Original waypoint atlas is absent")
    definitions = {}
    for at, kind in hud.rows(globals_tag.address, "HUDGlobals", "waypoint arrows", 16):
        name = hud.value(at, kind, "name", "<32s").split(b"\0", 1)[0].decode("ascii")
        if name in definitions:
            raise SourceError("INTEGRITY", "Original waypoint name is repeated")
        definitions[name] = at, kind
    def arrow(name):
        if name not in definitions:
            raise SourceError("MISSING_SOURCE", "Original objective waypoint definition is absent")
        at, kind = definitions[name]
        rgb = hud.value(at, kind, "color", "<I")
        opacity = hud.value(at, kind, "opacity", "<f")
        if not 0 <= opacity <= 1 or hud.value(at, kind, "flags", "<I"):
            raise SourceError("UNSUPPORTED_FORMAT", "Original waypoint requires additional rendering flags")
        tint = (round(opacity * 255) << 24) | (rgb & 0xFFFFFF)
        sequences = tuple(hud.value(at, kind, state + " sequence index", "<h") for state in WAYPOINT_STATES)
        return tint, sequences

    # Four on-screen masks plus two common states fit the original six slots.
    # Keep both original tints and require exact sequence sharing before folding.
    shapes = []
    for blue, red in WAYPOINTS:
        normal, sequences = arrow(blue)
        alert, red_sequences = arrow(red)
        if sequences != red_sequences or (shapes and
                ((normal, alert) != shapes[0][2:4] or sequences[1:] != shapes[0][4][1:])):
            raise SourceError("UNSUPPORTED_FORMAT", "Objective waypoint states cannot share the Saturn HUD slots")
        shapes.append((blue, red, normal, alert, sequences))
    scale = .5 * (multiplayer_scale if split else 1.0)
    for index in range(len(shapes) + 2):
        state = max(0, index - len(shapes) + 1)
        blue, red, normal, alert, sequences = shapes[0 if state else index]
        image, source = _image(hud, bitmap, sequences[state])
        width, height = (max(1, round(v * scale)) for v in image.size)
        if width > 17 or height > 17:
            raise SourceError("CAPACITY", "Objective waypoint exceeds the Saturn HUD slot")
        sprite = image.resize((width, height), Image.Resampling.BILINEAR)
        packed = Image.merge("LA", (Image.new("L", sprite.size, 255), sprite.getchannel("A"))).tobytes()
        yield (3, 0, 0, width, height, (normal, alert, *(0,) * 9), packed, {
            "element": blue + " waypoint " + WAYPOINT_STATES[state], "source": source,
            "payload_sha256": _sha(packed), "definition": globals_tag.name,
            "tints": {blue: normal, red: alert}, "shared_state": bool(state),
        })


def _layouts(hud, edition, objectives):
    unit, globals_tag, multiplayer_scale, motion_range, motion_velocity, motion_radius, insets = _source_layout(hud)
    unit_kind = "UnitHUDInterface"
    center_x, center_y = hud.value(unit.address, unit_kind, "motion sensor center anchor offset", "<2h")
    center_flags = hud.value(unit.address, unit_kind, "motion sensor center scaling flags", "<H")
    if center_flags or not 0 <= center_x <= 64 or not 0 <= center_y <= 64:
        raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original motion-sensor center")
    sources = []
    for field, bitmap_field, anchor in SPRITES:
        bitmap = hud.dependency(unit.address, unit_kind, field + " " + bitmap_field, "bitm")
        if bitmap is None:
            raise SourceError("MISSING_SOURCE", "Original multiplayer HUD element has no bitmap")
        sequence = hud.value(unit.address, unit_kind, field + " sequence index", "<h")
        image, provenance = _image(hud, bitmap, sequence)
        ox, oy = hud.value(unit.address, unit_kind, field + " anchor offset", "<2h")
        sx = hud.value(unit.address, unit_kind, field + " width scale", "<f")
        sy = hud.value(unit.address, unit_kind, field + " height scale", "<f")
        flags = hud.value(unit.address, unit_kind, field + " scaling flags", "<H")
        if not (flags & ~7 == 0 and all(math.isfinite(v) and 0 < v <= 4 for v in (sx, sy))):
            raise SourceError("UNSUPPORTED_FORMAT", "Unsupported original HUD scaling")
        meter = bitmap_field == "meter bitmap"
        styling = _meter(hud, unit, field, field.startswith("shield")) if meter else (
            hud.value(unit.address, unit_kind, field + " default color", "<I"), 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0)
        sources.append((field, anchor, image, ox, oy, sx, sy, flags, meter, styling, provenance))

    grenade_sources = _grenade_layout(hud)
    blip_tag = _tag(hud, "bitm", "ui\\hud\\bitmaps\\hud_sensor_blip")
    blip, blip_source = _image(hud, blip_tag, 0)
    for split in (False, True):
        rows = []
        for field, anchor, image, ox, oy, sx, sy, flags, meter, styling, provenance in sources + grenade_sources:
            x, y, sprite = _place(image, ox, oy, sx, sy, flags, anchor, insets, split, multiplayer_scale)
            intensity, _, _, alpha = sprite.split()
            # The meter texture stores threshold in RGB and coverage in alpha.
            # Static icons need only their actual coverage and retain tag tint.
            if not meter:
                intensity = Image.new("L", sprite.size, 255)
            packed = Image.merge("LA", (intensity, alpha)).tobytes()
            rows.append((anchor, x, y, *sprite.size, styling, packed, {
                "element": field, "flags": flags, "offset": [ox, oy], "scale": [sx, sy],
                "source": provenance, "payload_sha256": _sha(packed),
            }))
        scale = .5 * (multiplayer_scale if split else 1.0)
        # The game draws motion blips as small filtered quads, independent of the atlas canvas.
        small = blip.getchannel("A").resize((4 if split else 5, 4 if split else 5), Image.Resampling.BILINEAR)
        packed = Image.merge("LA", (Image.new("L", small.size, 255), small)).tobytes()
        rows.insert(len(SPRITES), (2, 0, 0, *small.size, (0,) * 11, packed, {
            "element": "motion sensor blip", "source": blip_source, "payload_sha256": _sha(packed),
        }))
        if objectives:
            rows.extend(_waypoints(hud, globals_tag, split, multiplayer_scale))
        yield rows, {
            "edition": edition, "split": split, "source_sha256": hud.reader.sha256,
            "unit_tag": unit.name, "unit_datum": unit.datum,
            "globals_tag": globals_tag.name, "globals_datum": globals_tag.datum,
            "motion_range": round(motion_range * 65536), "motion_velocity": max(1, round(motion_velocity * 65536)),
            "motion_radius": round(motion_radius * scale),
            "motion_center": [insets[0] + round(center_x * scale), -insets[3] - round(center_y * scale)],
        }


def build_player_hud_bundle(*, catalogue, definitions, output, palette, objectives=False, cancel=None, progress=None):
    sources = _catalogue(catalogue)
    target = _private_output(output)
    stage = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR", "Player HUD output or staging already exists")
    budget = Budget(180, cancel, progress)

    def check():
        budget.check()
        return False

    palette = load_palette(palette)
    layouts = []
    for edition, name, reader_type in (("xbox", "beavercreek", CacheReader), ("pc", "timberland", PcCacheReader)):
        budget.check(stage="gameplay-player-hud", map=name)
        source = sources[f"{edition}:{name}"]
        reader = reader_type(source["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != source["sha256"] or reader.header["name"] != name:
            raise SourceError("INTEGRITY", "Original multiplayer HUD cache changed")
        resource = sources["pc:bitmaps"]
        context = PcBitmapResources(resource["path"], expected_sha256=resource["sha256"], cancel=check) if edition == "pc" else nullcontext()
        with context as bitmaps:
            layouts.extend(_layouts(_Hud(reader, definitions, bitmaps, palette, check), edition, objectives))

    index = bytearray()
    payload = bytearray()
    offsets = {}
    element_count = len(SPRITES) + 1 + 2 * GRENADE_LAYERS + GRENADE_DIGITS
    if objectives:
        element_count += len(WAYPOINTS) + 2
    layout_stride = LAYOUT.size + ROW.size * element_count
    payload_at = HEADER.size + layout_stride * len(layouts)
    for rows, meta in layouts:
        index.extend(LAYOUT.pack(meta["motion_range"], meta["motion_velocity"], meta["motion_radius"],
                                 meta["globals_datum"], *meta["motion_center"]))
        meta["elements"] = []
        for anchor, x, y, width, height, styling, image, provenance in rows:
            if image not in offsets:
                offsets[image] = payload_at + len(payload)
                payload.extend(image)
            index.extend(ROW.pack(anchor, x, y, width, height, offsets[image], *styling))
            meta["elements"].append(provenance)
    version = 4 if objectives else 2
    data = HEADER.pack(b"HCPU", version, len(layouts), payload_at + len(payload)) + index + payload
    if len(data) > MAX_BYTES:
        raise SourceError("CAPACITY", "Cooked player HUD exceeds its Saturn arena budget")
    limits = ["The authored shield/health meter textures use a Saturn threshold and tint evaluation.",
              "Motion trails and sweep animation remain open."]
    limits.append("Waypoints use the original images with Saturn viewport edge placement." if objectives else
                  "Game objective waypoints require the extended HUD bank.")
    receipt = {
        "schema": f"saturn-player-hud-v{version}", "file": "PLAYER.HUD", "sha256": _sha(data), "bytes": len(data),
        "layouts": [meta for _, meta in layouts],
        "limits": limits,
    }
    stage.mkdir(parents=True)
    for name, content in (("PLAYER.HUD", data), ("MANIFEST.json", (json.dumps(receipt, sort_keys=True, indent=2) + "\n").encode())):
        with (stage / name).open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha((stage / name).read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY", "Player HUD readback differs")
    budget.check()
    stage.rename(target)
    return receipt

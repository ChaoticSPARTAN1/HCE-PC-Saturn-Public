"""Bake each owned edition's plasma meter combiner branches."""
import hashlib
import struct
import zlib

from .cache_reader import SourceError
from .gameplay_runtime_sprites import HEIGHTS, METER_PACK_LIMIT, WEAPON_NAMES, WIDTH
from .source_pack import inspect_pack
from .source_world import fields


def meter_header(path, expected_sha, definitions, viewmodel, *, disc_members=None):
    if path.stat().st_size > METER_PACK_LIMIT:
        raise SourceError("CAPACITY", "First-person meter source exceeds its bound")
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != expected_sha:
        raise SourceError("INTEGRITY", "First-person meter source differs from the cook")
    doc = inspect_pack(raw, limit=METER_PACK_LIMIT)
    if doc.get("content") != "first-person-plasma-meter-inputs-v1":
        raise SourceError("INTEGRITY", "First-person meter source content differs")
    # The viewmodel bank was verified before the meter is compiled. Check each
    # gauge sample's animation identity against the exact staged sprite row
    # (sub_frame == 0 for unified banded HCFB v4 banks; byte 28 is 0 in HCFP).
    frame_count, = struct.unpack_from(">I", viewmodel, 8)
    identities = {}
    for row in struct.iter_unpack(">4B3I6H4B", viewmodel[16:16 + frame_count*32]):
        if row[13] == 0:
            identities[row[:4]] = row[11:13]
    start = (16 + struct.unpack_from(">I", raw, 8)[0] + 15) & ~15
    chunks = {row["name"]: row for row in doc["chunks"]}

    def chunk(name):
        row = chunks[name]
        at = start + row["payload_offset"]
        return raw[at:at + row["bytes"]]

    rifle = WEAPON_NAMES.index("plasma rifle")
    pistol = WEAPON_NAMES.index("plasma pistol")
    kind = "ShaderTransparentMeter"
    shader_layout = fields(definitions, kind)
    materials = {}
    for row in doc["materials"]:
        edition = row["edition"]
        weapon = row["weapon_id"]
        shader = chunk(row["shader_chunk"])
        key = edition, weapon
        if (len(shader) != definitions.size(kind) or edition not in (0, 1) or
                weapon not in (rifle, pistol) or key in materials):
            raise SourceError("INTEGRITY", "First-person plasma meter material inventory differs")

        def get(name, fmt):
            offset = shader_layout[name][0]
            return struct.unpack_from("<" + fmt, shader, offset)

        if (get("meter flags", "H") != (0,) or get("flash color", "3f") != (0, 0, 0) or
                get("value source", "H") != (2 if weapon == rifle else 4,) or
                row["value_weapon_input"] != (1 if weapon == rifle else 10) or
                any(value for name, value in row["shader_sources"].items() if name != "value source")):
            raise SourceError("UNSUPPORTED_FORMAT", "Meter shader needs another source combiner")
        colors = tuple(get(name, "3f") for name in
                       ("gradient min color", "gradient max color", "background color", "meter tint color"))
        if not all(0 <= channel <= 1 for color in colors for channel in color):
            raise SourceError("INTEGRITY", "Plasma meter source color is outside its domain")
        materials[key] = tuple(tuple(round(channel * 255) for channel in color) for color in colors)
    if set(materials) != {(edition, weapon) for edition in (0, 1) for weapon in (rifle, pistol)}:
        raise SourceError("MISSING_SOURCE", "Original plasma meter materials are incomplete")

    payload, palette = bytearray(), {}
    frames, rows = {}, {}
    for row in doc["rows"]:
        edition, layout, weapon, pose = row["key"]
        key = edition, layout, weapon, pose
        if layout >= len(HEIGHTS) or (edition, weapon) not in materials or key in rows or not 0 <= pose < 28:
            raise SourceError("INTEGRITY", "Invalid source plasma meter pose key")
        expected_id = identities.get((edition, layout, weapon, pose))
        if expected_id is None and viewmodel[:4] == b"HCFB" and pose in (7, 8):
            expected_id = identities.get((edition, layout, weapon, 0))
        if expected_id != (row["clip"], row["frame"]):
            raise SourceError("INTEGRITY", "Plasma meter source pose differs from its staged viewmodel")
        rows[key] = (0, 0)
        if not row["samples"]:
            if row["pixels"]:
                raise SourceError("INTEGRITY", "Missing plasma meter geometry samples")
            continue
        rgba = chunk(row["samples"])
        if len(rgba) != row["pixels"] * 7 or row["pixels"] > 4096:
            raise SourceError("INTEGRITY", "Invalid plasma meter geometry sample size")
        dedup = edition, weapon, row["samples"]
        if dedup not in frames:
            minimum, maximum, background, _ = materials[edition, weapon]
            offset, last = len(payload), -1
            for y, x, _, _, blue, alpha in struct.iter_unpack(">BH4B", rgba):
                at = y*WIDTH + x
                if x >= WIDTH or y >= HEIGHTS[layout] or at <= last:
                    raise SourceError("INTEGRITY", "Plasma meter pixels are outside their ordered viewport")
                last = at
                # The owned Xbox stage-0 bias is an unsigned 8-bit 1/8 constant rounded to 32.
                gradient = blue if edition else min(255, (8*32*blue + 127)//255)
                lit = [(low*(255-gradient) + high*gradient + 127)//255 for low, high in zip(minimum, maximum)]
                color = (blue, *((channel*alpha + 127)//255 for channel in (*background, *lit)))
                index = palette.setdefault(color, len(palette))
                payload.extend(struct.pack(">BHH", y, x, index))
            frames[dedup] = offset, row["pixels"]
        rows[key] = frames[dedup]
    limit = (256 << 10) if disc_members is not None else (96 << 10)
    if not payload or len(payload) + len(palette)*7 > limit:
        raise SourceError("CAPACITY", "Native plasma meter pixels exceed their bound")
    if disc_members is not None:
        return _disc_meter(payload, tuple(palette), rows, materials, (rifle, pistol), disc_members)
    lines = ["static const uint8_t meter_pixels[] = {"]
    lines.extend("    " + ",".join(str(value) for value in payload[i:i+32]) + "," for i in range(0, len(payload), 32))
    lines += ["};", "static const uint8_t meter_palette[][7] = {"]
    lines.extend("    {" + ",".join(map(str,color)) + "}," for color in palette)
    lines += ["};", "static const uint8_t meter_tint[HC_WEAPONS][3] = {"]
    for weapon in (rifle,pistol):
        lines.append(f"    [{weapon}] = {{{','.join(map(str,materials[0,weapon][3]))}}},")
    lines += ["};", "static const MeterRow meter_rows[2][2][HC_WEAPONS][28] = {"]
    for edition in (0, 1):
        lines.append(f"    [{edition}] = {{")
        for layout in range(len(HEIGHTS)):
            lines.append(f"        [{layout}] = {{")
            for weapon in (rifle,pistol):
                lines.append(f"            [{weapon}] = {{")
                for (row_edition, row_layout, row_weapon, pose), (offset, count) in sorted(rows.items()):
                    if (row_edition, row_layout, row_weapon) == (edition, layout, weapon) and count:
                        lines.append(f"                [{pose}] = {{{offset},{count}}},")
                lines.append("            },")
            lines.append("        },")
        lines.append("    },")
    return ("\n".join(lines + ["};", ""])).encode("ascii")

def _disc_meter(payload, palette, rows, materials, weapons, members):
    descriptors = []
    for edition in range(2):
        for layout in range(2):
            local_palette = {}
            local_pixels = bytearray()
            local_spans = {}
            table = bytearray()
            for weapon in weapons:
                for pose in range(28):
                    offset, count = rows.get((edition, layout, weapon, pose), (0, 0))
                    if count and (offset, count) not in local_spans:
                        local_spans[offset, count] = len(local_pixels)
                        for y, x, color in struct.iter_unpack(">BHH", payload[offset:offset+count*5]):
                            index = local_palette.setdefault(palette[color], len(local_palette))
                            local_pixels.extend(struct.pack(">BHH", y, x, index))
                    table.extend(struct.pack(">IH", local_spans.get((offset, count), 0), count))
            colors = bytes(value for color in local_palette for value in color)
            data = struct.pack(">H", len(local_palette)) + table + colors + local_pixels
            name = f"METER{2*edition+layout}.BIN"
            members[name] = data
            descriptors.append(f'    {{"{name}",{len(data)},UINT32_C(0x{zlib.crc32(data):08x})}},')
    lines = ["static const uint8_t meter_tint[HC_WEAPONS][3] = {"]
    for weapon in weapons:
        lines.append(f"    [{weapon}] = {{{','.join(map(str,materials[0,weapon][3]))}}},")
    return ("\n".join(lines + ["};", "static const MeterMember meter_members[4] = {",
                               *descriptors, "};", ""])).encode("ascii")

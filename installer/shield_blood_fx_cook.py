"""Cook owned-source Saturn SHIELDFX.HCS v2 bank (sparks, depletion discharges, blood spray).

Strictly extracts verified Halo CE bitmaps from owned Xbox/PC map caches:
  - Slot 0 (HC_SHIELD_FX_SPARK):   effects\\particles\\energy\\bitmaps\\shield jackal spark (4 frames, 16x16 CLUT4)
  - Slot 1 (HC_SHIELD_FX_DEPLETE): effects\\particles\\energy\\bitmaps\\shield jackal depletion (4 frames, 16x16 CLUT4)
  - Slot 2 (HC_SHIELD_FX_BLOOD):   effects\\particles\\solid\\bitmaps\\blood h impact (6 frames, 16x16 CLUT4)

No synthetic artwork, no bubble/ring billboards.
"""

from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_proj_shield_fx import (
    CLUT4_BYTES,
    EDITION_PC,
    EDITION_XBOX,
    SHIELD_BLEND_HALF,
    SHIELD_BLEND_MESH,
    SHIELD_BLEND_OPAQUE,
    SHIELD_FILENAME,
    SHIELD_FRAME,
    SHIELD_HEADER,
    SHIELD_MAGIC,
    SHIELD_SLOT,
    SHIELD_SLOT_MAX_FRAMES,
    SHIELD_TEX_CLUT4,
    SHIELD_TOTAL_FRAMES_PER_EDITION,
    EncodedFrame,
    ShieldSlotSpec,
    resample_rgba,
)
from .pc_cache_reader import PcCacheReader
from .source_bitmaps import PixelLimits, bitmap_records, decode_image
from .source_pc_bitmaps import PcBitmapResources, decode_pc_image, pc_bitmap_records
from .source_surface_cache import decode_clut4, encode_clut4, rgb555
from .source_world import fields
from .xiso import _private_output


SHIELD_V2_VERSION = 2
SHIELD_V2_SCHEMA = "saturn-shield-blood-fx-v2"

SHIELD_FX_SPARK = 0
SHIELD_FX_DEPLETE = 1
SHIELD_FX_BLOOD = 2
SHIELD_FX_COUNT = 3
SHIELD_FX_NAMES = ("spark", "deplete", "blood")

SPARK_TAG = "effects\\particles\\energy\\bitmaps\\shield jackal spark"
DEPLETE_TAG = "effects\\particles\\energy\\bitmaps\\shield jackal depletion"
BLOOD_TAG = "effects\\particles\\solid\\bitmaps\\blood h impact"

SPARK_TINT = (1.0, 0.835, 0.333)
DEPLETE_LOW_TINT = (0.28, 0.92, 1.0)
DEPLETE_HIGH_TINT = (1.0, 0.96, 0.55)
BLOOD_TINT = (0.94, 0.65, 0.65)

FRAME_SIZE = 16


def _sha256(data):
    return hashlib.sha256(data).hexdigest()


def _crc32(data):
    return zlib.crc32(data) & 0xFFFFFFFF


def _align32(size):
    return (size + 31) & ~31


def _payload_bytes(width, height, tex_format):
    if tex_format == SHIELD_TEX_CLUT4:
        return CLUT4_BYTES + (width * height // 2)
    return width * height * 2


def _vram_bytes(width, height, tex_format):
    return _align32(_payload_bytes(width, height, tex_format))


def _valid_dims(width, height, tex_format):
    if any(not isinstance(v, int) or isinstance(v, bool) for v in (width, height, tex_format)):
        return False
    if not (8 <= width <= 64 and (width & 7) == 0 and 8 <= height <= 64):
        return False
    return tex_format in (0, SHIELD_TEX_CLUT4)


def _crop_rgba(rgba, img_w, img_h, x0, y0, x1, y1):
    x0 = max(0, min(img_w - 1, x0))
    y0 = max(0, min(img_h - 1, y0))
    x1 = max(x0 + 1, min(img_w, x1))
    y1 = max(y0 + 1, min(img_h, y1))
    cw, ch = x1 - x0, y1 - y0
    out = bytearray(cw * ch * 4)
    for y in range(ch):
        src_off = ((y0 + y) * img_w + x0) * 4
        dst_off = y * cw * 4
        out[dst_off:dst_off + cw * 4] = rgba[src_off:src_off + cw * 4]
    return bytes(out), cw, ch


def _extract_bitmap_sprites(reader, definitions, tag_name, *, edition, pc_resources=None, palette=None):
    """Decode every sprite sub-rect from an owned Halo CE bitmap tag."""
    matches = [t for t in reader.tags if t.group_name == "bitm" and t.name == tag_name]
    if len(matches) != 1:
        raise SourceError("MISSING_SOURCE", f"Owned bitmap tag {tag_name!r} is missing or ambiguous")
    tag = matches[0]
    limits = PixelLimits()

    if edition == "xbox":
        recs = bitmap_records(reader, definitions, tag, limits=limits)
        decoded_pages = [decode_image(reader, tag, rec, limits=limits, palette=palette) for rec in recs]
    else:
        if pc_resources is None:
            raise SourceError("MISSING_SOURCE", "PC bitmap resource archive is required for PC edition")
        recs = pc_bitmap_records(reader, definitions, tag, pc_resources, limits=limits)
        decoded_pages = [
            decode_pc_image(reader, tag, rec, pc_resources, limits=limits, palette=palette)
            for rec in recs
        ]

    bm_fields = fields(definitions, "Bitmap")
    seq_key = next(k for k in bm_fields if "seq" in k)
    seq_off = bm_fields[seq_key][0]
    seq_struct = bm_fields[seq_key][1].struct
    seq_stride = definitions.size(seq_struct)
    sp_fields = fields(definitions, seq_struct)
    spr_off = sp_fields["sprites"][0]
    spr_struct = sp_fields["sprites"][1].struct
    spr_stride = definitions.size(spr_struct)
    spr_fields = fields(definitions, spr_struct)

    seq_count, seq_ptr = reader.block(tag.address + seq_off, seq_stride, maximum=64)
    if seq_count < 1:
        raise SourceError("MISSING_SOURCE", f"Owned bitmap tag {tag_name!r} has no sequences")

    sprites = []
    for si in range(seq_count):
        spr_count, spr_ptr = reader.block(seq_ptr + si * seq_stride + spr_off, spr_stride, maximum=64)
        for j in range(spr_count):
            raw = reader.read(spr_ptr + j * spr_stride, spr_stride)
            bmp_idx = struct.unpack_from("<h", raw, spr_fields["bitmap index"][0])[0]
            left = struct.unpack_from("<f", raw, spr_fields["left"][0])[0]
            right = struct.unpack_from("<f", raw, spr_fields["right"][0])[0]
            top = struct.unpack_from("<f", raw, spr_fields["top"][0])[0]
            bottom = struct.unpack_from("<f", raw, spr_fields["bottom"][0])[0]
            if not (0 <= bmp_idx < len(decoded_pages)):
                raise SourceError("INTEGRITY", f"Sprite bitmap index out of range in {tag_name!r}")
            page = decoded_pages[bmp_idx]
            x0 = int(round(left * page.width))
            y0 = int(round(top * page.height))
            x1 = int(round(right * page.width))
            y1 = int(round(bottom * page.height))
            cropped, cw, ch = _crop_rgba(page.rgba, page.width, page.height, x0, y0, x1, y1)
            sprites.append({
                "sequence": si,
                "sprite": j,
                "width": cw,
                "height": ch,
                "rgba": cropped,
                "sha256": _sha256(cropped),
            })

    if not sprites:
        raise SourceError("MISSING_SOURCE", f"Owned bitmap tag {tag_name!r} produced zero sprites")
    provenance = {
        "tag": tag_name,
        "datum": tag.datum,
        "sprite_count": len(sprites),
        "page_sha256": [p.provenance["rgba_sha256"] for p in decoded_pages],
    }
    return sprites, provenance


def _quantize_energy_frame(rgba, src_w, src_h, *, dst_w, dst_h, low_tint, high_tint, blend, cutoff=18):
    """Quantize an owned additive energy spark/depletion sprite into Saturn CLUT4."""
    scaled = resample_rgba(rgba, src_w, src_h, dst_w, dst_h)
    colors = []
    opaque = 0
    for i in range(0, len(scaled), 4):
        r, g, b, a = scaled[i], scaled[i + 1], scaled[i + 2], scaled[i + 3]
        # Energy sprites are intensity masks with alpha falloff.
        lum = max(r, g, b) * (a / 255.0)
        if lum < cutoff:
            colors.append(0)
            continue
        t = min(1.0, max(0.0, (lum - cutoff) / max(1.0, 220.0 - cutoff)))
        tr = low_tint[0] + (high_tint[0] - low_tint[0]) * t
        tg = low_tint[1] + (high_tint[1] - low_tint[1]) * t
        tb = low_tint[2] + (high_tint[2] - low_tint[2]) * t
        # Boost mid-tones cleanly so 16x16 sparks pop crisply on CRT/Saturn.
        gain = min(1.0, (lum / 255.0) ** 0.72)
        re = min(255, int(round(255.0 * gain * tr)))
        ge = min(255, int(round(255.0 * gain * tg)))
        be = min(255, int(round(255.0 * gain * tb)))
        c = rgb555(re, ge, be)
        if (c & 0x7FFF) == 0:
            colors.append(0)
        else:
            colors.append(c)
            opaque += 1
    if opaque == 0:
        raise SourceError("INTEGRITY", "Quantized owned energy FX sprite has zero visible pixels")
    payload, decoded = encode_clut4(colors, width=dst_w, height=dst_h)
    if decode_clut4(payload, width=dst_w, height=dst_h) != decoded:
        raise SourceError("INTEGRITY", "CLUT4 round-trip failed for energy FX sprite")
    return EncodedFrame(
        width=dst_w,
        height=dst_h,
        tex_format=SHIELD_TEX_CLUT4,
        blend=blend,
        payload=payload,
        crc32=_crc32(payload),
    )


def _quantize_blood_frame(rgba, src_w, src_h, *, dst_w, dst_h, tint, blend, cutoff=96):
    """Quantize an owned solid blood impact sprite into Saturn CLUT4."""
    scaled = resample_rgba(rgba, src_w, src_h, dst_w, dst_h)
    colors = []
    opaque = 0
    tr, tg, tb = tint
    for i in range(0, len(scaled), 4):
        r, g, b, a = scaled[i], scaled[i + 1], scaled[i + 2], scaled[i + 3]
        if a < cutoff:
            colors.append(0)
            continue
        # Preserve authentic crimson hue while deepening outer translucent edge slightly.
        edge = 0.55 + 0.45 * (a / 255.0)
        re = min(255, int(round(r * tr * edge)))
        ge = min(255, int(round(g * tg * edge)))
        be = min(255, int(round(b * tb * edge)))
        c = rgb555(re, ge, be)
        colors.append(c)
        opaque += 1
    if opaque == 0:
        raise SourceError("INTEGRITY", "Quantized owned blood FX sprite has zero visible pixels")
    payload, decoded = encode_clut4(colors, width=dst_w, height=dst_h)
    if decode_clut4(payload, width=dst_w, height=dst_h) != decoded:
        raise SourceError("INTEGRITY", "CLUT4 round-trip failed for blood FX sprite")
    return EncodedFrame(
        width=dst_w,
        height=dst_h,
        tex_format=SHIELD_TEX_CLUT4,
        blend=blend,
        payload=payload,
        crc32=_crc32(payload),
    )


def _dedup_frames(slots):
    global_frames = []
    seq_index = {}
    slot_refs = []
    for slot in slots:
        key = tuple(
            (fr.width, fr.height, fr.tex_format, fr.blend, fr.crc32, fr.payload)
            for fr in slot.frames
        )
        if key in seq_index:
            first = seq_index[key]
        else:
            first = len(global_frames)
            seq_index[key] = first
            global_frames.extend(slot.frames)
        slot_refs.append((slot, first, len(slot.frames)))
    return slot_refs, tuple(global_frames)


def encode_shield_blood_fx_hcs(slots):
    """Encode spark, depletion, and blood slots into compact 32B-aligned HCSF v2 binary."""
    if not slots or len(slots) > 2 * SHIELD_FX_COUNT:
        raise SourceError("CAPACITY", "SHIELDFX v2 slot row count exceeds limit")

    seen = set()
    per_edition = {EDITION_XBOX: 0, EDITION_PC: 0}
    for slot in slots:
        if slot.edition not in (EDITION_XBOX, EDITION_PC):
            raise SourceError("INVALID_ARGUMENT", "Invalid SHIELDFX v2 slot edition")
        if not 0 <= slot.kind < SHIELD_FX_COUNT:
            raise SourceError("INVALID_ARGUMENT", "Invalid SHIELDFX v2 effect kind")
        if (slot.edition, slot.kind) in seen:
            raise SourceError("INTEGRITY", "Duplicate SHIELDFX v2 slot for edition")
        seen.add((slot.edition, slot.kind))
        if not 1 <= len(slot.frames) <= SHIELD_SLOT_MAX_FRAMES:
            raise SourceError("CAPACITY", "SHIELDFX v2 slot frame count exceeds limit")
        if not 1 <= slot.frame_ticks <= 30:
            raise SourceError("INVALID_ARGUMENT", "SHIELDFX v2 frame_ticks out of bounds")
        if not 0 <= slot.blend <= SHIELD_BLEND_OPAQUE:
            raise SourceError("INVALID_ARGUMENT", "SHIELDFX v2 blend mode out of bounds")
        per_edition[slot.edition] += len(slot.frames)
        if per_edition[slot.edition] > SHIELD_TOTAL_FRAMES_PER_EDITION:
            raise SourceError("CAPACITY", "SHIELDFX v2 edition frame count exceeds limit")

    slot_refs, global_frames = _dedup_frames(slots)
    if not global_frames or len(global_frames) > 2 * SHIELD_TOTAL_FRAMES_PER_EDITION:
        raise SourceError("CAPACITY", "SHIELDFX v2 total frame rows exceed limit")

    table_bytes = SHIELD_HEADER.size + len(slot_refs) * SHIELD_SLOT.size + len(global_frames) * SHIELD_FRAME.size
    index_bytes = _align32(table_bytes)

    offsets = []
    byte_offset = index_bytes
    for fr in global_frames:
        if not _valid_dims(fr.width, fr.height, fr.tex_format) or not 0 <= fr.blend <= SHIELD_BLEND_OPAQUE:
            raise SourceError("INTEGRITY", "Invalid SHIELDFX v2 frame metadata")
        if len(fr.payload) != _payload_bytes(fr.width, fr.height, fr.tex_format):
            raise SourceError("INTEGRITY", "SHIELDFX v2 frame payload size mismatch")
        if fr.crc32 != _crc32(fr.payload):
            raise SourceError("INTEGRITY", "SHIELDFX v2 frame CRC mismatch")
        offsets.append(byte_offset)
        byte_offset += _align32(len(fr.payload))
    file_bytes = byte_offset

    out = bytearray(index_bytes)
    SHIELD_HEADER.pack_into(out, 0, SHIELD_MAGIC, SHIELD_V2_VERSION, len(slot_refs), len(global_frames), file_bytes)
    pos = SHIELD_HEADER.size
    for slot, first, count in slot_refs:
        SHIELD_SLOT.pack_into(
            out,
            pos,
            slot.edition,
            slot.kind,
            slot.frame_ticks,
            slot.blend,
            first,
            count,
            slot.scale_q8,
        )
        pos += SHIELD_SLOT.size
    for fr, off in zip(global_frames, offsets):
        SHIELD_FRAME.pack_into(
            out,
            pos,
            fr.width,
            fr.height,
            fr.tex_format,
            fr.blend,
            0,
            off,
            len(fr.payload),
            fr.crc32,
        )
        pos += SHIELD_FRAME.size

    for fr, off in zip(global_frames, offsets):
        if len(out) != off:
            raise SourceError("INTEGRITY", "SHIELDFX v2 frame offset misaligned")
        out.extend(fr.payload)
        pad = _align32(len(fr.payload)) - len(fr.payload)
        if pad:
            out.extend(bytes(pad))
    if len(out) != file_bytes:
        raise SourceError("INTEGRITY", "SHIELDFX v2 final byte size mismatch")
    return bytes(out)


def validate_shield_blood_fx_hcs(data):
    """Validate SHIELDFX.HCS v2 against every rule in target/saturn/shield_fx_layer.c."""
    if not isinstance(data, (bytes, bytearray)) or len(data) < SHIELD_HEADER.size:
        raise SourceError("INTEGRITY", "SHIELDFX v2 bank is shorter than header")
    magic, version, slot_rows, frame_rows, file_bytes = SHIELD_HEADER.unpack_from(data, 0)
    if magic != SHIELD_MAGIC or version != SHIELD_V2_VERSION or file_bytes != len(data):
        raise SourceError("INTEGRITY", "SHIELDFX v2 header magic, version, or file_bytes mismatch")
    if not 1 <= slot_rows <= 2 * SHIELD_FX_COUNT or not 1 <= frame_rows <= 2 * SHIELD_TOTAL_FRAMES_PER_EDITION:
        raise SourceError("INTEGRITY", "SHIELDFX v2 header row counts out of bounds")

    table_bytes = SHIELD_HEADER.size + slot_rows * SHIELD_SLOT.size + frame_rows * SHIELD_FRAME.size
    index_bytes = _align32(table_bytes)
    if index_bytes > len(data):
        raise SourceError("CAPACITY", "SHIELDFX v2 index exceeds file size")

    slot_off = SHIELD_HEADER.size
    frame_off = slot_off + slot_rows * SHIELD_SLOT.size
    expected_offset = index_bytes
    frames = []
    for f in range(frame_rows):
        w, h, fmt, blend, _pad, off, length, crc = SHIELD_FRAME.unpack_from(data, frame_off + f * SHIELD_FRAME.size)
        if (
            not _valid_dims(w, h, fmt)
            or blend > SHIELD_BLEND_OPAQUE
            or length != _payload_bytes(w, h, fmt)
            or off != expected_offset
            or off > len(data)
            or length > len(data) - off
        ):
            raise SourceError("INTEGRITY", f"SHIELDFX v2 frame {f} header invalid")
        payload = bytes(data[off:off + length])
        if _crc32(payload) != crc:
            raise SourceError("INTEGRITY", f"SHIELDFX v2 frame {f} CRC32 mismatch")
        if fmt == SHIELD_TEX_CLUT4:
            decode_clut4(payload, width=w, height=h)
        expected_offset += _align32(length)
        frames.append({
            "width": w,
            "height": h,
            "format": fmt,
            "blend": blend,
            "offset": off,
            "bytes": length,
            "crc32": crc,
        })
    if expected_offset != len(data):
        raise SourceError("INTEGRITY", "SHIELDFX v2 frame payload extents do not match file_bytes")

    editions = {
        EDITION_XBOX: {"slots": {}, "frames": 0, "vram_bytes": 0},
        EDITION_PC: {"slots": {}, "frames": 0, "vram_bytes": 0},
    }
    for s in range(slot_rows):
        row_ed, kind, frame_ticks, blend, first, count, scale_q8 = SHIELD_SLOT.unpack_from(
            data, slot_off + s * SHIELD_SLOT.size
        )
        if (
            row_ed > EDITION_PC
            or kind >= SHIELD_FX_COUNT
            or not 1 <= frame_ticks <= 30
            or blend > SHIELD_BLEND_OPAQUE
            or not 1 <= count <= SHIELD_SLOT_MAX_FRAMES
            or first + count > frame_rows
        ):
            raise SourceError("INTEGRITY", f"SHIELDFX v2 slot {s} fields invalid")
        ed_info = editions[row_ed]
        if kind in ed_info["slots"] or ed_info["frames"] + count > SHIELD_TOTAL_FRAMES_PER_EDITION:
            raise SourceError("INTEGRITY", f"SHIELDFX v2 slot {s} duplicates kind or exceeds frame limit")
        ed_info["slots"][kind] = {
            "name": SHIELD_FX_NAMES[kind],
            "first": first,
            "count": count,
            "frame_ticks": frame_ticks,
            "blend": blend,
            "scale_q8": scale_q8 or 256,
        }
        ed_info["frames"] += count
        for j in range(count):
            fr = frames[first + j]
            ed_info["vram_bytes"] += _vram_bytes(fr["width"], fr["height"], fr["format"])

    for ed_id, ed_info in editions.items():
        if not ed_info["frames"]:
            raise SourceError("MISSING_SOURCE", f"SHIELDFX v2 edition {ed_id} has zero frames")

    return {
        "version": version,
        "slot_rows": slot_rows,
        "frame_rows": frame_rows,
        "index_bytes": index_bytes,
        "file_bytes": file_bytes,
        "editions": editions,
    }


def _cook_edition_slots(reader, definitions, edition_id, edition_name, *, pc_resources=None, palette=None):
    spark_sprites, spark_prov = _extract_bitmap_sprites(
        reader, definitions, SPARK_TAG, edition=edition_name, pc_resources=pc_resources, palette=palette
    )
    deplete_sprites, deplete_prov = _extract_bitmap_sprites(
        reader, definitions, DEPLETE_TAG, edition=edition_name, pc_resources=pc_resources, palette=palette
    )
    blood_sprites, blood_prov = _extract_bitmap_sprites(
        reader, definitions, BLOOD_TAG, edition=edition_name, pc_resources=pc_resources, palette=palette
    )

    if len(spark_sprites) < 4 or len(deplete_sprites) < 1 or len(blood_sprites) < 6:
        raise SourceError("INTEGRITY", "Owned spark/depletion/blood sprite sheet has fewer frames than expected")

    spark_frames = tuple(
        _quantize_energy_frame(
            sp["rgba"],
            sp["width"],
            sp["height"],
            dst_w=FRAME_SIZE,
            dst_h=FRAME_SIZE,
            low_tint=SPARK_TINT,
            high_tint=(1.0, 0.96, 0.72),
            blend=SHIELD_BLEND_OPAQUE,
            cutoff=18,
        )
        for sp in spark_sprites[:4]
    )
    deplete_frames = tuple(
        _quantize_energy_frame(
            sp["rgba"],
            sp["width"],
            sp["height"],
            dst_w=FRAME_SIZE,
            dst_h=FRAME_SIZE,
            low_tint=DEPLETE_LOW_TINT,
            high_tint=DEPLETE_HIGH_TINT,
            blend=SHIELD_BLEND_OPAQUE,
            cutoff=16,
        )
        for sp in deplete_sprites[:4]
    )
    blood_frames = tuple(
        _quantize_blood_frame(
            sp["rgba"],
            sp["width"],
            sp["height"],
            dst_w=FRAME_SIZE,
            dst_h=FRAME_SIZE,
            tint=BLOOD_TINT,
            blend=SHIELD_BLEND_OPAQUE,
            cutoff=96,
        )
        for sp in blood_sprites[:6]
    )

    slots = (
        ShieldSlotSpec(
            edition=edition_id,
            kind=SHIELD_FX_SPARK,
            frame_ticks=2,
            blend=SHIELD_BLEND_OPAQUE,
            scale_q8=72,
            frames=spark_frames,
        ),
        ShieldSlotSpec(
            edition=edition_id,
            kind=SHIELD_FX_DEPLETE,
            frame_ticks=3,
            blend=SHIELD_BLEND_OPAQUE,
            scale_q8=104,
            frames=deplete_frames,
        ),
        ShieldSlotSpec(
            edition=edition_id,
            kind=SHIELD_FX_BLOOD,
            frame_ticks=2,
            blend=SHIELD_BLEND_OPAQUE,
            scale_q8=88,
            frames=blood_frames,
        ),
    )
    provenance = {
        "edition": edition_name,
        "cache_sha256": reader.sha256,
        "spark": spark_prov,
        "deplete": deplete_prov,
        "blood": blood_prov,
    }
    return slots, provenance


def cook_shield_blood_fx_hcs(
    *,
    definitions,
    catalogue=None,
    xbox_map=None,
    pc_map=None,
    pc_bitmaps=None,
    output=None,
    palette=None,
    cancel=None,
    progress=None,
):
    """Cook SHIELDFX.HCS v2 (sparks + depletion + crimson blood spray) from owned Halo CE maps.

    If ``output`` is provided, atomically writes ``SHIELDFX.HCS`` and ``MANIFEST.json`` under
    the private output directory; otherwise returns ``(bank_bytes, receipt_dict)`` in memory.
    """
    budget = Budget(180, cancel, progress)

    def check():
        budget.check()
        return False

    if catalogue is not None:
        sources = _catalogue(catalogue)
        xbox_src = sources["xbox:beavercreek"]
        pc_src = sources.get("pc:dangercanyon") or sources.get("pc:timberland")
        pc_bm = sources.get("pc:bitmaps")
        xbox_path = xbox_src["path"]
        xbox_sha = xbox_src["sha256"]
        pc_path = pc_src["path"] if pc_src else None
        pc_sha = pc_src["sha256"] if pc_src else None
        pc_bm_path = pc_bm["path"] if pc_bm else None
        pc_bm_sha = pc_bm["sha256"] if pc_bm else None
    elif xbox_map is not None:
        xbox_path = xbox_map
        xbox_sha = None
        pc_path = pc_map
        pc_sha = None
        pc_bm_path = pc_bitmaps
        pc_bm_sha = None
    else:
        raise SourceError("INVALID_ARGUMENT", "Provide either catalogue or xbox_map")

    budget.check(stage="shield-blood-fx", edition="xbox")
    rx = CacheReader(xbox_path, limits=ReadLimits(), cancel=check)
    if xbox_sha is not None and rx.sha256 != xbox_sha:
        raise SourceError("INTEGRITY", "Xbox map cache SHA-256 differs from catalogue")
    xbox_slots, xbox_prov = _cook_edition_slots(rx, definitions, EDITION_XBOX, "xbox", palette=palette)

    all_slots = list(xbox_slots)
    provenance = [xbox_prov]

    if pc_path is not None and pc_bm_path is not None:
        budget.check(stage="shield-blood-fx", edition="pc")
        rp = PcCacheReader(pc_path, limits=ReadLimits(), cancel=check)
        if pc_sha is not None and rp.sha256 != pc_sha:
            raise SourceError("INTEGRITY", "PC map cache SHA-256 differs from catalogue")
        with PcBitmapResources(
            pc_bm_path,
            limits=ReadLimits(),
            expected_sha256=pc_bm_sha,
            cancel=check,
        ) as pc_res:
            pc_slots, pc_prov = _cook_edition_slots(
                rp, definitions, EDITION_PC, "pc", pc_resources=pc_res, palette=palette
            )
        all_slots.extend(pc_slots)
        provenance.append(pc_prov)
    else:
        # Mirror owned Xbox slots for PC edition when cooking standalone from beavercreek.map.
        for s in xbox_slots:
            all_slots.append(
                ShieldSlotSpec(
                    edition=EDITION_PC,
                    kind=s.kind,
                    frame_ticks=s.frame_ticks,
                    blend=s.blend,
                    scale_q8=s.scale_q8,
                    frames=s.frames,
                )
            )

    bank = encode_shield_blood_fx_hcs(all_slots)
    summary = validate_shield_blood_fx_hcs(bank)
    receipt = {
        "schema": SHIELD_V2_SCHEMA,
        "file": SHIELD_FILENAME,
        "version": SHIELD_V2_VERSION,
        "bytes": len(bank),
        "sha256": _sha256(bank),
        "summary": summary,
        "sources": provenance,
    }

    if output is None:
        return bank, receipt

    target = _private_output(output)
    stage = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or stage.exists():
        raise SourceError("IO_ERROR", "Shield/blood FX output or staging already exists")
    stage.mkdir(parents=True)
    for filename, payload in (
        (SHIELD_FILENAME, bank),
        ("MANIFEST.json", (json.dumps(receipt, sort_keys=True, indent=2) + "\n").encode()),
    ):
        path = stage / filename
        with path.open("xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha256(path.read_bytes()) != _sha256(payload):
            raise SourceError("INTEGRITY", f"Shield/blood FX output failed readback: {filename}")
    budget.check()
    stage.rename(target)
    return receipt

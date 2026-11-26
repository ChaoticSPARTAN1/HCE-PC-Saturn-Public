"""Cook directional Saturn textures from original multiplayer vehicle bind poses."""

from collections import Counter
import math
import os
import struct
import zlib

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_runtime_sprites import MAX_PACK, _Materials, _Raster, _json, _model_polygons, _sha
from .gameplay_vehicle_sources import MODEL_CLASSES, VehicleSource
from .map_runtime_vehicle import SOURCES, VARIANTS
from .pc_cache_reader import PcCacheReader
from .source_actor_materials import prepare_actor_materials
from .source_bitmaps import load_palette
from .source_models import extract_models
from .source_pack import PackLimits, encode_pack, inspect_pack
from .source_pose import compose, model_bind
from .xiso import _private_output


DIRECTIONS = 8
MAX_WIDTH = 72
MAX_HEIGHT = 48
HEIGHT = 160
CENTER = (160, HEIGHT // 2)
HEADER = struct.Struct(">4sHHII")
FRAME = struct.Struct(">4B2H2h3I")
FILENAME = "VEHICLES.HCS"
REPRESENTATIVES = (("bloodgulch", "xbox"), ("deathisland", "pc"))


def _bake(model, materials, check, *, extra_models=None, transforms_by_datum=None):
    if transforms_by_datum is None:
        world, inverse = model_bind(model)
        transforms = [compose(node, bind) for node, bind in zip(world, inverse)]
        models_map = {model["datum"]: model}
        transforms_map = {model["datum"]: transforms}
    else:
        models_map = {model["datum"]: model}
        if extra_models:
            models_map.update(extra_models)
        transforms_map = transforms_by_datum
    triangles, evidence = _model_polygons(models_map, transforms_map, materials, check)
    expected = {"smet", "sgla", "schi", "alpha-blended-decal"}
    if not triangles or evidence["omitted_triangles"].keys() - expected:
        raise SourceError("UNSUPPORTED_FORMAT", "Original vehicle has an unqualified base material")

    elevation = math.radians(15)
    sine, cosine = math.sin(elevation), math.cos(elevation)
    vertices = [v for triangle, _ in triangles for v in triangle]
    horizontal = max(math.hypot(x, y) for x, y, *_ in vertices)
    vertical = max(abs(v[2]) for v in vertices) * cosine + horizontal * sine
    viewport_fit = max(2 * horizontal / (MAX_WIDTH - 8), 2 * vertical / (MAX_HEIGHT - 2))
    q16_per_pixel = math.ceil(viewport_fit * 65536)
    if q16_per_pixel <= 0:
        raise SourceError("INTEGRITY", "Original vehicle has empty posed bounds")
    scale = 65536 / q16_per_pixel

    frames = []
    for direction in range(DIRECTIONS):
        check()
        yaw = direction * math.tau / DIRECTIONS
        sx, cx = math.sin(yaw), math.cos(yaw)
        raster = _Raster(HEIGHT)

        def project(v):
            x, y, z, u, value = v
            near = x * cx + y * sx
            right = x * sx - y * cx
            up = z * cosine - near * sine
            return (CENTER[0] + right * scale, CENTER[1] - up * scale,
                    2 * horizontal + 2 * vertical + near * cosine + z * sine, u, value)

        for triangle, texture in triangles:
            raster._projected(*(project(v) for v in triangle), texture, perspective=False)
        (left, top, width, height), pixels, opaque = raster.crop()
        # Keep the projection anchor CENTER inside the cropped frame so runtime
        # origin bounds (0 <= -rel_left <= width, 0 <= -rel_top <= height) hold
        # even when hovering vehicles sit slightly above z=0.
        if top > CENTER[1]:
            pad_top = top - CENTER[1]
            pixels = bytes(width * pad_top * 2) + pixels
            top = CENTER[1]
            height += pad_top
        if top + height < CENTER[1]:
            pad_bot = CENTER[1] - (top + height)
            pixels = pixels + bytes(width * pad_bot * 2)
            height += pad_bot
        if not 0 < width <= MAX_WIDTH or not 0 < height <= MAX_HEIGHT:
            raise SourceError("CAPACITY", "Original vehicle pose exceeds the Saturn texture budget")
        frames.append((width, height, left - CENTER[0], top - CENTER[1], pixels, opaque))
    return q16_per_pixel, frames, evidence


def build_vehicle_sprite_bundle(*, catalogue, definitions, output, palette, cancel=None, progress=None):
    sources = _catalogue(catalogue)
    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    if target.exists() or staging.exists():
        raise SourceError("IO_ERROR", "Vehicle sprite output or staging already exists")
    colors = load_palette(palette)
    budget = Budget(240, cancel, progress)

    def check():
        budget.check()
        return False

    records, payload, evidence = [], bytearray(), []
    for name, edition in REPRESENTATIVES:
        budget.check(stage="vehicle-sprites", map=name)
        source = sources[f"{edition}:{name}"]
        reader = (CacheReader if edition == "xbox" else PcCacheReader)(source["path"], limits=ReadLimits(), cancel=check)
        if reader.sha256 != source["sha256"] or reader.header["name"] != name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Original vehicle cache differs from the selected backup")
        resolver = VehicleSource(reader, definitions)
        tags = {}
        for tag in reader.tags:
            variant = SOURCES.get((edition, tag.name)) if tag.group_name == "vehi" else None
            if variant is not None:
                if variant in tags:
                    raise SourceError("INTEGRITY", "Original multiplayer vehicle identity is ambiguous")
                tags[variant] = (tag, resolver.tag(tag.address, "Vehicle", "model", MODEL_CLASSES))
        expected = {variant for (source_edition, _), variant in SOURCES.items() if source_edition == edition}
        if tags.keys() != expected:
            raise SourceError("MISSING_SOURCE", "Original multiplayer vehicle inventory differs")
        datums = sorted({model.datum for _, model in tags.values()})
        banshee_tfs = cyborg_mtag = cyborg_tfs = banshee_pose_prov = None
        if "HC_BANSHEE" in tags:
            from .vehicle_blender import _resolve_banshee_closed_pilot_pose
            snapshot = extract_models(reader, definitions, cancel=check)
            models = {model["datum"]: model for model in snapshot["models"]}
            bvtag, bmtag = tags["HC_BANSHEE"]
            banshee_tfs, cyborg_mtag, cyborg_tfs, banshee_pose_prov = _resolve_banshee_closed_pilot_pose(
                reader, definitions, resolver, snapshot, models, bvtag, bmtag, check
            )
            datums = sorted(set(datums) | {cyborg_mtag.datum})
        else:
            snapshot = extract_models(reader, definitions, model_datums=datums, cancel=check)
            models = {model["datum"]: model for model in snapshot["models"]}
        resource = sources["pc:bitmaps"] if edition == "pc" else None
        retained = prepare_actor_materials(reader, definitions, snapshot, datums, palette=colors,
                    resource_path=resource["path"] if resource else None,
                    expected_resource_sha256=resource["sha256"] if resource else None,
                    limits=PackLimits(bytes=MAX_PACK), cancel=check)
        encoded = encode_pack(retained, limit=MAX_PACK)
        metadata = inspect_pack(encoded, limit=MAX_PACK)
        materials = _Materials(reader, definitions, encoded, metadata)
        for variant, (vehicle_tag, model_tag) in sorted(tags.items(), key=lambda item: VARIANTS.index(item[0])):
            model = models[model_tag.datum]
            if variant == "HC_BANSHEE" and banshee_tfs is not None and cyborg_mtag is not None:
                q16_per_pixel, frames, trace = _bake(
                    model, materials, check,
                    extra_models={cyborg_mtag.datum: models[cyborg_mtag.datum]},
                    transforms_by_datum={model["datum"]: banshee_tfs, cyborg_mtag.datum: cyborg_tfs},
                )
            else:
                q16_per_pixel, frames, trace = _bake(model, materials, check)
            pose_meta = dict(banshee_pose_prov) if (variant == "HC_BANSHEE" and banshee_pose_prov) else {}
            evidence.append({"edition":edition, "map":name, "source_sha256":reader.sha256,
                "pc_bitmap_sha256":metadata["resource_sha256"], "variant":variant,
                "vehicle":resolver.binding(vehicle_tag), "model":resolver.binding(model_tag),
                "model_retained_sha256":model["retained_sha256"], "scale_q16_per_pixel":q16_per_pixel,
                "opaque_pixels":[frame[5] for frame in frames], **pose_meta, **trace})
            for direction, (width, height, left, top, pixels, _) in enumerate(frames):
                records.append((int(edition == "pc"), VARIANTS.index(variant), direction, 0,
                                width, height, left, top, q16_per_pixel, len(payload), zlib.crc32(pixels)))
                payload.extend(pixels)

    inventory = Counter((entry["edition"], entry["variant"]) for entry in evidence)
    if set(inventory.values()) != {1} or len(records) != DIRECTIONS * len(inventory):
        raise SourceError("INTEGRITY", "Vehicle texture placements overlap or are missing")
    data_at = HEADER.size + len(records) * FRAME.size
    data = HEADER.pack(b"HCVS", 1, DIRECTIONS, len(records), data_at) + b"".join(FRAME.pack(*r) for r in records) + payload
    receipt = {"schema":"saturn-vehicle-sprites-v1", "file":FILENAME, "sha256":_sha(data),
        "bytes":len(data), "directions":DIRECTIONS, "elevation_degrees":15,
        "layout_manifest_sha256":definitions.source_manifest_sha256, "layout_reader_sha256":definitions.reader_sha256,
        "variants":evidence, "limits":["Original bind pose with the textured base model pass.",
            "Glass, effects, reflection, lighting, directional elevation and live animations need runtime qualification."]}
    staging.mkdir(parents=True)
    for name, content in ((FILENAME, data), ("MANIFEST.json", _json(receipt))):
        path = staging / name
        with path.open("xb") as stream:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(content):
            raise SourceError("INTEGRITY", "Vehicle texture bundle failed readback")
    check()
    staging.rename(target)
    return receipt

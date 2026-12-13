"""Objective melee frames from the multiplayer biped's weapon-type animation links."""

import math
import struct

from . import gameplay_actor_colors as actors
from .cache_reader import SourceError
from .gameplay_runtime import _animation_rows
from .source_pose import compose, matrix, model_bind
from .source_world import _block


TILE = (24, 32)
ANGLES = actors.V4_ANGLES
POSES = 5
_INFANTRY = 14


def _only(items, label):
    rows = list(items)
    if len(rows) != 1:
        raise SourceError("MISSING_SOURCE", f"Expected one original {label}")
    return rows[0]


def _slot(rows, slot, clips, name, kind):
    if slot >= len(rows):
        raise SourceError("MISSING_SOURCE", f"Missing animation slot for {name}")
    index = rows[slot]["values"]["animation"]
    if not 0 <= index < len(clips):
        raise SourceError("INTEGRITY", f"Unbound animation slot for {name}")
    clip = clips[index]["values"]
    if clip["type"] != kind or clip["name"] != name or not clip["frame count"]:
        raise SourceError("UNSUPPORTED_FORMAT", f"Unexpected animation for {name}")
    return index


def _object_binding(reader, definitions, graph, role):
    # Import at call time so the objective bundle can call this module.
    from .gameplay_ctf_flags import _grip_binding, _tag

    globals_tag = _only((t for t in reader.tags if t.group_name == "matg" and
                         t.name == "globals\\globals"), "globals tag")
    count, address, _, kind = _block(reader, definitions, globals_tag.address, "Globals",
                                     "multiplayer information")
    if count != 1:
        raise SourceError("INTEGRITY", "Ambiguous multiplayer objective table")
    weapon = _tag(reader, definitions, address, kind, role)
    if weapon.group_name != "weap" or weapon.name != f"weapons\\{role}\\{role}":
        raise SourceError("INTEGRITY", "Unexpected objective weapon")
    grip = _grip_binding(reader, definitions, graph, weapon)
    family, label = grip["weapon_family"], grip["label"]
    values = graph["data"]["values"]
    clips = values["animations"]
    group = _only((w["values"] for u in values["units"] if u["values"]["label"] == "stand"
                   for w in u["values"]["weapons"] if w["values"]["name"] == family), "standing family")
    item = _only((t["values"] for t in group["weapon types"] if t["values"]["label"] == label),
                 "objective weapon type")
    idle = _slot(group["animations"], 0, clips, f"stand {family} idle", 0)
    action = _slot(item["animations"], 8, clips, f"stand {family} {label} melee", 2)
    clip = clips[action]["values"]
    fp = _tag(reader, definitions, weapon.address, "Weapon", "first person animations")
    timing, _ = _animation_rows(reader, definitions, fp.datum)
    hit = _only((row for row in timing if row["role"] == "melee"), "objective melee timing")
    # The replacement graph has no impact event. The weapon's first-person
    # key is the gameplay hit tick. Sample the original windup, impact, lowest
    # follow-through and last visible recovery pose in that window.
    key = hit["key_frame"]
    end = min(clip["frame count"], hit["frame_count"] - (hit["frame_count"] >> 2)) - 1
    if not 1 < key < end - 1:
        raise SourceError("UNSUPPORTED_FORMAT", "Objective hit timing is outside its motion")
    evidence = {
        **grip, "role": role, "weapon": weapon.name, "weapon_datum": weapon.datum,
        "timing_graph": fp.name, "timing_datum": fp.datum, "timing": hit,
        "idle": clips[idle]["values"]["name"], "idle_index": idle,
        "clip": clip["name"], "clip_index": action, "weapon_type_slot": 8,
        "frame_count": clip["frame count"], "key_frame": clip["key frame index"],
        "damage_key": key, "last_visible": end,
    }
    return idle, action, evidence


def _hand(model):
    markers = model["data"]["values"]["markers"]
    marker = _only((m["values"] for m in markers if m["values"]["name"] == "right hand"),
                   "right hand marker")
    instance = _only(marker["instances"], "right hand instance")["values"]
    node = instance["node index"]
    bind, _ = model_bind(model)
    if not 0 <= node < len(bind):
        raise SourceError("INTEGRITY", "Hand node escapes the actor skeleton")
    return node, compose(bind[node], (matrix(instance["rotation"]), tuple(instance["translation"]))), instance


def _screen_axes(transform, angle):
    """Project local +Y (artwork right) and -Z (down) at the baked actor yaw."""
    r, _ = transform
    c, s = math.cos(math.radians(angle)), math.sin(math.radians(angle))
    right = (s * r[0][1] + c * r[1][1], -r[2][1])
    down = (-(s * r[0][2] + c * r[1][2]), r[2][2])
    rw, dh = math.hypot(*right), math.hypot(*down)
    area = right[0] * down[1] - right[1] * down[0]
    # Tile aspect bounds shear. For a nearly edge-on plane, preserve the
    # projected pole axis and face the artwork toward the camera.
    edge = abs(area) < 0.5
    if edge:
        if dh > 1e-8:
            right = (down[1], -down[0])
            rw = dh
        elif rw > 1e-8:
            down = (-right[1], right[0])
            dh = rw
        else:
            raise SourceError("INTEGRITY", "Degenerate objective orientation")
    if not all(math.isfinite(x) for x in (*right, *down, rw, dh)) or min(rw, dh) <= 0:
        raise SourceError("INTEGRITY", "Invalid hand matrix")
    return tuple(round(256 * v / n) for axis, n in ((right, rw), (down, dh)) for v in axis), edge


def _reference_tiles(graph, binding, models, materials, check):
    # Reproduce the exact infantry sample set used by ACTORCOL v4. Appended
    # tiles are mapped into those buckets but never update the shared CLUT.
    clips = graph["data"]["values"]["animations"]
    tiles = []
    for _, name, num, den, final, w, h in actors.V4_POSES[:_INFANTRY]:
        idx = _only((i for i, c in enumerate(clips) if c["values"]["name"] == name), name)
        if not tiles:
            idle = idx
        count = clips[idx]["values"]["frame count"]
        frame = count - 1 if final else num * count // den
        polys, _ = actors._actor_polygons(graph, binding, models, materials, idx, frame, idle, check)
        if not tiles:
            heights = [v[2] for tri, _ in polys for v in tri]
            height = max(heights) - min(heights)
        for angle in ANGLES:
            check()
            pixels, _ = actors._raster_v4_tile(polys, angle, w, h, height)
            tiles.append(((w, h), pixels))
    return tiles, height


def bake_objective_third_person(reader, definitions, name, edition, resources, palette, check):
    """Return flag and ball CLUT4 tiles, Q8.8 grips and axes in pose-major order.

    resources is the original PC bitmaps catalogue row or None on Xbox.
    Each transform maps objective-local points into cyborg model space.
    """
    if (name, edition) not in actors.SOURCES or reader.header["name"] != name:
        raise SourceError("INTEGRITY", "Unexpected actor source edition")
    animation, models, materials, trace = actors._source_rows(
        reader, definitions, map_name=name, resource=resources, palette=palette,
        actors_root=None, animations_root=None, check=check, actor_only=True)
    graph, binding = _only(((g, b) for g in animation["graphs"] for b in g["bindings"]
                            if b["role"] == "animation graph" and b["object_path"] == actors.ACTOR_PATH),
                           "cyborg animation binding")
    datum = _only(binding["qualification"]["components"], "cyborg model")["model_datum"]
    model = models[datum]
    node, grip_bind, marker = _hand(model)
    volume, noise = actors._load_plasma_shield_noise(reader, definitions, edition, resources)
    actor_materials = actors._ActorMaterials(materials, edition, noise_volume=volume)
    tiles, height = _reference_tiles(graph, binding, models, actor_materials, check)
    base_count = len(tiles)
    result = {}
    for role in ("flag", "ball"):
        idle, action, info = _object_binding(reader, definitions, graph, role)
        key, end = info["damage_key"], info["last_visible"]

        def pose(index):
            check()
            transforms = actors._replacement_transforms(graph["data"], binding, models, idle, action, index)
            return transforms, compose(transforms[datum][node], grip_bind)

        low = min(range(key + 1, end), key=lambda i: pose(i)[1][1][2])
        frames = (0, key // 2, key, low, end)
        grips, axes = bytearray(), bytearray()
        poses, hands = [], []
        for frame in frames:
            transforms, hand = pose(frame)
            hands.append(hand)
            polys, source = actors._model_polygons(models, transforms, actor_materials, check)
            views = []
            for angle in ANGLES:
                check()
                grid, coverage = actors._raster_v4_tile(polys, angle, *TILE, height)
                tiles.append((TILE, grid))
                xy = actors._raster_v4_tile(polys, angle, *TILE, height, grip=hand[1])
                projected, edge = _screen_axes(hand, angle)
                grips.extend(struct.pack(">hh", *xy))
                axes.extend(struct.pack(">4h", *projected))
                views.append({"angle": angle, "grip": xy, "axes": projected,
                              "camera_facing": edge, **coverage})
            poses.append({"frame": frame, "hand": hand, "views": views, **source})
        info.update({"edition": edition, "map": name, "trace": trace, "noise": noise,
                     "actor_datum": binding["object_datum"], "graph_datum": graph["datum"],
                     "actor_model": model["name"], "model_datum": datum,
                     "model_sha256": model["retained_sha256"], "marker": marker,
                     "poses": poses, "angles": ANGLES, "tile": TILE,
                     "grips_sha256": actors._sha(grips), "axes_sha256": actors._sha(axes)})
        result[role] = {"pose_dims": (TILE,) * POSES, "frames": frames, "transforms": tuple(hands),
                        "grips": bytes(grips), "axes": bytes(axes), "evidence": info,
                        "frame_count": info["frame_count"], "key_frame": info["key_frame"],
                        "damage_key": key}
    packed, _, teams, _ = actors._quantize_shared_edition_v4(tiles, ())
    reference = actors._sha(b"".join(packed[:base_count]))
    stride = POSES * len(ANGLES)
    for i, row in enumerate(result.values()):
        start = base_count + stride * i
        pixels = b"".join(packed[start:start + stride])
        if len(pixels) != stride * TILE[0] * TILE[1] // 2:
            raise SourceError("INTEGRITY", "Incomplete objective pose bank")
        row["pixels"] = pixels
        row["evidence"].update({"pixels_sha256": actors._sha(pixels),
                                "infantry_tiles_sha256": reference,
                                "team_cluts_sha256": actors._sha(b"".join(teams))})
    return result

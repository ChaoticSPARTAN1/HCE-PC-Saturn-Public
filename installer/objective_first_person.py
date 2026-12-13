"""Original first-person flag and ball melee clips in the held-objective camera."""

from .cache_reader import SourceError
from .gameplay_runtime_sprites import (
    MELEE_POSE, _Raster, _arm_model_datum, _json, _sha, _source_pose,
)


# Sample authored poses, preserving their indices and the graph's impact event.
# Flag frames 30 through 39 hold the recovered pose. The skull returns at the
# end of its shorter clip after dropping entirely out of the camera.
_SAMPLES = {
    r"weapons\flag\flag": (40, (0, 5, 6, 11, 16, 21, 30)),
    r"weapons\ball\ball": (28, (0, 2, 5, 6, 8, 23, 27)),
}
# The game centers each 320-wide raster and places its bottom at the window
# bottom. Only the inner 304 columns and the lower rows reach the display.
_WINDOWS = {224: 184, 112: 80}


def _visible(raster):
    top = raster.height - _WINDOWS[raster.height]
    return any(any(raster.pixels[row + 8:row + 312])
               for row in range(320 * top, 320 * raster.height, 320))


def _clip(graph, binding, arm, reader):
    path = binding.get("object_path")
    if (path not in _SAMPLES or binding.get("role") != "first person animations"
            or not binding.get("qualification", {}).get("qualified")
            or arm != _arm_model_datum(reader, binding)):
        raise SourceError("UNQUALIFIED_BINDING", "Objective melee requires a bound first-person graph and hands")
    weapon = reader.tag(binding["object_datum"])
    if not weapon or weapon.group_name != "weap" or weapon.name != path:
        raise SourceError("INTEGRITY", "Objective melee weapon binding differs from the source")
    values = graph["data"]["values"]
    groups = values["first person weapons"]
    if len(groups) != 1 or len(groups[0]["values"]["animations"]) <= MELEE_POSE:
        raise SourceError("MISSING_SOURCE", "Original first-person objective melee slot is absent")
    clip = groups[0]["values"]["animations"][MELEE_POSE]["values"]["animation"]
    if not 0 <= clip < len(values["animations"]):
        raise SourceError("MISSING_SOURCE", "Original first-person objective melee clip is absent")
    data = values["animations"][clip]
    source = data["values"]
    count, frames = _SAMPLES[path]
    if (source["name"] != "first-person melee" or source["type"] != 0
            or source["frame count"] != count or source["key frame index"] != 6):
        raise SourceError("UNSUPPORTED_FORMAT", "Original objective melee timeline differs")
    return clip, data, frames


def export_melee(graph, binding, models, materials, arm, reader, check):
    """Return per-height samples and provenance, with inclusive hidden ranges.

    Each sample is (source frame, display xywh, texture wh, big-endian RGB555).
    Coordinates refer to the original 320-wide raster, as for the idle sprite.
    """
    # Share the exact crop, alpha threshold and downsampling used for idle.
    from .gameplay_ctf_flags import _pack_first_person

    clip, data, frames = _clip(graph, binding, arm, reader)
    source = data["values"]
    model = binding["qualification"]["components"][0]["model_datum"]
    views = {h: [] for h in _WINDOWS}
    hidden = {h: [] for h in _WINDOWS}
    samples = {h: [] for h in _WINDOWS}
    evidence = None
    for frame in range(source["frame count"]):
        check()
        triangles, pose = _source_pose(
            graph, binding, models, materials, clip, frame, check, arm_datum=arm)
        if not triangles or pose["omitted_triangles"]:
            raise SourceError("UNSUPPORTED_FORMAT", "Objective melee needs another material pass")
        if evidence is None:
            evidence = pose
        elif pose != evidence:
            raise SourceError("INTEGRITY", "Objective melee geometry or materials changed within the clip")
        selected = frame in frames
        for height, output in views.items():
            check()
            raster = _Raster(height, track_arms=selected)
            for index, (vertices, texture, is_arm) in enumerate(triangles):
                raster.triangle(vertices, texture, is_arm=is_arm)
                # Unsampled poses need only a visibility test. A later triangle
                # may cover a visible pixel, but cannot make it transparent.
                if not selected and index % 128 == 127 and _visible(raster):
                    break
            if not _visible(raster):
                if selected:
                    raise SourceError("INTEGRITY", "Selected objective melee pose is outside the game window")
                intervals = hidden[height]
                if intervals and intervals[-1][1] + 1 == frame:
                    intervals[-1][1] = frame
                else:
                    intervals.append([frame, frame])
            if not selected:
                continue
            if not any(raster.is_arm) or not any(raster.is_weapon):
                raise SourceError("INTEGRITY", "Selected objective melee pose lacks hands or the held object")
            size, pixels, (width, rows, x, y) = _pack_first_person(raster)
            rect = (x, y, width, rows)
            output.append((frame, rect, size, pixels))
            samples[height].append({
                "frame": frame, "display_rect": rect, "texture_size": size,
                "pixel_sha256": _sha(pixels), "hand_pixels": sum(raster.is_arm),
                "weapon_pixels": sum(raster.is_weapon),
            })

    for shader in evidence["source_shaders"]:
        shader["shader"] = reader.tag(shader["shader_datum"]).name
        shader["bitmap"] = reader.tag(shader["bitmap_datum"]).name
    return views, {
        "cache_sha256": reader.sha256, "weapon": binding["object_path"],
        "weapon_datum": binding["object_datum"], "model": models[model]["name"],
        "model_sha256": models[model]["retained_sha256"], "hands": models[arm]["name"],
        "hands_sha256": models[arm]["retained_sha256"], "graph": graph["name"],
        "graph_datum": graph["datum"], "slot": MELEE_POSE, "clip": clip,
        "clip_name": source["name"], "clip_sha256": _sha(_json(data)),
        "frame_count": source["frame count"], "key_frame": source["key frame index"],
        "sample_count": len(frames), "frames": list(frames), "hidden_ranges": hidden,
        "samples": samples, **evidence,
    }

"""Original animation graph retention and bounded source-frame channel decoding."""
from dataclasses import asdict, dataclass
import hashlib
import json
import math
import struct

from .cache_reader import Budget, CacheReader, SourceError
from .source_models import FLOAT_TYPES, INTEGER_TYPES, _dependency
from .source_world import fields, _block


@dataclass(frozen=True)
class AnimationLimits:
    graphs: int = 256
    structures: int = 200000
    clips: int = 10000
    frames: int = 1000000
    node_frames: int = 8000000
    depth: int = 32
    retained_bytes: int = 256 << 20
    seconds: float = 180.0

    def __post_init__(self):
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for k, v in asdict(self).items() if k != "seconds") or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid animation limits")


def channel_layout(values):
    count = values["node count"]
    if not 0 < count <= 64:
        raise SourceError("UNSUPPORTED_FORMAT", "Animation node count exceeds source mask width")
    masks = {name: values["node " + name + " flag data"][0] | values["node " + name + " flag data"][1] << 32
             for name in ("rotation", "transform", "scale")}
    # Only node_count bits address channels in the source compile contract.
    # Retail clips can retain higher bits; preserve them without inventing nodes.
    frame_offset = default_offset = 0
    layout = []
    for node in range(count):
        channels = []
        for name, width in (("rotation", 8), ("transform", 12), ("scale", 4)):
            animated = bool(masks[name] & (1 << node))
            channels.append((animated, frame_offset if animated else default_offset))
            if animated:
                frame_offset += width
            else:
                default_offset += width
        layout.append(channels)
    if frame_offset != values["frame size"]:
        raise SourceError("INTEGRITY", "Animation frame stride disagrees with channel masks")
    return layout, frame_offset, default_offset


def _pose(layout, stride, defaults, frames, frame):
    pose = []
    for channels in layout:
        decoded = []
        for (animated, offset), fmt in zip(channels, ("<4h", "<3f", "<f")):
            decoded.append(struct.unpack_from(fmt, frames if animated else defaults, offset + (frame * stride if animated else 0)))
        quaternion, translation, scale = decoded
        squared = sum(value * value for value in quaternion)
        if not squared:
            raise SourceError("UNSUPPORTED_ZERO_QUATERNION", "Zero source quaternion has no qualified rotation; no identity fallback")
        if not all(math.isfinite(value) for value in translation + scale):
            raise SourceError("INTEGRITY", "Nonfinite animation translation or scale")
        unit = tuple(value / math.sqrt(squared) for value in quaternion)
        pose.append({"rotation_raw": quaternion, "rotation_unit": unit, "translation": translation, "scale": scale[0]})
    return pose


def decode_pose(clip, frame):
    """Decode one local source frame, with no interpolation, overlay or timing.

    Unit quaternions describe the encoded signed-short orientation. Raw values
    remain available; engine float-rounding parity is not implied. A model
    binding must separately qualify before these channels can pose geometry.
    """
    values = clip["values"] if "values" in clip else clip
    if not isinstance(frame, int) or isinstance(frame, bool) or not 0 <= frame < values["frame count"]:
        raise SourceError("INVALID_ARGUMENT", "Source animation frame is out of range")
    layout, stride, default_size = channel_layout(values)
    if values["flags"] & 1:
        raise SourceError("UNSUPPORTED_CODEC", "Compressed animation codec is not qualified")
    defaults = bytes.fromhex(values["default data"]["raw"])
    frames = bytes.fromhex(values["frame data"]["raw"])
    if len(defaults) != default_size or len(frames) != stride * values["frame count"] or values["offset to compressed data"]:
        raise SourceError("INTEGRITY", "Uncompressed animation buffers differ from their declared strides")
    return _pose(layout, stride, defaults, frames, frame)


def graph_parents(nodes):
    """Use retained child/sibling links; preserve the cached root-parent word."""
    count = len(nodes)
    if count > 64:
        raise SourceError("UNSUPPORTED_FORMAT", "Graph node inventory exceeds clip mask width")
    parents = [65535] * count
    for parent, node in enumerate(nodes):
        at, seen = node["values"]["first child node index"], set()
        while at != 65535:
            if not 0 <= at < count or at in seen or at == parent or parents[at] != 65535:
                raise SourceError("INTEGRITY", "Animation graph child/sibling hierarchy is invalid")
            seen.add(at); parents[at] = parent
            at = nodes[at]["values"]["next sibling node index"]
    for index in range(count):
        seen, at = set(), index
        while at != 65535:
            if at in seen:
                raise SourceError("INTEGRITY", "Animation graph hierarchy contains a cycle")
            seen.add(at); at = parents[at]
        raw = nodes[index]["values"]["parent node index"]
        if raw != parents[index] and not (parents[index] == 65535 and raw == index):
            raise SourceError("INTEGRITY", "Animation graph parent disagrees with child topology")
        sibling = nodes[index]["values"]["next sibling node index"]
        if sibling != 65535 and (sibling >= count or parents[sibling] != parents[index]):
            raise SourceError("INTEGRITY", "Animation sibling parent differs")
        sibling_seen = set()
        at = index
        while at != 65535:
            if at in sibling_seen:
                raise SourceError("INTEGRITY", "Animation root/sibling chain contains a cycle")
            sibling_seen.add(at)
            at = nodes[at]["values"]["next sibling node index"]
    return parents


def source_bindings(reader, definitions, limits):
    hands = []
    for tag in reader.tags:
        if tag.group_name == "matg":
            count, pointer, stride, kind = _block(reader, definitions, tag.address, "Globals", "first person interface")
            if count > limits.structures:
                raise SourceError("CAPACITY", "First-person interface count exceeds limit")
            offset = fields(definitions, kind)["first person hands"][0]
            for index in range(count):
                dep = _dependency(reader, reader.read(pointer + index * stride + offset, 16))
                if dep["class"] is not None:
                    hands.append(dep)
    result = {}
    classes = ("bipd", "weap", "vehi", "eqip", "proj", "scen", "mach", "ctrl", "lifi", "ssce")
    for tag in reader.tags:
        if tag.group_name not in classes:
            continue
        fs = fields(definitions, definitions.fourcc_struct(tag.group))
        pairs = [("model", "animation graph")]
        if tag.group_name == "weap":
            pairs.append(("first person model", "first person animations"))
        for model_name, graph_name in pairs:
            if model_name not in fs or graph_name not in fs:
                continue
            graph = _dependency(reader, reader.read(tag.address + fs[graph_name][0], 16))
            if graph["class"] is None:
                continue
            if graph["class"] != "antr":
                raise SourceError("INTEGRITY", "Object animation dependency is not a graph")
            model = _dependency(reader, reader.read(tag.address + fs[model_name][0], 16))
            components = [model] + (hands if graph_name == "first person animations" else [])
            result.setdefault(graph["datum"], []).append({"object_datum": tag.datum, "object_class": tag.group_name,
                "object_path": tag.name, "role": graph_name, "graph_dependency": graph, "model_dependencies": components})
    return result


def bind_skeleton(graph, binding, models):
    """Return explicit qualification; source mismatches never gain a guessed map."""
    components = []
    component_ids = set()
    for dep in binding["model_dependencies"]:
        model = models.get(dep["datum"])
        if model is None:
            return {"status": "MISSING_MODEL", "qualified": False}
        if model["datum"] not in component_ids:
            components.append(model)
            component_ids.add(model["datum"])
    if not components:
        return {"status": "MISSING_MODEL", "qualified": False}
    values = graph["values"]
    graph_nodes = values["nodes"]
    clips = values["animations"]
    if not clips:
        return {"status": "NO_SOURCE_CLIPS", "qualified": False}
    if not graph_nodes:
        if len(components) == 1:
            model_values = components[0]["data"]["values"]
            count = len(model_values["nodes"])
            checksum = model_values["node list checksum"]
            if all(clip["values"]["node count"] == count and clip["values"]["node list checksum"] == checksum for clip in clips):
                return {"status": "SOURCE_MODEL_CHECKSUM", "qualified": True,
                        "components": [{"model_datum": components[0]["datum"], "graph_indices": list(range(count))}],
                        "node_metadata": "Graph omits nodes; exact original model node count/checksum binds source order"}
        return {"status": "MISSING_GRAPH_NODES_CHECKSUM_MISMATCH", "qualified": False}
    graph_names = [node["values"]["name"] for node in graph_nodes]
    if len(set(graph_names)) != len(graph_names):
        return {"status": "DUPLICATE_GRAPH_NODE_NAMES", "qualified": False}
    lookup = {name: index for index, name in enumerate(graph_names)}
    parents = graph_parents(graph_nodes)
    anchors = [model["datum"] for model in components
               if [node["values"]["name"] for node in model["data"]["values"]["nodes"]] == graph_names
               and all(clip["values"]["node count"] == len(graph_nodes) and
                       clip["values"]["node list checksum"] == model["data"]["values"]["node list checksum"] for clip in clips)]
    owned = set()
    mappings = []
    shared = set()
    for model in components:
        nodes = model["data"]["values"]["nodes"]
        names = [node["values"]["name"] for node in nodes]
        if len(set(names)) != len(names) or any(name not in lookup for name in names):
            return {"status": "NODE_NAME_MISMATCH", "qualified": False}
        indices = [lookup[name] for name in names]
        overlap = owned.intersection(indices)
        if overlap and not anchors:
            return {"status": "AMBIGUOUS_MODEL_COMPONENTS", "qualified": False}
        shared.update(overlap)
        owned.update(indices)
        attachments = []
        for node, index in zip(nodes, indices):
            parent = node["values"]["parent node index"]
            if parent != 65535 and parents[index] != indices[parent]:
                return {"status": "NODE_PARENT_MISMATCH", "qualified": False}
            if parent == 65535 and parents[index] != 65535:
                if len(components) == 1 or parents[index] in indices:
                    return {"status": "MODEL_ROOT_MISMATCH", "qualified": False}
                attachments.append({"graph_node": index, "source_graph_parent": parents[index]})
            child = node["values"]["first child node index"]
            children, visited = set(), set()
            while child != 65535:
                if child >= len(nodes) or child in visited:
                    return {"status": "NODE_CHILD_MISMATCH", "qualified": False}
                visited.add(child); children.add(indices[child])
                child = nodes[child]["values"]["next sibling node index"]
            if children != {mapped for mapped in indices if parents[mapped] == index}:
                return {"status": "NODE_CHILD_MISMATCH", "qualified": False}
        mappings.append({"model_datum": model["datum"], "model_retained_sha256": model.get("retained_sha256"),
                         "graph_indices": indices, "source_component_attachments": attachments})
    if owned != set(range(len(graph_nodes))):
        return {"status": "UNCOVERED_GRAPH_NODES", "qualified": False}
    if len(components) == 1 and any(clip["values"]["node list checksum"] != components[0]["data"]["values"]["node list checksum"] for clip in clips):
        return {"status": "CHECKSUM_MISMATCH", "qualified": False}
    return {"status": "SOURCE_ANCHORED_SHARED_TOPOLOGY" if shared else "SOURCE_NODE_HIERARCHY",
            "qualified": True, "components": mappings, "complete_graph_model_anchors": anchors,
            "shared_graph_indices": sorted(shared),
            "node_metadata": "Exact names, parents and mapped child edges; source component-root attachments retained",
            "model_transform_policy": "Graph index mapping only; each model retains its own original bind transforms and geometry"}


def extract_animations(reader, definitions, model_snapshot, *, limits=AnimationLimits(), cancel=None, progress=None):
    if not isinstance(reader, CacheReader) or reader.header.get("version") not in (5, 7) or model_snapshot.get("schema") != "original-model-source-v1" or model_snapshot.get("source_sha256") != reader.sha256:
        raise SourceError("INTEGRITY", "Animation reader/model snapshot source mismatch")
    expected_origin = "original-xbox-v5" if reader.header["version"] == 5 else "native-retail-pc-v7"
    if model_snapshot.get("origin") != expected_origin or not model_snapshot.get("buffer_coverage", {}).get("complete_model_inventory"):
        raise SourceError("INTEGRITY", "Animation binding needs complete matching original model inventory")
    models = {model["datum"]: model for model in model_snapshot["models"]}
    if len(models) != model_snapshot["model_count"]:
        raise SourceError("INTEGRITY", "Duplicate or missing retained model identities")
    selected = [tag for tag in reader.tags if tag.group_name == "antr"]
    if not selected or len(selected) > limits.graphs:
        raise SourceError("CAPACITY", "Source animation graph count exceeds limit")
    budget = Budget(limits.seconds, cancel, progress)
    bindings = source_bindings(reader, definitions, limits)
    retained = structures = frame_total = node_frames = clip_total = 0
    active = set()

    def reserve(size):
        nonlocal retained
        retained += size
        if retained > limits.retained_bytes:
            raise SourceError("CAPACITY", "Animation retention exceeds byte limit")

    def decode(at, kind, depth, references):
        nonlocal structures
        budget.check()
        structures += 1
        if depth > limits.depth or structures > limits.structures:
            raise SourceError("CAPACITY", "Animation graph traversal exceeds bounds")
        if (at, kind) in active:
            raise SourceError("INTEGRITY", "Animation reflexive graph contains a cycle")
        active.add((at, kind))
        raw = reader.read(at, definitions.size(kind)); reserve(len(raw) * 2 + 2048)
        values = {}
        for offset, field in definitions.fields(kind):
            if field.kind == "pad":
                continue
            items = []
            for number in range(field.count):
                location = at + offset + number * field.size
                payload = reader.read(location, field.size)
                if field.kind == "TagReflexive":
                    stride = definitions.size(field.struct)
                    count, pointer = reader.block(location, stride)
                    if structures + count > limits.structures:
                        raise SourceError("CAPACITY", "Animation block count exceeds bounds")
                    value = [decode(pointer + index * stride, field.struct, depth + 1, references) for index in range(count)]
                elif field.kind == "TagDataOffset":
                    size, flags, file_offset, pointer, identifier = struct.unpack("<5I", payload)
                    reserve(size * 2)
                    data = reader.read(pointer, size) if size else b""
                    value = {"descriptor_raw": payload.hex(), "bytes": size, "flags": flags, "file_offset": file_offset,
                             "pointer": pointer, "identifier": identifier, "raw": data.hex(), "sha256": hashlib.sha256(data).hexdigest()}
                elif field.kind == "TagDependency":
                    value = _dependency(reader, payload)
                elif field.type in FLOAT_TYPES:
                    vector = struct.unpack("<" + "f" * (field.size // 4), payload)
                    if not all(math.isfinite(item) for item in vector):
                        raise SourceError("INTEGRITY", "Nonfinite animation metadata")
                    value = vector[0] if len(vector) == 1 else vector
                elif field.type in INTEGER_TYPES:
                    value = struct.unpack("<" + INTEGER_TYPES[field.type], payload)[0]
                    if field.type == "Index" and field.raw.get("reflexive") in ("animations", "sound references"):
                        references.append((field.raw["reflexive"], value))
                elif field.type == "TagString":
                    text = payload.split(b"\0", 1)[0]
                    if any(char < 32 or char > 126 for char in text):
                        raise SourceError("INTEGRITY", "Unsupported source animation string encoding")
                    value = text.decode("ascii")
                elif field.type in definitions.enums or field.type in definitions.bitfields:
                    value = int.from_bytes(payload, "little")
                else:
                    raise SourceError("UNSUPPORTED_FORMAT", "Unqualified animation structure field")
                items.append(value)
            values[field.name] = items[0] if field.count == 1 else items
        active.remove((at, kind))
        return {"structure": kind, "address": at, "raw": raw.hex(), "values": values}

    graphs = []
    for number, tag in enumerate(selected):
        budget.check(stage="source-animations", graph=tag.name, graphs_done=number, graphs_total=len(selected))
        if tag.indexed or not tag.address:
            raise SourceError("UNSUPPORTED_FORMAT", "Animation graph is not in original tag storage")
        references = []
        graph = decode(tag.address, "ModelAnimations", 0, references)
        values = graph["values"]; clips = values["animations"]
        clip_total += len(clips)
        if clip_total > limits.clips:
            raise SourceError("CAPACITY", "Animation clip inventory exceeds bounds")
        graph_parents(values["nodes"])
        for target, index in references:
            if index != 65535 and index >= len(values[target]):
                raise SourceError("INTEGRITY", "Animation graph index escapes referenced inventory")
        for index, clip in enumerate(clips):
            budget.check()
            cv = clip["values"]; count = cv["frame count"]
            if not count:
                raise SourceError("INTEGRITY", "Source animation has no frames")
            frame_total += count; node_frames += count * cv["node count"]
            if frame_total > limits.frames or node_frames > limits.node_frames:
                raise SourceError("CAPACITY", "Animation frame validation exceeds limit")
            if values["nodes"] and cv["node count"] != len(values["nodes"]):
                raise SourceError("INTEGRITY", "Animation clip node count differs from graph")
            event_errors = []
            for label in ("loop frame index", "sound frame index"):
                if cv[label] != 65535 and cv[label] >= count:
                    event_errors.append({"field": label, "value": cv[label], "frame_count": count})
            for label in ("key frame index", "second key frame index"):
                if cv[label] != 65535 and cv[label] > count:
                    event_errors.append({"field": label, "value": cv[label], "frame_count": count})
            for label in ("left foot frame index", "right foot frame index"):
                if cv[label] < -1 or cv[label] >= count:
                    event_errors.append({"field": label, "value": cv[label], "frame_count": count})
            clip["event_validation"] = {"status": "OUT_OF_RANGE_SOURCE_EVENTS" if event_errors else "INDEX_BOUNDS_ONLY",
                                        "bounds_valid": not event_errors, "scheduling_qualified": False, "errors": event_errors}
            if cv["sound"] != 65535 and cv["sound"] >= len(values["sound references"]):
                raise SourceError("INTEGRITY", "Animation sound reference is out of range")
            if cv["main animation index"] != 65535 and cv["main animation index"] >= len(clips):
                raise SourceError("INTEGRITY", "Animation permutation root is out of range")
            seen, at = set(), index
            while at != 65535:
                if at >= len(clips) or at in seen:
                    raise SourceError("INTEGRITY", "Animation permutation chain is out of range or cyclic")
                seen.add(at); at = clips[at]["values"]["next animation"]
            layout, stride, default_size = channel_layout(cv)
            clip["unused_mask_bits"] = {name: (cv["node " + name + " flag data"][0] |
                cv["node " + name + " flag data"][1] << 32) >> cv["node count"] for name in ("rotation", "transform", "scale")}
            info_type = cv["frame info type"]
            if info_type not in (0, 1, 2, 3):
                raise SourceError("UNSUPPORTED_FORMAT", "Unknown source frame-info type")
            info_width = (0, 8, 12, 16)[info_type]
            info = bytes.fromhex(cv["frame info"]["raw"])
            if len(info) != info_width * count:
                raise SourceError("INTEGRITY", "Source frame-info size differs from frame count")
            frame_info = list(struct.iter_unpack("<" + "f" * (info_width // 4), info)) if info_width else []
            if any(not math.isfinite(value) for row in frame_info for value in row):
                raise SourceError("INTEGRITY", "Nonfinite source root-motion information")
            clip["frame_info_values"] = frame_info
            clip["source_time"] = {"unit": "source frame index", "pal_25hz_flag": bool(cv["flags"] & 4),
                                   "literal_rate_field": None, "runtime_rate_applied": False,
                                   "status": "Encoded PAL flag retained; default engine playback rate and event scheduling unqualified"}
            frames = bytes.fromhex(cv["frame data"]["raw"])
            defaults = bytes.fromhex(cv["default data"]["raw"])
            if cv["flags"] & 1:
                if cv["offset to compressed data"] > len(frames):
                    raise SourceError("INTEGRITY", "Compressed animation offset escapes frame buffer")
                clip["pose_validation"] = {"status": "UNSUPPORTED_CODEC", "qualified": False, "samples": []}
                continue
            if len(frames) != stride * count or len(defaults) != default_size or cv["offset to compressed data"]:
                raise SourceError("INTEGRITY", "Uncompressed animation buffers differ from channel layout")
            samples, digest, unsupported = [], hashlib.sha256(), None
            selected_frames = {0, count // 2, count - 1}
            for frame in range(count):
                budget.check()
                try:
                    pose = _pose(layout, stride, defaults, frames, frame)
                except SourceError as error:
                    if error.code != "UNSUPPORTED_ZERO_QUATERNION":
                        raise
                    unsupported = error.code; break
                digest.update(json.dumps(pose, sort_keys=True, separators=(",", ":"), allow_nan=False).encode())
                if frame in selected_frames:
                    reserve(len(pose) * 512)
                    samples.append({"frame": frame, "nodes": pose})
            clip["pose_validation"] = {"status": unsupported or "SOURCE_CHANNELS", "qualified": unsupported is None,
                                       "validated_frames": frame + 1 if unsupported is None else frame,
                                       "all_local_poses_sha256": digest.hexdigest() if unsupported is None else None,
                                       "samples": [] if unsupported else samples}
        qualified_bindings = []
        for binding in bindings.get(tag.datum, []):
            qualified_bindings.append({**binding, "qualification": bind_skeleton(graph, binding, models)})
        graphs.append({"datum": tag.datum, "name": tag.name, "class": tag.group_name, "data": graph,
                       "bindings": qualified_bindings,
                       "binding_status": "BOUND" if qualified_bindings and all(row["qualification"]["qualified"] for row in qualified_bindings) else "EXPLICIT_BINDING_FAILURE" if qualified_bindings else "NO_SOURCE_MODEL_BINDING"})
    result = {"schema": "original-animation-source-v1", "source_sha256": reader.sha256, "origin": expected_origin,
              "source_header": reader.header, "layout_manifest_sha256": definitions.source_manifest_sha256,
              "layout_reader_sha256": definitions.reader_sha256, "model_content_sha256": model_snapshot["retained_content_sha256"],
              "graph_count": len(graphs), "clip_count": clip_total, "frame_count": frame_total,
              "node_frame_count": node_frames, "structure_count": structures, "graphs": graphs, "runtime_ready": False,
              "limitations": ["Source local frame channels only; no runtime cadence, interpolation, overlay/replacement blending, event scheduling or root-motion integration.",
                              "Quaternion samples retain raw signed shorts and a unit orientation representation; engine rounding parity is unqualified.",
                              "Compressed codecs and zero quaternions remain explicit unsupported cases with original bytes retained; no fabricated identity/motion.",
                              "Model binding qualification is separate from channel decoding; failed or absent bindings cannot pose game geometry."]}
    encoded = json.dumps(result, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()
    if len(encoded) > limits.retained_bytes:
        raise SourceError("CAPACITY", "Animation canonical output exceeds limit")
    result["retained_content_sha256"] = hashlib.sha256(encoded).hexdigest()
    budget.check()
    return result

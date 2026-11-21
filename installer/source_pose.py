"""Source-frame pose diagnostics; no playback timing or animation blending."""
import math

from .cache_reader import SourceError
from .source_animations import bind_skeleton, decode_pose, graph_parents
from .source_models import validate_nodes


def matrix(q):
    """Original ijkw orientation as a column-vector forward rotation."""
    if len(q) != 4 or not all(math.isfinite(v) for v in q):
        raise SourceError("INTEGRITY", "Invalid source quaternion")
    x, y, z, w = q
    norm = sum(v * v for v in q)
    if not norm or not math.isfinite(norm):
        raise SourceError("UNSUPPORTED_ZERO_QUATERNION", "Source rotation has no orientation")
    return (((x*x-y*y-z*z+w*w)/norm, 2*(x*y+z*w)/norm, 2*(x*z-y*w)/norm),
            (2*(x*y-z*w)/norm, (-x*x+y*y-z*z+w*w)/norm, 2*(y*z+x*w)/norm),
            (2*(x*z+y*w)/norm, 2*(y*z-x*w)/norm, (-x*x-y*y+z*z+w*w)/norm))


def transpose(a):
    return tuple(zip(*a))


def multiply(a, b):
    return tuple(tuple(sum(a[i][k]*b[k][j] for k in range(3)) for j in range(3)) for i in range(3))


def vector(a, v):
    return tuple(sum(row[k]*v[k] for k in range(3)) for row in a)


def compose(parent, local):
    a, p = parent
    b, q = local
    return multiply(a, b), tuple(x+y for x, y in zip(vector(a, q), p))


def point(transform, p):
    return tuple(x+y for x, y in zip(vector(transform[0], p), transform[1]))


def hierarchy(parents, locals_):
    if not 0 < len(parents) == len(locals_) <= 64:
        raise SourceError("CAPACITY", "Source pose requires one to 64 matching nodes")
    result = [None] * len(parents)
    active = set()

    def visit(n):
        if not 0 <= n < len(parents) or n in active:
            raise SourceError("INTEGRITY", "Pose hierarchy has an invalid index or cycle")
        if result[n] is not None:
            return result[n]
        active.add(n)
        p = parents[n]
        result[n] = locals_[n] if p == 65535 else compose(visit(p), locals_[n])
        active.remove(n)
        return result[n]
    for n in range(len(parents)):
        visit(n)
    return result


def model_bind(model):
    nodes = model["data"]["values"]["nodes"]
    validate_nodes(nodes)
    parents, locals_, inverses = [], [], []
    for node in nodes:
        v = node["values"]
        parents.append(v["parent node index"])
        locals_.append((matrix(v["default rotation"]), tuple(v["default translation"])))
        stored = v["rotation"]
        if len(stored) != 9 or v["scale"] != 1 or not all(math.isfinite(x) for x in (*stored, *v["translation"])):
            raise SourceError("UNSUPPORTED_FORMAT", "Invalid or scaled compiled inverse bind")
        rows = tuple(tuple(stored[i:i+3]) for i in (0, 3, 6))
        inverses.append((transpose(rows), tuple(v["translation"])))
    return hierarchy(parents, locals_), inverses


def bind_error(model):
    forward, inverse = model_bind(model)
    rotation_error = translation_error = 0.0
    for f, inv in zip(forward, inverse):
        r, t = compose(f, inv)
        rotation_error = max(rotation_error, *(abs(r[i][j] - (i == j)) for i in range(3) for j in range(3)))
        translation_error = max(translation_error, *map(abs, t))
    return {"rotation_max_abs": rotation_error, "translation_max_abs": translation_error, "nodes": len(forward)}


def frame_transforms(graph, binding, models, clip_index, frame):
    qualified = bind_skeleton(graph, binding, models)
    if not qualified.get("qualified"):
        raise SourceError("UNQUALIFIED_BINDING", "Source graph/model topology is unqualified")
    values = graph["values"]
    if not isinstance(clip_index, int) or isinstance(clip_index, bool) or not 0 <= clip_index < len(values["animations"]):
        raise SourceError("INVALID_ARGUMENT", "Source clip index is out of range")
    clip = values["animations"][clip_index]
    if clip["values"]["type"] != 0:
        raise SourceError("UNSUPPORTED_ANIMATION_TYPE", "Overlay/replacement composition is not qualified")
    poses = decode_pose(clip, frame)
    if values["nodes"]:
        parents = graph_parents(values["nodes"])
    else:
        component = qualified["components"][0]
        parents = [n["values"]["parent node index"] for n in models[component["model_datum"]]["data"]["values"]["nodes"]]
    local = []
    for pose in poses:
        scale = pose["scale"]
        if not math.isfinite(scale) or scale <= 0:
            raise SourceError("UNSUPPORTED_SCALE", "Nonpositive source pose scale is unqualified")
        local.append((tuple(tuple(x*scale for x in row) for row in matrix(pose["rotation_raw"])), tuple(pose["translation"])))
    world = hierarchy(parents, local)
    result = {}
    for component in qualified["components"]:
        model = models[component["model_datum"]]
        error = bind_error(model)
        if max(error["rotation_max_abs"], error["translation_max_abs"]) > 2**-18:
            raise SourceError("UNQUALIFIED_BIND", "Compiled inverse bind differs from source defaults")
        _, inverse = model_bind(model)
        result[model["datum"]] = [compose(world[g], inv) for g, inv in zip(component["graph_indices"], inverse)]
    return result


def skin_position(vertex, transforms):
    weights = vertex["weights"]
    indices = vertex["node_indices"]
    if len(weights) != 2 or len(indices) != 2 or any(not math.isfinite(w) or not 0 <= w <= 1 for w in weights) or abs(sum(weights)-1) > 2**-20:
        raise SourceError("INTEGRITY", "Invalid original two-bone weights")
    result = [0.0]*3
    for index, weight in zip(indices, weights):
        if weight == 0:
            continue
        if not 0 <= index < len(transforms):
            raise SourceError("INTEGRITY", "Weighted bone escapes model transforms")
        for k, value in enumerate(point(transforms[index], vertex["position"])):
            result[k] += value*weight
    if not all(math.isfinite(x) for x in result):
        raise SourceError("INTEGRITY", "Source skin result is nonfinite")
    return tuple(result)

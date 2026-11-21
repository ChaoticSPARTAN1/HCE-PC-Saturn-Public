"""Explicit retail shader direction semantics, independent of lighting/material evaluation."""
import math
from .cache_reader import SourceError
from .source_actor_materials import source_frame
from .source_pose import vector


def skin_direction(direction,vertex,transforms):
    if len(direction)!=3 or not all(math.isfinite(x) for x in direction):
        raise SourceError("INTEGRITY","Invalid source direction")
    if len(vertex["weights"])!=2 or len(vertex["node_indices"])!=2 or any(not math.isfinite(w) or not 0<=w<=1 for w in vertex["weights"]) or abs(sum(vertex["weights"])-1)>2**-20:
        raise SourceError("INTEGRITY","Invalid original direction weights")
    result=[0.]*3
    for index,weight in zip(vertex["node_indices"],vertex["weights"]):
        if not weight: continue
        if not 0<=index<len(transforms): raise SourceError("INTEGRITY","Weighted direction bone is absent")
        value=vector(transforms[index][0],direction)
        for k in range(3): result[k]+=weight*value[k]
    if not all(math.isfinite(x) for x in result): raise SourceError("INTEGRITY","Source direction result is nonfinite")
    return tuple(result)


def retail_shader_frame(vertex,transforms,program):
    """9/10/17: normal magnitude retained.14/18: each TBN axis normalized.

    Program identifiers refer to the exact retained retail Xbox shader table.
    This does not select a shader for a material or claim native PC shader parity.
    """
    if len(vertex["weights"])!=2 or vertex["weights"][1]!=1-vertex["weights"][0]:
        raise SourceError("UNQUALIFIED_WEIGHTS","Retail shader derives its second weight; independent source weights differ")
    frame=source_frame(vertex)
    if program in (9,10,17): return (skin_direction(frame[0],vertex,transforms),)
    if program not in (14,18): raise SourceError("UNQUALIFIED_SHADER","Direction semantics are not qualified for this shader")
    result=[]
    for direction in frame:
        value=skin_direction(direction,vertex,transforms)
        length=math.sqrt(sum(x*x for x in value))
        if not length: raise SourceError("UNSUPPORTED_ZERO_DIRECTION","Source shader normalization has a zero direction; no substitute")
        result.append(tuple(x/length for x in value))
    return tuple(result)

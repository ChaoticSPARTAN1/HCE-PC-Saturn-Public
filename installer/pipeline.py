"""Deterministic pipeline boundaries. No input is opened or output promoted yet."""
from dataclasses import dataclass
from enum import Enum
from typing import Mapping


class Status(str, Enum):
    NOT_IMPLEMENTED = "NOT_IMPLEMENTED"
    INVALID_ARGUMENT = "INVALID_ARGUMENT"
    MISSING_SOURCE = "MISSING_SOURCE"
    UNSUPPORTED_EDITION = "UNSUPPORTED_EDITION"
    INTEGRITY = "INTEGRITY"
    CAPACITY = "CAPACITY"


class Stage(str, Enum):
    IDENTIFY = "identify"
    EXTRACT = "extract"
    PARSE = "parse"
    DEPENDENCY_GRAPH = "dependency_graph"
    CANONICAL = "canonical"
    WORLD = "world"
    ACTOR_SPRITES = "actor_sprites"
    VIEWMODELS = "viewmodels"
    VEHICLES = "vehicles"
    EFFECTS_UI = "effects_ui"
    AUDIO = "audio"
    TUNING = "tuning"
    NAVIGATION = "navigation"
    PACKAGE = "package"
    VERIFY = "verify"
    PROMOTE = "promote"


@dataclass(frozen=True)
class Recipe:
    schema_version: int
    input_sha256: tuple[str, ...]
    transitive_graph_sha256: str
    tool_sha256: tuple[str, ...]
    # Must include units/axes, rounding/overflow, byte order, alignment,
    # palette/dither, audio coefficients, compression, seed and fixed timestamps.
    parameters: Mapping[str, str]


@dataclass(frozen=True)
class Limits:
    input_bytes: int
    expanded_bytes: int
    memory_bytes: int
    output_bytes: int
    graph_nodes: int
    cpu_seconds: int


@dataclass(frozen=True)
class Request:
    stage: Stage
    selected_inputs: tuple[str, ...]
    private_run_root: str
    recipe: Recipe
    limits: Limits


@dataclass(frozen=True)
class Result:
    status: Status
    stage: Stage
    message: str
    accepted_outputs: tuple[str, ...] = ()


def run_stage(request: Request) -> Result:
    """Fail closed until the selected stage has parser and provenance validation.

    Exit requires bounded path/archive parsing, reviewed edition allowlists,
    immutable input hashes before/after, transitive cache invalidation and
    two clean/incremental equivalent results. Atomic promotion follows complete
    manifest validation only. No network, device writes or automatic downloads.
    """
    if not isinstance(request.stage, Stage):
        raise ValueError("unknown pipeline stage")
    return Result(Status.NOT_IMPLEMENTED, request.stage,
                  "Stage unavailable; no inputs read and no outputs accepted.")


def launch_gui() -> int:
    """Open source identification without implying converter completion."""
    from .gui import main
    return main()

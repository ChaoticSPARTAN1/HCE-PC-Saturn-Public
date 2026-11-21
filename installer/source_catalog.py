"""Explicit source selection for the complete multiplayer input inventory."""
from dataclasses import asdict, dataclass
from pathlib import Path
import re
from .cache_reader import Budget, Cancelled, ReadLimits, SourceError, inspect_source

MAPS = (
    ("beavercreek", "xbox"), ("hangemhigh", "xbox"), ("chillout", "xbox"),
    ("prisoner", "xbox"), ("wizard", "xbox"), ("damnation", "xbox"),
    ("bloodgulch", "xbox"), ("sidewinder", "xbox"), ("ratrace", "xbox"),
    ("carousel", "xbox"), ("longest", "xbox"), ("putput", "xbox"),
    ("boardingaction", "xbox"), ("dangercanyon", "pc"), ("icefields", "pc"),
    ("timberland", "pc"), ("gephyrophobia", "pc"), ("deathisland", "pc"), ("infinity", "pc"))
REQUIRED = MAPS + (("ui", "xbox"), ("ui", "pc"), ("a50", "pc"), ("bitmaps", "pc"), ("sounds", "pc"))


@dataclass(frozen=True)
class SourceLimits:
    per_file: ReadLimits = ReadLimits()
    total_input_bytes: int = 4 << 30
    seconds: float = 600.0

    def __post_init__(self):
        if not isinstance(self.per_file, ReadLimits) or not isinstance(self.total_input_bytes, int) or isinstance(self.total_input_bytes, bool) or not 0 < self.total_input_bytes <= 64 << 30 or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not 0 < self.seconds <= 86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid catalogue limits")


def _sha(value):
    return isinstance(value, str) and re.fullmatch("[0-9a-f]{64}", value) is not None


def audit_sources(*, xbox_maps, pc_maps, limits, normalized_maps=None, normalized_lineage=None,
                  expected_hashes=None, cancel=None, progress=None):
    """Return private identification evidence; never promote converted content.

    Header compatibility is distinct from original-media extraction provenance.
    Callers supply every source root. No sibling directories are searched.
    """
    expected_hashes = expected_hashes or {}
    normalized_lineage = normalized_lineage or {}
    for value in expected_hashes.values():
        if not _sha(value):
            raise SourceError("INVALID_ARGUMENT", "Expected hashes must be lowercase SHA-256")
    budget = Budget(limits.seconds, cancel, progress)
    roots = {"xbox": Path(xbox_maps), "pc": Path(pc_maps)}
    rows = []
    total = 0
    specifications = [(name, edition, True) for name, edition in REQUIRED]
    if normalized_maps is not None:
        roots["normalized-pc"] = Path(normalized_maps)
        specifications += [(name, "normalized-pc", False) for name, edition in MAPS if edition == "pc"]
    for number, (name, edition, required) in enumerate(specifications):
        budget.check(stage="identify", source=edition + ":" + name, files_done=number, files_total=len(specifications))
        key = edition + ":" + name
        path = roots[edition] / (name + ".map")
        row = {"key": key, "required": required, "origin": edition, "status": "UNVERIFIED"}
        try:
            if total + path.stat().st_size > limits.total_input_bytes:
                raise SourceError("CAPACITY", "Catalogue exceeds total input byte limit")
            def report(event):
                budget.check(**event)
            def stop_requested():
                budget.check()
                return False
            result = inspect_source(path, limits=limits.per_file,
                                    resource_kind=name if name in ("bitmaps", "sounds") else None,
                                    cancel=stop_requested, progress=report)
            total += result["bytes"]
            identity = result["identity"]
            if name not in ("bitmaps", "sounds"):
                expected_version = 7 if edition == "pc" else 5
                expected_kind = 2 if name == "ui" else 0 if name == "a50" else 1
                if identity["version"] != expected_version or identity["name"] != name or identity["kind"] != expected_kind:
                    raise SourceError("UNSUPPORTED_EDITION", "Selected cache does not match required edition/name/type")
                expected_build = "01.00.00.0564" if edition == "pc" else "01.10.12.2276"
                if identity["build"] != expected_build:
                    raise SourceError("UNSUPPORTED_EDITION", "Cache build is outside the reviewed format set")
            row.update(result)
            if key in expected_hashes and result["sha256"] != expected_hashes[key]:
                raise SourceError("INTEGRITY", "Source hash differs from supplied expectation")
            row["hash_identity"] = "matched-expectation" if key in expected_hashes else "fresh-unbound"
            row["status"] = "IDENTIFIED"
            row["lineage"] = "selected-source; original-media extraction chain not established here"
            if edition == "normalized-pc":
                row["status"] = "DERIVED_UNVERIFIED"
                lineage = normalized_lineage.get(name)
                source = next((r for r in rows if r["key"] == "pc:" + name and r["status"] == "IDENTIFIED"), None)
                if lineage and source and all(_sha(lineage.get(field)) for field in ("source_sha256", "output_sha256", "tool_sha256", "recipe_sha256")) and lineage["source_sha256"] == source["sha256"] and lineage["output_sha256"] == result["sha256"]:
                    row["lineage"] = dict(lineage)
                    row["status"] = "DERIVED_BOUND"
                else:
                    row["lineage"] = "derived PC v5; missing or mismatched source/output/tool/recipe binding"
        except Cancelled:
            raise
        except (OSError, SourceError) as error:
            row["status"] = getattr(error, "code", "MISSING_SOURCE")
            row["message"] = str(error) if isinstance(error, SourceError) else "Source file could not be opened"
        rows.append(row)
    complete = all(row["status"] == "IDENTIFIED" for row in rows if row["required"])
    return {"schema": "source-catalogue-v1", "required_map_count": 19, "required_file_count": 24,
            "identification_complete": complete, "conversion_ready": False,
            "input_bytes_hashed": total, "limits": asdict(limits), "sources": rows,
            "limitations": ["Identification does not prove original-media extraction lineage or gameplay completeness.",
                            "Normalized PC caches remain derived; no version-5 header establishes Xbox origin.",
                            "No source content has been converted or promoted."]}

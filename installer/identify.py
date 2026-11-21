"""Cancellable local source checks with original-disc extraction lineage."""
from dataclasses import asdict
import hashlib
import json
import os
from pathlib import Path

from .cache_reader import Budget, SourceError
from .source_catalog import SourceLimits, audit_sources
from .xiso import DiscLimits, _private_output, extract_xbox_maps


def check_game_files(*, xbox_input, pc_maps, output, source_limits=SourceLimits(),
                     disc_limits=DiscLimits(), expected_image_sha256=None,
                     expected_hashes=None, cancel=None, progress=None):
    """Save a source-check report, never a converted or installable game.

    Disc input establishes a fresh image/extent/cache chain. Selected folders
    retain their explicitly unbound lineage. Failed or cancelled runs have no
    completed catalogue marker; partial private extraction can be inspected.
    """
    target = _private_output(output)
    xbox_input, pc_maps = Path(xbox_input), Path(pc_maps)
    if not pc_maps.is_dir() or not (xbox_input.is_dir() or xbox_input.is_file()):
        raise SourceError("MISSING_SOURCE", "Select an Xbox backup or maps folder and a PC maps folder")
    expected_hashes = dict(expected_hashes or {})
    budget = Budget(min(source_limits.seconds, disc_limits.seconds), cancel, progress)
    module_root = Path(__file__).parent
    modules = ("cache_reader.py", "source_catalog.py", "xiso.py", "identify.py")
    tool_hashes = {name: hashlib.sha256((module_root / name).read_bytes()).hexdigest() for name in modules}

    def report(event):
        budget.check(**event)

    def stop_requested():
        budget.check()
        return False

    budget.check(stage="prepare-source-check")
    target.mkdir(parents=True, exist_ok=False)
    extraction = None
    xbox_maps = xbox_input
    if xbox_input.is_file():
        xbox_maps = target / "xbox-maps"
        extraction = extract_xbox_maps(xbox_input, xbox_maps, limits=disc_limits,
                                      expected_image_sha256=expected_image_sha256,
                                      cancel=stop_requested, progress=report)
        for record in extraction["files"]:
            key = "xbox:" + Path(record["output"]).stem
            if key in expected_hashes and expected_hashes[key] != record["sha256"]:
                raise SourceError("INTEGRITY", "Extracted cache differs from supplied source expectation")
            expected_hashes[key] = record["sha256"]
    elif expected_image_sha256 is not None:
        raise SourceError("INVALID_ARGUMENT", "An image hash requires disc input")
    result = audit_sources(xbox_maps=xbox_maps, pc_maps=pc_maps, limits=source_limits,
                           expected_hashes=expected_hashes, cancel=stop_requested, progress=report)
    if extraction:
        records = {Path(record["output"]).stem: record for record in extraction["files"]}
        for row in result["sources"]:
            if row["origin"] == "xbox" and row["status"] == "IDENTIFIED":
                record = records[row["key"].split(":", 1)[1]]
                row["lineage"] = {"kind": "fresh-original-disc-extraction",
                                  "image_sha256": extraction["image_sha256"],
                                  "image_bytes": extraction["image_bytes"],
                                  "offset": record["offset"], "bytes": record["bytes"],
                                  "cache_sha256": record["sha256"]}
        result["extraction_manifest_sha256"] = hashlib.sha256((xbox_maps / "EXTRACTION.json").read_bytes()).hexdigest()
        result["limitations"][0] = "Xbox cache rows bind a fresh image/extent/hash chain; PC folder acquisition lineage and gameplay completeness remain unqualified."
    result["source_check_recipe"] = {"schema": "source-check-v1", "tools": tool_hashes,
                                     "source_limits": asdict(source_limits),
                                     "disc_limits": asdict(disc_limits)}
    for name, digest in tool_hashes.items():
        if hashlib.sha256((module_root / name).read_bytes()).hexdigest() != digest:
            raise SourceError("INTEGRITY", "Source-check code changed during the run")
    budget.check(stage="complete-source-check")
    temporary = target / "catalogue.partial.json"
    with temporary.open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(result, stream, indent=2, sort_keys=True)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    budget.check()
    temporary.replace(target / "catalogue.json")
    return result

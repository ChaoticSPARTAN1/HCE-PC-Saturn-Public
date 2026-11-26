"""Write private, fresh identification evidence for explicitly selected sources."""
import argparse
import json
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from installer.cache_reader import SourceError
from installer.source_catalog import SourceLimits, audit_sources


def private_output(path):
    path = Path(path).absolute()
    resolved = path.resolve()
    if not any(resolved.is_relative_to(ROOT / name) for name in (".private", "build")):
        raise SourceError("UNSAFE_PATH", "Output must stay in this project's ignored private/build root")
    if resolved != path:
        raise SourceError("UNSAFE_PATH", "Output path contains a symlink or reparse component")
    return path


def write_private(path, value):
    path = private_output(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".partial")
    if path.exists() or temporary.exists():
        raise SourceError("OUTPUT_EXISTS", "Choose a new private output path")
    try:
        with temporary.open("x", encoding="utf-8") as stream:
            json.dump(value, stream, indent=2, sort_keys=True, allow_nan=False)
            stream.write("\n")
        # Link creation fails if the final name already exists, including a race.
        os.link(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--xbox-maps", type=Path, required=True)
    parser.add_argument("--pc-maps", type=Path, required=True)
    parser.add_argument("--normalized-maps", type=Path)
    parser.add_argument("--expected-hashes", type=Path)
    parser.add_argument("--normalized-lineage", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    private_output(args.output)
    result = audit_sources(xbox_maps=args.xbox_maps, pc_maps=args.pc_maps, limits=SourceLimits(),
                           normalized_maps=args.normalized_maps,
                           expected_hashes=json.loads(args.expected_hashes.read_text()) if args.expected_hashes else None,
                           normalized_lineage=json.loads(args.normalized_lineage.read_text()) if args.normalized_lineage else None)
    write_private(args.output, result)
    print("Identified %u/%u required files; conversion readiness remains unavailable." %
          (sum(row["status"] == "IDENTIFIED" for row in result["sources"] if row["required"]), result["required_file_count"]))
    return 0 if result["identification_complete"] else 2


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SourceError as error:
        print(error.code + ": " + str(error), file=sys.stderr)
        raise SystemExit(2)

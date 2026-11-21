"""Open the local installer or report a converter stage's availability."""
import argparse
import json
from .pipeline import Stage, launch_gui


def main() -> int:
    parser = argparse.ArgumentParser(description="HCE+PC-Saturn local owned-input installer")
    parser.add_argument("--gui", action="store_true")
    parser.add_argument("--check-gui", action="store_true")
    parser.add_argument("--stage", choices=[s.value for s in Stage], default="identify")
    parser.add_argument("--xbox-input", help="local Xbox backup image or maps folder")
    parser.add_argument("--pc-maps", help="local retail PC maps folder")
    parser.add_argument("--output", help="new private source-check directory")
    parser.add_argument("--image-sha256", help="optional expected original-image SHA-256")
    args = parser.parse_args()
    if args.check_gui:
        import tkinter
        print(json.dumps({"status": "AVAILABLE", "scope": "desktop-module-import-only"}))
        return 0
    if args.gui:
        return launch_gui()
    if any((args.xbox_input, args.pc_maps, args.output, args.image_sha256)):
        if args.stage != "identify" or not all((args.xbox_input, args.pc_maps, args.output)):
            parser.error("source checking requires --stage identify, --xbox-input, --pc-maps and --output")
        from .identify import check_game_files
        from .cache_reader import SourceError
        try:
            result = check_game_files(xbox_input=args.xbox_input, pc_maps=args.pc_maps,
                                      output=args.output, expected_image_sha256=args.image_sha256)
        except (SourceError, OSError) as error:
            print(json.dumps({"status": getattr(error, "code", "IO_ERROR"), "accepted_outputs": [],
                              "message": "Source checking failed; no game build was accepted."}))
            return 2
        complete = result["identification_complete"]
        print(json.dumps({"status": "SOURCE_CHECK_COMPLETE" if complete else "SOURCE_CHECK_INCOMPLETE",
                          "identified_files": sum(row["status"] == "IDENTIFIED" for row in result["sources"]),
                          "required_files": result["required_file_count"], "accepted_outputs": [],
                          "conversion_ready": False}, sort_keys=True))
        return 0 if complete else 2
    payload = {"status": "NOT_IMPLEMENTED", "stage": args.stage,
               "accepted_outputs": [], "message": "No inputs read or outputs written."}
    print(json.dumps(payload, sort_keys=True, separators=(",", ":")))
    return 2


if __name__ == "__main__":
    raise SystemExit(main())

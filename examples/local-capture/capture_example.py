"""Operate an installed ContainerCapture batch without third-party Python modules."""

import argparse
import json
from pathlib import Path
import sys


installed_python = Path(__file__).resolve().parents[2] / "python"
if (installed_python / "container_capture").is_dir():
    sys.path.insert(0, str(installed_python))

from container_capture import API_VERSION, CaptureError, Client


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("validate", "run", "resume", "inspect", "sample", "cancel"))
    parser.add_argument("path", type=Path)
    parser.add_argument("sample_id", nargs="?")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--cli", type=Path)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--api-version", type=int, default=API_VERSION)
    parser.add_argument("--validation", action="store_true")
    parser.add_argument("--samples", action="store_true")
    parser.add_argument("--cancel-after", type=int)
    args = parser.parse_args(argv)

    def emit(document):
        print(json.dumps(document, ensure_ascii=True), flush=True)

    try:
        client = Client(args.cli, renderer=args.renderer, version=args.api_version)
        if args.action == "validate":
            emit(client.validate(args.path))
        elif args.action == "inspect":
            emit(client.inspect(args.path, samples=args.samples))
        elif args.action == "sample":
            if args.sample_id is None:
                parser.error("a sample ID is required")
            emit(client.sample(args.path, args.sample_id))
        elif args.action == "cancel":
            emit({"cancelRequested": client.cancel(args.path)})
        else:
            if args.output is None:
                parser.error("--output is required for run and resume")
            return client.run(args.path, args.output, resume=args.action == "resume", validation=args.validation,
                              on_progress=emit, cancel_after=args.cancel_after)
    except CaptureError as error:
        print(json.dumps({"code": error.code, "message": str(error)}), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

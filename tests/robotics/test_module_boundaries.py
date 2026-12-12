"""Verify that forbidden dependencies fail the real CPU profile graph check."""

import argparse
from copy import deepcopy
from pathlib import Path

from check_module_boundaries import PREFIX, check_targets, load_targets


def require_rejection(targets, diagnostic):
    try:
        check_targets(targets, physics=False, urdf=False, cpu_only=True)
    except ValueError as error:
        if diagnostic not in str(error):
            raise
        print(f"Correctly rejected: {error}")
        return
    raise AssertionError(f"Checker accepted a forbidden dependency: {diagnostic}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--config", required=True)
    args = parser.parse_args()
    targets = load_targets(args.build, args.config)
    check_targets(targets, physics=False, urdf=False, cpu_only=True)

    # Mutate only the in-memory codemodel. A non-project bridge must not hide
    # an indirect edge to a renderer target.
    changed = deepcopy(targets)
    start, bridge, renderer = PREFIX + "robotics_drive", "TestBridge", PREFIX + "renderer"
    changed[start].setdefault("dependencies", []).append({"id": bridge})
    changed[bridge] = {"id": bridge, "dependencies": [{"id": renderer}]}
    changed[renderer] = {"id": renderer}
    require_rejection(changed, " -> ".join((start, bridge, renderer)))

    # Imported SDK targets can appear only in the final executable link line.
    changed = deepcopy(targets)
    fragments = changed["cpu_header_consumer"]["link"]["commandFragments"]
    fragments.append({"role": "libraries", "fragment": "-lvulkan"})
    require_rejection(changed, "cpu_header_consumer links a graphics dependency: -lvulkan")


if __name__ == "__main__":
    main()

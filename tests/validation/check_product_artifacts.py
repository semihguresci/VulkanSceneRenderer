#!/usr/bin/env python3
"""Verify the configured renderer and Slang outputs without launching the GPU product."""

import argparse
import json
from pathlib import Path
import re
import sys

from ltc_package_smoke import require, safe_relative, sha256

CATALOG = Path(__file__).resolve().parents[2] / "cmake" / "selected-dependency-catalog.json"


def describe(build, path):
    require(path.is_file(), f"Missing artifact: {path}")
    size = path.stat().st_size
    require(size > 0, f"Empty artifact: {path}")
    return {"path": path.relative_to(build).as_posix(), "bytes": size, "sha256": sha256(path)}


def check_windows_identity(build, config, revision, renderer):
    path = build / "release_identity" / config / "renderer.json"
    record = describe(build, path)
    try:
        identity = json.loads(path.read_text(encoding="utf-8"))
    except ValueError as error:
        raise RuntimeError(f"Invalid build identity {path}: {error}") from error
    expected = {"schema": "container.windows-renderer-build-identity", "version": 1,
                "catalogSha256": sha256(CATALOG),
                "configuration": config, "revision": revision, "sha256": renderer["sha256"]}
    for key, value in expected.items():
        require(isinstance(identity, dict) and identity.get(key) == value,
                f"Renderer build identity {key} mismatch in {path} for {renderer['path']}")
    record["catalogSha256"] = identity["catalogSha256"]
    return record


def check_shader(build, runtime, relative):
    path = build / relative
    record = describe(build, path)
    # Check only the SPIR-V header and word alignment, not module semantics.
    with path.open("rb") as stream:
        require(record["bytes"] >= 20 and record["bytes"] % 4 == 0
                and stream.read(4) == b"\x03\x02\x23\x07", f"Invalid SPIR-V file: {path}")
    if runtime != build:
        staged = describe(build, runtime / relative)
        require(staged["sha256"] == record["sha256"],
                f"Staged shader {staged['path']} differs from {record['path']}")
        record["stagedPath"] = staged["path"]
    return record


def verify(build, config, expected_revision=None):
    require(len(safe_relative(config).parts) == 1, f"Invalid configuration: {config}")
    inventory = build / "product-artifacts" / config / "inventory.txt"
    inventory_record = describe(build, inventory)
    lines = inventory.read_text(encoding="utf-8").splitlines()
    require(len(lines) > 1, f"No configured shaders in {inventory}")
    executable = safe_relative(lines[0])
    require(executable.name in ("VulkanSceneRenderer", "VulkanSceneRenderer.exe")
            and executable.parent.as_posix() in (".", config),
            f"Unexpected renderer in {inventory}: {executable}")
    runtime = build / executable.parent
    renderer = describe(build, build / executable)

    revision_path = build / "src" / "RendererBuildRevision.txt"
    revision = revision_path.read_text(encoding="utf-8").strip()
    require(re.fullmatch(r"(?:[a-fA-F0-9]{40}|[a-fA-F0-9]{64})(?:-dirty)?", revision),
            f"Invalid source revision in {revision_path}: {revision!r}")
    if expected_revision is not None:
        require(revision.removesuffix("-dirty") == expected_revision,
                f"Source revision {revision} in {revision_path} does not match {expected_revision}")
    if executable.suffix == ".exe":
        renderer["buildIdentity"] = check_windows_identity(build, config, revision, renderer)

    shaders = []
    seen = set()
    for name in lines[1:]:
        relative = safe_relative(name)
        require(relative.parts[0] == "spv_shaders" and relative.suffix == ".spv",
                f"Unexpected shader path in {inventory}: {name}")
        require(name not in seen, f"Duplicate shader in {inventory}: {name}")
        seen.add(name)
        shaders.append(check_shader(build, runtime, relative))
    return {"revision": revision, "renderer": renderer, "inventory": inventory_record,
            "shaderCount": len(shaders), "shaderBytes": sum(s["bytes"] for s in shaders),
            "shaders": shaders}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--config", required=True)
    parser.add_argument("--expected-revision", help="Full checkout commit ID, allowing local -dirty builds")
    parser.add_argument("--evidence", type=Path, required=True)
    args = parser.parse_args(argv)
    evidence = {"schema": "container.product-artifacts", "version": 1, "configuration": args.config}
    try:
        evidence.update(verify(args.build, args.config, args.expected_revision))
        evidence["status"] = "passed"
    except (OSError, RuntimeError, ValueError) as error:
        evidence.update(status="failed", error=str(error))
    args.evidence.parent.mkdir(parents=True, exist_ok=True)
    args.evidence.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    if evidence["status"] == "failed":
        print(f"Product artifact check failed: {evidence['error']}", file=sys.stderr)
        return 1
    print(f"Verified {evidence['renderer']['path']} and {evidence['shaderCount']} shaders ({args.evidence})")
    return 0


if __name__ == "__main__":
    sys.exit(main())

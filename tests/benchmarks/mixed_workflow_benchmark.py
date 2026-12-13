"""Measure mixed workloads on one qualified Windows package. Timing never enables validation."""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import importlib
import json
import os
from pathlib import Path
import sys
import traceback
from types import SimpleNamespace
import uuid

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "validation"))
sys.path.insert(0, str(HERE.parents[1] / "tools"))

from bim_robotics_benchmark_memory import host_identity
from ltc_package_smoke import isolated_environment, require, safe_relative, sha256
from qualify_candidate import CAPTURE, JOURNEYS, RENDERER, save, verify_product
from mixed_workflow_stats import calibrate, compare, summarize


def checked_file(root, name, digest):
    path = (root / safe_relative(name)).resolve(strict=True)
    require(path.is_relative_to(root) and sha256(path) == digest, f"Missing or changed input: {name}")
    return path


def load_candidate(args):
    from windows_dataset_package_smoke import verify_manifest
    index = args.qualification.resolve(strict=True)
    directory = index.parent
    data = json.loads(index.read_bytes())
    require(data["schema"] == "container.candidate-qualification" and data["version"] == 1
            and data["status"] == "passed" and set(data["journeys"]) == set(JOURNEYS),
            "Expected a complete passing candidate qualification")
    record = data["candidate"]
    manifest = checked_file(directory, record["manifest"], record["manifestSha256"])
    runtime = manifest.parent
    require(manifest.name == "build-info.json", "Expected the original package manifest")
    info = verify_manifest(runtime)
    product = checked_file(directory, record["product"], record["productSha256"])
    shaders = verify_product(info, json.loads(product.read_bytes()))
    device = record["device"]
    require(info["source_commit"] == record["sourceCommit"] == device["build"]["revision"]
            and device["build"]["configuration"] == "Release" and shaders == record["shaders"]
            and record["rendererSha256"] == info["runtime_sha256"][RENDERER]
            and record["captureSha256"] == info["runtime_sha256"][CAPTURE],
            "Candidate renderer, capture CLI, shaders or source revision changed")
    for key, value in record["options"].items():
        require(info[key] == value, f"Changed package option {key}")
    for name, entry in data["journeys"].items():
        path = checked_file(directory, entry["receipt"], entry["sha256"])
        receipt = json.loads(path.read_bytes())
        count, expected = JOURNEYS[name]
        require(entry["status"] == receipt["status"] == "passed" and receipt["revision"] == info["source_commit"]
                and len(receipt["fixtures"]) == count and receipt["fixtures"] == entry["fixtures"]
                and tuple(step["operation"] for step in receipt["steps"] if step["status"] == "passed") == expected,
                f"Incomplete qualification evidence for {name}")
        for relative, digest in receipt["fixtures"].items():
            checked_file(directory, relative, digest)
    return SimpleNamespace(root=runtime, renderer=runtime / RENDERER, capture=runtime / CAPTURE,
                           info=info, device=device, revision=info["source_commit"], fixture=sha256,
                           media_build=args.media_build, video_fixtures=args.video_fixtures), record


def measure(args):
    require(__debug__ and os.name == "nt", "Use Windows Python with assertions enabled")
    require(args.cycles >= 6, "Use at least six measured lifecycle cycles")
    output = args.output.resolve()
    output.mkdir(parents=True)
    report = {"schema": "container.mixed-workflow-run", "version": 1, "status": "incomplete",
              "id": uuid.uuid4().hex, "startedUtc": datetime.now(timezone.utc).isoformat(),
              "slices": {}, "unmeasured": {}}
    target = output / "run.json"
    save(target, report)
    try:
        candidate, record = load_candidate(args)
        workloads = ["rendering", "capture"]
        if candidate.info["video_decoder_enabled"]:
            require(args.media_build and args.video_fixtures, "Media packages require --media-build and --video-fixtures")
            workloads.append("media")
        else:
            report["unmeasured"]["media"] = "Video decoder disabled in build-info.json"
        report["subject"] = {
            "revision": candidate.revision, "packageSha256": record["sha256"],
            "rendererSha256": record["rendererSha256"], "captureSha256": record["captureSha256"],
            "shaderSha256": record["shaders"], "manifestSha256": record["manifestSha256"],
        }
        report["qualification"] = {"index": str(args.qualification), "sha256": sha256(args.qualification)}
        report["configuration"] = {
            "host": host_identity(), "device": {k: v for k, v in candidate.device.items() if k != "build"},
            "compiler": candidate.device["build"]["compiler"], "mode": "Release", "validation": False,
            "options": record["options"], "cycles": args.cycles, "python": sys.version.split()[0],
            "drivers": {file.name: sha256(file) for file in (
                Path(__file__), HERE / "mixed_workflow_stats.py", *(HERE / f"mixed_{s}.py" for s in workloads),
                HERE / "dataset_capture_benchmark.py", HERE.parent / "validation/candidate_rendering.py",
                HERE.parent / "validation/candidate_capture.py")},
        }
        # The qualified programs stay in their extracted directory. The test
        # drivers supply absolute paths to all non-system programs.
        drivers = {s: importlib.import_module("mixed_" + s) for s in workloads}
        original = dict(os.environ)
        environment, _ = isolated_environment()
        try:
            os.environ.clear()
            os.environ.update({k: v for k, v in environment.items()
                               if not k.upper().startswith(("CONTAINER_", "PYTHON", "VCPKG_", "CMAKE_"))})
            os.environ["VK_LOADER_LAYERS_DISABLE"] = "~implicit~"
            for name, driver in drivers.items():
                print(f"Measuring {name} in {output}", flush=True)
                work = output / name
                work.mkdir()
                result = driver.run(candidate, work, args.cycles)
                if name == "media":
                    report["subject"]["mediaExecutableSha256"] = result["raw"][0]["test"]["executableSha256"]
                samples = work / "samples.json"
                save(samples, result)
                report["slices"][name] = {
                    "path": samples.relative_to(output).as_posix(), "sha256": sha256(samples),
                    "summary": summarize(result, args.cycles),
                }
                save(target, report)
        finally:
            os.environ.clear()
            os.environ.update(original)
        check, final = load_candidate(args)
        require(record == final and check.root == candidate.root
                and report["qualification"]["sha256"] == sha256(args.qualification),
                "Candidate changed while measuring")
        report["status"] = "measured"
        report["finishedUtc"] = datetime.now(timezone.utc).isoformat()
        print(f"Measured only. Compare against a baseline before assessing budgets: {target}")
    except BaseException as error:
        report.update(status="failed", failure=str(error))
        (output / "failure.log").write_text(traceback.format_exc(), encoding="utf-8")
        raise
    finally:
        save(target, report)


def read_run(path):
    report = json.loads(path.read_bytes())
    require(report["schema"] == "container.mixed-workflow-run" and report["version"] == 1
            and report["status"] == "measured", f"Incomplete measurement: {path}")
    config = report["configuration"]
    expected = {"rendering", "capture"}
    if config["options"]["video_decoder_enabled"]:
        expected.add("media")
    require(set(report["slices"]) == expected and config["mode"] == "Release" and config["validation"] is False,
            f"Missing workload, validation or non-Release run: {path}")
    summary = {}
    for name, row in report["slices"].items():
        payload = json.loads(checked_file(path.resolve().parent, row["path"], row["sha256"]).read_bytes())
        summary[name] = summarize(payload, config["cycles"])
        require(summary[name] == row["summary"], f"Summary does not match raw {name} samples in {path}")
    return {key: report[key] for key in ("id", "qualification", "configuration", "subject", "unmeasured")} | {
        "summary": summary, "run": str(path), "sha256": sha256(path),
    }


def write_new(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("x", encoding="utf-8") as file:
        json.dump(data, file, indent=2, allow_nan=False)
        file.write("\n")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    run = commands.add_parser("measure")
    run.add_argument("--qualification", type=Path, required=True)
    run.add_argument("--cycles", type=int, default=6)
    run.add_argument("--media-build", type=Path)
    run.add_argument("--video-fixtures", type=Path)
    baseline = commands.add_parser("calibrate")
    baseline.add_argument("--run", type=Path, required=True, action="append")
    baseline.add_argument("--reason", required=True)
    change = baseline.add_mutually_exclusive_group(required=True)
    change.add_argument("--initial", action="store_true")
    change.add_argument("--previous", type=Path)
    check = commands.add_parser("compare")
    check.add_argument("--run", type=Path, required=True)
    check.add_argument("--baseline", type=Path, required=True)
    check.add_argument("--build-change", help="Explain an intentional change of qualified package")
    for sub in (run, baseline, check):
        sub.add_argument("--output", type=Path, required=True)
    args = parser.parse_args(argv)
    if args.action == "measure":
        measure(args)
        return 0
    if args.action == "calibrate":
        previous = None
        if args.previous:
            old = json.loads(args.previous.read_bytes())
            require(old.get("schema") == "container.mixed-workflow-baseline" and old.get("version") == 1,
                    "Expected the previous baseline")
            previous = {"file": str(args.previous), "sha256": sha256(args.previous), "subject": old["subject"]}
        data = calibrate([read_run(path) for path in args.run], args.reason, previous)
        write_new(args.output, data)
        print(f"Calibrated {len(data['budgets'])} measurements in {args.output}")
        return 0
    try:
        base = json.loads(args.baseline.read_bytes())
        result = compare(base, read_run(args.run), args.build_change)
        result["baselineSha256"] = sha256(args.baseline)
    except FileNotFoundError as error:
        result = {"status": "missing", "detail": str(error)}
    except (ValueError, KeyError, TypeError, RuntimeError, AttributeError, OSError) as error:
        result = {"status": "invalid", "detail": str(error)}
    result.update(baseline=str(args.baseline), run=str(args.run))
    write_new(args.output, result)
    print(f"{result['status']}: {args.output}")
    return 0 if result["status"] == "passed" else 1


if __name__ == "__main__":
    sys.exit(main())

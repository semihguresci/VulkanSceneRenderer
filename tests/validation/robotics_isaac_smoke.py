#!/usr/bin/env python3
"""Prepare a portable native BIM replay and compare its imported witnesses."""

import argparse
import importlib.util
import json
import math
from pathlib import Path
import subprocess
import sys


BACKEND_MODULES = {
    "openusd": ("pxr",),
    "isaac-sim": ("isaacsim",),
    "isaac-lab": ("isaacsim", "isaaclab"),
}
SDK_BACKENDS = ("isaac-sim", "isaac-lab")
RESULT_SCHEMA = "container.bim-robotics-isaac-smoke-result"


def write_json(path, value):
    temporary = path.with_suffix(".json.tmp")
    temporary.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8", newline="\n")
    temporary.replace(path)


def check_sdk_process(directory, output, backend, timeout, *, bundle):
    from robotics_isaac_sdk import SDK_REPORT_SCHEMA, verify_sdk_receipt

    # Kit can terminate its own Python process during shutdown. Keep that
    # process separate so its console log and actual exit status are evidence.
    command = [sys.executable, "-B", str(Path(__file__).resolve()), "_sdk-worker",
               "--bundle", str(directory), "--backend", backend, "--output-dir", str(output)]
    log_path = output / "sdk-process.log"
    with log_path.open("wb") as log:
        try:
            process = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT,
                                     stdin=subprocess.DEVNULL, timeout=timeout)
        except subprocess.TimeoutExpired as error:
            raise RuntimeError(f"{backend} exceeded {timeout:g} seconds. See {log_path}") from error
    evidence = output / "sdk"
    report_path = evidence / "sdk-report.json"
    try:
        report = json.loads(report_path.read_bytes())
    except (OSError, ValueError) as error:
        if process.returncode != 0:
            raise RuntimeError(f"{backend} exited with code {process.returncode}. See {log_path}") from error
        raise RuntimeError(f"{backend} did not write its completion receipt. See {log_path}") from error
    if process.returncode != 0:
        detail = ""
        if (isinstance(report, dict) and report.get("schema") == SDK_REPORT_SCHEMA and report.get("backend") == backend
                and report.get("bundleManifestSha256") == bundle["bundleManifestSha256"] and report.get("status") == "failed"):
            failure = report.get("shutdownError") or report.get("error")
            if isinstance(failure, str) and failure:
                detail = f" {failure}"
        raise RuntimeError(f"{backend} exited with code {process.returncode}.{detail} See {log_path}")
    try:
        verify_sdk_receipt(report, backend, bundle, evidence)
    except (OSError, RuntimeError) as error:
        raise RuntimeError(f"{report_path}: {error}") from error
    return report


def check_bundle(directory, output, backend, timeout):
    from robotics_isaac_compare import load_bundle, verify_dependencies, verify_stage

    output.mkdir(parents=True, exist_ok=False)
    receipt = output / "result.json"
    report = {"schema": RESULT_SCHEMA, "version": 1,
              "backend": backend, "status": "running"}
    write_json(receipt, report)
    try:
        bundle = load_bundle(directory)
        report["bundleManifestSha256"] = bundle["bundleManifestSha256"]
        unavailable = [module for module in BACKEND_MODULES[backend] if importlib.util.find_spec(module) is None]
        if unavailable:
            report.update(status="unavailable", missingModules=unavailable)
            print(f"SKIP {backend} requires {', '.join(unavailable)} in this Python environment", file=sys.stderr)
            return 77
        if backend == "openusd":
            from pxr import Usd

            verify_dependencies(bundle)
            stage = Usd.Stage.Open(str(bundle["stage"]))
            report["runtime"] = {"openusdVersion": list(Usd.GetVersion())}
            report["comparison"] = verify_stage(stage, bundle)
        else:
            report["sdkProcessLog"] = "sdk-process.log"
            report["comparison"] = check_sdk_process(directory, output, backend, timeout, bundle=bundle)
        if load_bundle(directory)["bundleManifestSha256"] != report["bundleManifestSha256"]:
            raise RuntimeError("The bundle manifest changed during comparison")
        report["status"] = "passed"
        print(f"Verified {backend} comparison in {receipt}", flush=True)
        return 0
    except KeyboardInterrupt:
        report.update(status="interrupted", error="Comparison interrupted")
        raise
    except Exception as error:
        report.update(status="failed", error=str(error))
        raise
    finally:
        write_json(receipt, report)


def verify_saved_sdk_evidence(directory, evidence, backend):
    from robotics_isaac_compare import file_in, load_bundle, read_json, require
    from robotics_isaac_sdk import verify_sdk_receipt

    bundle = load_bundle(directory)
    parent = read_json(file_in(evidence, "result.json"))
    require(parent.get("schema") == RESULT_SCHEMA and type(parent.get("version")) is int
            and parent["version"] == 1 and parent.get("status") == "passed" and parent.get("backend") == backend
            and parent.get("bundleManifestSha256") == bundle["bundleManifestSha256"]
            and parent.get("sdkProcessLog") == "sdk-process.log",
            "result.json does not record a passed comparison for the selected backend and bundle")
    file_in(evidence, "sdk-process.log")
    sdk = evidence / "sdk"
    receipt = read_json(file_in(sdk, "sdk-report.json"))
    require(parent.get("comparison") == receipt, "result.json comparison does not match sdk/sdk-report.json")
    verify_sdk_receipt(receipt, backend, bundle, sdk, allow_relocated=True)
    print(f"Verified saved {backend} evidence in {evidence}", flush=True)
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True, metavar="{prepare,check,verify-sdk-evidence}")
    prepare = commands.add_parser("prepare", help="generate the portable fixture using native CPU tools")
    prepare.add_argument("--exporter", type=Path, required=True, help="BimRoboticsUsd executable")
    prepare.add_argument("--simulator", type=Path, required=True, help="BimRoboticsSim executable")
    prepare.add_argument("--collision", type=Path, required=True, help="BimRoboticsCollision executable")
    prepare.add_argument("--bundle", type=Path, required=True, help="new directory for the portable fixture")
    check = commands.add_parser("check", help="compare the imported stage in the selected runtime")
    check.add_argument("--bundle", type=Path, required=True)
    check.add_argument("--backend", choices=BACKEND_MODULES, default="openusd")
    check.add_argument("--output-dir", type=Path, required=True, help="new directory for the comparison evidence")
    check.add_argument("--timeout", type=float, default=900, help="timeout in seconds for the Isaac SDK process")
    verify = commands.add_parser("verify-sdk-evidence", help="recheck a saved SDK comparison without launching the SDK")
    verify.add_argument("--bundle", type=Path, required=True)
    verify.add_argument("--backend", choices=SDK_BACKENDS, required=True)
    verify.add_argument("--evidence-dir", type=Path, required=True, help="existing SDK check output directory")
    worker = commands.add_parser("_sdk-worker")
    worker.add_argument("--bundle", type=Path, required=True)
    worker.add_argument("--backend", choices=SDK_BACKENDS, required=True)
    worker.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    try:
        if args.command == "_sdk-worker":
            from robotics_isaac_compare import load_bundle
            from robotics_isaac_sdk import run_sdk

            run_sdk(args.backend, load_bundle(args.bundle.resolve(strict=True)), args.output_dir.resolve(strict=True))
            return 0
        if args.command == "check":
            if not math.isfinite(args.timeout) or args.timeout <= 0:
                parser.error("--timeout must be positive and finite")
            return check_bundle(args.bundle.resolve(strict=True), args.output_dir.resolve(), args.backend, args.timeout)
        if args.command == "verify-sdk-evidence":
            return verify_saved_sdk_evidence(args.bundle.resolve(strict=True), args.evidence_dir.resolve(strict=True),
                                             args.backend)
        from robotics_isaac_fixture import prepare_bundle

        bundle = args.bundle.resolve()
        exporter, simulator, collision = (tool.resolve(strict=True) for tool in
                                          (args.exporter, args.simulator, args.collision))
        bundle.mkdir(parents=True, exist_ok=False)
        prepare_bundle(exporter, simulator, collision, bundle)
        print(f"Prepared native BIM replay at {bundle}", flush=True)
        return 0
    except Exception as error:
        print(f"Isaac smoke {args.command} failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

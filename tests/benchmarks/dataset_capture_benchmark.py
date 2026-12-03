"""Measure offscreen Vulkan dataset capture and verify the resulting sensor frames."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
from statistics import median
import subprocess
import sys
import time

from dataset_capture_fixtures import write_fixture
from dataset_capture_parity import compare_captures, verify_capture


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from bim_robotics_benchmark_memory import ProcessMemory, host_identity


SCHEMA = "container.dataset-capture-benchmark"
NATIVE_SCHEMA = "container.sensor-camera-benchmark"
DEVICES = {"nvidia": 0x10DE, "amd": 0x1002, "intel": 0x8086}
FIXTURES = {"small": (320, 240), "multi-instance": (640, 480)}
CHANNELS = ["R", "G", "B", "Z", "InstanceID", "ClassID", "N.X", "N.Y", "N.Z"]
TIMERS = (
    "gpuSceneRenderMs", "gpuCaptureMs", "gpuRgbReadbackMs", "gpuDepthLabelsReadbackMs",
    "cpuRgbInvalidateMs", "cpuDepthLabelsInvalidateMs", "cpuEncodeMs", "cpuWriteMs",
)
HIDDEN_PROCESS = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def read_json(path):
    return json.loads(path.read_bytes())


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            result.update(chunk)
    return result.hexdigest()


def positive_count(text):
    try:
        count = int(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected a positive integer") from error
    if count < 1:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return count


def distribution(values):
    values = sorted(value for value in values if value is not None)
    if not values:
        return {"count": 0, "min": None, "median": None, "p95": None, "max": None}
    return {"count": len(values), "min": values[0], "median": median(values),
            "p95": values[math.ceil(0.95 * len(values)) - 1], "max": values[-1]}


def parity_summary(comparison):
    frames = comparison["frames"]
    return {"passed": comparison["passed"], "comparedPixels": comparison["comparedPixels"],
            "edgeMaskPixels": comparison["edgeMaskPixels"],
            "idMismatches": {name: sum(frame["ids"][name]["mismatches"] for frame in frames if "ids" in frame)
                             for name in ("ClassID", "InstanceID")},
            "maximumFloatAbsoluteError": {
                name: max((frame["floatChannels"][name]["maxAbsoluteError"] or 0 for frame in frames
                           if "floatChannels" in frame), default=None)
                for name in CHANNELS if name not in ("ClassID", "InstanceID")},
            "calibrationDifferences": len(comparison["metadataDifferences"]) +
                                      sum(len(frame["metadataDifferences"]) for frame in frames)}


def probe_devices(output, env):
    executable = shutil.which("vulkaninfo")
    if not executable:
        return {"status": "unavailable", "reason": "vulkaninfo is not on PATH", "devices": []}
    try:
        result = subprocess.run([executable, "--summary"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                env=env, encoding="utf-8", errors="replace", timeout=25,
                                creationflags=HIDDEN_PROCESS)
    except (OSError, subprocess.TimeoutExpired) as error:
        return {"status": "unavailable", "reason": str(error), "devices": []}
    (output / "vulkaninfo.log").write_text(result.stdout, encoding="utf-8")
    devices = []
    blocks = re.split(r"(?m)^\s*GPU\d+:[ \t]*$", result.stdout)
    for block in blocks[1:]:
        fields = dict(re.findall(r"(?m)^[ \t]*(\w+)[ \t]*=[ \t]*([^\r\n]+)", block))
        if not {"vendorID", "deviceID", "deviceName"} <= fields.keys():
            continue
        devices.append({"vendorId": int(fields["vendorID"].strip(), 0), "deviceId": int(fields["deviceID"].strip(), 0),
                        "name": fields["deviceName"].strip(), "driver": fields.get("driverInfo", "").strip()})
    if result.returncode or not devices:
        return {"status": "unavailable", "reason": "vulkaninfo did not enumerate devices successfully", "devices": devices}
    return {"status": "enumerated", "devices": devices}


def run_renderer(command, cwd, log, env, timeout):
    with log.open("wb") as stream:
        started = time.monotonic()
        with subprocess.Popen(command, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT,
                              creationflags=HIDDEN_PROCESS) as process, ProcessMemory(process.pid) as memory:
            try:
                while True:
                    memory.sample()
                    exit_code = process.poll()
                    if exit_code is not None:
                        break
                    if time.monotonic() - started > timeout:
                        raise TimeoutError(f"capture exceeded {timeout} seconds, see {log}")
                    time.sleep(.01)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
            elapsed = time.monotonic() - started
            memory.sample()
    if exit_code:
        raise RuntimeError(f"renderer exited with {exit_code}, see {log}")
    return elapsed, memory.metrics()


def require_timing_report(native, width, height, frames, path):
    identity = (native.get("schema"), native.get("version"), native.get("captureTarget"),
                native.get("width"), native.get("height"))
    if identity != (NATIVE_SCHEMA, 1, "offscreen", width, height):
        raise ValueError(f"unexpected offscreen benchmark format in {path}")
    rows = native["frames"]
    if [row["sampleIndex"] for row in rows] != list(range(frames)):
        raise ValueError(f"native benchmark did not time every scheduled sample in {path}")
    for row in rows:
        for field in TIMERS:
            if field not in row:
                raise ValueError(f"missing {field} in {path}; build the current renderer")
            value = row[field]
            if value is None and field.startswith("gpu"):
                continue
            if type(value) not in (int, float) or not math.isfinite(value) or value < 0:
                raise ValueError(f"invalid elapsed time for {field} in {path}")
    for field in ("sampledPeakAllocationBytes", "sampledPeakDeviceLocalBytes", "sampleCount"):
        value = native["memory"].get(field)
        if type(value) is not int or value < 0 or (field == "sampleCount" and value == 0):
            raise ValueError(f"missing sampled Vulkan memory metric {field} in {path}; build the current renderer")


def run_case(args, env, name, size):
    directory = args.output / name
    directory.mkdir()
    total = args.warmup + args.measure
    fixture = write_fixture(directory / "fixture", name, *size, args.warmup, args.measure)
    fingerprints = {file.name: digest(file) for file in sorted(fixture.manifest.parent.iterdir()) if file.is_file()}
    runs = []
    samples = []
    identity = None
    for repeat in range(1, args.repeat + 1):
        run = directory / f"run-{repeat:02}"
        run.mkdir()
        dataset, timings, log = run / "dataset", run / "timings.json", run / "renderer.log"
        command = [str(args.renderer), *fixture.renderer_args(dataset, timings)]
        print(f"Capturing {name} {repeat}/{args.repeat} at {size[0]}×{size[1]}", flush=True)
        elapsed, host_memory = run_renderer(command, args.renderer.parent, log, env, args.timeout)
        native = read_json(timings)
        require_timing_report(native, *size, total, timings)
        device = native["device"]
        if args.vendor and device["vendorId"] != DEVICES[args.vendor]:
            raise ValueError(f"requested {args.vendor} but Vulkan selected {device['name']} (see {timings})")
        here = {"build": native["build"], "device": device}
        if identity is not None and identity != here:
            raise ValueError(f"renderer identity changed between {name} runs")
        identity = here
        verification = verify_capture(dataset, fixture.expected)
        if not verification["passed"]:
            raise ValueError(f"{name} output failed its analytic checks: {verification}")
        row = {"dataset": dataset.relative_to(args.output).as_posix(), "timings": timings.relative_to(args.output).as_posix(),
               "command": command, "processSeconds": elapsed, "endToEndFramesPerSecond": total / elapsed,
               "datasetBytes": sum(file.stat().st_size for file in dataset.iterdir() if file.is_file()),
               "hostMemory": host_memory, "deviceMemory": native["memory"], "gpuTiming": native["gpuTiming"],
               "analyticParity": verification}
        if runs:
            row["repeatParity"] = compare_captures(args.output / runs[0]["dataset"], dataset)
            write_json(run / "parity.json", row["repeatParity"])
            if not row["repeatParity"]["passed"]:
                raise ValueError(f"{name} differs from its first run, see {run / 'parity.json'}")
        runs.append(row)
        samples.extend(native["frames"][args.warmup:])

    metrics = {name: distribution(frame[name] for frame in samples) for name in TIMERS}
    metrics["gpuReadbackMs"] = distribution(
        frame["gpuRgbReadbackMs"] + frame["gpuDepthLabelsReadbackMs"]
        if frame["gpuRgbReadbackMs"] is not None and frame["gpuDepthLabelsReadbackMs"] is not None else None
        for frame in samples)
    metrics["cpuReadbackInvalidateMs"] = distribution(
        frame["cpuRgbInvalidateMs"] + frame["cpuDepthLabelsInvalidateMs"] for frame in samples)
    summary = {"width": size[0], "height": size[1], "channels": CHANNELS,
               "labelledInstances": fixture.expected["instanceCount"], "analyticProbesPerFrame": len(fixture.expected["probes"]),
               "warmupFramesPerRun": args.warmup, "measuredFramesPerRun": args.measure, "runs": len(runs),
               "datasetBytes": distribution(run["datasetBytes"] for run in runs),
               "processSeconds": distribution(run["processSeconds"] for run in runs),
               "endToEndFramesPerSecond": distribution(run["endToEndFramesPerSecond"] for run in runs),
               "peakHostResidentBytes": distribution(run["hostMemory"]["peakResidentBytes"] for run in runs),
               "sampledPeakDeviceLocalBytes": distribution(run["deviceMemory"]["sampledPeakDeviceLocalBytes"] for run in runs),
               "sampledPeakVmaAllocationBytes": distribution(run["deviceMemory"]["sampledPeakAllocationBytes"] for run in runs),
               "stageMilliseconds": metrics,
               "repeatParity": [parity_summary(run["repeatParity"]) for run in runs[1:]]}
    return identity, {"fixtureSha256": fingerprints, "runs": runs, "summary": summary}


def report_dataset(path, relative):
    parent = path.parent.resolve()
    dataset = (parent / relative).resolve()
    if not dataset.is_relative_to(parent):
        raise ValueError("benchmark dataset path escapes its report directory")
    return dataset


def compare_report(reference, candidate, candidate_path):
    other = read_json(reference)
    if (other.get("schema"), other.get("version")) != (SCHEMA, 1):
        raise ValueError(f"{reference} is not a dataset benchmark results.json")
    report = {}
    for key, case in candidate["cases"].items():
        previous = other["cases"][key]
        if case["fixtureSha256"] != previous["fixtureSha256"]:
            raise ValueError(f"{key} fixture fingerprints differ; use matching frame counts and fixtures")
        report[key] = compare_captures(report_dataset(reference, previous["runs"][0]["dataset"]),
                                      report_dataset(candidate_path, case["runs"][0]["dataset"]))
    return {"referenceDevice": other["renderer"]["device"], "cases": report,
            "passed": all(result["passed"] for result in report.values())}


def hardware_status(inventory, selected):
    status = {}
    for vendor, identifier in DEVICES.items():
        if selected["vendorId"] == identifier:
            status[vendor] = {"status": "measured", "device": selected["name"]}
        elif inventory["status"] != "enumerated":
            status[vendor] = {"status": "untested", "reason": "Vulkan device inventory unavailable"}
        elif any(device["vendorId"] == identifier for device in inventory["devices"]):
            status[vendor] = {"status": "untested", "reason": "device enumerated but not selected for this run"}
        else:
            status[vendor] = {"status": "untested", "reason": "no accessible Vulkan device enumerated"}
    return status


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="fresh output directory")
    parser.add_argument("--vendor", choices=DEVICES, help="require the selected Vulkan device to be from this vendor")
    parser.add_argument("--warmup", type=int, default=4, help="initial frames excluded from stage timing")
    parser.add_argument("--measure", type=positive_count, default=16, help="frames measured after warm-up")
    parser.add_argument("--repeat", type=positive_count, choices=range(2, 6), default=2)
    parser.add_argument("--timeout", type=positive_count, default=120, help="per-renderer timeout in seconds")
    parser.add_argument("--reference", type=Path, help="results.json from another machine or GPU with datasets beside it")
    args = parser.parse_args(argv)
    if args.warmup < 0 or args.warmup + args.measure > 1024:
        parser.error("warm-up must be nonnegative and total frames must be at most 1024")
    args.renderer = args.renderer.resolve()
    args.output = args.output.resolve()
    env = dict(os.environ)
    # Keep overlay interference out of the controlled baseline. Drivers and explicit layers remain selectable.
    env["VK_LOADER_LAYERS_DISABLE"] = "~implicit~"
    try:
        if not args.renderer.is_file():
            raise ValueError(f"renderer executable does not exist: {args.renderer}")
        args.output.mkdir(parents=True, exist_ok=False)
        inventory = probe_devices(args.output, env)
        renderer = None
        cases = {}
        for name, size in FIXTURES.items():
            identity, cases[name] = run_case(args, env, name, size)
            if renderer is not None and renderer != identity:
                raise ValueError("renderer or selected device changed between fixtures")
            renderer = identity
        renderer["executableSha256"] = digest(args.renderer)
        result = {"schema": SCHEMA, "version": 1, "passed": True, "host": host_identity(),
                  "renderer": renderer, "inventory": inventory, "hardware": hardware_status(inventory, renderer["device"]),
                  "scope": {"stages": "measured frames only after the in-process warm-up",
                            "endToEnd": "all exported frames divided by full process wall time, including warm-up and final drain",
                            "memory": "OS process high-water mark and sampled renderer VMA allocation bytes"}, "cases": cases}
        path = args.output / "results.json"
        if args.reference:
            result["crossDeviceParity"] = compare_report(args.reference.resolve(), result, path)
            result["passed"] = result["crossDeviceParity"]["passed"]
        write_json(path, result)
        summary = {key: value for key, value in result.items() if key not in ("cases", "crossDeviceParity")}
        summary["cases"] = {name: {"fixtureSha256": case["fixtureSha256"], **case["summary"]}
                            for name, case in cases.items()}
        if args.reference:
            comparison = result["crossDeviceParity"]
            summary["crossDeviceParity"] = {"referenceDevice": comparison["referenceDevice"], "passed": comparison["passed"],
                                            "cases": {name: parity_summary(case) for name, case in comparison["cases"].items()}}
        write_json(args.output / "summary.json", summary)
        print(f"{'PASS' if result['passed'] else 'FAIL'} dataset capture benchmark, see {path}", flush=True)
        return 0 if result["passed"] else 1
    except (OSError, ValueError, RuntimeError, KeyError) as error:
        print(f"Dataset capture benchmark: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

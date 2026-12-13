"""Time packaged capture cancellation and a separate instrumented sensor batch."""

import math
import os
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "validation"))
import candidate_capture as capture
import dataset_capture_benchmark as benchmark
from ltc_package_smoke import require


SIZE = benchmark.FIXTURES["small"]
WARMUP, MEASURED = 4, 16
STAGES = ("gpuSceneRenderMs", "gpuRgbReadbackMs", "gpuDepthLabelsReadbackMs", "cpuEncodeMs", "cpuWriteMs")


def verify_log(path, device):
    output = path.read_text(encoding="utf-8", errors="replace")
    require(f"Vulkan device UUID selected: {device['deviceUuid']}" in output and
            "Vulkan capture target: offscreen" in output, f"Unexpected sensor target or device in {path}")
    require("VK_LAYER_KHRONOS_validation" not in output and "validation layer:" not in output,
            f"Vulkan validation overhead in timed capture {path}")


def cli_cycle(candidate, path, recipe, plan):
    """Include CLI startup, worker process, publication and exit. Time inspections separately."""
    cli, batch = (candidate.capture,), path / "batch"
    samples = capture.SAMPLES
    (path / "logs").mkdir()
    (path / "foreign cwd").mkdir()
    started = time.perf_counter()
    capture.run_capture(path, "cancel", cli, "run", recipe, batch, samples[:1],
                        status=130, extra=("--cancel-after", "1"))
    cancelled = time.perf_counter()
    partial = capture.checkpoint(path, "partial", cli, batch, ("complete", "pending"), "cancelled", 1, samples=samples)
    inspected = time.perf_counter()
    first = batch / capture.sample_relative(samples[0]) / "sample.json"
    saved = first.stat().st_mtime_ns, capture.fingerprint(first)

    restart = time.perf_counter()
    capture.run_capture(path, "resume", cli, "resume", recipe, batch, samples[1:])
    resumed = time.perf_counter()
    final = capture.checkpoint(path, "final", cli, batch, ("complete", "complete"), "complete", 2, samples=samples)
    finished = time.perf_counter()
    require(saved == (first.stat().st_mtime_ns, capture.fingerprint(first)), f"Resume rewrote {first}")
    require(capture.read_json(batch / "batch.json") == plan and
            partial["rendererBuild"] == final["rendererBuild"] == candidate.device["build"] and
            final["diagnostic"] is None, f"Unexpected plan or renderer in {batch}")

    # Reopen the actual sample files independently of the checkpoint summaries.
    for sample, receipt in capture.verify_result(batch, samples, candidate.renderer):
        verify_log(capture.sample_log(batch, sample), candidate.device)
        require(receipt["renderer"]["build"] == final["rendererBuild"], f"Mixed build for {sample} in {batch}")
    published = capture.capture_files(batch)
    capture.write_json(path / "published.json", published)
    pending = len(samples) - final["completed"]
    staged = [p for p in batch.glob(".capture-*") if p.name != ".capture-control.lock"]
    require(not pending and not staged and final["current"] is None and not list(batch.glob(".cancel-*")),
            f"Capture did not quiesce in {batch}")
    return {"runToCancelMs": 1000 * (cancelled - started), "inspectCancelledMs": 1000 * (inspected - cancelled),
            "resumeMs": 1000 * (resumed - restart), "inspectCompleteMs": 1000 * (finished - resumed),
            "pendingAfterCancel": len(samples) - partial["completed"], "pendingAfterResume": pending,
            "stagedWrites": len(staged), "current": final["current"], "state": final["state"]}, published


def sensor_cycle(candidate, path, fixture):
    """Keep the per-frame timers and OS/VMA readings scoped to this native launch."""
    timings, dataset, log = path / "timings.json", path / "dataset", path / "renderer.log"
    command = [str(candidate.renderer), *fixture.renderer_args(dataset, timings, validation=False)]
    elapsed, host = benchmark.run_renderer(command, candidate.renderer.parent, log, os.environ.copy(), 180)
    verify_log(log, candidate.device)
    native = benchmark.read_json(timings)
    benchmark.require_timing_report(native, *SIZE, WARMUP + MEASURED, timings)
    gpu = native["device"]
    expected = candidate.device
    require(native["build"] == expected["build"] and
            (gpu["name"], gpu["vendorId"], gpu["deviceId"], gpu["driverVersion"], gpu["apiVersion"]) ==
            (expected["gpu"], expected["vendorId"], expected["deviceId"], expected["driverVersion"],
             expected["vulkanApiVersion"]), f"Unexpected sensor build or device in {timings}")
    memory = native["memory"]
    require(memory["sampleCount"] == WARMUP + MEASURED + 2 and
            0 < memory["deviceLocalBytes"] <= memory["sampledPeakDeviceLocalBytes"] and
            memory["deviceLocalBytes"] <= memory["allocationBytes"] <= memory["sampledPeakAllocationBytes"] and
            math.isfinite(native["finalFenceWaitMs"]) and native["finalFenceWaitMs"] >= 0,
            f"Missing completion or inconsistent VMA samples in {timings}")
    verification = benchmark.verify_capture(dataset, fixture.expected)
    require(verification["passed"] and benchmark.read_json(dataset / "dataset.json")["build"] == native["build"],
            f"Incorrect sensor output in {dataset}")
    benchmark.write_json(path / "parity.json", verification)
    for frame in native["frames"]:
        index = frame["sampleIndex"]
        size = sum((dataset / f"frame-{index:08d}.{suffix}").stat().st_size for suffix in ("exr", "json"))
        require(frame["tick"] == index and frame["outputBytes"] == size, f"Unpublished frame {index} in {dataset}")
    return {"command": command, "processMs": elapsed * 1000, "framesPerSecond": len(native["frames"]) / elapsed,
            "hostMemory": host, "timings": native}


def run(candidate, work, cycles):
    require(__debug__ and cycles > 0, "The capture profile needs Python assertions and at least one measured cycle")
    require(candidate.device["build"]["revision"] == candidate.revision and
            candidate.device["build"]["configuration"] == "Release", "Expected the qualified Release renderer")
    (work / "logs").mkdir()
    (work / "foreign cwd").mkdir()
    recipe, plan = capture.prepare(candidate, work, (candidate.capture,))
    spec = capture.read_json(recipe)
    fixture = benchmark.write_fixture(work / "fixture", "small", *SIZE, WARMUP, MEASURED)
    hashes = {p.relative_to(work).as_posix(): candidate.fixture(p)
              for directory in (fixture.manifest.parent, recipe.parent) for p in sorted(directory.iterdir())}
    workload = {
        "cycles": cycles, "warmupCycles": 1, "fixtureSha256": hashes,
        "cachePolicy": "Fresh processes and output directories. OS and Vulkan driver caches persist.",
        "cli": {"samples": list(capture.SAMPLES), "cancelAfter": 1, "camera": spec["camera"], "seed": spec["seed"],
                "scope": "CLI and worker wall time including startup, publication, exit and driver receipt checks."},
        "sensor": {"fixture": "small", "width": SIZE[0], "height": SIZE[1], "channels": benchmark.CHANNELS,
                   "camera": benchmark.read_json(fixture.camera), "warmupFrames": WARMUP, "measuredFrames": MEASURED,
                   "scope": "Throughput includes process startup, warm-up, capture, final drain and exit. "
                            "Stage metrics exclude the first four frames."},
    }
    raw, quiescence = [], []
    for cycle in range(cycles + 1):
        path = work / f"cycle-{cycle:02d}"
        path.mkdir()
        cli, published = cli_cycle(candidate, path, recipe, plan)
        if not cycle:
            reference = published
        require(published == reference, f"Resumed batch differs from warm-up in {path}")
        sensor = sensor_cycle(candidate, path, fixture)
        row = {"cycle": cycle, "warmup": cycle == 0, "directory": path.name, "cli": cli, "sensor": sensor}
        benchmark.write_json(path / "measurements.json", row)
        raw.append(row)
        if cycle:
            native = sensor["timings"]
            quiescence.append({"cycle": cycle, "state": cli["state"], "pendingSamples": cli["pendingAfterResume"],
                               "current": cli["current"], "stagedWrites": cli["stagedWrites"],
                               "publishedFrames": len(native["frames"]), "finalFenceWaitMs": native["finalFenceWaitMs"],
                               "finalAllocationBytes": native["memory"]["allocationBytes"],
                               "finalDeviceBytes": native["memory"]["deviceLocalBytes"], "rendererExited": True})

    measured = [row["sensor"] for row in raw[1:]]
    memory = [row["timings"]["memory"] for row in measured]
    metrics = {
        "cliRunToCancelMs": [row["cli"]["runToCancelMs"] for row in raw[1:]],
        "cliResumeMs": [row["cli"]["resumeMs"] for row in raw[1:]],
        "batchFramesPerSecond": [row["framesPerSecond"] for row in measured],
        "peakHostBytes": [row["hostMemory"]["peakResidentBytes"] for row in measured],
        "peakDeviceBytes": [m["sampledPeakDeviceLocalBytes"] for m in memory],
        "peakAllocationBytes": [m["sampledPeakAllocationBytes"] for m in memory],
        "finalDeviceBytes": [m["deviceLocalBytes"] for m in memory],
        "finalAllocationBytes": [m["allocationBytes"] for m in memory],
    }
    unavailable = [
        "CLI child-process memory, live queue depth and per-stage times are not reported by ContainerCapture.",
        "The sensor reports VMA allocations before teardown, not physical GPU residency or process-exit memory.",
        "Driver compilation, import and cold OS reads within process startup are not separated by this sensor report.",
    ]
    for name in STAGES:
        metrics[name] = [frame[name] for row in measured for frame in row["timings"]["frames"][WARMUP:]]
    for name, samples in list(metrics.items()):
        if None in samples:
            unavailable.append(f"{name} missing in one or more measured samples. See native timing and memory reports.")
            del metrics[name]
    return {"workload": workload, "raw": raw, "metrics": metrics, "quiescence": quiescence,
            "unavailable": unavailable}

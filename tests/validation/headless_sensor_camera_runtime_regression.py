"""Exercise direct Vulkan sensor capture without a desktop and compare the windowed path."""

import argparse
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from bim_sensor_camera_runtime_regression import INTRINSICS, read_exr, write_json
from display_capture_test_support import capture_environment, require_validation
from gltf_sensor_camera_runtime_regression import (
    BASE_POSES, CHANNELS, NORMAL_CHANNELS, PANELS, verify_dataset, write_fixture, write_sidecar,
)
from sensor_capture_batch_regression import sample_log
from sensor_capture_recipe_regression import stage_recipe


DISPLAY_ENV = ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XDG_RUNTIME_DIR", "MIR_SOCKET")
FLOAT_TOLERANCES = {"R": 0.003, "G": 0.003, "B": 0.003, "Z": 0.0003,
                    **dict.fromkeys(NORMAL_CHANNELS, 0.003)}
CAPTURE_FLAGS = ("--validation", "--render-technique", "deferred-raster", "--msaa", "1", "--no-taa",
                 "--no-bloom", "--no-ray-query", "--no-ddgi", "--sky", "plain", "--sky-horizon", "0", "0", "0",
                 "--environment-intensity", "0", "--directional-intensity", "0", "--bounce-intensity", "0")
READBACK_CHANNELS = CHANNELS | dict.fromkeys(NORMAL_CHANNELS, 2)


def child_environment(work, headless):
    environment = capture_environment(work)
    if headless:
        for name in DISPLAY_ENV:
            environment.pop(name, None)
    return environment


def run_renderer(renderer, log_path, arguments, environment, *, failure=False):
    with log_path.open("wb") as stream:
        result = subprocess.run([str(renderer), *arguments], cwd=renderer.parent, env=environment,
                                stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), timeout=180)
    if not failure and result.returncode:
        raise RuntimeError(f"Renderer exited with status {result.returncode}, see {log_path}")
    require_validation(log_path, require_layers=not failure)
    if failure:
        if not result.returncode:
            raise RuntimeError(f"Expected renderer failure in {log_path}")
        return log_path.read_text(encoding="utf-8", errors="replace")


def camera_spec(intrinsics, count=1):
    return {"schema": "container.sensor-camera", "version": 1, "intrinsics": intrinsics,
            "baseFromCamera": {"xyz": [0, 0, 0]},
            "timing": {"ticksPerSecond": 12, "framesPerSecondMilliHz": 12000,
                       "firstTick": 0, "lastTick": count - 1}}


def capture_args(model, sidecar, camera, output, *, headless):
    target = ("--sensor-headless",) if headless else ("--hidden", "--no-ui")
    return ["--model", str(model), *target, *CAPTURE_FLAGS,
            "--sensor-camera", str(camera), "--sensor-gltf-labels", str(sidecar),
            "--sensor-normals", "--sensor-output", str(output)]


def inspect_capture(output, benchmark, intrinsics, target):
    report = json.loads(benchmark.read_bytes())
    assert report["captureTarget"] == target, report
    assert (report["width"], report["height"]) == (intrinsics["width"], intrinsics["height"]), report
    assert len(report["frames"]) == 1, report
    device = report["device"]
    assert device["name"] and device["apiVersion"] >= ((1 << 22) | (4 << 12)), device
    manifest = json.loads((output / "dataset.json").read_bytes())
    assert (manifest["schema"], manifest["version"], manifest["frameCount"]) == (
        "container.sensor-camera-dataset", 2, 1), manifest
    assert manifest.get("captureTarget") == ("offscreen" if target == "offscreen" else None), manifest
    frame = json.loads((output / "frame-00000000.json").read_bytes())
    assert frame["intrinsics"] == intrinsics and frame["tick"] == frame["sampleIndex"] == 0, frame
    planes = read_exr(output / "frame-00000000.exr", expected_channels=READBACK_CHANNELS,
                      width=intrinsics["width"], height=intrinsics["height"])
    pairs = set(zip((item for row in planes["InstanceID"] for item in row),
                    (item for row in planes["ClassID"] for item in row), strict=True))
    assert pairs == {panel.ids for panel in PANELS}, (output, pairs)
    for channel in FLOAT_TOLERANCES:
        assert all(math.isfinite(item) for row in planes[channel] for item in row), (output, channel)
    assert min(item for row in planes["Z"] for item in row) == 0, output
    assert max(item for row in planes["Z"] for item in row) > 3, output
    return planes, device


def capture(renderer, work, model, sidecar, settings, name, intrinsics, *, headless):
    output, benchmark = work / name, work / f"{name}.benchmark.json"
    run_renderer(renderer, work / f"{name}.log",
                 [*capture_args(model, sidecar, settings, output, headless=headless),
                  "--sensor-benchmark", str(benchmark)], child_environment(work, headless))
    return inspect_capture(output, benchmark, intrinsics, "offscreen" if headless else "window")


def compare(first, second):
    planes_a, device_a = first
    planes_b, device_b = second
    assert device_a == device_b, (device_a, device_b)
    for channel in ("InstanceID", "ClassID"):
        assert planes_a[channel] == planes_b[channel], f"Different native UINT samples in {channel}"
    deltas = {}
    for channel, tolerance in FLOAT_TOLERANCES.items():
        delta = max(abs(a_value - b_value)
                    for a_row, b_row in zip(planes_a[channel], planes_b[channel], strict=True)
                    for a_value, b_value in zip(a_row, b_row, strict=True))
        assert delta <= tolerance, (channel, delta, tolerance)
        deltas[channel] = delta
    return deltas


def verify_template(renderer, work, model, sidecar):
    generated = work / "template.labels.json"
    run_renderer(renderer, work / "template.log",
                 ["--model", str(model), "--sensor-headless", *CAPTURE_FLAGS,
                  "--write-sensor-gltf-labels", str(generated)], child_environment(work, True))
    template = json.loads(generated.read_bytes())
    assert template["source"] == sidecar["source"], template
    assert {(row["nodeIndex"], row.get("instanceIndex")) for row in template["instances"]} == {
        (0, 0), (0, 1), (1, None), (2, None)}, template


def verify_missing_driver(renderer, work, model, sidecar, settings):
    environment = child_environment(work, True)
    no_driver = str(work / "nonexistent-icd.json")
    environment.update(VK_DRIVER_FILES=no_driver, VK_ICD_FILENAMES=no_driver)
    environment.pop("VK_ADD_DRIVER_FILES", None)
    output = work / "missing-driver"
    log = run_renderer(renderer, work / "missing-driver.log",
                       capture_args(model, sidecar, settings, output, headless=True), environment, failure=True)
    assert any(message in log.lower() for message in (
        "vkcreateinstance", "no vulkan device available for offscreen capture",
        "no compatible vulkan device for offscreen capture", "failed to create vulkan instance",
        "vk_error_incompatible_driver", "errorincompatibledriver", "failed to load vulkan")), log
    assert not (output / "dataset.json").exists(), output


def interrupt_capture(renderer, work, model, sidecar):
    camera, output, log = work / "long.camera.json", work / "interrupted", work / "interrupted.log"
    write_json(camera, camera_spec(INTRINSICS, count=256))
    arguments = capture_args(model, sidecar, camera, output, headless=True)
    deadline = time.monotonic() + 180
    with log.open("wb") as stream, subprocess.Popen(
            [str(renderer), *arguments], cwd=renderer.parent, env=child_environment(work, True),
            stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
        try:
            while not (output / "frame-00000000.exr").exists():
                assert process.poll() is None and time.monotonic() < deadline, f"No frame to interrupt; see {log}"
                time.sleep(0.01)
            assert process.poll() is None and not (output / "dataset.json").exists(), log
        finally:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=30)
    assert process.returncode != 0 and not (output / "dataset.json").exists(), log
    require_validation(log)


def verify_batch(renderer, work):
    runner = Path(__file__).resolve().parents[2] / "tools" / "run_sensor_capture_batch.py"
    recipe, _ = stage_recipe(work / "batch-recipe")
    output = work / "batch"
    arguments = [str(recipe), "--renderer", str(renderer), "--output", str(output), "--headless", "--validation"]
    receipts = {}
    for command in ("run", "resume"):
        log_path = work / f"batch-{command}.log"
        with log_path.open("wb") as stream:
            result = subprocess.run([sys.executable, "-B", str(runner), command, *arguments],
                                    cwd=work, env=child_environment(work, True), stdin=subprocess.DEVNULL,
                                    stdout=stream, stderr=subprocess.STDOUT, timeout=180)
        if result.returncode:
            raise RuntimeError(f"Headless batch {command} exited {result.returncode}, see {log_path}")
        manifest, progress = (json.loads((output / name).read_bytes()) for name in ("batch.json", "progress.json"))
        assert manifest["captureTarget"] == "offscreen" and manifest["sampleCount"] == 2, manifest
        assert (progress["state"], progress["completed"]) == ("complete", 2), progress
        samples = sorted((output / "samples").glob("*/*/sample.json"))
        assert len(samples) == 2, samples
        for index, path in enumerate(samples):
            payload = path.read_bytes()
            receipt = json.loads(payload)
            dataset = json.loads(path.with_name("dataset.json").read_bytes())
            assert receipt["sampleId"] == f"part:{index}", receipt
            assert receipt["captureTarget"] == dataset["captureTarget"] == "offscreen", (receipt, dataset)
            if command == "run":
                require_validation(sample_log(output, receipt["sampleId"]))
                receipts[path] = payload
            else:
                assert payload == receipts[path], f"Resume changed completed receipt {path}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--compare-windowed", action="store_true")
    args = parser.parse_args()
    opt_in = "CONTAINER_RUN_GPU_SENSOR_CAMERA" if args.compare_windowed else "CONTAINER_RUN_GPU_SENSOR_CAMERA_HEADLESS"
    if os.environ.get(opt_in) != "1":
        print(f"SKIP: set {opt_in}=1 to run the sensor capture")
        return 77

    renderer = args.renderer.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="headless-camera-", dir=args.output.resolve()))
    print(f"Sensor capture artifacts: {work}", flush=True)
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    model, sidecar = work / "assembly.gltf", work / "assembly.labels.json"
    expected = write_sidecar(sidecar, model, write_fixture(model))
    camera, resized_camera = work / "static.camera.json", work / "resized.camera.json"
    write_json(camera, camera_spec(INTRINSICS))
    resized = dict(INTRINSICS, width=101, height=77, fx=59, fy=52, cx=43, cy=34)
    write_json(resized_camera, camera_spec(resized))

    verify_template(renderer, work, model, expected)
    first = capture(renderer, work, model, sidecar, camera, "offscreen", INTRINSICS, headless=True)
    verify_dataset(work / "offscreen", expected, [BASE_POSES[0]], True)
    changed_extent = capture(renderer, work, model, sidecar, resized_camera, "resized", resized, headless=True)
    assert changed_extent[1] == first[1], (first[1], changed_extent[1])
    verify_missing_driver(renderer, work, model, sidecar, camera)
    interrupt_capture(renderer, work, model, sidecar)
    recovery = capture(renderer, work, model, sidecar, camera, "recovery", INTRINSICS, headless=True)
    comparison = {"device": first[1], "recoveryMaxAbsoluteError": compare(first, recovery)}
    if args.compare_windowed:
        baseline = capture(renderer, work, model, sidecar, camera, "window", INTRINSICS, headless=False)
        comparison["windowMaxAbsoluteError"] = compare(first, baseline)
    verify_batch(renderer, work)
    write_json(work / "comparison.json", comparison)
    print(json.dumps(comparison), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

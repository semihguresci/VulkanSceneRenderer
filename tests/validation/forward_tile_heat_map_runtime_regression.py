"""Check raster capture support for the Tile Light Heat Map diagnostic."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

from bim_floor_plan_runtime_regression import (
    OVERVIEW_EXTENT, SHADOW_PLAN_COLOR, SOURCE, read_capture, require, settings, shadow_cascades_fixture,
)
from display_capture_test_support import validation_log_error


FORWARD, DEFERRED = "forward-raster", "deferred-raster"
HEAT_MAP = "tile-light-heat-map"
HEAT_MAP_ALIAS = "tile_light_heat_map"
DISPLAY_MODES = {"final-lit": 0, "overview": 8, "shadow-cascades": 11, HEAT_MAP: 12, HEAT_MAP_ALIAS: 12}
LANES = (
    ("forward-unsupported", FORWARD, HEAT_MAP, False),
    ("forward-unsupported-alias", FORWARD, HEAT_MAP_ALIAS, False),
    ("switch-unsupported", DEFERRED, HEAT_MAP, True),
    ("deferred-heat-map", DEFERRED, HEAT_MAP, False),
    ("forward-lit-alias", FORWARD, "final-lit", False),
    ("forward-overview", FORWARD, "overview", False),
    ("forward-shadow-cascades", FORWARD, "shadow-cascades", False),
)


def write_sequence(path, switch):
    style = settings(elevation=SOURCE, color=SHADOW_PLAN_COLOR)
    frames = [4, 8]
    events = [
        {"frame": 1, "orthographic": True, "bimFloorPlan": {**style, "enabled": False}},
        {"frame": 2, "lightAdd": {"type": "point"}},
        {"frame": 7, "bimFloorPlan": style},
    ]
    if switch:
        switch_frame = 11
        frames.append(switch_frame)
        events.append({"frame": switch_frame, "technique": FORWARD})
    path.write_text(json.dumps(dict(schemaVersion=1, frames=frames[-1], sampleFrames=frames, events=events),
                               indent=2) + "\n", encoding="utf-8")
    return frames


def capture_paths(target, frame, last_frame):
    image = target if frame == last_frame else target.with_name(f"{target.stem}.frame-{frame:04d}{target.suffix}")
    return image, Path(f"{image}.capture.json"), image.with_suffix(".telemetry.json")


def check_capture(image, frame, technique, mode, model):
    sample = read_capture(image, frame, technique, extent=OVERVIEW_EXTENT)
    state, metadata = sample["state"], sample["metadata"]
    plan = state["bim"]["floorPlan"]
    require(metadata["displayMode"] == DISPLAY_MODES[mode] and state["msaaSamples"] == 1
            and not state["taa"]["enabled"] and state["lighting"]["pointLightCount"] > 0,
            f"Unexpected display or lighting state in {image}")
    require(Path(state["scene"]["auxiliary"]).resolve() == model
            and metadata["bim"] == state["bim"] and plan["enabled"] == (frame == 8) and plan["drawCount"] > 0,
            f"Missing BIM fixture or mismatched plan state in {image}")
    active_passes = {entry["name"] for entry in state["passes"] if entry["active"]}
    if mode == HEAT_MAP:
        require("TileCull" in active_passes and int(sample["pixels"].max()) > 32,
                f"Deferred Tile Light Heat Map did not render in {image}")
    return sample


def check_plan_pixels(samples, mode):
    import numpy as np

    if mode == "overview":
        region = np.s_[72:80, 108:151]
    else:
        region = np.s_[260:270, 322:442]
    off, on = (sample["pixels"][region].astype(np.int16) for sample in samples)
    difference = np.abs(on - off).max(axis=2)
    changed = int(np.count_nonzero(difference > 3))
    require(changed >= 20, f"{mode}: the exposed floor-plan line did not appear ({changed} pixels)")
    return {"changedPlanPixels": changed, "maximumChannelDelta": int(difference.max())}


def check_rejection(stderr, exit_code, mode):
    message = stderr.read_text(encoding="utf-8", errors="replace")
    diagnostic = f"unsupported display mode '{mode}' for render technique '{FORWARD}'"
    require(exit_code > 0 and diagnostic in message.lower(),
            f"Expected '{diagnostic}' on stderr: {stderr} (exit {exit_code})")


def run_lane(renderer, output, model, lane, technique, mode, switch, report, *, generate_only):
    directory = output / lane
    directory.mkdir()
    target, sequence = directory / "viewport.png", directory / "events.json"
    stdout, stderr = directory / "stdout.log", directory / "stderr.log"
    reject_on_start = technique == FORWARD and DISPLAY_MODES[mode] == DISPLAY_MODES[HEAT_MAP]
    frames = [4] if reject_on_start else write_sequence(sequence, switch)
    capture_timing = (["--capture-frame", str(frames[-1])] if reject_on_start
                      else ["--capture-sequence", str(sequence)])
    width, height = OVERVIEW_EXTENT
    command = [str(renderer), "--model", str(model), "--import-scale", "1", "--hidden", "--no-ui", "--validation",
               "--width", str(width), "--height", str(height), "--msaa", "1", "--no-taa", "--no-bloom",
               "--no-ddgi", "--no-ray-query", "--render-technique", technique, "--display-mode", mode,
               "--camera-position", "0", ".45", "8", "--camera-target", "0", ".45", "0", "--camera-fov", "45",
               "--sky", "plain", "--sky-horizon", "0", "0", "0", "--environment-intensity", "0",
               "--directional-intensity", "2", "--directional-direction", "-.3", "-.2", "-1", "--bounce-intensity", "0",
               "--tone-map", "neutral", "--exposure", "1", "--fixed-dt", ".016666667", "--screenshot-viewport",
               *capture_timing, "--screenshot", str(target)]
    row = report["lanes"][lane] = dict(command=command, stdout=str(stdout), stderr=str(stderr), captures=[])
    if generate_only:
        return

    environment = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    with stdout.open("w", encoding="utf-8") as out, stderr.open("w", encoding="utf-8") as err:
        process = subprocess.run(command, cwd=renderer.parent, env=environment, stdout=out, stderr=err,
                                 timeout=120, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    row["exitCode"] = process.returncode
    messages = stdout.read_text(encoding="utf-8", errors="replace") + stderr.read_text(encoding="utf-8", errors="replace")
    require(not validation_log_error(messages), f"Vulkan validation error in {directory}")

    if reject_on_start or switch:
        check_rejection(stderr, process.returncode, mode)
    if not reject_on_start:
        require('Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages,
                f"Vulkan validation layer was not loaded in {directory}")
    if not (reject_on_start or switch):
        require(process.returncode == 0, f"Vulkan capture failed in {directory}")

    if reject_on_start:
        expected_frames = []
    else:
        expected_frames = frames[:-1] if switch else frames
    expected_paths = {path for frame in expected_frames for path in capture_paths(target, frame, frames[-1])}
    actual_paths = set(directory.glob("viewport*"))
    require(actual_paths == expected_paths,
            f"Wrong capture outputs in {lane}. Missing {sorted(expected_paths - actual_paths)}. "
            f"Unexpected {sorted(actual_paths - expected_paths)}.")
    samples = []
    for frame in expected_frames:
        paths = capture_paths(target, frame, frames[-1])
        samples.append(check_capture(paths[0], frame, technique, mode, model))
        row["captures"].append({"frame": frame, "image": str(paths[0]), "sidecar": str(paths[1]),
                                "telemetry": str(paths[2])})
    if len(samples) == 2:
        row.update(check_plan_pixels(samples, mode))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true", help="Write to a fresh run directory beneath the output.")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_BIM_FLOOR_PLAN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1 to run GPU captures")
        return 77
    renderer, output = args.renderer.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    print(f"Captures: {output}", flush=True)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    model = output / "floor-plan.bim"
    shadow_cascades_fixture(model)

    report = dict(passed=False, generatedOnly=args.generate_only, lanes={}, errors=[])
    try:
        for lane, technique, mode, switch in LANES:
            try:
                run_lane(renderer, output, model, lane, technique, mode, switch, report, generate_only=args.generate_only)
            except (RuntimeError, subprocess.TimeoutExpired) as error:
                report["errors"].append(f"{lane}: {error}")
        require(not report["errors"], "\n".join(report["errors"]))
        report["passed"] = not args.generate_only
    finally:
        (output / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

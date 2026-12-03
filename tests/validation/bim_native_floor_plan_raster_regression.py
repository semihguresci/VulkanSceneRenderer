"""Replay the same Tekla floor plan in both Lit raster viewports."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile

from bim_floor_plan_runtime_regression import check_floor_plan_recording, read_capture, require, settings
from display_capture_test_support import validation_log_error


OPT_IN = "CONTAINER_RUN_GPU_BIM_FLOOR_PLAN"
MODELS = {
    "TeklaHouse.ifc": "1e0e087b7b5a9a8aaaccb2896ad9317c5a1cf1a86da30236b04a3ead8d9eac71",
    "TeklaHouse.ifcx": "c5a42d143554ac3505bc6f55ee2e4962cb257eeaca0a0f9c49958b4ba823c401",
}
EXTENT = (640, 480)
POSITION, TARGET = (90, 53, 50), (31, 13, -19)
DEFERRED, FORWARD = "deferred-raster", "forward-raster"
STYLES = {
    "off": settings(enabled=False, color=(.02, .02, .02), opacity=.85, width=1),
    "ground": settings(color=(.02, .02, .02), opacity=.85, width=1),
    "source-depth": settings(elevation="source-elevation", depth=True, color=(1, .07, .75), width=2),
}
# The route switches retain the complete style rather than reapplying it.
CASES = (
    (6, "deferred-off", DEFERRED, "off"),
    (12, "deferred-ground", DEFERRED, "ground"),
    (18, "forward-ground-retained", FORWARD, "ground"),
    (24, "forward-off", FORWARD, "off"),
    (30, "forward-ground-reenabled", FORWARD, "ground"),
    (36, "forward-source-depth", FORWARD, "source-depth"),
    (42, "deferred-source-depth-retained", DEFERRED, "source-depth"),
    (48, "deferred-off-again", DEFERRED, "off"),
)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def sequence():
    events = []
    previous_engine, previous_style = DEFERRED, None
    for frame, _, engine, style in CASES:
        # Give each configuration six submitted frames before comparison.
        event = {"frame": frame - 5}
        if engine != previous_engine:
            event["technique"] = engine
        if style != previous_style:
            event["bimFloorPlan"] = STYLES[style]
        events.append(event)
        previous_engine, previous_style = engine, style
    return {"schemaVersion": 1, "frames": CASES[-1][0], "sampleFrames": [row[0] for row in CASES], "events": events}


def validate_sample(sample, model, style):
    state, metadata = sample["state"], sample["metadata"]
    bim = state["bim"]
    overlay = bim["floorPlan"]
    require(Path(state["scene"]["auxiliary"]).resolve() == model and bim["modelFormat"] == model.suffix[1:],
            f"Wrong BIM source in {sample['image']}")
    require(metadata["build"] == state["build"] and bim["revision"] == state["build"]["revision"]
            and bim["technique"] == state["technique"], f"Inconsistent viewport sidecars: {sample['image']}")
    require(metadata["displayMode"] == 0 and metadata["colorSpace"] == "sRGB"
            and state["msaaSamples"] == 1 and not state["taa"]["enabled"], f"Wrong viewport settings: {sample['image']}")
    require(overlay["requested"] == overlay["enabled"] == style["enabled"]
            and overlay["elevation"] == style["elevation"] and overlay["depthTest"] == style["depthTest"]
            and overlay["lineWidth"] == style["lineWidth"], overlay)
    require(math.isclose(style["opacity"], overlay["opacity"], abs_tol=1e-6)
            and all(math.isclose(wanted, actual, abs_tol=1e-6)
                    for wanted, actual in zip(style["color"], overlay["color"], strict=True)), overlay)
    require(overlay["pipelineReady"], overlay)
    image_route = "scene-color" if style["depthTest"] else "presentation-overlay"
    require(metadata["bimFloorPlanImageRoute"] == overlay["viewportRoute"] == image_route, metadata)

    route = "none"
    if style["enabled"]:
        draws = overlay["sourceElevationDrawCount"] if style["depthTest"] else overlay["projectedGroundDrawCount"]
        require(draws > 0 and overlay["drawCount"] == draws, overlay)
        route = "presentation"
        if style["depthTest"]:
            active = {item["name"] for item in state["passes"] if item["active"]}
            route = "oit" if {"OitClear", "OitResolve"} <= active else "scene-color"
    check_floor_plan_recording(sample, route)


def pixel_checks(samples, measurements):
    import numpy as np

    def pixels(label):
        return samples[label]["pixels"].astype(np.int16)

    # Compare each engine to its own Lit off frame to avoid interpreting
    # legitimate differences in material lighting as overlay visibility.
    def witness(on, off, *, depth):
        foreground, background = pixels(on), pixels(off)
        delta = foreground - background
        if depth:
            before = np.minimum(background[:, :, 0], background[:, :, 2]) - background[:, :, 1]
            after = np.minimum(foreground[:, :, 0], foreground[:, :, 2]) - foreground[:, :, 1]
            visible = after - before > 12
        else:
            visible = (np.min(delta, axis=2) < -5) & (np.max(delta, axis=2) < 3)
        measurements[on] = {"baseline": off, "overlayPixels": int(np.count_nonzero(visible)),
                            "changedPixels": int(np.count_nonzero(np.max(np.abs(delta), axis=2) > 5))}
        return visible

    deferred = witness("deferred-ground", "deferred-off", depth=False)
    forward = witness("forward-ground-retained", "forward-off", depth=False)
    retoggled = witness("forward-ground-reenabled", "forward-off", depth=False)
    forward_depth = witness("forward-source-depth", "forward-off", depth=True)
    deferred_depth = witness("deferred-source-depth-retained", "deferred-off-again", depth=True)
    require(all(row["overlayPixels"] > 100 for row in measurements.values()), measurements)

    def iou(lhs, rhs):
        return float(np.count_nonzero(lhs & rhs) / np.count_nonzero(lhs | rhs))

    measurements["groundMaskAgreement"] = iou(deferred, forward)
    measurements["forwardRetoggleAgreement"] = iou(forward, retoggled)
    measurements["sourceDepthMaskAgreement"] = iou(deferred_depth, forward_depth)
    off_motion = int(np.count_nonzero(np.max(np.abs(pixels("deferred-off") - pixels("deferred-off-again")), axis=2) > 5))
    measurements["deferredOffControlChangedPixels"] = off_motion
    require(measurements["groundMaskAgreement"] >= .8 and measurements["forwardRetoggleAgreement"] >= .98,
            f"Ground line support changed after technique switch or retoggle: {measurements}")
    require(measurements["sourceDepthMaskAgreement"] >= .8,
            f"Depth-tested source line support changed after technique switch: {measurements}")
    require(off_motion <= measurements["deferred-ground"]["overlayPixels"] * .05,
            f"The fixed-camera Deferred off controls drifted: {measurements}")


def run_case(renderer, model, output, timeout, report):
    log = output / "renderer.log"
    options = output / "floor-plan.sequence.json"
    options.write_text(json.dumps(sequence(), indent=2) + "\n", encoding="utf-8")
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    screenshot = output / "floor-plan.png"
    command = [str(renderer), "--model", str(model),
               "--import-scale", "1", "--hidden", "--no-ui", "--validation", "--msaa", "1", "--no-taa",
               "--no-bloom", "--no-ddgi", "--no-ray-query", "--display-mode", "lit", "--render-technique", DEFERRED,
               "--width", str(EXTENT[0]), "--height", str(EXTENT[1]), "--camera-fov", "45",
               "--camera-position", *map(str, POSITION), "--camera-target", *map(str, TARGET), "--exposure", ".25",
               "--environment-intensity", "1", "--directional-intensity", "2", "--fixed-dt", ".016666667",
               "--capture-sequence", str(options), "--screenshot-viewport", "--screenshot", str(screenshot)]
    report.update(command=command, log=str(log), captures={}, pixelChecks={})
    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    with log.open("wb") as stream:
        result = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                timeout=timeout, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    log_text = log.read_text(encoding="utf-8", errors="replace")
    require(result.returncode == 0 and not validation_log_error(log_text)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in log_text,
            f"Renderer or synchronization validation failed: {log}")
    samples = {}
    for frame, label, engine, style_name in CASES:
        image = screenshot if frame == CASES[-1][0] else output / f"floor-plan.frame-{frame:04}.png"
        sample = read_capture(image, frame, engine, extent=EXTENT)
        samples[label] = sample
        report["captures"][label] = {key: sample[key] for key in ("frame", "image", "metadata", "decodedSha256")}
        report["captures"][label]["telemetry"] = str(image.with_suffix(".telemetry.json"))
        validate_sample(sample, model, STYLES[style_name])
    state = samples["deferred-off"]["state"]
    report["build"] = state["build"]
    report["gpu"] = state["gpu"]
    report["camera"] = state["camera"]["unjitteredViewProjColumns"]
    for sample in samples.values():
        require(sample["state"]["build"] == state["build"]
                and sample["state"]["camera"]["unjitteredViewProjColumns"] == report["camera"],
                f"The camera or renderer build changed: {sample['image']}")
    pixel_checks(samples, report["pixelChecks"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--models", type=Path, required=True, help="directory with the pinned TeklaHouse IFC and IFCX")
    parser.add_argument("--output", type=Path, required=True, help="parent directory for a fresh evidence run")
    parser.add_argument("--timeout", type=int, default=180, help="maximum seconds for each renderer invocation")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if os.environ.get(OPT_IN) != "1":
        print(f"SKIP: set {OPT_IN}=1 to run GPU captures")
        return 77
    renderer = args.renderer.resolve(strict=True)
    models = args.models.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="run-", dir=args.output.resolve()))
    print(f"Native floor-plan evidence: {output}", flush=True)
    report = {"schema": "container.native-bim-floor-plan-raster-regression", "version": 1, "passed": False,
              "rendererSha256": sha256(renderer), "models": {}}
    for filename, pinned in MODELS.items():
        model = models / filename
        case_dir = output / model.suffix[1:]
        case_dir.mkdir()
        case = report["models"][filename] = {"source": str(model), "expectedSha256": pinned, "passed": False}
        try:
            case["sha256"] = sha256(model)
            require(case["sha256"] == pinned, f"Source does not match the pinned buildingSMART fixture: {model}")
            run_case(renderer, model, case_dir, args.timeout, case)
            case["passed"] = True
            print(f"PASS {filename}: {case['pixelChecks']}", flush=True)
        except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as error:
            case["error"] = str(error)
            print(f"FAIL {filename}: {error}", flush=True)
    report["passed"] = all(case["passed"] for case in report["models"].values()) and sha256(renderer) == report["rendererSha256"]
    (output / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

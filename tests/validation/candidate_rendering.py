"""Qualify live BIM floor-plan transitions on the packaged raster renderer."""

import json
import os
from pathlib import Path

import bim_floor_plan_runtime_regression as plan
from screenshot_offscreen_runtime_regression import run_renderer


DEFERRED, FORWARD = "deferred-raster", "forward-raster"
START, WIDE = (plan.WIDTH, plan.HEIGHT), (400, plan.HEIGHT)
OFF = "off"
STYLES = {
    OFF: plan.settings(enabled=False),
    plan.GROUND: plan.settings(),
    plan.SOURCE: plan.settings(elevation=plan.SOURCE, color=(0, 0, 1)),
}
# The wider viewport keeps the same vertical projection. Keep the style
# unchanged across every engine switch and resize to test retained state.
CASES = (
    (4, DEFERRED, START, OFF),
    (8, DEFERRED, START, plan.GROUND),
    (12, FORWARD, START, plan.GROUND),
    (16, FORWARD, START, OFF),
    (20, FORWARD, START, plan.SOURCE),
    (24, FORWARD, WIDE, plan.SOURCE),
    (28, FORWARD, WIDE, OFF),
    (32, FORWARD, WIDE, plan.SOURCE),
    (36, FORWARD, START, plan.SOURCE),
    (40, DEFERRED, START, plan.SOURCE),
    (44, DEFERRED, START, OFF),
)


def sequence():
    events = []
    previous = DEFERRED, START, None
    for frame, technique, extent, style in CASES:
        event = {"frame": frame - 3}
        if technique != previous[0]:
            event["technique"] = technique
        if extent != previous[1]:
            event["resize"] = extent
        if style != previous[2]:
            event["bimFloorPlan"] = STYLES[style]
        events.append(event)
        previous = technique, extent, style
    return {"schemaVersion": 1, "frames": CASES[-1][0], "sampleFrames": [row[0] for row in CASES], "events": events}


def capture(candidate, model, recipe, target, report):
    arguments = [
        "--model", str(model), "--import-scale", "1", "--hidden", "--no-ui", "--validation",
        "--width", str(START[0]), "--height", str(START[1]), "--msaa", "1", "--no-taa", "--no-bloom",
        "--no-ddgi", "--no-ray-query", "--ray-shadows", "raster", "--render-technique", DEFERRED,
        "--display-mode", "lit", "--exposure", "1", "--camera-position", *map(str, plan.POSITION),
        "--camera-target", *map(str, plan.TARGET), "--camera-fov", str(plan.FOV), "--sky", "plain",
        "--sky-horizon", "0", "0", "0", "--environment-intensity", "0", "--directional-intensity", "2",
        "--directional-direction", "-.3", "-.2", "-1", "--bounce-intensity", "0", "--fixed-dt", ".016666667",
        "--screenshot-viewport", "--capture-sequence", str(recipe), "--screenshot", str(target),
    ]
    run_renderer(candidate.renderer, os.environ.copy(), target.with_suffix(".log"), arguments, report)


def check_viewport(pixels, style, image):
    red, blue = plan.line_mask(pixels), plan.line_mask(pixels, channel=2)
    if style == OFF:
        plan.require(not red.any() and not blue.any(), f"Disabled plan left visible linework in {image}")
        return {"overlayPixels": 0}
    source = style == plan.SOURCE
    plan.require(not (red if source else blue).any(), f"Previous plan color survived in {image}")
    count, bounds = plan.check_band(blue if source else red, 1.2 if source else 0)
    # The wall spans x = -2 to +2. It stays centered after a width-only resize.
    plan.require(abs(bounds[0] + bounds[2] + 1 - pixels.shape[1]) <= 2,
                 f"Floor plan did not follow the viewport center in {image}")
    return {"overlayPixels": count, "bounds": bounds}


def verify(candidate, model, target, result):
    # Compare radiance only within a single engine and viewport extent.
    # Each such group must include both an off control and visible linework.
    groups = {}
    for frame, technique, extent, style in CASES:
        image = target if frame == CASES[-1][0] else target.with_stem(f"{target.stem}.frame-{frame:04d}")
        try:
            sample = plan.read_capture(image, frame, technique, extent=extent)
            plan.check_floor_plan_telemetry(sample, STYLES[style])
            state, metadata = sample["state"], sample["metadata"]
            scene = state["scene"]
            plan.require(Path(scene["auxiliary"]).resolve() == model and scene["auxiliaryImportScale"] == 1
                         and not scene["primary"] and scene["auxiliaryObjectCount"] > 0, "Wrong BIM source or scale")
            plan.require(metadata["build"] == state["build"] and state["build"]["revision"] == candidate.revision
                         and metadata["sceneRevisions"] == state["sceneRevisions"], "Build or scene identity mismatch")
            plan.require(state["resolution"] == list(extent) and state["frameHistory"][-1]["frameIndex"] == frame - 1
                         and state["msaaSamples"] == 1 and not state["taa"]["enabled"], "Wrong frame or raster settings")
            identity = {key: state[key] for key in ("build", "deviceUuid", "driverVersion", "gpu", "sceneRevisions")}
            identity["bounds"] = scene["auxiliaryBounds"]
            plan.require(identity["deviceUuid"] and result.setdefault("identity", identity) == identity,
                         "Renderer, device or BIM geometry changed between captures")
            matrices = result.setdefault("cameraByWidth", {})
            camera = state["camera"]["unjitteredViewProjColumns"]
            plan.require(matrices.setdefault(str(extent[0]), camera) == camera, "Fixed camera changed")
            row = {"frame": frame, "technique": technique, "extent": list(extent), "plan": style,
                   "image": image.name, "metadata": image.name + ".capture.json",
                   "telemetry": image.with_suffix(".telemetry.json").name,
                   "decodedSha256": sample["decodedSha256"], "route": metadata["bimFloorPlanImageRoute"]}
            pixels = sample["pixels"]
            if target.suffix == ".png":
                plan.require(metadata["displayMode"] == 0 and metadata["colorSpace"] == "sRGB",
                             "Expected a Lit sRGB viewport")
                row.update(check_viewport(pixels, style, image))
            else:
                plan.require(float(pixels.max()) > .01, "Empty scene-linear capture")
            groups.setdefault((technique, extent), []).append(row)
            result["runs"][-1]["captures"].append(row)
        except Exception as error:
            raise RuntimeError(f"{technique} {style} frame {frame} from {model}, inspect {image}: {error}") from error

    for (technique, extent), rows in groups.items():
        plan.require({row["plan"] == OFF for row in rows} == {True, False},
                     f"Missing overlay control for {technique} at {extent}")
        if target.suffix == ".exr":
            plan.require(len({row["decodedSha256"] for row in rows}) == 1,
                         f"Overlay changed raw radiance for {technique} at {extent}: {target}")


def run(candidate, work):
    work = work.resolve()
    model, recipe = work / "wall-and-roof.bim", work / "transitions.json"
    backend = f"{DEFERRED} / {FORWARD}"
    with candidate.step("render-plan-fixture", str(model), backend):
        plan.fixture(model)
        recipe.write_text(json.dumps(sequence(), indent=2) + "\n", encoding="utf-8")
        candidate.fixture(model)
        candidate.fixture(recipe)

    capabilities = {name: {"viewportFloorPlan": "supported", "sceneLinearFloorPlan": "excluded-by-design"}
                    for name in (DEFERRED, FORWARD)}
    capabilities.update({"path-tracing": "unqualified", "ray-tracing": "unqualified"})
    report = {"capabilities": capabilities, "runs": []}
    for name, suffix in (("viewport", ".png"), ("linear", ".exr")):
        target = work / (name + suffix)
        with candidate.step("render-plan-" + name, str(model), backend):
            capture(candidate, model, recipe, target, report)
        with candidate.step("verify-plan-" + name, str(model), backend):
            verify(candidate, model, target, report)
    return report

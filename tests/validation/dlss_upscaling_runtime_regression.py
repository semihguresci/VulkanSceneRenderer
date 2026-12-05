"""Exercise Vulkan DLSS Super Resolution and its native fallback through the viewer."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess

import numpy as np
from PIL import Image

from bim_floor_plan_runtime_regression import check_floor_plan_recording
from fsr_upscaling_runtime_regression import sequence
from gltf_extended_materials_runtime_regression import validation_log_error


ROOT = Path(__file__).resolve().parents[2]
EXTENT = (640, 360)
RESIZED = (720, 400)
GLASS_EXTENT = (1280, 720)
BIM_EXTENT = (640, 480)
BIM_FLOOR_PLAN_STAGES = {1: False, 5: True, 41: False, 73: True, 105: False, 137: True}
BIM_FLOOR_PLAN_SAMPLES = (4, 5, 8, 9, 12, 40, 41, 42, 72, 73, 74, 80, 104, 105, 106,
                          136, 137, 138, 144, 168, 169, 176)
BIM_WALL_FIXTURE = ROOT / "tests/fixtures/bim/opaque-floor-plan-wall.ifc"
BIM_SCENE_ARGS = ("--camera-fov", "41", "--camera-position", "8", "9", "11",
                  "--camera-target", "1", "1.7", "0", "--tone-map", "neutral",
                  "--exposure", "1", "--directional-intensity", "3")
BIM_ISSUE_PIN = {"issuePin": [-1.8, 2.45, -.25]}
BIM_FLOOR_PLAN_STYLE = {"elevation": "source-elevation", "depthTest": True, "color": [1., .015, .8],
                        "opacity": 1., "lineWidth": 3.}
BIM_FLOOR_PLAN_EDIT_SAMPLES = (8, 9, 40, 41, 72, 73, 136, 137, 168, 169, 200, 201, 208)
DEFAULT_SCENE_ARGS = ("--environment-intensity", ".35", "--directional-intensity", "3", "--exposure", ".5")


def check_mode(state, requested, effective, extent):
    dlss = state["dlss"]
    assert dlss["requested"] == requested and dlss["mode"] == effective, dlss
    assert dlss["active"] == (effective != "native") and dlss["displayExtent"] == list(extent), dlss
    if dlss["active"]:
        assert all(0 < source < target for source, target in zip(dlss["renderExtent"], extent)), dlss
        assert not state["fsr"]["active"], state["fsr"]
        assert any(p["name"] == "TemporalResolve" and p["active"] for p in state["passes"]), dlss
    elif not state["fsr"]["active"]:
        assert dlss["renderExtent"] == list(extent), dlss
        if requested != "native":
            assert dlss["status"], dlss


def check_bim_floor_plan_frame(state, image, model, technique, revision, style):
    metadata = json.loads(Path(f"{image}.capture.json").read_bytes())
    check_mode(state, "quality", "quality", BIM_EXTENT)
    assert state["technique"] == technique and metadata["displayMode"] == 0, (image, metadata)
    assert (metadata["source"], metadata["includesUi"]) == ("viewport", False), metadata
    assert metadata["build"] == state["build"] and state["build"]["revision"] == revision, image
    assert Path(state["scene"]["auxiliary"]).resolve() == model, state["scene"]
    active = {item["name"] for item in state["passes"] if item["active"]}
    assert state["msaaSamples"] == 1 and not state["taa"]["enabled"] and state["validationEnabled"], image
    assert not ({"OitClear", "OitResolve"} & active), (image, active)
    plan = state["bim"]["floorPlan"]
    assert state["bim"]["modelFormat"] == "ifc" and plan["pipelineReady"], (image, plan)
    assert plan["requested"] == plan["enabled"] == style["enabled"] and plan["drawCount"] > 0, (image, plan)
    assert all(plan[key] == style[key] for key in ("elevation", "depthTest")), (image, plan)
    assert all(math.isclose(plan[key], style[key], abs_tol=1e-6) for key in ("opacity", "lineWidth")), (image, plan)
    np.testing.assert_allclose(plan["color"], style["color"], atol=1e-6, rtol=0., err_msg=image)
    route = "scene-color" if style["enabled"] else "none"
    check_floor_plan_recording({"image": image, "metadata": metadata, "state": state}, route)
    return plan


def issue_pin_pixels(image):
    red, green, blue = np.moveaxis(image[168:193, 219:244].astype(np.int16), 2, 0)
    return int(np.count_nonzero(blue - np.maximum(red, green) > 20))


def check_bim_floor_plan_history(capture, report):
    model = BIM_WALL_FIXTURE
    report["fixture"] = {"path": str(model), "sha256": hashlib.sha256(model.read_bytes()).hexdigest()}
    style = BIM_FLOOR_PLAN_STYLE
    runs = {}
    for label, toggle in (("plan", True), ("always-off", False)):
        events = {frame: {"frame": frame, "bimFloorPlan": dict(style, enabled=toggle and enabled)}
                  for frame, enabled in BIM_FLOOR_PLAN_STAGES.items()}
        events[1]["bimAnnotations"] = BIM_ISSUE_PIN
        events[9] = {"frame": 9, "technique": "forward-raster"}
        events[169] = {"frame": 169, "technique": "deferred-raster"}
        config = {"schemaVersion": 1, "frames": BIM_FLOOR_PLAN_SAMPLES[-1],
                  "sampleFrames": BIM_FLOOR_PLAN_SAMPLES,
                  "events": [events[frame] for frame in sorted(events)]}
        runs[label] = capture(label, "quality", config, extent=BIM_EXTENT, model_path=model, scene_args=BIM_SCENE_ARGS)

    states, images = runs["plan"]
    off_states, off_images = runs["always-off"]
    report["revision"] = states[4]["build"]["revision"]
    measurements = report["floorPlanInk"] = {}
    matrix = states[4]["camera"]["unjitteredViewProjColumns"]

    def line_signal(image):
        # The fixed source-elevation strip occupies (422, 290)–(451, 302) at display resolution.
        red, green, blue = np.moveaxis(image[283:309, 415:459].astype(np.int16), 2, 0)
        return np.minimum(red, blue) - green

    for frame in BIM_FLOOR_PLAN_SAMPLES:
        technique = "forward-raster" if 9 <= frame < 169 else "deferred-raster"
        stage = max(start for start in BIM_FLOOR_PLAN_STAGES if start <= frame)
        enabled = BIM_FLOOR_PLAN_STAGES[stage]
        for label, state, expected in (("plan", states[frame], enabled), ("always-off", off_states[frame], False)):
            image = report["captures"][label]["frames"][frame]["image"]
            check_bim_floor_plan_frame(state, image, model, technique, report["revision"], dict(style, enabled=expected))
            assert state["camera"]["unjitteredViewProjColumns"] == matrix, image
        assert states[frame]["camera"]["jitterUv"] == off_states[frame]["camera"]["jitterUv"], frame

        delta = line_signal(images[frame]) - line_signal(off_images[frame])
        pin_counts = {}
        for label, image in (("plan", images[frame]), ("always-off", off_images[frame])):
            pin_counts[label] = issue_pin_pixels(image)
            assert pin_counts[label] >= 100, (label, frame, "Persistent issue pin missing")
        measurements[frame] = {"technique": technique, "enabled": enabled, "pinPixels": pin_counts,
                               "visiblePixels": int(np.count_nonzero(delta > 20)), "peak": int(delta.max()),
                               "positiveSum": int(np.maximum(delta, 0).sum()), "epoch": states[frame]["taa"]["epoch"]}

    for frame in (9, 12, 40, 80, 104, 144, 168, 169, 176):
        assert measurements[frame]["visiblePixels"] > 35, (frame, "Expected visible plan", measurements[frame])
    for frame, settled in ((9, 12), (169, 176)):
        assert measurements[frame]["positiveSum"] >= .8 * measurements[settled]["positiveSum"], (
            frame, "Engine switch lost first-frame plan contrast", measurements[frame], measurements[settled])
    for frame in (41, 42, 105, 106):
        assert measurements[frame]["visiblePixels"] <= 2, (frame, "Disabled plan left stale pixels", measurements[frame])
    for frame, settled in ((73, 80), (137, 144)):
        minimum = .8 * min(measurements[9]["positiveSum"], measurements[settled]["positiveSum"])
        assert measurements[frame]["positiveSum"] >= minimum and measurements[frame]["visiblePixels"] > 35, (
            frame, "Re-enabled plan lost first-frame contrast", measurements[frame], minimum)


def check_bim_floor_plan_edits(output, capture, report):
    source = BIM_WALL_FIXTURE.read_bytes()
    # Raise the wall in its IFC placement so the two plan elevations have separate pixel regions.
    placement = b"#69=IFCCARTESIANPOINT((0.0,-0.0,0.0));"
    assert source.count(placement) == 1, BIM_WALL_FIXTURE
    raised = source.replace(placement, b"#69=IFCCARTESIANPOINT((0.0,-0.0,1.5));")
    model = output / "raised-floor-plan-wall.ifc"
    model.write_bytes(raised)
    report["fixture"] = {"path": str(model), "sha256": hashlib.sha256(raised).hexdigest()}

    original = dict(BIM_FLOOR_PLAN_STYLE, enabled=True)
    green = dict(original, color=[.03, 1., .06])
    dim = dict(green, opacity=.18)
    wide = dict(dim, lineWidth=7.)
    bright = dict(wide, opacity=1.)
    styles = {1: original, 41: green, 73: dim, 137: wide, 169: bright,
              201: dict(bright, elevation="projected-ground")}
    runs = {}
    for label in ("live-edits", "reset-reference"):
        events = {frame: {"frame": frame, "bimFloorPlan": style} for frame, style in styles.items()}
        events[1]["bimAnnotations"] = BIM_ISSUE_PIN
        events[9] = {"frame": 9, "technique": "forward-raster"}
        if label == "reset-reference":
            # Every edit is on phase zero of the 32-frame jitter cycle started by the Forward switch.
            for frame in styles.keys() - {1}:
                events[frame]["reset"] = True
        config = {"schemaVersion": 1, "frames": BIM_FLOOR_PLAN_EDIT_SAMPLES[-1],
                  "sampleFrames": BIM_FLOOR_PLAN_EDIT_SAMPLES,
                  "events": [events[frame] for frame in sorted(events)]}
        runs[label] = capture(label, "quality", config, extent=BIM_EXTENT, model_path=model, scene_args=BIM_SCENE_ARGS)

    states, _ = runs["live-edits"]
    report["revision"] = states[8]["build"]["revision"]
    matrix = states[8]["camera"]["unjitteredViewProjColumns"]
    regions = {"source": np.s_[231:255, 421:464], "ground": np.s_[283:309, 415:459]}
    measurements = report["floorPlanEdits"] = {}
    for frame in BIM_FLOOR_PLAN_EDIT_SAMPLES:
        stage = max(start for start in styles if start <= frame)
        technique = "deferred-raster" if frame < 9 else "forward-raster"
        row = measurements[frame] = {"technique": technique, "style": styles[stage]}
        for label, (run_states, images) in runs.items():
            state = run_states[frame]
            image = report["captures"][label]["frames"][frame]["image"]
            plan = check_bim_floor_plan_frame(state, image, model, technique, report["revision"], styles[stage])
            assert state["camera"]["unjitteredViewProjColumns"] == matrix, image
            assert state["camera"]["jitterUv"][:2] == states[frame]["camera"]["jitterUv"][:2], image
            if label == "reset-reference" and frame == stage:
                assert state["taa"]["resetReason"] == "capture sequence reset", (image, state["taa"])
            assert issue_pin_pixels(images[frame]) >= 100, (image, "Persistent issue pin missing")
            receipt = row[label] = {"recordedPipeline": plan["recordedPipeline"],
                                    "rasterLineWidth": plan["rasterLineWidth"], "epoch": state["taa"]["epoch"]}
            for region, bounds in regions.items():
                red, green, blue = np.moveaxis(images[frame][bounds].astype(np.int16), 2, 0)
                magenta = np.minimum(red, blue) - green
                green_signal = green - np.maximum(red, blue)
                receipt[region] = {"magentaPixels": int(np.count_nonzero(magenta > 20)),
                                   "greenPixels": int(np.count_nonzero(green_signal > 20)),
                                   "greenEnergy": int(np.maximum(green_signal, 0).sum())}

    color = measurements[41]
    assert color["reset-reference"]["source"]["greenPixels"] > 35, color
    assert color["live-edits"]["source"]["magentaPixels"] <= 2, (41, "Previous plan color persisted", color)
    assert color["live-edits"]["source"]["greenPixels"] >= .8 * color["reset-reference"]["source"]["greenPixels"], (
        41, "New plan color did not appear", color)

    opacity = measurements[73]
    expected_energy = opacity["reset-reference"]["source"]["greenEnergy"]
    assert 0 < expected_energy < .6 * color["reset-reference"]["source"]["greenEnergy"], opacity
    assert .75 * expected_energy <= opacity["live-edits"]["source"]["greenEnergy"] <= 1.25 * expected_energy, (
        73, "Previous plan opacity persisted", opacity)

    width = measurements[137]
    # A device without wide lines records the same one-pixel stroke at both settings.
    if width["reset-reference"]["rasterLineWidth"] > opacity["reset-reference"]["rasterLineWidth"]:
        expected_pixels = width["reset-reference"]["source"]["greenPixels"]
        assert expected_pixels >= 1.2 * opacity["reset-reference"]["source"]["greenPixels"] > 0, width
        assert .8 * expected_pixels <= width["live-edits"]["source"]["greenPixels"] <= 1.2 * expected_pixels, (
            137, "Previous plan width persisted", width)

    elevation = measurements[201]
    assert measurements[200]["reset-reference"]["source"]["greenPixels"] > 35
    assert elevation["reset-reference"]["source"]["greenPixels"] <= 2, elevation
    assert elevation["live-edits"]["source"]["greenPixels"] <= 2, (201, "Previous plan elevation persisted", elevation)
    assert elevation["reset-reference"]["ground"]["greenPixels"] > 35, elevation
    assert elevation["live-edits"]["ground"]["greenPixels"] >= .8 * elevation["reset-reference"]["ground"]["greenPixels"], (
        201, "Plan missing at newly selected elevation", elevation)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--model", type=Path, default=ROOT / "models/validation/taa_scene.gltf")
    parser.add_argument("--expect-unavailable", action="store_true", help="Require bit-identical native fallback")
    parser.add_argument("--expect-fsr", action="store_true", help="Require active FSR during the backend switch")
    focused = parser.add_mutually_exclusive_group()
    focused.add_argument("--bim-floor-plan-history-only", action="store_true",
                         help="Check first-frame floor-plan visibility and ghosting with active DLSS Quality")
    focused.add_argument("--bim-floor-plan-edits-only", action="store_true",
                         help="Compare enabled floor-plan edits with same-phase DLSS history resets")
    args = parser.parse_args()
    focused_bim = args.bim_floor_plan_history_only or args.bim_floor_plan_edits_only
    if focused_bim and args.expect_unavailable:
        parser.error("Focused BIM floor-plan checks require active DLSS")
    renderer, output, model = (path.resolve() for path in (args.renderer, args.output, args.model))
    output.mkdir(parents=True, exist_ok=False)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output))
    if focused_bim:
        env.update(VK_LOADER_DEBUG="layer", VK_LOADER_LAYERS_DISABLE="~implicit~")
    captures = {}

    def capture(label, mode, config, *, technique="deferred-raster", extent=EXTENT, model_path=model,
                scene_args=DEFAULT_SCENE_ARGS):
        sequence_path = output / f"{label}.sequence.json"
        sequence_path.write_text(json.dumps(config), encoding="utf-8")
        image = output / f"{label}.png"
        command = [str(renderer), "--hidden", "--validation", "--no-ui", "--screenshot-viewport", "--no-taa",
                   "--msaa", "1", "--width", str(extent[0]), "--height", str(extent[1]), "--model", str(model_path),
                   "--import-scale", "1", "--display-mode", "lit", "--render-technique", technique,
                   "--no-bloom", "--no-ddgi", "--no-ray-query", "--ray-shadows", "raster", "--sky", "plain",
                   *scene_args,
                   "--fixed-dt", ".016666667", "--capture-sequence", str(sequence_path), "--screenshot", str(image)]
        if mode is not None:
            command.extend(("--dlss", mode))
        log = output / f"{label}.log"
        with log.open("w", encoding="utf-8") as stream:
            run = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT, timeout=240)
        log_text = log.read_text(encoding="utf-8", errors="replace")
        assert run.returncode == 0 and not validation_log_error(log_text), log
        assert "Undefined-Value-StorageImage-FormatMismatch-ImageView" not in log_text, log
        if focused_bim:
            assert 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in log_text, log

        states, images, frames = {}, {}, {}
        for frame in config["sampleFrames"]:
            name = label if frame == config["frames"] else f"{label}.frame-{frame:04d}"
            receipt = output / f"{name}.telemetry.json"
            frame_image = output / f"{name}.png"
            state = json.loads(receipt.read_text(encoding="utf-8"))
            states[frame] = state
            with Image.open(frame_image) as readback:
                assert list(readback.size) == state["dlss"]["displayExtent"], state["dlss"]
                images[frame] = np.asarray(readback.convert("RGB"))
            assert float(np.std(images[frame])) > 8, frame_image
            frames[frame] = {"state": state["dlss"], "fsr": state["fsr"], "image": str(frame_image),
                             "telemetry": str(receipt), "historyEpoch": state["taa"]["epoch"]}
        timed = [p["gpuMs"] for state in states.values() for p in state["passes"]
                 if p["name"] == "TemporalResolve" and p["gpuTimed"]]
        captures[label] = {"frames": frames, "medianResolveGpuMs": statistics.median(timed) if timed else None,
                           "medianKnownGpuMs": statistics.median(state["gpuKnownMs"] for state in states.values()),
                           "temporalAllocationBytes": states[config["sampleFrames"][-1]]["taa"]["allocatedImageBytes"],
                           "command": command, "log": str(log)}
        print(f"{label}: {len(frames)} Vulkan-validation-clean captures", flush=True)
        return states, images

    if focused_bim:
        report = {"passed": False, "captures": captures}
        try:
            if args.bim_floor_plan_edits_only:
                check_bim_floor_plan_edits(output, capture, report)
            else:
                check_bim_floor_plan_history(capture, report)
            report["passed"] = True
        finally:
            (output / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        return

    motion = sequence(24, [1, 8, 13, 16, 18, 24], [{"frame": 12, "exposure": .8}, {"frame": 15, "reset": True}])
    motion["camera"] = [motion["camera"][0],
                        {"frame": 17, "position": [.2, 1.8, 6.5], "target": [0, .8, 0]},
                        {"frame": 18, "position": [2, 2.5, -6], "target": [0, .8, 0]}]
    native_states, native = capture("deferred-native", None, motion)
    quality, rebuilt = capture("deferred-quality", "quality", motion)
    for frame in quality:
        check_mode(native_states[frame], "native", "native", EXTENT)
        check_mode(quality[frame], "quality", "native" if args.expect_unavailable else "quality", EXTENT)

    glass = sequence(24, [8, 16, 24], moving="Glass front")
    glass["camera"] = glass["camera"][:1]
    native_forward, native_glass = capture("forward-native", "native", glass, technique="forward-raster", extent=GLASS_EXTENT)
    forward, rebuilt_glass = capture("forward-performance", "performance", glass,
                                     technique="forward-raster", extent=GLASS_EXTENT)
    for frame, state in forward.items():
        check_mode(native_forward[frame], "native", "native", GLASS_EXTENT)
        check_mode(state, "performance", "native" if args.expect_unavailable else "performance", GLASS_EXTENT)
        assert any(p["name"] == "OitResolve" and p["active"] for p in state["passes"]), state["passes"]

    for label, normal, candidate in (("deferred-quality", native, rebuilt), ("forward-performance", native_glass, rebuilt_glass)):
        if args.expect_unavailable:
            assert all(np.array_equal(normal[frame], candidate[frame]) for frame in normal), label
            captures[label]["nativePixelExact"] = True
        else:
            mae = {frame: float(np.mean(np.abs(candidate[frame].astype(float) - normal[frame]))) for frame in normal}
            assert max(mae.values()) < 25 and any(error > 0 for error in mae.values()), (label, mae)
            captures[label]["nativeMae8Bit"] = mae

    # Only the glass moves. The interior of the native change mask isolates
    # the layer's appearance/disocclusion from subpixel edges and the sky.
    glass_delta = native_glass[24].astype(np.float32) - native_glass[8]
    changed = np.max(np.abs(glass_delta), axis=2) >= 10
    interior = changed[2:-2, 2:-2] & changed[2:-2, :-4] & changed[2:-2, 4:] & changed[:-4, 2:-2] & changed[4:, 2:-2]
    assert np.count_nonzero(interior) > 256, "Moving glass did not cover enough interior pixels"
    rebuilt_delta = rebuilt_glass[24].astype(np.float32) - rebuilt_glass[8]
    glass_error = float(np.mean(np.abs((rebuilt_delta - glass_delta)[2:-2, 2:-2][interior])))
    glass_signal = float(np.mean(np.abs(glass_delta[2:-2, 2:-2][interior])))
    assert glass_error < .55 * glass_signal, (glass_error, glass_signal)
    captures["forward-performance"]["glassMotion"] = {"pixels": int(np.count_nonzero(interior)),
                                                       "nativeDelta8Bit": glass_signal, "deltaMae8Bit": glass_error}

    if not args.expect_unavailable:
        assert quality[16]["taa"]["epoch"] > quality[13]["taa"]["epoch"], quality[16]["taa"]
        assert quality[18]["taa"]["epoch"] > quality[16]["taa"]["epoch"], quality[18]["taa"]
        assert quality[18]["taa"]["resetReason"] == "camera cut", quality[18]["taa"]
        events = [{"frame": 4, "dlss": "balanced"}, {"frame": 7, "dlss": "performance"},
                  {"frame": 10, "dlss": "native"}, {"frame": 13, "dlss": "quality"},
                  {"frame": 15, "reload": str(model)}, {"frame": 16, "resize": list(RESIZED)},
                  {"frame": 19, "samples": 4}, {"frame": 22, "samples": 1},
                  {"frame": 25, "fsr": "quality"}, {"frame": 28, "dlss": "balanced"}]
        samples = [1, 4, 7, 10, 13, 15, 17, 20, 24, 26, 30]
        switched, _ = capture("switch-resize-msaa", "quality", sequence(30, samples, events))
        requested = ("quality", "balanced", "performance", "native", "quality", "quality", "quality", "quality",
                     "quality", "native", "balanced")
        for (frame, state), mode in zip(switched.items(), requested):
            check_mode(state, mode, "native" if frame == 20 else mode, RESIZED if frame > 16 else EXTENT)
        epochs = [state["taa"]["epoch"] for state in switched.values()]
        assert all(second > first for first, second in zip(epochs, epochs[1:])), epochs
        sizes = [switched[frame]["dlss"]["renderExtent"] for frame in (1, 4, 7)]
        assert all(quality_dim > balanced > performance for quality_dim, balanced, performance in zip(*sizes)), sizes
        fsr = switched[26]["fsr"]
        assert fsr["requested"] == "quality", fsr
        assert fsr["active"] or (not args.expect_fsr and fsr["status"]), fsr

    report = {"passed": True, "gpu": quality[24]["gpu"], "sdkFallbackExpected": args.expect_unavailable, "captures": captures}
    (output / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()

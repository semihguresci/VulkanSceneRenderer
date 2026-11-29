"""Verify SSR diagnostic values and glass coverage at a 4x MSAA material seam."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

import numpy as np

from bim_native_transparency_runtime_regression import sample_path, save
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import capture_command, require
from msaa_screen_reflections_runtime_regression import (
    EYE, FOV, FRAMES, GLASS_ALPHA, HEIGHT, TARGET, TECHNIQUE, WIDTH, expected_pane_green,
    medium_options, read_linear, write_fixture, write_sequence,
)
from screen_reflections_runtime_regression import CARD_CENTER, RECEIVER_BIAS, TRACE_LIMIT, camera_axes, miss_codes, project_point


GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_SSR_DIAGNOSTICS"
RAW_TOLERANCE = .008
DISPLAY_TOLERANCE = .012
MODES = {"confidence": 3, "distance": 4, "source": 5, "history": 6, "hit-uv": 7, "miss-reason": 8}
CHECKS = {"weights": ("confidence", "source"), "trace": ("distance", "hit-uv", "miss-reason"),
          "history": ("history",)}
HISTORY_FRAMES = {**FRAMES, "reset4": (7, 4, ())}
GLASS_PHASES = (("mirror-glass4", True), ("rough-glass4", False))


def read_viewport(image):
    from PIL import Image

    receipt = json.loads(Path(f"{image}.capture.json").read_bytes())
    require((receipt["width"], receipt["height"], receipt["source"], receipt["includesUi"])
            == (WIDTH, HEIGHT, "viewport", False) and receipt["colorSpace"] == "sRGB",
            f"Expected an sRGB viewport receipt for {image}: {receipt}")
    with Image.open(image) as png:
        require(png.size == (WIDTH, HEIGHT) and png.format == "PNG", image)
        encoded = np.asarray(png.convert("RGB"), dtype=np.float32) / 255.
    return np.where(encoded <= .04045, encoded / 12.92, ((encoded + .055) / 1.055) ** 2.4)


def capture(renderer, output, model, sequence, mode, viewport, args, row, *, volume_options=()):
    name = f"{mode}-{args.medium}" if volume_options else mode
    basename = f"{name}-viewport.png" if viewport else f"{name}.exr"
    image = output / basename
    log = image.with_suffix(".log")
    command = capture_command(renderer, model, sequence, image, TECHNIQUE)
    options = {"--width": [WIDTH], "--height": [HEIGHT], "--directional-intensity": [0],
               "--camera-position": EYE, "--camera-target": TARGET, "--camera-fov": [FOV]}
    for flag, values in options.items():
        start = command.index(flag) + 1
        command[start:start + len(values)] = list(map(str, values))
    history = mode == "history"
    command += ["--screen-reflections", mode]
    if not history:
        command.append("--no-screen-reflections-history")
    if viewport:
        command += ["--tone-map", "clip"]
    command.extend(volume_options)
    row.update(command=command, log=str(log), captures={})
    if args.generate_only:
        return {}

    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if args.layer_dir:
        env["VK_LAYER_PATH"] = str(args.layer_dir.resolve(strict=True))
    with log.open("w", encoding="utf-8") as stream:
        child = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(child.returncode == 0 and not validation_log_error(messages)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages, f"Vulkan capture failed: {log}")
    row["validationClean"] = True

    captures = {}
    frames = HISTORY_FRAMES if history else FRAMES
    for label, (frame, samples, pane_nodes) in frames.items():
        path = sample_path(image, frame, FRAMES["rough-glass4"][0])
        telemetry = path.with_suffix(".telemetry.json")
        state = json.loads(telemetry.read_bytes())
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        reflection = state.get("screenReflections", {})
        expected_records = 1 if args.expect_legacy else samples
        composites_transparency = bool(pane_nodes) and (viewport or args.expect_legacy)
        require(state["technique"] == TECHNIQUE and state["validationEnabled"] and state["msaaSamples"] == samples
                and not state["taa"]["enabled"] and not state["oit"]["overflowed"]
                and "ScreenReflections" in passes and reflection.get("mode") == MODES[mode]
                and reflection.get("recordedSamples") == expected_records
                and not reflection.get("rayFallbackActive") and bool(reflection.get("historyAvailable")) == history
                and ("OitClear" in passes) == composites_transparency
                and ("OitResolve" in passes) == composites_transparency,
                f"Unexpected diagnostic route at {path}: {reflection}, {sorted(passes)}")
        require(state["gui"]["selectedMeshNodeId"] in (-1, 2 ** 32 - 1),
                f"Selection decoration can obscure the seam at {path}")
        sources = {item["sourceIndex"] for item in state["gltfNodeFlags"]["nodes"]
                   if item["sourceIndex"] >= 0 and item["effectiveVisible"]}
        require(Path(state["scene"]["primary"]).resolve() == model and sources == {0, 1, 2, *pane_nodes},
                f"Unexpected seam scene visibility at {path}: {sources}")
        fog = state.get("volumetricFog", {})
        visible_fog = bool(volume_options) and viewport and args.medium in ("fog", "both")
        visible_vdb = bool(volume_options) and viewport and args.medium in ("openvdb", "both")
        # The 1x viewport records VDB inside Lighting before replacing RGB
        # with diagnostics. Only the MSAA viewport schedules a VDB pass.
        vdb_pass = visible_vdb and samples > 1
        combined = visible_fog and vdb_pass
        require(("OpenVdbVolume" in passes) == vdb_pass
                and ("VolumetricFog" in passes) == (visible_fog and not combined)
                and ("VolumetricFogPrepare" in passes) == combined and bool(fog.get("active")) == visible_fog
                and bool(fog.get("combined")) == combined,
                f"Unexpected media activity at {path}: {fog}, {sorted(passes)}")
        row["captures"][label] = dict(image=str(path), telemetry=str(telemetry), build=state["build"],
                                      projection=state["camera"]["unjitteredViewProjColumns"],
                                      recordedSamples=reflection["recordedSamples"], activePasses=sorted(passes),
                                      historyReprojected=bool(reflection.get("historyReprojected")), fog=fog)
        captures[label] = read_viewport(path) if viewport else read_linear(path, (WIDTH, HEIGHT))
    return captures


def compare_weights(images, receiver_pixel, report, expect_legacy):
    x, y = receiver_pixel
    rows = slice(y - 4, y + 5)
    for phase in ("clear1", "clear4"):
        confidence = images["confidence"][phase][rows, x - 4:x + 5]
        source = images["source"][phase][rows, x - 4:x + 5]
        require(float(np.min(confidence[:, 0, 0])) > .8, f"Missing reflective control in {phase}")
        np.testing.assert_allclose(confidence[:, -1], 0., atol=RAW_TOLERANCE, rtol=0)
        np.testing.assert_allclose(confidence, np.broadcast_to(confidence[:, :, :1], confidence.shape),
                                   atol=RAW_TOLERANCE, rtol=0)
        np.testing.assert_allclose(source[:, :, [0, 2]], 0., atol=RAW_TOLERANCE, rtol=0)
        np.testing.assert_allclose(source[:, :, 1], confidence[:, :, 0], atol=RAW_TOLERANCE, rtol=0)
    clear4 = images["confidence"]["clear4"][rows, x, 0]
    full4 = images["confidence"]["clear4"][rows, x - 4, 0]
    mean_error = float(np.max(np.abs(clear4 - .5 * full4)))
    viewport = images["confidence-viewport"]
    report.update(comparedPixels=len(clear4), fullConfidence=full4.tolist(), meanConfidence=clear4.tolist(),
                  meanWeightError=mean_error, viewport={})
    np.testing.assert_allclose(viewport["clear4"][rows, x, 0], clear4, atol=DISPLAY_TOLERANCE, rtol=0)
    for label, covers_mirror in GLASS_PHASES:
        rgb = viewport[label][rows, x]
        green_difference = rgb[:, 1] - rgb[:, 0]
        expected_red = clear4 * (1. - GLASS_ALPHA if covers_mirror else 1.)
        report["viewport"][label] = dict(linearRed=rgb[:, 0].tolist(), greenMinusRed=green_difference.tolist(),
                                         redMaxError=float(np.max(np.abs(rgb[:, 0] - expected_red))))
        if expect_legacy:
            require(float(np.min(np.abs(green_difference - .5 * GLASS_ALPHA))) > .25,
                    f"Expected the baseline's single-sample glass at {label}: {report}")
        else:
            np.testing.assert_allclose(green_difference, .5 * GLASS_ALPHA, atol=DISPLAY_TOLERANCE, rtol=0,
                                       err_msg=f"{label}: green glass lost its half-pixel coverage")
            np.testing.assert_allclose(rgb[:, 0], expected_red, atol=DISPLAY_TOLERANCE, rtol=0,
                                       err_msg=f"{label}: glass attenuated different diagnostic samples")
            source_rgb = images["source-viewport"][label][rows, x]
            np.testing.assert_allclose(source_rgb[:, [0, 2]], 0., atol=DISPLAY_TOLERANCE, rtol=0)
            np.testing.assert_allclose(source_rgb[:, 1], expected_red + .5 * GLASS_ALPHA,
                                       atol=DISPLAY_TOLERANCE, rtol=0,
                                       err_msg=f"{label}: Source lost half-glass coverage or attenuated the wrong weights")
            report["viewport"][label]["sourceGreen"] = source_rgb[:, 1].tolist()
    if not expect_legacy:
        require(mean_error <= RAW_TOLERANCE, f"Reflection weight must average across MSAA samples: {report}")


def check_clean_payloads(images, modes, receiver_pixel, report):
    x, y = receiver_pixel
    region = np.s_[y - 4:y + 5, x - 4:x + 5]
    for mode in modes:
        for label, _ in GLASS_PHASES:
            difference = float(np.max(np.abs(images[mode][label][region] - images[mode]["clear4"][region])))
            report[f"{mode}-{label}-rawMaxDelta"] = difference
            require(difference == 0., f"Raw {mode} payload changed when the {label} pane appeared")


def analytic_sample_hit(pixel, offset):
    forward, right, up = camera_axes(TARGET)
    center = np.array([WIDTH, HEIGHT]) * .5
    focal = center[1] / np.tan(np.deg2rad(FOV * .5))
    screen = np.asarray(pixel) + offset - center
    incoming = forward + right * (screen[0] / focal) - up * (screen[1] / focal)
    incoming /= np.linalg.norm(incoming)
    receiver = EYE - incoming * (EYE[1] / incoming[1])
    origin = receiver + [0., RECEIVER_BIAS, 0.]
    reflected = incoming * [1., -1., 1.]
    distance = (CARD_CENTER[2] - origin[2]) / reflected[2]
    return project_point(origin + reflected * distance), distance


def compare_trace(images, receiver_pixel, report):
    x, y = receiver_pixel
    rows = slice(y - 4, y + 5)
    extent = np.array([WIDTH, HEIGHT])
    for phase, probe, offset in (("clear1", (x - 4, y), (.5, .5)), ("clear4", (x, y), (.375, .125))):
        hit_uv = images["hit-uv"][phase]
        reason = miss_codes(images["miss-reason"][phase])
        distance = images["distance"][phase]
        valid = hit_uv[:, :, 2] > 0.
        np.testing.assert_array_equal(valid, reason == 0, err_msg=f"{phase}: Hit UV and Miss Reason report different rays")
        require(np.any(valid) and np.all(hit_uv[~valid] == 0.), f"{phase}: Hit UV lost the zero miss sentinel")
        require(np.all(reason[rows, x + 4] == 1), f"{phase}: the rough control was not marked ineligible")
        texels = hit_uv[valid, :2] * extent
        texel_error = np.max(np.abs(texels - (np.floor(texels) + .5)), axis=0)
        require(np.all(texel_error <= extent * 2**-11 + 1e-6), f"{phase}: Hit UV mixed multiple texels")
        normalized = np.broadcast_to(hit_uv[:, :, 2:3] / TRACE_LIMIT, distance.shape)
        np.testing.assert_allclose(distance, normalized, atol=5e-5, rtol=.002,
                                   err_msg=f"{phase}: Distance disagreed with the representative hit")
        expected_texel, expected_distance = analytic_sample_hit(probe, offset)
        px, py = probe
        payload = hit_uv[py, px]
        actual_texel = payload[:2] * extent
        require(valid[py, px] and np.max(np.abs(actual_texel - expected_texel)) <= 3.
                and abs(float(payload[2]) - expected_distance) <= .12,
                f"{phase}: representative trace missed its analytic red card: {payload}")
        report[phase] = dict(receiverPixel=[px, py], sampleOffset=offset, actualPayload=payload.tolist(),
                             expectedHitPixel=expected_texel.tolist(), expectedDistance=expected_distance,
                             maximumTexelCenterError=texel_error.tolist())
    for mode in CHECKS["trace"]:
        payload = images[mode]["clear4"][rows, x]
        for label, _ in GLASS_PHASES:
            # The same representative payload is visible behind either half
            # of the pane. Hit UV's distance channel can clip in the PNG.
            expected = np.clip((1. - .5 * GLASS_ALPHA) * payload + [0., .5 * GLASS_ALPHA, 0.], 0., 1.)
            actual = images[f"{mode}-viewport"][label][rows, x]
            delta = float(np.max(np.abs(actual - expected)))
            report[f"{mode}-{label}-viewportMaxDelta"] = delta
            require(delta <= DISPLAY_TOLERANCE, f"{mode}/{label}: lost half-glass coverage or mixed payloads: {delta}")


def compare_history(images, receiver_pixel, report, captures):
    x, y = receiver_pixel
    rows = slice(y - 4, y + 5)
    labels = ("clear1", "reset4", "clear4")
    for phase in labels:
        raw = images["history"][phase][rows, x - 4:x + 5]
        gray = raw[:, :, 0]
        np.testing.assert_array_equal(raw, np.broadcast_to(gray[:, :, None], raw.shape))
        samples = HISTORY_FRAMES[phase][1]
        np.testing.assert_array_equal(gray * samples, np.rint(gray * samples),
                                      err_msg=f"{phase}: History does not report accepted-sample fractions")
        if phase == "reset4":
            require(not np.any(gray) and not captures[phase]["historyReprojected"],
                    "History accepted samples on the reset frame")
        else:
            require(float(np.mean(gray[:, 0])) > .85 and not np.any(gray[:, -1])
                    and captures[phase]["historyReprojected"], f"{phase}: warm mirror/rough controls failed")
        report[phase] = dict(fullMirror=gray[:, 0].tolist(), seam=gray[:, 4].tolist())
    seam = images["history"]["clear4"][rows, x, 0]
    require(np.any(seam > 0.) and np.max(seam) <= .5, f"History treated mixed materials as one sample: {seam}")

    # Visibility changes can invalidate reuse temporarily. The pane coverage
    # witness subtracts the gray History display instead of assuming it is steady.
    for label, _ in GLASS_PHASES:
        raw = images["history"][label][rows, x]
        np.testing.assert_array_equal(raw, np.broadcast_to(raw[:, :1], raw.shape),
                                      err_msg=f"Raw History unexpectedly includes glass in {label}")
        rgb = images["history-viewport"][label][rows, x]
        difference = rgb[:, 1] - rgb[:, 0]
        report[f"{label}-viewportGreenMinusRed"] = difference.tolist()
        np.testing.assert_allclose(difference, .5 * GLASS_ALPHA, atol=DISPLAY_TOLERANCE, rtol=0)


def compare_medium(images, medium, receiver_pixel, evidence):
    x, y = receiver_pixel
    rows = np.arange(y - 4, y + 5)
    for phase in FRAMES:
        with_medium = images["medium"][phase][rows, x - 4:x + 5]
        without_medium = images["confidence"][phase][rows, x - 4:x + 5]
        np.testing.assert_array_equal(with_medium, without_medium,
                                      err_msg=f"{medium} modified the raw SSR payload at {phase}")
    viewport = images["medium-viewport"]
    attenuation = (images["confidence-viewport"]["clear4"][rows, x, 0] - viewport["clear4"][rows, x, 0])
    require(np.min(attenuation) > .035, f"{medium} caused no visible attenuation in Confidence")
    evidence["visibleClearAttenuation"] = attenuation.tolist()
    for phase, _ in GLASS_PHASES:
        rgb = viewport[phase][rows, x]
        measured = rgb[:, 1] - rgb[:, 0]
        expected = .5 * expected_pane_green(medium, x, rows)
        np.testing.assert_allclose(measured, expected, atol=DISPLAY_TOLERANCE, rtol=0,
                                   err_msg=f"{medium} lost half-covered glass in {phase}")
        evidence[phase] = dict(expected=expected.tolist(), measured=measured.tolist())


def write_diagnostic_sequence(path, *, history=False):
    write_sequence(path)
    sequence = json.loads(path.read_bytes())
    sequence["events"].append(dict(frame=3, viewportPointer=dict(action="select", pixel=[8, 8])))
    if history:
        reset = HISTORY_FRAMES["reset4"][0]
        sequence["sampleFrames"].append(reset)
        sequence["sampleFrames"].sort()
        sequence["events"].append(dict(frame=reset, reset=True))
    sequence["events"].sort(key=lambda event: event["frame"])
    save(path, sequence)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--expect-legacy", action="store_true")
    parser.add_argument("--check", choices=CHECKS, action="append", help="run only the selected diagnostic groups")
    parser.add_argument("--medium", choices=("fog", "openvdb", "both"), help="add Confidence media smoke to weights")
    parser.add_argument("--tool", type=Path, help="OpenVDB-enabled tool for an OpenVDB medium")
    parser.add_argument("--native-sparse", action="store_true", help="use sparse NanoVDB storage in the medium smoke test")
    args = parser.parse_args()
    checks = tuple(dict.fromkeys(args.check or (("weights",) if args.expect_legacy else CHECKS)))
    if args.expect_legacy and checks != ("weights",):
        parser.error("--expect-legacy applies only to Confidence and Source weights")
    if args.medium and (args.expect_legacy or "weights" not in checks):
        parser.error("--medium needs the fixed weights lane as its reference")
    if args.medium in ("openvdb", "both") and not args.tool:
        parser.error("--tool is required for an OpenVDB medium")
    if args.native_sparse and args.medium not in ("openvdb", "both"):
        parser.error("--native-sparse requires an OpenVDB medium")
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run Vulkan captures")
        return 77
    renderer, output = args.renderer.resolve(strict=not args.generate_only), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    print(f"Captures: {output}", flush=True)
    model, sequence = output / "ssr-material-boundary.gltf", output / "capture.json"
    fixture = write_fixture(model)
    write_diagnostic_sequence(sequence)
    history_sequence = output / "history-capture.json"
    if "history" in checks:
        write_diagnostic_sequence(history_sequence, history=True)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = dict(rendererSha256=None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest(),
                  generatedOnly=args.generate_only, expectedLegacy=args.expect_legacy, fixture=fixture, checks=checks,
                  medium=args.medium, runs={}, comparisons={}, passed=False)
    try:
        images = {}
        for check in checks:
            for mode in CHECKS[check]:
                for viewport in (False, True):
                    if args.expect_legacy and mode == "source" and viewport:
                        continue
                    label = f"{mode}-viewport" if viewport else mode
                    row = report["runs"][label] = {}
                    events = history_sequence if mode == "history" else sequence
                    images[label] = capture(renderer, output, model, events, mode, viewport, args, row)
        if args.medium:
            options = medium_options(args, output, fixture)
            for viewport in (False, True):
                label = "medium-viewport" if viewport else "medium"
                row = report["runs"][label] = {}
                images[label] = capture(renderer, output, model, sequence, "confidence", viewport, args, row,
                                        volume_options=options)
        if not args.generate_only:
            projection = next(iter(report["runs"].values()))["captures"]["clear4"]["projection"]
            require(all(capture["projection"] == projection for row in report["runs"].values()
                        for capture in row["captures"].values()), "Camera changed across SSR diagnostic captures")
            receiver = fixture["receiverPixel"]
            for check in checks:
                evidence = report["comparisons"][check] = {}
                if not args.expect_legacy and check != "history":
                    check_clean_payloads(images, CHECKS[check], receiver, evidence)
                if check == "weights":
                    compare_weights(images, receiver, evidence, args.expect_legacy)
                elif check == "trace":
                    compare_trace(images, receiver, evidence)
                else:
                    compare_history(images, receiver, evidence, report["runs"]["history"]["captures"])
            if args.medium:
                evidence = report["comparisons"]["medium"] = {}
                compare_medium(images, args.medium, receiver, evidence)
            print(report["comparisons"], flush=True)
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

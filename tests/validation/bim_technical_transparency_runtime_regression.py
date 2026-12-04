"""Check Technical and Hidden line BIM contours against layered geometry."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from bim_annotation_runtime_regression import REFERENCE_BACKENDS, REFERENCE_SAMPLES, read_capture as read_annotation_capture
from bim_floor_plan_runtime_regression import panel, read_capture as read_scene_capture
from display_capture_test_support import validation_log_error
from msaa_attachment_capabilities_runtime_regression import VALIDATION, layer_files, verify_layers

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "visual-regression/ddgi"))
from device_matrix_validation import require_sync_validation, validation_environment, write_validation_settings


WIDTH, HEIGHT = 512, 384
EXR_MAX_LINEAR_DELTA = .002
TECHNIQUES = ("deferred-raster", "forward-raster")
MODES = ("lit", "overview", "exr")
FRAMES = {"off": 4, "no-depth": 8, "depth": 12, "hidden-line": 16, "off-again": 20}
REFERENCE_FRAMES = FRAMES | {"clear-depth-control": 24}
ROOF_PIXEL, CLEAR_PIXEL = [448, 192], [64, 192]
DEPTH_STYLES = ("depth", "hidden-line")
ZONES = (("clear", -1.2, ()), ("rear", -.4, ((-1.5, 250), (-1.2, 250))),
         ("front", .4, ((1.2, 250), (1.5, 250))), ("opaque", 1.2, ((1.5, 255),)))
# Pixel centers inside the Overview Lit tile, matching post_process.slang.
OVERVIEW_LIT = (13, 18, 171, 101)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def fixture(path):
    meshes, elements = [], []
    for zone, x, covers in ZONES:
        mesh_id = len(meshes) + 1
        # Keep the target translucent so an opaque target prepass cannot hide
        # rear glass and accidentally make unconditionally early lines pass.
        meshes.append(panel(mesh_id, (x - .23, 1.16, x + .23, 2.19), 0))
        elements.append(dict(mesh_id=mesh_id, guid=f"{zone}-wall", type="IfcWall",
                             color=dict(r=150, g=150, b=150, a=64)))
        for layer, (z, alpha) in enumerate(((-1.9, 255), *covers)):
            mesh_id = len(meshes) + 1
            # Use a tall triangle whose sloping edge stays outside the contour
            # measurement region. Match clear and covered background colors.
            meshes.append(dict(mesh_id=mesh_id,
                               coordinates=[x - .39, -z, -8, x + .39, -z, -8,
                                            x + .39, -z, 160], indices=[0, 1, 2]))
            elements.append(dict(mesh_id=mesh_id, guid=f"{zone}-panel-{layer}", type="IfcRoof",
                                 color=dict(r=180, g=180, b=180, a=alpha)))
    write_json(path, dict(schema_version="1.1.0", meshes=meshes, elements=elements))


def sequence_plan():
    return dict(schemaVersion=1, frames=max(FRAMES.values()), sampleFrames=list(FRAMES.values()), events=[
        {"frame": 1, "orthographic": True, "bimAnnotations": {}},
        {"frame": 5, "bimAnnotations": {"technicalLines": False}},
        {"frame": 9, "bimAnnotations": {"technicalLines": True}},
        {"frame": 13, "bimAnnotations": {"hiddenLines": True}},
        {"frame": 17, "bimAnnotations": {}},
    ])


def reference_sequence_plan():
    plan = sequence_plan()
    probes = [{"frame": frame, "depthProbe": CLEAR_PIXEL if label == "clear-depth-control" else ROOF_PIXEL}
              for label, frame in REFERENCE_FRAMES.items()]
    plan.update(frames=max(REFERENCE_FRAMES.values()), sampleFrames=list(REFERENCE_FRAMES.values()),
                events=sorted([*plan["events"], *probes], key=lambda event: event["frame"]))
    return plan


def read_capture(image, frame, technique, mode, model):
    sample = read_scene_capture(image, frame, technique, extent=(WIDTH, HEIGHT))
    metadata, state = sample["metadata"], sample["state"]
    require(mode == "exr" or metadata["displayMode"] == (8 if mode == "overview" else 0),
            f"Wrong display mode: {image}")
    require(state["msaaSamples"] == 1 and not state["taa"]["enabled"], f"Wrong renderer settings: {image}")
    require(Path(state["scene"]["auxiliary"]).resolve() == model and
            state["scene"]["auxiliaryObjectCount"] >= sum(2 + len(covers) for _, _, covers in ZONES),
            f"Incomplete BIM fixture: {image}")
    require(not state["oit"]["overflowed"], f"OIT overflow invalidates the occlusion control: {image}")
    active = {entry["name"] for entry in state["passes"] if entry["active"]}
    require({"OitClear", "OitResolve"} <= active, f"Missing transparent passes: {image}")
    return sample


def capture_command(renderer, model, sequence, screenshot, technique, mode):
    lighting = (["--path-spp", "4", "--path-samples", str(REFERENCE_SAMPLES), "--path-bounces", "2",
                 "--path-seed", "23"] if technique in REFERENCE_BACKENDS else ["--no-ray-query"])
    return [str(renderer), "--model", str(model), "--import-scale", "1", "--hidden", "--no-ui",
               "--validation", "--width", str(WIDTH), "--height", str(HEIGHT), "--msaa", "1", "--no-taa",
               "--no-bloom", "--no-ddgi", *lighting, "--render-technique", technique,
               "--display-mode", "lit" if mode == "exr" else mode,
               "--camera-position", "0", "1.675", "8", "--camera-target", "0", "1.675", "0",
               "--camera-fov", "45", "--tone-map", "neutral", "--exposure", "1", "--sky", "plain",
               "--sky-horizon", ".15", ".15", ".15", "--directional-intensity", "4",
               "--directional-direction", "-.2", "-.25", "-1", "--environment-intensity", ".5",
               "--bounce-intensity", ".25", "--fixed-dt", ".016666667", "--capture-sequence", str(sequence),
               "--screenshot", str(screenshot), "--screenshot-viewport"]


def record(renderer, output, model, sequence, technique, mode, report, generate_only):
    folder = output / f"{technique}-{mode}"
    folder.mkdir()
    extension = "exr" if mode == "exr" else "png"
    screenshot, log = folder / f"lines.{extension}", folder / "renderer.log"
    command = capture_command(renderer, model, sequence, screenshot, technique, mode)
    row = dict(technique=technique, displayMode=mode, command=command, log=str(log), captures=[])
    report["runs"].append(row)
    write_json(folder / "command.json", command)
    if generate_only:
        return {}
    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=renderer.parent,
                                 env=dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer"),
                                 stdout=stream, stderr=subprocess.STDOUT, timeout=180,
                                 creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    row["exitCode"] = process.returncode
    text = log.read_text(encoding="utf-8", errors="replace")
    require(process.returncode == 0 and not validation_log_error(text), f"Vulkan capture failed: {log}")
    require('Insert instance layer "VK_LAYER_KHRONOS_validation"' in text, f"Missing validation layer: {log}")
    images, camera = {}, None
    for label, frame in FRAMES.items():
        image = screenshot if frame == max(FRAMES.values()) else folder / f"lines.frame-{frame:04}.{extension}"
        sample = read_capture(image, frame, technique, mode, model)
        current_camera = sample["state"]["camera"]["unjitteredViewProjColumns"]
        if camera is None:
            camera = current_camera
        require(current_camera == camera and [column[3] for column in camera] == [0, 0, 0, 1]
                and abs(camera[0][0] - .625) < 1e-5 and abs(camera[1][1] - 5 / 6) < 1e-5,
                f"Unexpected Technical measurement camera: {image}")
        images[label] = sample["pixels"]
        row["captures"].append(dict(kind=label, frame=frame, image=str(image),
                                    revision=sample["state"]["build"]["revision"],
                                    decodedSha256=sample["decodedSha256"]))
    return images


def inspect(images, technique, mode):
    import numpy as np

    off = images["off"]
    errors = []
    if mode == "exr":
        require(float(off.max()) > .01, f"{technique}: empty scene-linear control")
        raw = {}
        for label in ("no-depth", *DEPTH_STYLES, "off-again"):
            delta = np.max(np.abs(images[label] - off), axis=2)
            raw[label] = dict(changedPixels=int(np.count_nonzero(delta)),
                              pixelsAboveLimit=int(np.count_nonzero(delta > EXR_MAX_LINEAR_DELTA)),
                              maxLinearDelta=float(delta.max()))
            if raw[label]["pixelsAboveLimit"]:
                errors.append(f"{label} contour changed the scene-linear image")
        return {"sceneLinearFrames": raw, "maxAllowedLinearDelta": EXR_MAX_LINEAR_DELTA}, errors

    if not np.array_equal(off, images["off-again"]):
        errors.append("disabling elevation contours left stale pixels")

    overview = mode == "overview"
    if overview:
        left, top, right, bottom = OVERVIEW_LIT
        viewport = np.s_[top:bottom, left:right]
    else:
        viewport = np.s_[:, :]
    counts = contour_coverage(images, viewport)
    minimum = 8 if overview else 32
    no_depth = counts["no-depth"]
    for name, pixels in no_depth.items():
        if pixels["visiblePixels"] < max(minimum, .6 * no_depth["clear"]["visiblePixels"]):
            errors.append(f"no-depth contour disappeared in the {name} control")
    for label in DEPTH_STYLES:
        depth = counts[label]
        if depth["clear"]["visiblePixels"] < minimum:
            errors.append(f"clear {label} contour disappeared")
        if depth["rear"]["visiblePixels"] < max(minimum, .65 * depth["clear"]["visiblePixels"]):
            errors.append(f"rear transparent geometry attenuated the {label} contour")
        if depth["opaque"]["changedPixels"]:
            errors.append(f"{label} contour leaked through opaque geometry")
        if depth["front"]["visiblePixels"]:
            errors.append(f"{label} contour escaped the nearly opaque front glass")

    diagnostics = {}
    if overview:
        outside = np.ones((HEIGHT, WIDTH), dtype=bool)
        outside[viewport] = False
        if not np.array_equal(images["no-depth"][outside], off[outside]):
            errors.append("no-depth Technical changed pixels outside the Overview Lit tile")
        for name, left, right in (("transparency", .03, .33), ("revealage", .35, .65)):
            pane = np.s_[round(.51 * HEIGHT):round(.72 * HEIGHT), round(left * WIDTH):round(right * WIDTH)]
            diagnostics[name] = {}
            for label in DEPTH_STYLES:
                changed = int(np.count_nonzero(np.any(images[label][pane] != off[pane], axis=2)))
                diagnostics[name][label] = changed
                if changed:
                    errors.append(f"{label} changed the Overview {name} tile")
    return {"interiorPixels": counts, "sortedDepth": True, "diagnosticPixelsChanged": diagnostics}, errors


def contour_coverage(images, viewport):
    import numpy as np

    background = images["off"][viewport].astype(np.int16)
    height, width = background.shape[:2]
    rows = slice(round(.19 * height), round(.81 * height))
    margin = round(.0375 * width)
    counts = {}
    for label in ("no-depth", *DEPTH_STYLES):
        delta = np.max(np.abs(images[label][viewport].astype(np.int16) - background), axis=2)
        counts[label] = {}
        for index, (name, _, _) in enumerate(ZONES):
            columns = slice(index * width // 4 + margin, (index + 1) * width // 4 - margin)
            patch = delta[rows, columns]
            counts[label][name] = dict(visiblePixels=int(np.count_nonzero(patch > 8)),
                                       changedPixels=int(np.count_nonzero(patch)))
    return counts


def reference_checkpoint(image, frame, label, model, technique, expected_revision):
    pixels, state = read_annotation_capture(image, technique, extent=(WIDTH, HEIGHT), mode="lit")
    scene = state["scene"]
    build = state["build"]
    require(build["configuration"] == "Release" and
            (not expected_revision or build["revision"] == expected_revision), f"Wrong renderer build in {image}")
    require(Path(scene["auxiliary"]).resolve() == model and scene["auxiliaryObjectCount"] >= 13
            and not scene["primary"] and state["msaaSamples"] == 1 and not state["taa"]["enabled"]
            and not state["bim"]["floorPlan"]["requested"], f"Wrong BIM viewport configuration in {image}")
    projection = state["camera"]["unjitteredViewProjColumns"]
    require([column[3] for column in projection] == [0, 0, 0, 1]
            and abs(projection[0][0] - .625) < 1e-5 and abs(projection[1][1] - 5 / 6) < 1e-5,
            f"Wrong orthographic projection in {image}")
    probe = state["depthProbe"]
    clear = label == "clear-depth-control"
    expected_depth = (-1.9 if clear else 1.5) * projection[2][2] + projection[3][2]
    require(probe["pixel"] == (CLEAR_PIXEL if clear else ROOF_PIXEL) and probe["opaque"] is not None
            and abs(probe["opaque"] - expected_depth) < 2e-6,
            f"Expected the opaque roof or clear lane backdrop in {image}: {probe}")
    checkpoint = dict(kind=label, frame=frame, image=str(image), build=build, projection=projection,
                      opaqueDepth=probe, decodedSha256=hashlib.sha256(pixels.tobytes()).hexdigest())
    if technique in REFERENCE_BACKENDS:
        path = state["referencePath"]
        require(path["display"] == "beauty", f"Expected reference Beauty display in {image}: {path}")
        checkpoint["reference"] = {key: path[key] for key in ("backend", "attemptedSamples", "historyResets")}
    return pixels, checkpoint


def record_reference_elevation(args, output, model, sequence, technique, mode, report, validation_library):
    folder = output / f"{technique}-{mode}"
    folder.mkdir()
    extension = "exr" if mode == "exr" else "png"
    screenshot, log = folder / f"lines.{extension}", folder / "renderer.log"
    command = capture_command(args.renderer, model, sequence, screenshot, technique, mode)
    command.extend(("--asset-cache-dir", str(folder / "cache")))
    row = dict(technique=technique, displayMode=mode, command=command, log=str(log), captures={})
    report["runs"].append(row)
    write_json(folder / "command.json", command)
    if args.generate_only:
        return {}, row
    env = validation_environment({**os.environ, "VK_LOADER_LAYERS_DISABLE": "~implicit~"}, layer_dir=args.layer_dir,
                                 settings_dir=folder, force_layer=True)
    write_validation_settings(folder)
    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=args.renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                 timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    row["exitCode"] = process.returncode
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(process.returncode == 0 and not validation_log_error(messages), f"Vulkan capture failed: {log}")
    verify_layers(messages, validation_library, None)
    row["syncValidationReports"] = require_sync_validation(messages)

    images = {}
    for label, frame in REFERENCE_FRAMES.items():
        image = screenshot if frame == max(REFERENCE_FRAMES.values()) else folder / f"lines.frame-{frame:04}.{extension}"
        images[label], checkpoint = reference_checkpoint(image, frame, label, model, technique, args.expected_revision)
        row["captures"][label] = checkpoint
        baseline = row["captures"]["off"]
        require(all(checkpoint.get(key) == baseline.get(key) for key in ("build", "projection", "reference")),
                f"Elevation style changed the renderer, camera or reference accumulation in {image}")
    return images, row


def inspect_reference_elevation(images, technique):
    import numpy as np

    counts = contour_coverage(images, np.s_[:, :])
    for label in ("off-again", "clear-depth-control"):
        require(np.array_equal(images[label], images["off"]), f"{technique}: disabling contours left stale pixels")
    for zone in ("clear", "opaque"):
        require(counts["no-depth"][zone]["visiblePixels"] >= 32,
                f"{technique}: missing no-depth Technical contours in the {zone} lane: {counts}")
    for label in DEPTH_STYLES:
        require(counts[label]["clear"]["visiblePixels"] >= 32 and counts[label]["opaque"]["changedPixels"] == 0,
                f"{technique}: missing exposed {label} contours or visible contours behind the opaque roof: {counts}")
    return counts


def run_reference_elevation(args, output, model, sequence, report):
    validation_library = None
    if not args.generate_only:
        validation_library, report["validationLayer"] = layer_files(args.layer_dir, VALIDATION)
    for technique in ("forward-raster", *REFERENCE_BACKENDS):
        png, preview = record_reference_elevation(args, output, model, sequence, technique, "lit", report,
                                                 validation_library)
        if technique in REFERENCE_BACKENDS:
            exr, raw = record_reference_elevation(args, output, model, sequence, technique, "exr", report,
                                                 validation_library)
        if args.generate_only:
            continue
        if technique == "forward-raster":
            # Keep the existing raster glass ordering checks as the positive control.
            checks, failures = inspect(png, technique, "lit")
            require(not failures, f"{technique}: {failures}")
        else:
            require(float(exr["off"].max()) > .01, f"{technique}: empty raw reference")
            for label, pixels in exr.items():
                require(pixels.tobytes() == exr["off"].tobytes(),
                        f"{technique}: {label} changed raw scene-linear radiance")
                require(all(preview["captures"][label][key] == raw["captures"][label][key]
                            for key in ("build", "projection", "reference", "opaqueDepth")),
                        f"{technique}: PNG and EXR facts differ at {label}")
            checks = {"interiorPixels": inspect_reference_elevation(png, technique), "sceneLinearFramesExact": len(exr)}
        report["checks"][f"{technique}-lit"] = checks
        print(technique, "lit", checks, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true", help="Make a fresh run directory beneath the output.")
    parser.add_argument("--reference-elevation", action="store_true",
                        help="Check all elevation styles against both ray-traced backends and a Forward control")
    parser.add_argument("--layer-dir", type=Path, help="Pinned Khronos validation manifest directory for reference testing")
    parser.add_argument("--expected-revision", help="Require an exact native build revision in reference captures")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_BIM_FLOOR_PLAN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1 to run GPU captures")
        return 77
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    renderer, output = args.renderer.resolve(), args.output.resolve()
    args.renderer = renderer
    if args.reference_elevation and not args.generate_only:
        if not args.layer_dir:
            parser.error("--reference-elevation requires --layer-dir")
        args.layer_dir = args.layer_dir.resolve(strict=True)
    if args.managed_output:
        output.mkdir(parents=True, exist_ok=True)
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    else:
        output.mkdir(parents=True)
    model, sequence = output / "technical-lines-and-transparent-roof.bim", output / "events.json"
    fixture(model)
    write_json(sequence, reference_sequence_plan() if args.reference_elevation else sequence_plan())
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = dict(passed=False, generatedOnly=args.generate_only, runs=[], checks={}, failures=[])
    if not args.generate_only:
        report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    report["fixtureSha256"] = hashlib.sha256(model.read_bytes()).hexdigest()
    report["sequenceSha256"] = hashlib.sha256(sequence.read_bytes()).hexdigest()
    try:
        if args.reference_elevation:
            run_reference_elevation(args, output, model, sequence, report)
        else:
            for technique in TECHNIQUES:
                for mode in MODES:
                    images = record(renderer, output, model, sequence, technique, mode, report, args.generate_only)
                    if not args.generate_only:
                        checks, failures = inspect(images, technique, mode)
                        report["checks"][f"{technique}-{mode}"] = checks
                        report["failures"].extend(f"{technique}/{mode}: {failure}" for failure in failures)
                        print(technique, mode, checks, flush=True)
        if not args.generate_only:
            require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["rendererSha256"], "Renderer changed")
            require(not report["failures"], "\n".join(report["failures"]))
            report["passed"] = True
    finally:
        write_json(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

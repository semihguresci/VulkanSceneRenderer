"""Compare BIM annotation routes in raster and reference captures."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from bim_floor_plan_runtime_regression import OVERVIEW_EXTENT, overview_panel_slice, panel
from display_capture_test_support import emitter_fixture, validation_log_error
from physics_auxiliary_regression import cube


WIDTH, HEIGHT = 320, 240
TECHNIQUES = ("deferred-raster", "forward-raster")
REFERENCE_BACKENDS = {"path-tracing": "inline-ray-query", "ray-tracing": "vulkan-ray-tracing-pipeline"}
REFERENCE_SAMPLES = 8
FRAMES = {
    "off": 4, "issue-pin": 5, "clash-marker": 6, "section-visual": 7,
    "cap-fill": 8, "cap-hatching": 9, "section-markers": 10, "hidden-lines": 11,
    "bim-hover": 12, "mesh-hover": 13, "off-again": 14,
}
TECHNICAL_FRAMES = {"technical-depth": 15, "technical-no-depth": 16, "technical-off": 17}
TECHNICAL_PREVIEWS = ("technical-depth", "technical-no-depth")
PIN_DEPTH_ZONES = (
    ("clear", -1.2, (), 0),
    ("behind", -.4, (-1.5, -1.2), 166),
    ("front", .4, (1.2, 1.5), 166),
    ("opaque", 1.2, (1.5,), 255),
)
PIN_DEPTH_STAGES = ("off", *(zone[0] for zone in PIN_DEPTH_ZONES), "off-again")
PIN_HEIGHT = 1.2
HOVER_DEPTH_STAGES = (*PIN_DEPTH_STAGES[:-1], "front-pick", "opaque-pick", "off-again")
HOVER_CAMERA_HEIGHT = 1.2
CAP_STAGES = {"off": {}, "fill": {"capFill": True}, "hatch": {"capHatch": True},
              "both": {"capFill": True, "capHatch": True}, "off-again": {}}
CAP_PLANE = {"rear-cut": [0, 0, -1, .15], "front-cut": [0, 0, 1, -.15]}
GRID_STAGES = {"off": {}, "grid": {"sectionVisual": True}, "off-again": {}}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def fixtures(folder):
    mesh = folder / "hover.gltf"
    asset = emitter_fixture(mesh, {
        "emissiveFactor": [.45, .45, .45],
        "extensions": {"KHR_materials_emissive_strength": {"emissiveStrength": 1}},
        "pbrMetallicRoughness": {"baseColorFactor": [.5, .5, .5, 1]},
    })
    asset["nodes"][0].update(translation=[1.65, 1, -.3], scale=[.5, .7, 1])
    mesh.write_text(json.dumps(asset), encoding="utf-8")

    bim = folder / "annotations.bim"
    points, _, indices = cube()
    meshes, elements = [], []
    boxes = [((-1.2, 1., 0.), (1.2, 1.5, 1.6)),
             ((-.35, .9, -.35), (1.2, 1.5, 1.6)),
             # Entirely behind the clipped left wall from the fixed camera.
             # Only the no-depth Technical route should show its wireframe.
             ((-1.35, 1., -1.3), (.62, .62, .35))]
    for index, (center, size) in enumerate(boxes):
        points_world = [(size[0] * x + center[0], size[1] * y + center[1], size[2] * z + center[2])
                        for x, y, z in points]
        # DotBIM has Z up and Y forward. Author coordinates in its native axes.
        coordinates = [component for x, y, z in points_world for component in (x, -z, y)]
        meshes.append(dict(mesh_id=index, coordinates=coordinates, indices=indices))
        elements.append(dict(mesh_id=index, guid=f"wall-{index}", type="IfcWall",
                             color=dict(r=160, g=160, b=160, a=255)))
    bim.write_text(json.dumps(dict(schema_version="1.1.0", meshes=meshes, elements=elements)), encoding="utf-8")
    return mesh, bim


def pin_depth_fixture(path, *, opaque_only=False):
    meshes, elements = [], []
    for label, x, depths, alpha in PIN_DEPTH_ZONES:
        for z in depths:
            mesh_id = len(meshes) + 1
            # The octahedral pin extends 0.35 units either side of its center.
            # Keep all wire tips covered without touching either adjacent zone.
            meshes.append(panel(mesh_id, (x - .385, PIN_HEIGHT - .40, x + .385, PIN_HEIGHT + .40), z))
            elements.append(dict(mesh_id=mesh_id, guid=f"{label}-{mesh_id}", type="IfcRoof",
                                 color=dict(r=180, g=180, b=180, a=255 if opaque_only else alpha)))
    path.write_text(json.dumps(dict(schema_version="1.1.0", meshes=meshes, elements=elements), indent=2) + "\n",
                    encoding="utf-8")


def pin_depth_sequence(path, techniques, stages, *, marker="issue-pin"):
    frames = {}
    events = [{"frame": 2, "orthographic": True}]
    require(marker in ("issue-pin", "clash-marker"), f"Unknown pin depth marker: {marker}")
    annotations = {
        label: {"clash": {"objects": [0, 1], "position": [x, PIN_HEIGHT, 0]}}
        if marker == "clash-marker" else {"issuePin": [x, PIN_HEIGHT, 0]}
        for label, x, _, _ in PIN_DEPTH_ZONES
    }
    active_technique = techniques[0]
    for technique in techniques:
        for stage in stages:
            frame = (len(frames) + 1) * 4
            frames[f"{technique}/{stage}"] = frame
            event = {"frame": frame - 1, "bimAnnotations": annotations.get(stage, {})}
            if technique != active_technique:
                event["technique"] = technique
                active_technique = technique
            events.append(event)
    path.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()),
                                    events=events), indent=2) + "\n", encoding="utf-8")
    return frames


def hover_depth_fixture(path):
    meshes, elements = [], []

    def add(name, kind, bounds, z, alpha, gray=180):
        mesh_id = len(meshes) + 1
        meshes.append(panel(mesh_id, bounds, z))
        elements.append(dict(mesh_id=mesh_id, guid=name, type=kind, color=dict(r=gray, g=gray, b=gray, a=alpha)))

    for zone, x, depths, alpha in PIN_DEPTH_ZONES:
        # A pickable translucent target leaves the rear glass visible within
        # its triangle edges on both native and shader-based wireframe routes.
        add(f"{zone}-target", "IfcWall", (x - .24, .55, x + .24, 1.90), 0, 64)
        lower_bounds = (x - .33, .45, x + .33, 1.10)
        if zone == "clear":
            # Match the brightness of the surface behind the hovered target
            # in the rear-glass lane without adding another OIT layer here.
            add("clear-backdrop", "IfcRoof", lower_bounds, -1.5, 255, gray=204)
        for index, depth in enumerate(depths):
            # Leave an exposed pick region above the roof while fully covering
            # the target's measured lower edges.
            add(f"{zone}-roof-{index}", "IfcRoof", lower_bounds, depth, alpha)
    path.write_text(json.dumps(dict(schema_version="1.1.0", meshes=meshes, elements=elements), indent=2) + "\n",
                    encoding="utf-8")


def hover_depth_sequence(path, techniques, stages):
    frames, probes = {}, {}
    events = [{"frame": 1, "orthographic": True}]
    # The fixed orthographic width of 3.2 places the four centers at x=64,
    # 192, 320 and 448. y=128 is exposed, y=248 is inside the partial cover.
    pointer = {"off": ([5, 5], None), "off-again": ([5, 5], None),
               "clear": ([64, 128], "clear-target"), "behind": ([192, 248], "behind-target"),
               "front": ([320, 128], "front-target"), "opaque": ([448, 128], "opaque-target"),
               "front-pick": ([320, 248], "front-roof-1"), "opaque-pick": ([448, 248], "opaque-roof-0"),
               "error-off": ([5, 5], None), "error-hover": ([64, 128], "clear-target"),
               "beauty-restored": ([64, 128], "clear-target"), "final-off": ([5, 5], None)}
    reference_display = {"error-off": "standard-error", "beauty-restored": "beauty"}
    active_technique = techniques[0]
    for technique in techniques:
        for stage in stages:
            frame = (len(frames) + 1) * 4
            label = f"{technique}/{stage}"
            frames[label] = frame
            pixel, guid = pointer[stage]
            probes[label] = (pixel, guid)
            # The renderer consumes the pointer after submitting a frame.
            if technique != active_technique:
                events.append({"frame": frame - 2, "technique": technique})
                active_technique = technique
            hover = {"frame": frame - 1, "viewportPointer": {"action": "hover", "pixel": pixel}}
            if stage in reference_display:
                hover["referenceDisplay"] = reference_display[stage]
            events.extend([hover, {"frame": frame, "depthProbe": pixel}])
    path.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()),
                                    events=events), indent=2) + "\n", encoding="utf-8")
    return frames, probes


def section_cap_fixture(path):
    meshes, elements = [], []

    def add(name, kind, mesh, alpha, gray):
        meshes.append(mesh)
        color = dict(r=gray, g=gray, b=gray, a=alpha)
        elements.append(dict(mesh_id=mesh["mesh_id"], guid=name, type=kind, color=color))

    for zone, x, _, _ in PIN_DEPTH_ZONES:
        # Four lateral faces intersect either half-space in the same closed
        # contour. The observer-facing opening keeps the front-cut cap visible.
        ymin, ymax, w = .65, 1.35, .28
        rim = [(x - w, ymin), (x + w, ymin), (x + w, ymax), (x - w, ymax)]
        coords = [value for z in (-.65, .65) for dx, dy in rim for value in (dx, -z, dy)]
        indices = [0, 2, 1, 0, 3, 2]
        for i in range(4):
            j = (i + 1) % 4
            indices.extend((i, j, j + 4, i, j + 4, i + 4))
        add(f"{zone}-wall", "IfcWall", dict(mesh_id=len(meshes), coordinates=coords, indices=indices), 255, 185)
        layers = {"behind": (-.10, -.25), "front": (.32, .48), "opaque": (.45,)}.get(zone, ())
        alpha = {"behind": 250, "front": 166, "opaque": 255}.get(zone, 255)
        for i, z in enumerate(layers):
            bounds = (x - w - .03, ymin - .03, x + w + .03, ymax + .03)
            add(f"{zone}-cover-{i}", "IfcRoof", panel(len(meshes), bounds, z), alpha, 185)
    path.write_text(json.dumps(dict(schema_version="1.1.0", meshes=meshes, elements=elements), indent=2) + "\n",
                    encoding="utf-8")


def section_cap_sequence(path, cuts, stages=CAP_STAGES):
    frames, events = {}, [{"frame": 1, "orthographic": True}]
    for technique in TECHNIQUES:
        for cut in cuts:
            for stage, flags in stages.items():
                frame = (len(frames) + 1) * 3 + 3
                frames[f"{technique}/{cut}/{stage}"] = frame
                event = {"frame": frame - 2, "bimAnnotations": flags}
                if stage == "off":
                    event.update(technique=technique, sectionPlane=CAP_PLANE[cut])
                events.append(event)
    path.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()),
                                    events=events), indent=2) + "\n", encoding="utf-8")
    return frames


def sequence_plan(frames):
    snapshots = {
        "off": {}, "issue-pin": {"issuePin": [-1.8, 2.45, -.25]},
        "clash-marker": {"clash": {"objects": [0, 1], "position": [1.8, 2.45, -.25]}},
        "section-visual": {"sectionVisual": True}, "cap-fill": {"capFill": True},
        "cap-hatching": {"capHatch": True}, "section-markers": {"sectionMarkers": True},
        "hidden-lines": {"hiddenLines": True}, "bim-hover": {},
    }
    if "technical-depth" in frames:
        snapshots.update({"technical-depth": {"technicalLines": True},
                          "technical-no-depth": {"technicalLines": False}, "technical-off": {}})
    events = {frames[name]: {"frame": frames[name], "bimAnnotations": state} for name, state in snapshots.items()}
    # Hold the real section plane fixed for all preview and raw captures. Hover
    # is resolved against the completed frame and affects the following draw.
    events[1] = {"frame": 1, "sectionPlane": [0, 0, -1, .15], "bimAnnotations": {},
                 "viewportPointer": {"action": "select", "pixel": [4, 4]}}
    for frame, pixel in ((11, [114, 120]), (12, [217, 120]), (13, [4, 4])):
        events.setdefault(frame, {"frame": frame})["viewportPointer"] = {"action": "hover", "pixel": pixel}
    return dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()),
                events=[events[frame] for frame in sorted(events)])


def read_capture(path, technique, *, extent=(WIDTH, HEIGHT), mode=None):
    import cv2
    import numpy as np
    from PIL import Image

    metadata = json.loads(Path(f"{path}.capture.json").read_bytes())
    state = json.loads(path.with_suffix(".telemetry.json").read_bytes())
    width, height = extent
    require((metadata["width"], metadata["height"], metadata["includesUi"]) == (width, height, False) and
            state["technique"] == technique and state["validationEnabled"], f"Wrong capture state for {path}")
    backend = REFERENCE_BACKENDS.get(technique)
    if backend:
        reference, receipt = state["referencePath"], metadata["referencePath"]
        require(reference["active"] and reference["backend"] == receipt["backend"] == backend and
                reference["attemptedSamples"] == receipt["attemptedSamplesPerPixel"] == REFERENCE_SAMPLES and
                reference["historyResets"] == receipt["historyResets"] and
                reference["unsupportedSamples"] == receipt["unsupportedSamples"] ==
                reference["rejectedSamples"] == receipt["rejectedSamples"] == 0,
                f"Unexpected reference backend or sample state for {path}: {reference}")
    if path.suffix == ".exr":
        expected_source = "path-trace-mean" if backend else "raster-scene-composite"
        require(metadata["source"] == expected_source and metadata["colorSpace"] == "linear-sRGB" and
                not metadata["exposureApplied"] and not metadata["toneMappingApplied"], f"Wrong EXR metadata for {path}")
        bgr = cv2.imdecode(np.frombuffer(path.read_bytes(), dtype=np.uint8), cv2.IMREAD_UNCHANGED)
        require(bgr is not None and bgr.shape == (height, width, 3) and bgr.dtype == np.float32 and
                np.isfinite(bgr).all(), f"Invalid scene-linear radiance {path}")
        return bgr[:, :, ::-1], state
    require(metadata["source"] == "viewport"
            and (mode is None or metadata["displayMode"] == (8 if mode == "overview" else 0)),
            f"Wrong viewport capture route for {path}")
    with Image.open(path) as image:
        require(image.format == "PNG" and image.size == extent, f"Wrong viewport image {path}")
        return np.asarray(image.convert("RGB")), state


def record(renderer, output, model, bim, sequence, frames, technique, extension, report, generate_only, *,
           mode="lit", ordering=None, probes=None, samples=1, overlay_only_stages=None, reference_hover=False,
           screen_reflections=None, editor_overlay=None):
    reference = technique in REFERENCE_BACKENDS
    name = f"{ordering}-ordering-{mode}-{extension}" if ordering else f"{technique}-{extension}"
    if overlay_only_stages is not None:
        name += "-opaque-only"
    if screen_reflections is not None:
        name += f"-ssr-{screen_reflections}"
    if editor_overlay:
        name += f"-editor-{editor_overlay}-{samples}x"
    screenshot = output / f"{name}.{extension}"
    log = output / f"{name}.log"
    extent = OVERVIEW_EXTENT if (ordering or reference) and model is None else (WIDTH, HEIGHT)
    width, height = extent
    camera_height = str({"issue-pin": PIN_HEIGHT, "clash-marker": PIN_HEIGHT,
                         "bim-hover": HOVER_CAMERA_HEIGHT}.get(ordering, HOVER_CAMERA_HEIGHT if reference_hover else 1))
    model_args = ["--model", str(bim)] if model is None else ["--model", str(model), "--bim-model", str(bim)]
    command = [str(renderer), *model_args, "--import-scale", "1",
               "--hidden", "--no-ui", "--validation", "--width", str(width), "--height", str(height),
               "--msaa", str(samples), "--no-taa", "--no-bloom", "--render-technique", technique,
               "--display-mode", mode, "--camera-position", "0", camera_height, "8", "--camera-target", "0", camera_height, "0",
               "--camera-fov", "45", "--sky", "plain", "--sky-horizon", "0", "0", "0",
               "--exposure", "1", "--directional-intensity", "2", "--directional-direction", "-.3", "-.2", "-1",
               "--environment-intensity", "0", "--bounce-intensity", ".2", "--fixed-dt", ".016666667",
               "--screenshot-viewport", "--capture-sequence", str(sequence), "--screenshot", str(screenshot)]
    if ordering:
        command += ["--no-ddgi", "--no-ray-query", "--tone-map", "neutral"]
    if screen_reflections is not None:
        command += ["--no-ddgi", "--no-ray-query", "--screen-reflections", screen_reflections,
                    "--no-screen-reflections-history"]
    if reference:
        command += ["--no-ddgi", "--tone-map", "neutral", "--path-spp", "4", "--path-samples", str(REFERENCE_SAMPLES),
                    "--path-bounces", "2", "--path-seed", "23"]
    if reference_hover or editor_overlay:
        command.remove("--no-ui")
        command += ["--editor-layout", str(output / f"{name}.ini"),
                    "--review-recovery-dir", str(output / f"{name}-recovery")]
    row = dict(technique=technique, mode=mode, format=extension, command=command, log=str(log), captures=[])
    if editor_overlay:
        row["msaaSamples"] = samples
    report["runs"].append(row)
    if generate_only:
        return {}
    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=renderer.parent, env=dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output)),
                                 stdout=stream, stderr=subprocess.STDOUT, timeout=480 if reference else 150,
                                 creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    row["exitCode"] = process.returncode
    text = log.read_text(encoding="utf-8", errors="replace")
    require(process.returncode == 0 and not validation_log_error(text), f"Vulkan capture failed: {log}")
    if os.environ.get("VK_LOADER_DEBUG") == "layer":
        require('Insert instance layer "VK_LAYER_KHRONOS_validation"' in text, f"Missing validation layer: {log}")
    images = {}
    projection = None
    history_resets = None
    expected_objects = 5 if model is None and screen_reflections is None else 3
    if probes:
        expected_objects = 10
    for kind, frame in frames.items():
        image = screenshot if frame == max(frames.values()) else output / f"{name}.frame-{frame:04}.{extension}"
        active_technique = kind.split("/", 1)[0] if ordering else technique
        capture_mode = mode if (ordering or reference or screen_reflections is not None) and not reference_hover else None
        pixels, state = read_capture(image, active_technique, extent=extent, mode=capture_mode)
        require(state["msaaSamples"] == samples, f"Expected {samples}x MSAA in {image}")
        require(Path(state["scene"]["auxiliary"]).resolve() == bim
                and state["scene"]["auxiliaryObjectCount"] >= expected_objects,
                f"Incomplete fixture in {image}")
        if ordering:
            current = state["camera"]["unjitteredViewProjColumns"]
            if projection is None:
                projection = current
            active_passes = {row["name"] for row in state["passes"] if row["active"]}
            expected_oit = overlay_only_stages is None or kind.rsplit("/", 1)[-1] in overlay_only_stages
            oit_passes = {"OitClear", "OitResolve"}
            require(current == projection and (model is not None or [column[3] for column in current] == [0, 0, 0, 1])
                    and oit_passes & active_passes == (oit_passes if expected_oit else set())
                    and not state["oit"]["overflowed"],
                    f"Unexpected camera or OIT routing in {image}: active passes {sorted(active_passes)}")
        images[kind] = pixels
        sample = dict(kind=kind, frame=frame, technique=active_technique, image=str(image),
                      revision=state["build"]["revision"], decodedSha256=hashlib.sha256(pixels.tobytes()).hexdigest())
        if screen_reflections is not None:
            active_passes = {entry["name"] for entry in state["passes"] if entry["active"]}
            reflection = state.get("screenReflections") or {}
            confidence = screen_reflections == "confidence"
            require(("ScreenReflections" in active_passes) == confidence and
                    "SceneRefractionSnapshot" not in active_passes and
                    bool(reflection.get("active")) == confidence and
                    (not confidence or (reflection["mode"] == 3 and reflection["recordedSamples"] > 0
                                        and not reflection["historyAvailable"])),
                    f"Unexpected {screen_reflections} SSR route in {image}: {reflection}")
            sample["screenReflections"] = reflection
            if editor_overlay:
                oit_passes = {"OitClear", "OitResolve"}
                expected_oit = samples == 4 and (editor_overlay == "wireframe" or kind in ("vertices", "normals"))
                require(oit_passes & active_passes == (oit_passes if expected_oit else set()) and
                        not state["oit"]["overflowed"] and
                        (not confidence or reflection["recordedSamples"] == samples),
                        f"Unexpected {samples}x editor {editor_overlay} composition in {image}: {sorted(active_passes)}")
                sample["oitActive"] = expected_oit
        if reference:
            current = state["camera"]["unjitteredViewProjColumns"]
            path = state["referencePath"]
            if projection is None:
                projection, history_resets = current, path["historyResets"]
                row["cameraProjection"] = projection
            require(current == projection and [column[3] for column in current] == [0, 0, 0, 1] and
                    path["historyResets"] == history_resets, f"Annotation changed the camera or accumulation in {image}")
            sample["referencePath"] = {key: path[key] for key in ("backend", "attemptedSamples", "historyResets")}
            if reference_hover:
                expected_display = "standard-error" if kind.rsplit("/", 1)[-1].startswith("error-") else "beauty"
                sample["referencePath"]["display"] = path["display"]
                sample["selectedBimObjectIndex"] = state["gui"]["selectedBimObjectIndex"]
                require(path["display"] == expected_display and sample["selectedBimObjectIndex"] == -1,
                        f"{kind}: incorrect reference display or hover changed selection: {sample}")
        if ordering:
            sample["oitActive"] = expected_oit
        if ordering == "mesh-hover":
            sample["selectedMeshNodeId"] = state["gui"]["selectedMeshNodeId"]
        if probes:
            probe = state["depthProbe"]
            sample["depthProbe"] = probe
            pixel, expected_guid = probes[kind]
            hit = probe["sceneInteraction"]["bim"]
            require(probe["pixel"] == pixel and probe["sceneInteraction"]["rawGpuId"] is not None
                    and (hit["guid"] if hit else None) == expected_guid, f"{kind}: unexpected viewport hit: {probe}")
        row["captures"].append(sample)
    return images


def run_ssr_technical(renderer, output, report, generate_only):
    _, bim = fixtures(output)
    stages = {"off": {}, "technical-depth": {"technicalLines": True},
              "technical-no-depth": {"technicalLines": False}, "hidden-lines": {"hiddenLines": True},
              "off-again": {}}
    frames = {name: 4 * index for index, name in enumerate(stages, start=1)}
    sequence = output / "ssr-technical.sequence.json"
    sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()),
                                        events=[dict(frame=frames[name] - 3, bimAnnotations=annotations)
                                                for name, annotations in stages.items()]), indent=2) + "\n",
                        encoding="utf-8")
    for technique in TECHNIQUES:
        for reflections in ("off", "confidence"):
            images = record(renderer, output, None, bim, sequence, frames, technique, "png", report, generate_only,
                            screen_reflections=reflections)
            if not generate_only:
                inspect_ssr_technical(images, report, technique, reflections)


def inspect_ssr_technical(images, report, technique, reflections):
    import numpy as np

    label = f"{technique} SSR {reflections}"
    background = images["off"].astype(np.int16)
    changed = {name: int(np.count_nonzero(np.any(np.abs(image.astype(np.int16) - background) > 2, axis=-1)))
               for name, image in images.items() if name != "off"}
    report["checks"][f"{technique}-{reflections}"] = {"changedPixels": changed}
    np.testing.assert_array_equal(images["off-again"], images["off"], err_msg=f"{label}: annotations left stale pixels")
    require(changed["technical-depth"] >= 100, f"{label}: no visible depth-tested Technical contours: {changed}")
    require(changed["technical-no-depth"] >= changed["technical-depth"] + 100,
            f"{label}: disabling depth testing did not reveal the occluded wireframe: {changed}")
    require(changed["hidden-lines"] >= 12, f"{label}: no visible Hidden line contours: {changed}")
    print(label, changed, flush=True)


def run_ssr_wireframe(renderer, output, report, generate_only):
    _, bim = fixtures(output)
    frames = {"off": 4, "depth": 8, "no-depth": 12, "off-again": 16}
    style = dict(mode="overlay", color=[0, 1, 1], intensity=1, lineWidth=1)
    stages = ((False, True), (True, True), (True, False), (False, True))
    for samples, reflection_modes in ((1, ("off", "confidence")), (4, ("confidence",))):
        events = [dict(frame=frame - 3, wireframe=dict(style, enabled=enabled, depthTest=depth))
                  for frame, (enabled, depth) in zip(frames.values(), stages)]
        # Capture events keep BIM Technical styling disabled and hold the
        # positioned issue pin fixed throughout the 4x OIT control.
        events[0]["bimAnnotations"] = {"issuePin": [-1.8, 2.45, -.25]} if samples == 4 else {}
        sequence = output / f"ssr-editor-wireframe-{samples}x.sequence.json"
        sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()),
                                            sampleFrames=list(frames.values()), events=events), indent=2) + "\n",
                            encoding="utf-8")
        for technique in TECHNIQUES:
            for reflections in reflection_modes:
                images = record(renderer, output, None, bim, sequence, frames, technique, "png", report, generate_only,
                                samples=samples, screen_reflections=reflections, editor_overlay="wireframe")
                if not generate_only:
                    inspect_ssr_wireframe(images, report, technique, reflections, samples)


def inspect_ssr_wireframe(images, report, technique, reflections, samples):
    import numpy as np

    label = f"{technique}-{samples}x-{reflections}"
    background = images["off"].astype(np.int16)
    contour_pixels = {}
    for name in ("depth", "no-depth"):
        rgb = images[name].astype(np.int16)
        changed = np.any(np.abs(rgb - background) > 2, axis=-1)
        cyan = ((rgb[:, :, 1] - rgb[:, :, 0]) > 50) & ((rgb[:, :, 2] - rgb[:, :, 0]) > 50)
        contour_pixels[name] = int(np.count_nonzero(changed & cyan))
    report["checks"][label] = {"editorWireframePixels": contour_pixels}
    np.testing.assert_array_equal(images["off-again"], images["off"], err_msg=f"{label}: wireframe left stale pixels")
    require(contour_pixels["depth"] >= 100, f"{label}: no depth-tested editor wireframe: {contour_pixels}")
    require(contour_pixels["no-depth"] >= contour_pixels["depth"] + 100,
            f"{label}: disabling wireframe depth testing did not reveal the occluded box: {contour_pixels}")
    print(label, contour_pixels, flush=True)


def run_ssr_editor_diagnostics(renderer, output, report, generate_only):
    _, bim = fixtures(output)
    frames = {"off": 4, "vertices": 8, "normals": 12, "off-again": 16}
    events = [dict(frame=frame - 3, editorDiagnostics=dict(vertices=name == "vertices", normalValidation=name == "normals"))
              for name, frame in frames.items()]
    sequence = output / "ssr-editor-diagnostics.sequence.json"
    sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()),
                                        sampleFrames=list(frames.values()), events=events), indent=2) + "\n",
                        encoding="utf-8")
    for samples in (1, 4):
        for technique in TECHNIQUES:
            for reflections in ("off", "confidence"):
                images = record(renderer, output, None, bim, sequence, frames, technique, "png", report, generate_only,
                                samples=samples, screen_reflections=reflections, editor_overlay="diagnostics")
                if not generate_only:
                    inspect_ssr_editor_diagnostics(images, report, technique, reflections, samples)


def inspect_ssr_editor_diagnostics(images, report, technique, reflections, samples):
    import numpy as np

    label = f"{technique}-{samples}x-{reflections}"
    background = images["off"].astype(np.int16)
    changed = {name: np.any(np.abs(images[name].astype(np.int16) - background) > 2, axis=-1)
               for name in ("vertices", "normals")}
    # Inspect the front face of the left fixture wall, away from its silhouette.
    # Normal strokes alone can survive 4x OIT even when SSR erases the blue face fill.
    interior = np.s_[106:132, 96:115]
    red, green, blue = np.moveaxis(images["normals"][interior].astype(np.int16), -1, 0)
    face_fill = changed["normals"][interior] & (blue > red + 60) & (blue > green + 60)
    evidence = dict(vertexPixels=int(np.count_nonzero(changed["vertices"])),
                    normalPixels=int(np.count_nonzero(changed["normals"])),
                    faceFillPixels=int(np.count_nonzero(face_fill)), faceInteriorPixels=int(face_fill.size))
    report["checks"][label] = evidence
    np.testing.assert_array_equal(images["off-again"], images["off"], err_msg=f"{label}: diagnostics left stale pixels")
    require(evidence["vertexPixels"] >= 12, f"{label}: no visible vertex markers: {evidence}")
    require(evidence["faceFillPixels"] >= .75 * evidence["faceInteriorPixels"],
            f"{label}: missing Normal Validation face tint: {evidence}")
    print(label, evidence, flush=True)


def inspect(png, exr, missing_previews):
    import numpy as np

    require(float(np.max(exr["off"])) > .1, "The raw reference is empty")
    for name, image in exr.items():
        np.testing.assert_array_equal(image, exr["off"], err_msg=f"{name} entered raw scene-linear export")
    np.testing.assert_array_equal(png["off"], png["off-again"], err_msg="Toggling previews left stale pixels")
    if "technical-off" in png:
        np.testing.assert_array_equal(png["off"], png["technical-off"],
                                      err_msg="Disabling Technical elevation left stale pixels")
    background = png["off"].astype(np.int16)
    results = {}
    for name, image in png.items():
        if name in ("off", "off-again", "technical-off"):
            continue
        diff = np.max(np.abs(image.astype(np.int16) - background), axis=2) > 4
        yy, xx = np.nonzero(diff)
        results[name] = dict(changedPixels=len(xx), bounds=None if not len(xx) else
                             [int(xx.min()), int(yy.min()), int(xx.max()), int(yy.max())])
        if name in missing_previews:
            np.testing.assert_array_equal(image, png["off"], err_msg=f"Expected baseline Forward raster to omit {name}")
            continue
        require(len(xx) >= 12, f"No visible {name} contribution: {results[name]}")
        if name in ("issue-pin", "clash-marker", "bim-hover", "mesh-hover"):
            region = slice(0, WIDTH // 2) if name in ("issue-pin", "bim-hover") else slice(WIDTH // 2, WIDTH)
            require(np.count_nonzero(diff[:, region]) >= len(xx) * .9, f"{name} appeared outside its expected region")
            channel = 0 if name == "clash-marker" else 2
            other = 2 if channel == 0 else 0
            color = image.astype(np.int16)
            require(np.count_nonzero(diff & ((color[:, :, channel] - color[:, :, other]) > 12)) >= 10,
                    f"{name} did not produce its expected highlight color")
    checks = dict(viewport=results, sceneLinearIdentical=len(exr))
    if "technical-depth" in png:
        depth_delta = np.abs(png["technical-depth"].astype(np.int16) - png["technical-no-depth"])
        changed = int(np.count_nonzero(np.max(depth_delta, axis=2) > 4))
        if "technical-depth" in missing_previews:
            require(changed == 0, "The control changed Technical elevation with the depth toggle")
        else:
            require(changed >= 12, f"The Technical elevation depth toggle changed only {changed} pixels")
            hidden_pixels = results["technical-depth"]["changedPixels"]
            visible_pixels = results["technical-no-depth"]["changedPixels"]
            require(visible_pixels - hidden_pixels >= 12,
                    f"Disabling depth should reveal the occluded box: {hidden_pixels} to {visible_pixels} pixels")
        checks["technicalDepthTogglePixels"] = changed
    return checks


def inspect_pin_depth(images, techniques, evidence, *, mode="lit", marker="issue-pin"):
    import numpy as np

    require(marker in ("issue-pin", "clash-marker"), f"Unknown pin depth marker: {marker}")
    annotation = "clash marker" if marker == "clash-marker" else "issue pin"
    signal_key = "redSignal" if marker == "clash-marker" else "blueSignal"
    channel, other_channels = (0, (1, 2)) if marker == "clash-marker" else (2, (0, 1))
    viewport = overview_panel_slice(.026, .046, .334, .264) if mode == "overview" else np.s_[:, :]

    def color_signal(rgb):
        return np.minimum(rgb[:, :, channel] - rgb[:, :, other_channels[0]],
                          rgb[:, :, channel] - rgb[:, :, other_channels[1]])

    for technique in techniques:
        off = images[f"{technique}/off"][viewport].astype(np.int16)
        signal_off = color_signal(off)
        zones = evidence[technique] = {}
        for index, (label, _, _, _) in enumerate(PIN_DEPTH_ZONES):
            image = images[f"{technique}/{label}"][viewport].astype(np.int16)
            width = image.shape[1]
            start, end = index * width // 4, (index + 1) * width // 4
            signal = np.maximum(color_signal(image) - signal_off, 0)[:, start:end]
            changed = np.any(image != off, axis=2)
            center = off[off.shape[0] // 2 - 2:off.shape[0] // 2 + 3, (start + end) // 2]
            zones[label] = {signal_key: int(signal.sum()), "visiblePixels": int(np.count_nonzero(signal > 4)),
                            "backgroundLevel": float(center.mean()), "changedPixels": int(changed.sum()),
                            "changedOutsideZone": int(changed[:, :start].sum() + changed[:, end:].sum())}
        print(f"{technique}/{mode}: depth-ordered BIM {annotation} {zones}", flush=True)

    for technique, zones in evidence.items():
        np.testing.assert_array_equal(images[f"{technique}/off-again"], images[f"{technique}/off"],
                                      err_msg=f"{technique}/{mode}: disabled {annotation} left a stale image")
        clear, behind, front, opaque = (zones[label] for label, _, _, _ in PIN_DEPTH_ZONES)
        min_pixels = 8 if mode == "overview" else 24
        require(clear["visiblePixels"] >= min_pixels, f"{technique}/{mode}: exposed {annotation} missing: {zones}")
        require(min(behind["backgroundLevel"], front["backgroundLevel"], opaque["backgroundLevel"])
                > clear["backgroundLevel"] + 5, f"{technique}/{mode}: an occluder missed the {annotation}: {zones}")
        require(behind[signal_key] >= .65 * clear[signal_key],
                f"{technique}/{mode}: farther translucent surfaces attenuated the {annotation}: {zones}")
        require(.02 * clear[signal_key] < front[signal_key] < .70 * clear[signal_key],
                f"{technique}/{mode}: nearer translucent surfaces must partially attenuate the {annotation}: {zones}")
        require(opaque["changedPixels"] == 0 and all(zone["changedOutsideZone"] == 0 for zone in zones.values()),
                f"{technique}/{mode}: {annotation} leaked through opaque depth or changed an unrelated zone: {zones}")

    if mode == "overview":
        evidence["diagnostics"] = inspect_overview_diagnostics(images, PIN_DEPTH_STAGES[1:-1], annotation.capitalize())


def inspect_overview_diagnostics(images, stages, annotation, *, technique="forward-raster"):
    import numpy as np

    diagnostics = {}
    for label, pane, threshold in (
            ("transparency", overview_panel_slice(.026, .506, .334, .724), 32),
            ("revealage", overview_panel_slice(.346, .506, .654, .724), 223)):
        off_tile = images[f"{technique}/off"][pane]
        brightness = off_tile.max(axis=2)
        roof_pixels = np.count_nonzero(brightness > threshold if label == "transparency" else brightness < threshold)
        require(roof_pixels > 100, f"{technique} Overview {label} diagnostic lacks transparent surfaces")
        for stage in stages:
            np.testing.assert_array_equal(images[f"{technique}/{stage}"][pane], off_tile,
                                          err_msg=f"{annotation} changed {technique} Overview {label} at {stage}")
        diagnostics[label] = {"roofPixels": int(roof_pixels), "changedPixels": 0}
    return diagnostics


def inspect_linear_pin_depth(images, *, marker="issue-pin"):
    annotation = "clash marker" if marker == "clash-marker" else "issue pin"
    compared = 0
    for technique in TECHNIQUES:
        off = images[f"{technique}/off"]
        require(float(off.max()) > .01, f"The {technique} EXR control lost its scene")
        for stage in ("behind", "front"):
            require(images[f"{technique}/{stage}"].tobytes() == off.tobytes(),
                    f"The {stage} {annotation} entered the {technique} scene-linear EXR")
            compared += 1
    return {"unchangedOnFrames": compared}


def run_pin_without_glass(renderer, output, report, generate_only, samples):
    """An annotation must activate the MSAA OIT route without surface transparency."""
    bim = output / "issue-pin-opaque-only.bim"
    pin_depth_fixture(bim, opaque_only=True)
    sequence = output / "issue-pin-opaque-only.sequence.json"
    frames = pin_depth_sequence(sequence, TECHNIQUES, ("off", "clear", "opaque", "off-again"))
    images = record(renderer, output, None, bim, sequence, frames, TECHNIQUES[0], "png", report, generate_only,
                    ordering="issue-pin", samples=samples, overlay_only_stages={"clear", "opaque"})
    if generate_only:
        return

    import numpy as np

    evidence = report["checks"].setdefault("issuePinOnlyOit", {})
    for technique in TECHNIQUES:
        off, clear, opaque, off_again = (images[f"{technique}/{stage}"] for stage in ("off", "clear", "opaque", "off-again"))
        exposed = np.any(clear != off, axis=2)
        visible = int(np.count_nonzero(exposed))
        evidence[technique] = {"visiblePixels": visible, "opaqueChangedPixels": int(np.count_nonzero(np.any(opaque != off, axis=2)))}
        require(visible >= 24 and not np.any(exposed[:, off.shape[1] // 4:]),
                f"{technique}: exposed issue pin missing or outside its zone")
        np.testing.assert_array_equal(opaque, off, err_msg=f"{technique}: issue pin leaked through opaque depth")
        np.testing.assert_array_equal(off_again, off, err_msg=f"{technique}: disabled issue pin left a stale image")


def run_pin_depth(renderer, output, report, generate_only, *, lit_only=False, marker="issue-pin", samples=1):
    bim = output / f"{marker}-depth-ordering.bim"
    pin_depth_fixture(bim)
    sequence = output / f"{marker}-ordering-lit.sequence.json"
    frames = pin_depth_sequence(sequence, TECHNIQUES, PIN_DEPTH_STAGES, marker=marker)
    lit = record(renderer, output, None, bim, sequence, frames, TECHNIQUES[0], "png", report, generate_only,
                 ordering=marker, samples=samples)
    evidence = report["checks"].setdefault("clashMarkerDepth" if marker == "clash-marker" else "issuePinDepth", {})
    if not generate_only:
        inspect_pin_depth(lit, TECHNIQUES, evidence.setdefault("lit", {}), marker=marker)
    if samples > 1 and marker == "issue-pin":
        run_pin_without_glass(renderer, output, report, generate_only, samples)
    if lit_only:
        return

    sequence = output / f"{marker}-ordering-linear.sequence.json"
    frames = pin_depth_sequence(sequence, TECHNIQUES, ("off", "behind", "front"), marker=marker)
    linear = record(renderer, output, None, bim, sequence, frames, TECHNIQUES[0], "exr", report, generate_only,
                    ordering=marker, samples=samples)
    sequence = output / f"{marker}-ordering-overview.sequence.json"
    frames = pin_depth_sequence(sequence, ("forward-raster",), PIN_DEPTH_STAGES, marker=marker)
    overview = record(renderer, output, None, bim, sequence, frames, "forward-raster", "png", report, generate_only,
                      mode="overview", ordering=marker, samples=samples)
    if not generate_only:
        evidence["sceneLinear"] = inspect_linear_pin_depth(linear, marker=marker)
        inspect_pin_depth(overview, ("forward-raster",), evidence.setdefault("overview", {}), mode="overview", marker=marker)


def run_clash_depth(renderer, output, report, generate_only, *, lit_only=False, samples=1):
    run_pin_depth(renderer, output, report, generate_only, lit_only=lit_only, marker="clash-marker", samples=samples)


def cyan_ink(rgb):
    import numpy as np

    return np.minimum(rgb[:, :, 1] - rgb[:, :, 0], rgb[:, :, 2] - rgb[:, :, 0])


def hover_zone_metrics(baseline, image, index):
    import numpy as np

    height, width = baseline.shape[:2]
    upper = slice(round(.17 * height), round(.51 * height))
    lower = slice(round(.57 * height), round(.80 * height))
    start, end = index * width // 4, (index + 1) * width // 4
    ink = np.maximum(cyan_ink(image) - cyan_ink(baseline), 0)[:, start:end]
    delta = np.any(image != baseline, axis=2)
    return dict(upperCyanPixels=int(np.count_nonzero(ink[upper] > 5)),
                upperCyanSignal=int(ink[upper].sum()),
                lowerCyanPixels=int(np.count_nonzero(ink[lower] > 5)),
                lowerCyanSignal=int(ink[lower].sum()), lowerChangedPixels=int(delta[lower, start:end].sum()),
                lowerBackground=float(baseline[round(.65 * height), (start + end) // 2].mean()),
                changedOutsideZone=int(delta[:, :start].sum() + delta[:, end:].sum()))


def inspect_hover_depth(images, techniques, evidence, *, mode="lit"):
    import numpy as np

    viewport = overview_panel_slice(.026, .046, .334, .264) if mode == "overview" else np.s_[:, :]

    for technique in techniques:
        off = images[f"{technique}/off"][viewport].astype(np.int16)
        height, width = off.shape[:2]
        # The common lower target area sits entirely inside each roof, and
        # separate upper rows prove that real hover activated each target.
        upper = slice(round(.17 * height), round(.51 * height))
        lower = slice(round(.57 * height), round(.80 * height))
        before = cyan_ink(off)
        zones = evidence[technique] = {}
        for index, (stage, _, _, _) in enumerate(PIN_DEPTH_ZONES):
            image = images[f"{technique}/{stage}"][viewport].astype(np.int16)
            zones[stage] = hover_zone_metrics(off, image, index)
        for index, stage in ((2, "front-pick"), (3, "opaque-pick")):
            image = images[f"{technique}/{stage}"][viewport].astype(np.int16)
            start, end = index * width // 4, (index + 1) * width // 4
            ink = np.maximum(cyan_ink(image) - before, 0)[:, start:end]
            # The foreground roof is wider than the target. Its outer edge
            # provides a visible witness independent of the GPU pick GUID.
            outer_width = round(.18 * ink.shape[1])
            roof_cyan = np.count_nonzero(ink[:, :outer_width] > 5) + np.count_nonzero(ink[:, -outer_width:] > 5)
            zones[stage] = dict(roofEdgeCyanPixels=int(roof_cyan),
                                upperChangedPixels=int(np.any(image[upper] != off[upper], axis=2).sum()))
        if mode == "lit":
            # The mirror lanes have the same pixel-aligned projection. Check
            # background parity along the line itself, including its edges.
            quarter = width // 4
            clear = images[f"{technique}/clear"][viewport].astype(np.int16)
            outline = (cyan_ink(clear) - before)[lower, :quarter] > 5
            background_delta = np.abs(off[lower, :quarter] - off[lower, quarter:2 * quarter]).max(axis=2)
            zones["clear"]["lowerBackgroundMaxChannelDelta"] = int(background_delta[outline].max(initial=0))
        print(f"{technique}/{mode}: depth-ordered BIM hover {zones}", flush=True)

    for technique, zones in evidence.items():
        np.testing.assert_array_equal(images[f"{technique}/off-again"], images[f"{technique}/off"],
                                      err_msg=f"{technique}/{mode}: moving the pointer away left hover ink")
        clear, behind, front, opaque = (zones[stage] for stage, _, _, _ in PIN_DEPTH_ZONES)
        minimum = 8 if mode == "overview" else 20
        require(all(zone["upperCyanPixels"] >= minimum and zone["changedOutsideZone"] == 0
                    for zone in (clear, behind, front, opaque))
                and clear["lowerCyanPixels"] >= minimum, f"{technique}/{mode}: target hover control failed: {zones}")
        for stage in ("front-pick", "opaque-pick"):
            require(zones[stage]["roofEdgeCyanPixels"] >= minimum and zones[stage]["upperChangedPixels"] == 0,
                    f"{technique}/{mode}: pointer did not move the highlight to the foreground roof: {zones}")
        require(min(zone["lowerBackground"] for zone in (clear, behind, front, opaque)) > 120,
                f"{technique}/{mode}: a panel missed the target wireframe: {zones}")
        require(abs(clear["lowerBackground"] - behind["lowerBackground"]) <= 8,
                f"{technique}/{mode}: clear and rear-glass backgrounds did not match: {zones}")
        if mode == "lit":
            require(clear["lowerBackgroundMaxChannelDelta"] <= 8,
                    f"{technique}: backgrounds differ along the sampled hover outline: {zones}")
        if mode == "overview":
            # Tile downsampling can miss thin edges in one lane more than
            # another. Normalize to that same target's exposed upper edges.
            for zone in (clear, behind, front, opaque):
                zone["coveredToExposedCyanRatio"] = zone["lowerCyanSignal"] / zone["upperCyanSignal"]
        signal = "coveredToExposedCyanRatio" if mode == "overview" else "lowerCyanSignal"
        require(behind[signal] >= .65 * clear[signal],
                f"{technique}/{mode}: rear transparency attenuated the hovered BIM mesh: {zones}")
        require(.01 * clear[signal] < front[signal] < .70 * clear[signal],
                f"{technique}/{mode}: front transparency did not partially attenuate hover: {zones}")
        require(behind[signal] > 2 * front[signal],
                f"{technique}/{mode}: rear and front transparency produced similar hover: {zones}")
        require(opaque["lowerChangedPixels"] == 0, f"{technique}/{mode}: hover leaked through opaque geometry: {zones}")

    if mode == "overview":
        evidence["diagnostics"] = inspect_overview_diagnostics(images, HOVER_DEPTH_STAGES[1:-1], "BIM hover")


def run_hover_depth(renderer, output, report, generate_only, *, lit_only=False, samples=1):
    bim = output / "bim-hover-depth-ordering.bim"
    hover_depth_fixture(bim)
    evidence = report["checks"].setdefault("bimHoverDepth", {})
    lanes = [("lit", "png", TECHNIQUES, HOVER_DEPTH_STAGES)]
    if not lit_only:
        lanes += [("lit", "exr", TECHNIQUES, ("off", "behind")),
                  ("overview", "png", ("forward-raster",), HOVER_DEPTH_STAGES)]
    for mode, extension, techniques, stages in lanes:
        sequence = output / f"bim-hover-ordering-{mode}-{extension}.sequence.json"
        frames, probes = hover_depth_sequence(sequence, techniques, stages)
        captures = record(renderer, output, None, bim, sequence, frames, techniques[0], extension, report,
                          generate_only, mode=mode, ordering="bim-hover", probes=probes, samples=samples)
        if generate_only:
            continue
        if extension == "exr":
            for technique in techniques:
                off = captures[f"{technique}/off"]
                require(float(off.max()) > .01 and off.tobytes() == captures[f"{technique}/behind"].tobytes(),
                        f"BIM hover entered {technique} scene-linear export or the reference is empty")
            evidence["sceneLinear"] = {"unchangedOnFrames": len(techniques)}
        else:
            inspect_hover_depth(captures, techniques, evidence.setdefault(mode, {}), mode=mode)


def run_primary_mesh_hover(renderer, output, report, generate_only, *, lit_only=False, samples=1):
    model, bim = fixtures(output)
    asset = json.loads(model.read_bytes())
    # Keep the default-selected mesh on the left and hover its unselected peer.
    asset["nodes"].insert(0, {**asset["nodes"][0], "translation": [-2.9, 1, 0]})
    asset["scenes"][asset.get("scene", 0)]["nodes"] = [0, 1]
    model.write_text(json.dumps(asset), encoding="utf-8")
    sequence = output / "primary-mesh-hover.sequence.json"
    events = [{"frame": 1, "sectionPlane": [0, 0, -1, .15], "bimAnnotations": {}}]
    frames = {}
    for technique in TECHNIQUES:
        for stage, pixel in (("off", [4, 4]), ("hover", [217, 120]), ("off-again", [4, 4])):
            frame = (len(frames) + 1) * 4 + 2
            frames[f"{technique}/{stage}"] = frame
            event = {"frame": frame - 2, "viewportPointer": {"action": "hover", "pixel": pixel}}
            if stage == "off":
                event["technique"] = technique
            events.append(event)
    sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()),
                                        events=events), indent=2) + "\n", encoding="utf-8")
    images = record(renderer, output, model, bim, sequence, frames, TECHNIQUES[0], "png", report, generate_only,
                    ordering="mesh-hover", samples=samples, overlay_only_stages={"hover"} if samples > 1 else set())
    if generate_only:
        return

    import numpy as np

    selected = {capture["selectedMeshNodeId"] for capture in report["runs"][-1]["captures"]}
    require(len(selected) == 1 and min(selected) >= 0, f"Default primary selection changed: {selected}")
    evidence = report["checks"].setdefault("primaryMeshHover", {})
    for technique in TECHNIQUES:
        off, on, off_again = (images[f"{technique}/{stage}"] for stage in ("off", "hover", "off-again"))
        delta = np.max(np.abs(on.astype(np.int16) - off), axis=2)
        red, _, blue = np.moveaxis(on.astype(np.int16), -1, 0)
        changed = delta > 4
        ink = int(np.count_nonzero(changed & (blue - red > 12)))
        outside = int(np.count_nonzero(changed[:, :WIDTH // 2]))
        sel_red, sel_green, sel_blue = np.moveaxis(off[:, :WIDTH // 2].astype(np.int16), -1, 0)
        outline = int(np.count_nonzero((sel_red > sel_green + 30) & (sel_green > sel_blue + 18)))
        evidence[technique] = {"cyanHoverPixels": ink, "defaultSelectionPixels": outline,
                               "changedOutsideTargetHalf": outside}
        require(ink >= 10 and outline >= 10 and outside == 0,
                f"{technique}: primary hover or default selection pixel check failed: {evidence}")
        np.testing.assert_array_equal(off_again, off, err_msg=f"{technique}: hover survived pointer exit")


def compare_section_caps(images, techniques, cuts, evidence, *, mode, extension):
    import numpy as np

    failures = []
    lit = overview_panel_slice(.026, .046, .334, .264) if mode == "overview" else np.s_[:, :]
    for technique in techniques:
        for cut in cuts:
            cases = {stage: images[f"{technique}/{cut}/{stage}"] for stage in CAP_STAGES}
            off = cases["off"]
            key = f"{technique}/{cut}"
            scores = evidence.setdefault(key, {})
            if extension == "exr":
                require(float(off.max()) > .01, f"Empty scene-linear cut reference in {key}")
                for stage in tuple(CAP_STAGES)[1:]:
                    delta = np.max(np.abs(off - cases[stage]), axis=2)
                    largest = float(delta.max())
                    scores[stage] = {"maxAbsoluteDelta": largest,
                                     "changedPixels": int(np.count_nonzero(delta))}
                    if largest > .002:
                        failures.append(f"{key}/{stage} changed scene-linear radiance: {scores[stage]}")
                continue
            if not np.array_equal(off, cases["off-again"]):
                failures.append(f"{key}/{mode} retained cap pixels after switching off")
            height = off[lit].shape[0]
            band = slice(round(.35 * height), round(.65 * height))
            rendered = {stage: image[lit][band, :, :3].astype(np.int16) for stage, image in cases.items()}
            hatch_mask = np.max(np.abs(rendered["hatch"] - rendered["off"]), axis=2) > 2
            for stage, reference in (("fill", "off"), ("hatch", "off"), ("both", "fill")):
                zones = {}
                bands = [np.array_split(pixels, 4, axis=1)
                         for pixels in (rendered[reference], rendered[stage], hatch_mask)]
                for (zone, *_), before, after, hatch in zip(PIN_DEPTH_ZONES, *bands, strict=True):
                    delta = np.max(np.abs(after - before), axis=2)
                    visible = delta > 2
                    peak = np.unravel_index(delta.argmax(), delta.shape)
                    center = (delta.shape[0] // 2, delta.shape[1] // 2)
                    zones[zone] = dict(signal=int(delta[visible].sum()),
                                       changedPixels=int(np.count_nonzero(visible)),
                                       maxAbsoluteDelta=int(delta[peak]),
                                       peakRgbBefore=before[peak].tolist(), peakRgbAfter=after[peak].tolist(),
                                       centerRgbBefore=before[center].tolist(), centerRgbAfter=after[center].tolist())
                    if stage == "both":
                        zones[zone]["pixelsOnHatch"] = int(np.count_nonzero(visible & hatch))
                scores[stage] = zones
                clear = zones["clear"]
                if clear["signal"] < (60 if mode == "overview" else 350):
                    failures.append(f"{key}/{mode}/{stage} lacks an exposed section cap: {zones}")
                if cut == "rear-cut":
                    rear = zones["behind"]
                    if mode == "overview" and stage != "fill":
                        # The subpixel placement of narrow hatch lines affects
                        # the downsampled intensity sum. Compare coverage and
                        # peak contrast independently in the smaller tile.
                        visible_behind = (rear["changedPixels"] >= .7 * clear["changedPixels"]
                                          and rear["maxAbsoluteDelta"] >= .6 * clear["maxAbsoluteDelta"])
                    else:
                        visible_behind = rear["signal"] >= .65 * clear["signal"]
                    if not visible_behind:
                        failures.append(f"{key}/{mode}/{stage} lost cap ink under rear glass: {zones}")
                else:
                    if zones["front"]["signal"] > .35 * clear["signal"]:
                        failures.append(f"{key}/{mode}/{stage} did not attenuate behind front glass: {zones}")
                    if zones["opaque"]["maxAbsoluteDelta"]:
                        failures.append(f"{key}/{mode}/{stage} appeared over opaque geometry: {zones}")
                if stage == "both":
                    for zone in ("clear", "behind") if cut == "rear-cut" else ("clear",):
                        result = zones[zone]
                        if result["pixelsOnHatch"] < .8 * result["changedPixels"]:
                            failures.append(f"{key}/{mode} changed cap fill outside its hatch: {zone}: {result}")
    if mode == "overview":
        diagnostic = {f"forward-raster/{stage}": images[f"forward-raster/rear-cut/{stage}"] for stage in CAP_STAGES}
        evidence["diagnostics"] = inspect_overview_diagnostics(diagnostic, tuple(CAP_STAGES)[1:], "Section cap")
    print(f"Section cap {mode}/{extension}: {len(images)} captures, {len(failures)} failed pixel checks", flush=True)
    return failures


def run_section_cap_depth(renderer, output, report, generate_only, *, lit_only=False, samples=1):
    bim = output / "section-cap-depth-ordering.bim"
    section_cap_fixture(bim)
    evidence = report["checks"].setdefault("sectionCapDepth", {})
    lanes = [("lit", "png", tuple(CAP_PLANE))]
    if not lit_only:
        lanes += [("overview", "png", ("rear-cut",)), ("lit", "exr", tuple(CAP_PLANE))]
    failures = []
    for mode, extension, cuts in lanes:
        sequence = output / f"section-cap-ordering-{mode}-{extension}.sequence.json"
        frames = section_cap_sequence(sequence, cuts)
        captures = record(renderer, output, None, bim, sequence, frames, TECHNIQUES[0], extension, report,
                          generate_only, mode=mode, ordering="section-cap", samples=samples)
        if not generate_only:
            failures.extend(compare_section_caps(captures, TECHNIQUES, cuts,
                                                evidence.setdefault(f"{mode}/{extension}", {}),
                                                mode=mode, extension=extension))
    evidence["failures"] = failures
    require(not failures, "\n".join(failures))


def compare_section_grid(images, evidence, *, mode, extension):
    import numpy as np

    failures = []
    lit = overview_panel_slice(.026, .046, .334, .264) if mode == "overview" else np.s_[:, :]
    for technique in TECHNIQUES:
        for cut in CAP_PLANE:
            key = f"{technique}/{cut}"
            off, grid, restored = [images[f"{key}/{stage}"] for stage in GRID_STAGES]
            if extension == "exr":
                require(float(off.max()) > .01, f"Empty scene-linear cut-plane reference in {key}")
                evidence[key] = {stage: float(np.max(np.abs(off - selected)))
                                 for stage, selected in (("grid", grid), ("off-again", restored))}
                if max(evidence[key].values()) > .002:
                    failures.append(f"{key} leaked the cut-plane grid into scene-linear radiance: {evidence[key]}")
                continue
            if not np.array_equal(off, restored):
                failures.append(f"{key}/{mode} retained cut-plane grid pixels after switching off")
            before, after = off[lit].astype(np.int16), grid[lit].astype(np.int16)
            height, width = before.shape[:2]
            # Sample the interior common to each wall and its cover. The
            # grid also spans the unoccluded margins of the viewport.
            rows = slice(round(.4 * height), round(.6 * height))
            zones = {}
            for i, (zone, _, _, _) in enumerate(PIN_DEPTH_ZONES):
                center = (i + .5) / 4
                columns = slice(round((center - .065) * width), round((center + .065) * width))
                delta = (after - before)[rows, columns]
                blue_ink = delta[:, :, 2] - delta[:, :, 0]
                visible = blue_ink > 4
                zones[zone] = dict(signal=int(blue_ink[visible].sum()),
                                   pixels=int(np.count_nonzero(visible)),
                                   peakBlueInk=int(blue_ink.max()), maxAbsoluteDelta=int(np.abs(delta).max()))
            evidence[key] = zones
            clear = zones["clear"]
            if clear["pixels"] < (5 if mode == "overview" else 30):
                failures.append(f"{key}/{mode} lacks an exposed cut-plane grid: {zones}")
            if cut == "rear-cut":
                rear = zones["behind"]
                if (rear["pixels"] < .55 * clear["pixels"]
                        or rear["peakBlueInk"] < .55 * clear["peakBlueInk"]):
                    failures.append(f"{key}/{mode} cut-plane grid disappeared behind rear glass: {zones}")
            else:
                if zones["front"]["signal"] > .35 * clear["signal"]:
                    failures.append(f"{key}/{mode} front glass did not attenuate the cut-plane grid: {zones}")
                if zones["opaque"]["maxAbsoluteDelta"]:
                    failures.append(f"{key}/{mode} cut-plane grid appeared over opaque geometry: {zones}")
    if mode == "overview":
        for technique in TECHNIQUES:
            for cut in CAP_PLANE:
                diagnostic = {f"{technique}/{stage}": images[f"{technique}/{cut}/{stage}"] for stage in GRID_STAGES}
                evidence[f"{technique}/{cut}/diagnostics"] = inspect_overview_diagnostics(
                    diagnostic, tuple(GRID_STAGES)[1:], f"Cut-plane grid {cut}", technique=technique)
    print(f"Cut-plane grid {mode}/{extension}: {len(images)} captures, {len(failures)} failed pixel checks",
          flush=True)
    return failures


def run_section_grid_depth(renderer, output, report, generate_only, *, lit_only=False, samples=1):
    bim = output / "section-grid-depth-ordering.bim"
    section_cap_fixture(bim)
    evidence = report["checks"].setdefault("sectionGridDepth", {})
    lanes = [("lit", "png")]
    if not lit_only:
        lanes += [("overview", "png"), ("lit", "exr")]
    failures = []
    for mode, extension in lanes:
        sequence = output / f"section-grid-ordering-{mode}-{extension}.sequence.json"
        frames = section_cap_sequence(sequence, CAP_PLANE, GRID_STAGES)
        captures = record(renderer, output, None, bim, sequence, frames, TECHNIQUES[0], extension,
                          report, generate_only, mode=mode, ordering="section-grid", samples=samples)
        if not generate_only:
            failures.extend(compare_section_grid(captures, evidence.setdefault(f"{mode}/{extension}", {}),
                                                mode=mode, extension=extension))
    evidence["failures"] = failures
    require(not failures, "\n".join(failures))


def run_reference_sections(renderer, output, report, generate_only):
    bim = output / "reference-sections.bim"
    section_cap_fixture(bim)
    sequence = output / "reference-sections.sequence.json"
    frames = {"off": 4, "grid": 6, "fill": 8, "hatch": 10, "off-again": 12}
    stages = {"grid": GRID_STAGES["grid"], "fill": CAP_STAGES["fill"],
              "hatch": CAP_STAGES["hatch"], "off-again": {}}
    events = [{"frame": 1, "orthographic": True, "sectionPlane": CAP_PLANE["front-cut"], "bimAnnotations": {}}]
    events.extend({"frame": frames[stage], "bimAnnotations": flags} for stage, flags in stages.items())
    sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()),
                                        events=events), indent=2) + "\n", encoding="utf-8")
    checks = report["checks"].setdefault("referenceSections", {})
    for technique in REFERENCE_BACKENDS:
        png, exr = (record(renderer, output, None, bim, sequence, frames, technique, extension, report, generate_only)
                    for extension in ("png", "exr"))
        if not generate_only:
            require(report["runs"][-2]["cameraProjection"] == report["runs"][-1]["cameraProjection"],
                    f"{technique}: PNG and EXR camera projections differ")
            checks[technique] = inspect_reference_sections(png, exr, technique)
            print(f"{technique}: {checks[technique]}", flush=True)


def inspect_reference_sections(png, exr, technique):
    import numpy as np

    require(float(exr["off"].max()) > .01, f"{technique}: scene-linear section fixture is dark")
    for stage, pixels in exr.items():
        np.testing.assert_array_equal(pixels, exr["off"], err_msg=f"{technique}: {stage} changed raw radiance")
    np.testing.assert_array_equal(png["off-again"], png["off"], err_msg=f"{technique}: section graphics stayed visible")

    baseline = png["off"].astype(np.int16)
    height, width = baseline.shape[:2]
    # The orthographic fixture spans four equal columns. Interior samples in
    # the left lane see the cut, while the right lane has an opaque cover.
    rows = slice(round(.4 * height), round(.6 * height))
    clear = slice(round(.06 * width), round(.19 * width))
    opaque = slice(round(.81 * width), round(.94 * width))
    masks, evidence = {}, {}
    for stage in ("grid", "fill", "hatch"):
        delta = np.max(np.abs(png[stage].astype(np.int16) - baseline), axis=2)
        masks[stage] = delta[rows, clear] > 4
        evidence[stage] = {"exposedPixels": int(np.count_nonzero(masks[stage])),
                           "coveredPixels": int(np.count_nonzero(delta[rows, opaque]))}
        require(evidence[stage]["exposedPixels"] >= 12 and evidence[stage]["coveredPixels"] == 0,
                f"{technique}: section {stage} missing from the exposed lane or drawn over opaque geometry: {evidence[stage]}")
    require(not np.array_equal(masks["fill"], masks["hatch"]) and not np.array_equal(masks["grid"], masks["hatch"]),
            f"{technique}: independent section controls drew indistinguishable coverage")
    return {"previews": evidence, "sceneLinearFramesExact": len(exr)}


def run_reference_markers(renderer, output, report, generate_only):
    bim = output / "reference-markers.bim"
    pin_depth_fixture(bim, opaque_only=True)
    sequence = output / "reference-markers.sequence.json"
    clear_x, opaque_x = PIN_DEPTH_ZONES[0][1], PIN_DEPTH_ZONES[-1][1]
    # Keep one section plane fixed in every capture. The excluded marker is
    # wholly behind it in the clear lane. The covered marker is wholly in front
    # of the plane but behind the rightmost opaque panel.
    cases = {"exposed": [clear_x, PIN_HEIGHT, 0.],
             "occluded": [opaque_x, PIN_HEIGHT, 0.],
             "clipped": [clear_x, PIN_HEIGHT, -1.1]}
    stages = {"off": {}}
    for location, position in cases.items():
        stages[f"pin-{location}"] = {"issuePin": position}
        stages[f"clash-{location}"] = {"clash": {"objects": [2, 3], "position": position}}
    stages["off-again"] = {}
    frames = {stage: 4 + 2 * index for index, stage in enumerate(stages)}
    events = [{"frame": 1, "orthographic": True, "sectionPlane": [0, 0, 1, .45], "bimAnnotations": {}}]
    events.extend({"frame": frames[stage], "bimAnnotations": flags} for stage, flags in stages.items() if stage != "off")
    sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()),
                                        events=events), indent=2) + "\n", encoding="utf-8")
    checks = report["checks"].setdefault("referenceMarkers", {})
    for technique in REFERENCE_BACKENDS:
        png, exr = (record(renderer, output, None, bim, sequence, frames, technique, extension, report, generate_only)
                    for extension in ("png", "exr"))
        if not generate_only:
            require(report["runs"][-2]["cameraProjection"] == report["runs"][-1]["cameraProjection"],
                    f"{technique}: marker PNG and EXR camera projections differ")
            checks[technique] = inspect_reference_markers(png, exr, technique)
            print(f"{technique}: {checks[technique]}", flush=True)


def inspect_reference_markers(png, exr, technique):
    import numpy as np

    require(float(exr["off"].max()) > .01, f"{technique}: scene-linear marker fixture is dark")
    for stage, pixels in exr.items():
        np.testing.assert_array_equal(pixels, exr["off"], err_msg=f"{technique}: {stage} changed raw radiance")
    np.testing.assert_array_equal(png["off-again"], png["off"], err_msg=f"{technique}: stale marker pixels")

    baseline = png["off"].astype(np.int16)
    clear_limit = baseline.shape[1] // 4
    previews = {}
    for marker in ("pin", "clash"):
        delta = np.max(np.abs(png[f"{marker}-exposed"].astype(np.int16) - baseline), axis=2)
        exposed = {
            "changedPixels": int(np.count_nonzero(delta)),
            "pixelsAboveFourLevels": int(np.count_nonzero(delta > 4)),
            "changedOutsideClearLane": int(np.count_nonzero(delta[:, clear_limit:])),
        }
        require(exposed["pixelsAboveFourLevels"] >= 40 and exposed["changedOutsideClearLane"] == 0,
                f"{technique}: expected visible {marker} in the clear lane: {exposed}")
        previews[marker] = {"exposed": exposed}
        for stage in ("occluded", "clipped"):
            changed = int(np.count_nonzero(np.any(png[f"{marker}-{stage}"] != png["off"], axis=2)))
            require(changed == 0, f"{technique}: {marker} rendered {changed} pixels while {stage}")
            previews[marker][stage] = {"changedPixels": changed}
    require(not np.array_equal(png["pin-exposed"], png["clash-exposed"]),
            f"{technique}: the two marker controls produced identical previews")
    return {"previews": previews, "sceneLinearFramesExact": len(exr)}


def run_reference_hover(renderer, output, report, generate_only):
    bim = output / "reference-hover.bim"
    hover_depth_fixture(bim)
    stages = ("off", "clear", "opaque", "opaque-pick", "off-again", "error-off", "error-hover",
              "beauty-restored", "final-off")
    checks = report["checks"].setdefault("referenceHover", {})
    for technique in REFERENCE_BACKENDS:
        sequence = output / f"reference-hover-{technique}.sequence.json"
        frames, probes = hover_depth_sequence(sequence, (technique,), stages)
        png, exr = (record(renderer, output, None, bim, sequence, frames, technique, extension, report, generate_only,
                           probes=probes, reference_hover=True) for extension in ("png", "exr"))
        if generate_only:
            continue
        png_run, exr_run = report["runs"][-2:]
        require(png_run["cameraProjection"] == exr_run["cameraProjection"],
                f"{technique}: hover PNG and EXR camera projections differ")
        for preview, raw in zip(png_run["captures"], exr_run["captures"], strict=True):
            probe = preview["depthProbe"]
            require(probe == raw["depthProbe"] and preview["referencePath"] == raw["referencePath"],
                    f"{preview['kind']}: viewport hit or reference history differs between PNG and EXR")
            hit = probe["sceneInteraction"]
            if hit["bim"]:
                require(hit["rawGpuId"] > 0, f"{preview['kind']}: BIM hover did not hit the GPU pick buffer")
        png = {kind.split("/", 1)[-1]: image for kind, image in png.items()}
        exr = {kind.split("/", 1)[-1]: image for kind, image in exr.items()}
        checks[technique] = inspect_reference_hover(png, exr, technique)
        print(f"{technique}: {checks[technique]}", flush=True)


def inspect_reference_hover(png, exr, technique):
    import numpy as np

    raw = exr["off"].tobytes()
    require(float(exr["off"].max()) > .01, f"{technique}: scene-linear hover fixture is dark")
    for stage, pixels in exr.items():
        require(pixels.tobytes() == raw, f"{technique}: {stage} changed raw radiance")

    baseline = png["off"].astype(np.int16)
    clear = hover_zone_metrics(baseline, png["clear"].astype(np.int16), 0)
    opaque = hover_zone_metrics(baseline, png["opaque"].astype(np.int16), len(PIN_DEPTH_ZONES) - 1)
    require(all(zone["upperCyanPixels"] >= 20 and zone["changedOutsideZone"] == 0 for zone in (clear, opaque))
            and clear["lowerCyanPixels"] >= 20, f"{technique}: missing or misplaced hover ink: {clear}, {opaque}")
    require(opaque["lowerCyanPixels"] == opaque["lowerChangedPixels"] == 0,
            f"{technique}: hover leaked through the opaque cover: {opaque}")
    for stage in ("off-again", "final-off"):
        np.testing.assert_array_equal(png[stage], png["off"], err_msg=f"{technique}: pointer exit left hover ink")
    np.testing.assert_array_equal(png["error-hover"], png["error-off"],
                                  err_msg=f"{technique}: Standard error showed hover ink")
    np.testing.assert_array_equal(png["beauty-restored"], png["clear"],
                                  err_msg=f"{technique}: returning to Beauty did not restore hover")
    return {"previews": {"clear": clear, "opaque": opaque}, "sceneLinearFramesExact": len(exr),
            "pointerExitExact": True, "standardErrorHoverExcluded": True, "beautyHoverRestored": True}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true", help="Make a fresh run directory beneath the output.")
    parser.add_argument("--msaa", type=int, choices=(1, 4), default=1,
                        help="Sample count for a focused depth-ordering check")
    focused = parser.add_mutually_exclusive_group()
    focused.add_argument("--issue-pin-ordering-only", nargs="?", const="all", choices=("lit", "all"),
                         help="run only the depth-tested issue-pin sequence, optionally Lit only")
    focused.add_argument("--clash-marker-ordering-only", nargs="?", const="all", choices=("lit", "all"),
                         help="run only the depth-tested scripted clash-marker sequence, optionally Lit only")
    focused.add_argument("--bim-hover-ordering-only", nargs="?", const="all", choices=("lit", "all"),
                         help="run only the depth-tested BIM hover sequence, optionally Lit only")
    focused.add_argument("--mesh-hover-ordering-only", action="store_const", const="lit",
                         help="check primary mesh hover and OIT activation in an opaque scene")
    focused.add_argument("--section-cap-ordering-only", nargs="?", const="all", choices=("lit", "all"),
                         help="run only the depth-tested section cap sequence, optionally Lit only")
    focused.add_argument("--section-grid-ordering-only", nargs="?", const="all", choices=("lit", "all"),
                         help="run only the depth-tested cut-plane grid sequence, optionally Lit only")
    focused.add_argument("--ssr-technical-only", action="store_true",
                         help="check Technical and Hidden line contours with SSR Off and Confidence in both raster engines")
    focused.add_argument("--ssr-wireframe-only", action="store_true",
                         help="check the editor Wireframe Overlay in both raster engines with SSR Confidence")
    focused.add_argument("--ssr-editor-diagnostics-only", action="store_true",
                         help="check vertex markers and Normal Validation with SSR Off and Confidence at 1x and 4x")
    focused.add_argument("--reference-sections-only", action="store_true",
                         help="check section graphics in both reference backends and raw exports")
    focused.add_argument("--reference-markers-only", action="store_true",
                         help="check BIM issue pins and positioned clash markers in both reference backends and raw exports")
    focused.add_argument("--reference-hover-only", action="store_true",
                         help="check opaque depth and diagnostic exclusion for BIM hover in both reference backends")
    baseline = parser.add_mutually_exclusive_group()
    baseline.add_argument("--expect-missing-forward-annotations", action="store_true",
                          help="check the older capture format on a build without Forward annotations")
    baseline.add_argument("--expect-missing-forward-technical", action="store_true",
                          help="expect only Technical elevation to be missing from Forward raster")
    args = parser.parse_args()
    expect_missing = args.expect_missing_forward_annotations or args.expect_missing_forward_technical
    focused_check = next(((runner, mode) for runner, mode in (
        (run_pin_depth, args.issue_pin_ordering_only),
        (run_clash_depth, args.clash_marker_ordering_only),
        (run_hover_depth, args.bim_hover_ordering_only),
        (run_primary_mesh_hover, args.mesh_hover_ordering_only),
        (run_section_cap_depth, args.section_cap_ordering_only),
        (run_section_grid_depth, args.section_grid_ordering_only),
    ) if mode), None)
    reference_check = next((runner for runner, selected in (
        (run_reference_sections, args.reference_sections_only),
        (run_reference_markers, args.reference_markers_only),
        (run_reference_hover, args.reference_hover_only),
    ) if selected), None)
    ssr_check = next((runner for runner, selected in (
        (run_ssr_technical, args.ssr_technical_only),
        (run_ssr_wireframe, args.ssr_wireframe_only),
        (run_ssr_editor_diagnostics, args.ssr_editor_diagnostics_only),
    ) if selected), None)
    if focused_check and expect_missing:
        parser.error("The depth-ordering checks require working raster annotation pipelines")
    if reference_check and expect_missing:
        parser.error("Reference annotation checks require current capture diagnostics")
    if ssr_check and expect_missing:
        parser.error("SSR overlay checks require current raster overlay pipelines")
    if args.msaa != 1 and not focused_check:
        parser.error("Multisample testing requires a focused depth-ordering check")
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_BIM_FLOOR_PLAN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1 to run GPU captures")
        return 77
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    renderer, output = args.renderer.resolve(), args.output.resolve()
    if args.managed_output:
        output.mkdir(parents=True, exist_ok=True)
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    else:
        output.mkdir(parents=True)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = dict(passed=False, runs=[], checks={}, msaaSamples=args.msaa,
                  expectedMissingForwardAnnotations=args.expect_missing_forward_annotations,
                  expectedMissingForwardTechnical=args.expect_missing_forward_technical)
    if not args.generate_only:
        report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    try:
        if ssr_check or reference_check or focused_check:
            if ssr_check:
                ssr_check(renderer, output, report, args.generate_only)
            elif reference_check:
                reference_check(renderer, output, report, args.generate_only)
            else:
                check_ordering, scope = focused_check
                check_ordering(renderer, output, report, args.generate_only, lit_only=scope == "lit", samples=args.msaa)
            if not args.generate_only:
                require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["rendererSha256"], "Renderer changed")
                report["passed"] = True
            return 0
        model, bim = fixtures(output)
        frames = FRAMES if args.expect_missing_forward_annotations else FRAMES | TECHNICAL_FRAMES
        sequence = output / "annotations.sequence.json"
        sequence.write_text(json.dumps(sequence_plan(frames), indent=2) + "\n", encoding="utf-8")
        for technique in TECHNIQUES:
            png, exr = (record(renderer, output, model, bim, sequence, frames, technique, extension, report, args.generate_only)
                        for extension in ("png", "exr"))
            if not args.generate_only:
                missing_previews = ()
                if technique == "forward-raster":
                    if args.expect_missing_forward_annotations:
                        missing_previews = frames
                    elif args.expect_missing_forward_technical:
                        missing_previews = TECHNICAL_PREVIEWS
                checks = inspect(png, exr, missing_previews)
                report["checks"][technique] = checks
                print(technique, checks, flush=True)
        if not expect_missing:
            run_pin_depth(renderer, output, report, args.generate_only)
            run_clash_depth(renderer, output, report, args.generate_only)
            run_hover_depth(renderer, output, report, args.generate_only)
            run_section_cap_depth(renderer, output, report, args.generate_only)
            run_section_grid_depth(renderer, output, report, args.generate_only)
        if not args.generate_only:
            require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["rendererSha256"], "Renderer changed")
            report["passed"] = True
    finally:
        (output / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

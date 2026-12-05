"""Pick an ordinary IFC wall in Lit and Overview using production viewport input."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

import bim_service_routes_runtime_regression as routes


OPT_IN = "CONTAINER_RUN_GPU_BIM_OVERVIEW_PICKING"
WALL_CENTER = (3.325, .4, -1.65)
EMPTY_LIT_PIXEL = [5, 5]
EMPTY_OVERVIEW_PIXEL = [23, 30]
NO_MESH_NODE = (1 << 32) - 1


def write_sequence(path, overview, verify_hover=False):
    wall = routes.overview_pixel(WALL_CENTER) if overview else routes.front_pixel(WALL_CENTER)
    empty = EMPTY_OVERVIEW_PIXEL if overview else EMPTY_LIT_PIXEL
    stages = (("bloom-empty", routes.front_pixel(WALL_CENTER)), ("wall", wall),
              ("bloom-retained", routes.front_pixel(WALL_CENTER)), ("clear", empty)) if overview else (
                  ("wall", wall), ("clear", empty))
    if verify_hover:
        hover = (("hover-wall", wall), ("hover-bloom", routes.front_pixel(WALL_CENTER)),
                 ("hover-clear", empty)) if overview else (("hover-wall", wall), ("hover-clear", empty))
        stages = hover + stages
    events, samples = [], {}
    stride = 4 * (len(stages) + 1)
    for engine_index, technique in enumerate(routes.OVERVIEW_ENGINES):
        first = 1 + engine_index * stride
        events.extend((dict(frame=first, technique=technique,
                            bimServiceRoutes=routes.routes(enabled=False),
                            bimFloorPlan={**routes.FLOOR_PLAN, "enabled": False}),
                       dict(frame=first + 2, viewportPointer=dict(action="select", pixel=empty))))
        for index, (label, pixel) in enumerate(stages, start=1):
            frame = first + 4 * index
            action = "hover" if label.startswith("hover-") else "select"
            events.append(dict(frame=frame, viewportPointer=dict(action=action, pixel=pixel)))
            samples[technique, label] = frame + 1
    routes.save(path, dict(schemaVersion=1, frames=max(samples.values()),
                           sampleFrames=list(samples.values()), events=events))
    return samples, dict(stages)


def capture_mode(args, renderer, output, model, camera, overview, report):
    mode = "overview" if overview else "lit"
    lane = output / mode
    lane.mkdir()
    target, log, sequence = lane / "wall.png", lane / "renderer.log", lane / "events.json"
    samples, picks = write_sequence(sequence, overview, args.verify_hover)
    command = [str(renderer), "--model", str(camera), "--gltf-camera-node", "1",
               "--bim-model", str(model), "--import-scale", "1", "--hidden", "--validation",
               "--width", str(routes.WIDTH), "--height", str(routes.HEIGHT), "--msaa", "1",
               "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query",
               "--render-technique", routes.OVERVIEW_ENGINES[0], "--display-mode", mode,
               "--tone-map", "neutral", "--exposure", "1", "--sky", "plain",
               "--sky-horizon", ".15", ".15", ".15", "--directional-intensity", "4",
               "--directional-direction", "-.2", "-.25", "-1", "--environment-intensity", ".5",
               "--fixed-dt", ".016666667", "--capture-sequence", str(sequence),
               "--screenshot", str(target), "--screenshot-viewport"]
    record = report["lanes"][mode] = dict(command=command, log=str(log), picks=picks, captures={})
    routes.save(lane / "command.json", command)
    if args.generate_only:
        return {}
    environment = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if args.layer_dir:
        environment["VK_LAYER_PATH"] = str(args.layer_dir.resolve())
    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=renderer.parent, env=environment,
                                 stdout=stream, stderr=subprocess.STDOUT, timeout=220,
                                 creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    record["exitCode"] = process.returncode
    messages = log.read_text(encoding="utf-8", errors="replace")
    routes.require(process.returncode == 0 and not routes.validation_log_error(messages)
                   and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages,
                   f"Vulkan capture failed: {log}")
    captures = {}
    for (technique, label), frame in samples.items():
        image = routes.sample_path(target, frame, max(samples.values()))
        captures[technique, label] = routes.read_capture(image, model, technique, False, overview=overview)
        state = json.loads(image.with_suffix(".telemetry.json").read_bytes())
        gui = state["gui"]
        record["captures"][f"{technique}/{label}"] = dict(
            image=str(image), build=state["build"], selectedBimObjectIndex=gui["selectedBimObjectIndex"],
            selectedMeshNodeId=gui["selectedMeshNodeId"], status=gui["status"])
        if args.verify_hover:
            record["captures"][f"{technique}/{label}"]["hoveredBimObjectIndex"] = gui.get("hoveredBimObjectIndex")
        if args.expected_revision:
            routes.require(state["build"]["revision"] == args.expected_revision, state["build"])
    return captures


def check_evidence(output, report, captures):
    import numpy as np

    errors = []
    for technique in routes.OVERVIEW_ENGINES:
        rows = {mode: report["lanes"][mode]["captures"] for mode in ("lit", "overview")}
        selected = rows["lit"][f"{technique}/wall"]
        wall_index = selected["selectedBimObjectIndex"]
        if wall_index < 0 or f"[{routes.GUIDS['wall']}]" not in selected["status"]:
            errors.append(f"{technique}: Lit control did not select the fixture wall: {selected}")
        for mode, labels in (("lit", ("wall", "clear")),
                             ("overview", ("bloom-empty", "wall", "bloom-retained", "clear"))):
            hover_labels = ()
            if report.get("verifyHover", False):
                hover_labels = ("hover-wall", "hover-bloom", "hover-clear") if mode == "overview" else (
                    "hover-wall", "hover-clear")
                labels = hover_labels + labels
            for label in labels:
                row = rows[mode][f"{technique}/{label}"]
                expected = wall_index if label in ("wall", "bloom-retained") else -1
                if row["selectedBimObjectIndex"] != expected or row["selectedMeshNodeId"] != NO_MESH_NODE:
                    errors.append(f"{technique}/{mode}/{label}: expected wall index {expected}, got {row}")
                if label in hover_labels:
                    expected_hover = wall_index if label == "hover-wall" else -1
                    if row["hoveredBimObjectIndex"] != expected_hover:
                        errors.append(f"{technique}/{mode}/{label}: expected hover index {expected_hover}, got {row}")
                _, _, metadata = captures[mode][technique, label]
                route = metadata["serviceRoutes"]
                routes.require(not route["enabled"] and route["plumbingSegments"] == route["electricalSegments"] == 0
                               and not metadata["floorPlan"]["requested"],
                               f"{technique}/{mode}/{label}: an overlay could intercept the ordinary body pick")
        # A geometric witness and camera check establish that both picks are
        # inside the same represented wall, independently of selection output.
        points = {}
        for mode, point in (("lit", routes.front_pixel(WALL_CENTER)),
                            ("overview", routes.overview_pixel(WALL_CENTER))):
            pixels, matrix, _ = captures[mode][technique, "clear"]
            _, other_matrix, _ = captures[mode][technique, "wall"]
            np.testing.assert_array_equal(matrix, other_matrix)
            x, y = point
            patch = pixels[y-1:y+2, x-1:x+2]
            blank_point = (2.65, .4, -1.65)
            bx, by = (routes.overview_pixel(blank_point) if mode == "overview"
                      else routes.front_pixel(blank_point))
            blank = pixels[by-1:by+2, bx-1:bx+2]
            contrast = int(np.max(np.abs(patch.mean(axis=(0, 1)) - blank.mean(axis=(0, 1)))))
            points[mode] = dict(pixel=point, bodyRgb=np.mean(patch, axis=(0, 1)).tolist(),
                                emptyRgb=np.mean(blank, axis=(0, 1)).tolist(), contrast=contrast)
            if contrast < 10:
                errors.append(f"{technique}/{mode}: picked pixel has no visible wall/background contrast: {points[mode]}")
        np.testing.assert_array_equal(captures["lit"][technique, "wall"][1],
                                      captures["overview"][technique, "wall"][1])
        # The raw Lit wall coordinate now lands in Overview's Bloom tile.
        # Bloom is disabled, so this is a visibly empty diagnostic pixel.
        bx, by = routes.front_pixel(WALL_CENTER)
        bloom = captures["overview"][technique, "bloom-empty"][0][by-1:by+2, bx-1:bx+2]
        bloom_max = int(np.max(bloom))
        if bloom_max > 2:
            errors.append(f"{technique}: the diagnostic negative pixel was not empty: maximum RGB {bloom_max}")
        report.setdefault("measurements", {})[technique] = dict(
            wallIndex=wall_index, wallPoints=points, bloomPixel=[bx, by], bloomMaxRgb=bloom_max)
    # Keep both engines' red screenshots and identities before reporting any
    # selection failure; the first wrong Overview pick must not mask the rest.
    report["selectionErrors"] = errors
    routes.save(output / "ordinary-pick-evidence.json", report)
    routes.require(not errors, "\n".join(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--expected-revision")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--verify-hover", action="store_true",
                        help="Also require ordinary wall hover telemetry and clearing on empty/diagnostic pixels")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(OPT_IN) != "1":
        print(f"SKIP: set {OPT_IN}=1 to run GPU captures")
        return 77
    renderer, output = args.renderer.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    print(f"Ordinary BIM picking evidence: {output}", flush=True)
    model, camera = output / "service-routes.ifc", output / "calibrated-cameras.gltf"
    routes.write_ifc(model)
    routes.write_camera(camera)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = dict(passed=False, generatedOnly=args.generate_only, verifyHover=args.verify_hover,
                  lanes={}, wallGuid=routes.GUIDS["wall"])
    if not args.generate_only:
        report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    try:
        captures = {mode: capture_mode(args, renderer, output, model, camera, mode == "overview", report)
                    for mode in ("lit", "overview")}
        if not args.generate_only:
            check_evidence(output, report, captures)
            report["passed"] = True
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        routes.save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

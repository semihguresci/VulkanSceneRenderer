"""Verify that editor vertex markers, normal tints and normal lines preserve 4x glass."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from bim_floor_plan_runtime_regression import read_capture
from bim_native_transparency_runtime_regression import sample_path, save
from bim_technical_transparency_runtime_regression import ZONES
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import TECHNIQUES, require
from msaa_attachment_capabilities_runtime_regression import VALIDATION, layer_environment, layer_files, verify_layers
from msaa_wireframe_overlays_runtime_regression import (
    HEIGHT, OIT_PASSES, RGB_TOLERANCE, WIDTH, combined_fixture, project, record, revealage_probes, srgb, tile,
)


GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_EDITOR_DIAGNOSTICS"
PHASES = ("off", "vertices", "normals", "off-again")
TARGET_Y = (1.16, 2.19)
TARGET_HALF_WIDTH = .23
WALL_SLOPE_XY = (2., 1.25)
EXR_TOLERANCE = .002


def write_sequence(sequence):
    events = [{"frame": 2, "viewportPointer": {"action": "select", "pixel": [8, 8]}}]
    for index, style in enumerate(PHASES):
        event = dict(frame=4 * index + 1, editorDiagnostics=dict(vertices=style == "vertices",
                                                                  normalValidation=style == "normals"))
        if index == 0:
            event["orthographic"] = True
        events.append(event)
    save(sequence, dict(schemaVersion=1, frames=4 * len(PHASES), sampleFrames=list(range(4, 4 * len(PHASES) + 1, 4)),
                        events=sorted(events, key=lambda event: event["frame"])))


def wall_depth(x, y, center):
    return WALL_SLOPE_XY[0] * (x - center) + WALL_SLOPE_XY[1] * (y - sum(TARGET_Y) / 2)


def diagnostics_fixture(model, bim, *, opaque_only=False):
    witness = combined_fixture(model, bim, opaque_only=opaque_only)
    auxiliary = json.loads(bim.read_bytes())
    # Tilt both axes without moving corners on screen. The normals then cross
    # several source rows, so the downsampled Lit tile can see their lines.
    centers = {f"{zone}-wall": center for zone, center, _ in ZONES}
    for mesh, element in zip(auxiliary["meshes"], auxiliary["elements"], strict=True):
        center = centers.get(element["guid"])
        if center is not None:
            coordinates = mesh["coordinates"]
            for offset in range(0, len(coordinates), 3):
                coordinates[offset + 1] = -wall_depth(coordinates[offset], coordinates[offset + 2], center)
    # No opaque backing under the clear translucent wall. A blue face tint
    # here can only come from the wall. Other zones keep the depth controls.
    clear_back = next(element["mesh_id"] for element in auxiliary["elements"] if element["guid"] == "clear-panel-0")
    auxiliary["meshes"] = [mesh for mesh in auxiliary["meshes"] if mesh["mesh_id"] != clear_back]
    auxiliary["elements"] = [element for element in auxiliary["elements"] if element["mesh_id"] != clear_back]
    save(bim, auxiliary)
    return witness


def check_revealage(captures, camera, witness, stats, failures, *, legacy):
    import numpy as np

    masks = revealage_probes(camera, witness)
    panels = {"Transparency": tile(0, 2)[2], "Revealage": tile(1, 2)[2]}
    for style, pixels in captures.items():
        expected_half = 255 if legacy and style in ("vertices", "normals") else srgb(.625)
        row = stats[style] = {}
        for name, expected in (("glass", srgb(.25)), ("half-glass", expected_half), ("opaque", 255)):
            samples = pixels[masks[name]]
            row[name] = dict(pixelCount=len(samples), expected=[expected] * 3, actual=np.unique(samples, axis=0).tolist())
            if np.max(np.abs(samples - expected)) > RGB_TOLERANCE:
                failures.append(f"{style}: {name} Revealage {row[name]}")
        if not legacy:
            for panel, mask in panels.items():
                maximum = int(np.max(np.abs(pixels[mask] - captures["off"][mask])))
                row[f"{panel}MaxDelta"] = maximum
                if maximum > RGB_TOLERANCE:
                    failures.append(f"{style}: editor diagnostic changed Overview {panel} by {maximum}")


def check_visible(captures, camera, stats, failures, *, overview):
    import numpy as np

    off, vertices, normals = (captures[phase] for phase in ("off", "vertices", "normals"))
    if not np.array_equal(captures["off-again"], off):
        failures.append("Turning off editor diagnostics left stale pixels")
    if overview:
        sx, sy, lit = tile(0, 0)
    else:
        sy, sx = np.indices((HEIGHT, WIDTH), dtype=np.float64) + .5
        lit = np.ones(sy.shape, dtype=bool)
    vertex_delta = np.max(np.abs(vertices - off), axis=2)
    blue_shift = (normals[..., 2] - normals[..., 0]) - (off[..., 2] - off[..., 0])
    normal_delta = np.max(np.abs(normals - off), axis=2)

    for zone, center, _ in ZONES:
        corners = [(x, y, wall_depth(x, y, center))
                   for x in (center - TARGET_HALF_WIDTH, center + TARGET_HALF_WIDTH) for y in TARGET_Y]
        corner_mask = np.zeros(lit.shape, dtype=bool)
        screen = project(corners, camera)
        for x, y in screen:
            corner_mask |= (np.abs(sx - x) < 4.5) & (np.abs(sy - y) < 4.5)
        interior = lit & (sx > screen[:, 0].min() + 4) & (sx < screen[:, 0].max() - 4)
        interior &= (sy > screen[:, 1].min() + 4) & (sy < screen[:, 1].max() - 4)

        # Use the local blue face as the color control for the cyan/yellow
        # shafts and tips, which can mix with blue during downsampling.
        inner_face = interior & (np.abs(sx - np.mean(screen[:, 0])) < 10)
        face_green = int(np.median(normals[..., 1][inner_face]))
        tip = (normals[..., 1] > face_green + 10) & (normals[..., 0] > 30) & (normal_delta > 8)
        base_indices = ((0, 2, 3), (0, 3, 1))
        points = np.array(corners)
        centroids = np.stack([points[list(triangle)].mean(axis=0) for triangle in base_indices])
        normal = np.array((-WALL_SLOPE_XY[0], -WALL_SLOPE_XY[1], 1.))
        normal /= np.linalg.norm(normal)
        endpoints = project(np.concatenate((centroids, centroids + .16 * normal)), camera)
        line_mask = np.zeros(lit.shape, dtype=bool)
        for start, finish in zip(endpoints[:2], endpoints[2:], strict=True):
            dx, dy = finish - start
            px, py = sx - start[0], sy - start[1]
            fraction = (px * dx + py * dy) / (dx * dx + dy * dy)
            distance = np.abs(px * dy - py * dx) / np.hypot(dx, dy)
            line_mask |= (fraction > .2) & (fraction < 1.15) & (distance < 3.)
        stats[zone] = dict(markerPixels=int(np.count_nonzero(vertex_delta[lit & corner_mask] > 8)),
                           tintPixels=int(np.count_nonzero(blue_shift[interior] > 15)),
                           tipPixels=int(np.count_nonzero(tip & line_mask & interior)))

    if any(row["markerPixels"] == 0 for row in stats.values()):
        failures.append(f"Vertex markers disappeared in a covered or clear zone: {stats}")
    if stats["clear"]["tintPixels"] < 15:
        failures.append(f"Face tint disappeared on the clear translucent wall: {stats}")
    if (stats["clear"]["tipPixels"] < 1 or stats["rear"]["tipPixels"] < 1
            or stats["front"]["tipPixels"] != 0 or stats["opaque"]["tipPixels"] != 0):
        failures.append(f"Incorrect front/rear/opaque depth ordering of normal tips: {stats}")


def record_direct(renderer, output, technique, mode, base_command, camera, env, library, row, *, generate_only):
    image = output / f"{technique}-{mode}.{'exr' if mode == 'raw' else 'png'}"
    log = image.with_suffix(".log")
    command = list(base_command)
    command[command.index("--display-mode") + 1] = "lit"
    command[command.index("--screenshot") + 1] = str(image)
    row.update(command=command, log=str(log), captures={})
    save(image.with_suffix(".command.json"), command)
    if generate_only:
        return {}

    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                 timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    log_text = log.read_text(encoding="utf-8", errors="replace")
    require(process.returncode == 0 and not validation_log_error(log_text), f"Vulkan capture failed: {log}")
    verify_layers(log_text, library, None)

    captures = {}
    for index, phase in enumerate(PHASES, start=1):
        sample_image = sample_path(image, 4 * index, 4 * len(PHASES))
        sample = read_capture(sample_image, 4 * index, technique, extent=(WIDTH, HEIGHT))
        state, metadata = sample["state"], sample["metadata"]
        active = {entry["name"] for entry in state["passes"] if entry["active"]}
        require(state["msaaSamples"] == 4 and not state["taa"]["enabled"] and not state["oit"]["overflowed"]
                and state["camera"]["unjitteredViewProjColumns"] == camera and OIT_PASSES <= active
                and int(metadata.get("displayMode", 0)) == 0, f"Incorrect direct capture state: {sample_image}")
        row["captures"][phase] = dict(image=str(sample_image), revision=state["build"]["revision"],
                                       activePasses=sorted(active), decodedSha256=sample["decodedSha256"])
        captures[phase] = sample["pixels"] if mode == "raw" else sample["pixels"].astype("int16")
    return captures


def check_raw(captures, stats, failures):
    import numpy as np

    off = captures["off"]
    require(off.max() > .5, "Empty scene-linear control")
    for phase in PHASES[1:]:
        delta = np.max(np.abs(captures[phase] - off), axis=-1)
        stats[phase] = dict(maxLinearDelta=float(delta.max()), changedPixels=int(np.count_nonzero(delta)),
                            pixelsAboveTolerance=int(np.count_nonzero(delta > EXR_TOLERANCE)))
        if stats[phase]["pixelsAboveTolerance"]:
            failures.append(f"{phase}: editor diagnostic changed scene-linear capture: {stats[phase]}")


def check_opaque_passes(row, failures):
    for phase, capture in row["captures"].items():
        actual = OIT_PASSES.intersection(capture["activePasses"])
        expected = OIT_PASSES if phase in ("vertices", "normals") else set()
        if actual != expected:
            failures.append(f"Opaque-only {phase}: expected {sorted(expected)}, got {sorted(actual)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    parser.add_argument("--expect-legacy-edge-hole", action="store_true")
    parser.add_argument("--direct-controls", action="store_true", help="Also verify full Lit and raw EXR captures.")
    parser.add_argument("--opaque-controls", action="store_true", help="Verify editor diagnostics schedule OIT with opaque geometry alone.")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run GPU captures")
        return 77
    if not args.generate_only and not args.layer_dir:
        parser.error("GPU validation requires --layer-dir")
    if args.expect_legacy_edge_hole and (args.direct_controls or args.opaque_controls):
        parser.error("Direct and opaque-only controls apply to fixed builds")
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    renderer, output = args.renderer.resolve(strict=not args.generate_only), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    print(f"Captures: {output}", flush=True)
    library, layer, env = None, None, {}
    if args.layer_dir:
        layer_dir = args.layer_dir.resolve(strict=True)
        library, layer = layer_files(layer_dir, VALIDATION)
        env = layer_environment(output, {}, layer_dir, None)
    model, bim, sequence = output / "edge.gltf", output / "tilted-walls.bim", output / "events.json"
    witness = diagnostics_fixture(model, bim)
    write_sequence(sequence)
    if args.opaque_controls:
        opaque = output / "opaque-only"
        opaque.mkdir()
        opaque_model, opaque_bim = opaque / "edge.gltf", opaque / "tilted-walls.bim"
        diagnostics_fixture(opaque_model, opaque_bim, opaque_only=True)
    report = dict(passed=False, generatedOnly=args.generate_only, legacy=args.expect_legacy_edge_hole,
                  validationLayer=layer, runs={}, checks={}, failures=[],
                  rendererSha256=None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest())
    try:
        for technique in args.technique or TECHNIQUES:
            rows = report["runs"][technique] = {"overview": {}}
            images, camera = record(renderer, output, model, bim, sequence, technique, env, library, PHASES,
                                    rows["overview"], opaque_only=False, generate_only=args.generate_only)
            if args.direct_controls:
                direct = {mode: record_direct(renderer, output, technique, mode, rows["overview"]["command"], camera,
                                              env, library, rows.setdefault(mode, {}), generate_only=args.generate_only)
                          for mode in ("lit", "raw")}
            if args.opaque_controls:
                opaque_images, opaque_camera = record(renderer, opaque, opaque_model, opaque_bim, sequence,
                                                      technique, env, library, PHASES, rows.setdefault("opaque", {}),
                                                      opaque_only=True, generate_only=args.generate_only)
            if args.generate_only:
                continue
            findings, errors = {}, []
            check_revealage(images, camera, witness, findings.setdefault("revealage", {}), errors,
                            legacy=args.expect_legacy_edge_hole)
            if not args.expect_legacy_edge_hole:
                check_visible(images, camera, findings.setdefault("overviewVisible", {}), errors, overview=True)
            if args.direct_controls:
                check_visible(direct["lit"], camera, findings.setdefault("litVisible", {}), errors, overview=False)
                check_raw(direct["raw"], findings.setdefault("sceneLinear", {}), errors)
            if args.opaque_controls:
                check_opaque_passes(rows["opaque"], errors)
                check_visible(opaque_images, opaque_camera, findings.setdefault("opaqueVisible", {}), errors,
                              overview=True)
            report["checks"][technique] = findings
            report["failures"].extend(f"{technique}: {error}" for error in errors)
            print(technique, findings, flush=True)
        if not args.generate_only:
            require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["rendererSha256"], "Renderer changed")
            require(not report["failures"], "\n".join(report["failures"]))
            report["passed"] = True
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

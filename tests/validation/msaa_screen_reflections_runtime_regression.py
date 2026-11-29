"""Check that a Deferred SSR contribution stays with the opaque sample that received it."""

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
from screen_reflections_runtime_regression import (
    Asset, CARD_CENTER, EYE, FOV, HEIGHT, TARGET, WIDTH, analytic_hit, camera_axes, card_point,
    project_point, read_linear,
)


TECHNIQUE = "deferred-raster"
GLASS_ALPHA = .75
FRAMES = {"clear1": (4, 1, ()), "clear4": (9, 4, ()),
          "mirror-glass4": (13, 4, (3,)), "rough-glass4": (17, 4, (4,))}
GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_SCREEN_REFLECTIONS"
GREEN_TOLERANCE = .004
REFLECTION_TOLERANCE = .012


def write_fixture(path):
    (x, y), _, hit, distance = analytic_hit()
    edge = x + .5
    asset = Asset()
    asset.model["nodes"].clear()
    asset.model["extensionsUsed"] = ["KHR_materials_unlit"]

    def add_quad(name, corners, normal, material):
        index = len(asset.model["meshes"])
        asset.model["nodes"].append(dict(name=name, mesh=index))
        asset.model["materials"].append(dict(doubleSided=True, **material))
        attributes = dict(POSITION=asset.accessor("VEC3", corners), NORMAL=asset.accessor("VEC3", [normal] * 4))
        indices = asset.accessor("SCALAR", (0, 1, 2, 0, 2, 3), 5123, indices=True)
        asset.model["meshes"].append(dict(primitives=[dict(attributes=attributes, indices=indices, material=index)]))

    forward, right, up = camera_axes(TARGET)
    focal = HEIGHT * .5 / np.tan(np.deg2rad(FOV * .5))

    def floor_point(px, py):
        ray = forward + right * ((px - WIDTH * .5) / focal) + up * ((HEIGHT * .5 - py) / focal)
        return EYE - ray * (EYE[1] / ray[1])

    def rect(project, left, right, top, bottom):
        return [project(px, py) for px, py in ((left, bottom), (right, bottom), (right, top), (left, top))]

    for name, roughness, left, right_edge in (("Metal mirror", .045, x - 72., edge),
                                              ("Rough receiver", .90, edge, x + 72.)):
        corners = rect(floor_point, left, right_edge, y - 36., y + 46.)
        add_quad(name, corners, (0, 1, 0), dict(pbrMetallicRoughness={
            "baseColorFactor": [.95, .95, .95, 1.], "metallicFactor": 1., "roughnessFactor": roughness}))

    cx, cy, cz = CARD_CENTER
    unlit = {"KHR_materials_unlit": {}}
    card = [(cx + dx, cy + dy, cz) for dx, dy in ((-.63, -.55), (.63, -.55), (.63, .55), (-.63, .55))]
    add_quad("Red reflection source", card, (0, 0, 1),
             dict(pbrMetallicRoughness=dict(baseColorFactor=[1., 0., 0., 1.]), extensions=unlit))

    # The Vulkan 4× sample pattern puts two samples on either side of x+.5.
    # Both panes use the same screen-space seam as the opaque materials.
    def glass_point(px, py):
        return card_point(px, py, 2.0, TARGET)

    for name, left, right_edge in (("Glass over mirror", x - 26., edge), ("Glass over rough", edge, x + 26.)):
        corners = rect(glass_point, left, right_edge, y - 20., y + 20.)
        add_quad(name, corners, (0, 0, 1), dict(pbrMetallicRoughness=dict(baseColorFactor=[0., 1., 0., GLASS_ALPHA]),
                                              alphaMode="BLEND", extensions=unlit))

    asset.model["scenes"][0]["nodes"] = list(range(len(asset.model["nodes"])))
    asset.write(path)
    for project in (floor_point, glass_point):
        for py in (y - 8., y + 8.):
            np.testing.assert_allclose(project_point(project(edge, py)), [edge, py], rtol=0, atol=1e-10)
    return dict(receiverPixel=[x, y], sampleBoundaryX=edge, analyticHitPixel=hit.tolist(),
                analyticHitDistance=distance)


def write_sequence(path):
    frames = [frame for frame, _, _ in FRAMES.values()]

    def visibility(frame, source_node, visible):
        return dict(frame=frame, nodeFlags=dict(sourceNode=source_node, visible=visible))

    save(path, dict(schemaVersion=1, frames=max(frames), sampleFrames=frames,
                    events=[visibility(1, 3, False), visibility(2, 4, False), dict(frame=6, samples=4),
                            visibility(10, 3, True), visibility(14, 3, False), visibility(15, 4, True)]))


def capture(renderer, output, model, sequence, mode, args, row):
    image = output / f"ssr-{mode}.exr"
    log = image.with_suffix(".log")
    command = capture_command(renderer, model, sequence, image, TECHNIQUE)
    option_values = {"--width": [WIDTH], "--height": [HEIGHT], "--directional-intensity": [0],
                     "--camera-position": EYE, "--camera-target": TARGET, "--camera-fov": [FOV]}
    for flag, values in option_values.items():
        argument = command.index(flag) + 1
        command[argument:argument + len(values)] = list(map(str, values))
    command += ["--screen-reflections", mode, "--no-screen-reflections-history"]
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

    images = {}
    for label, (frame, samples, visible_panes) in FRAMES.items():
        path = sample_path(image, frame, FRAMES["rough-glass4"][0])
        state_path = path.with_suffix(".telemetry.json")
        state = json.loads(state_path.read_bytes())
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        reflection = state.get("screenReflections") or {}
        nodes = {entry["sourceIndex"]: entry for entry in state["gltfNodeFlags"]["nodes"] if entry["sourceIndex"] >= 0}
        visible = tuple(sorted(src for src, node in nodes.items() if node["effectiveVisible"]))
        require(state["technique"] == TECHNIQUE and state["validationEnabled"] and state["msaaSamples"] == samples
                and not state["taa"]["enabled"] and not state["oit"]["overflowed"]
                and ("ScreenReflections" in passes) == (mode != "off")
                and not reflection.get("historyAvailable") and not reflection.get("rayFallbackActive")
                and ("OitClear" in passes) == bool(visible_panes) and ("OitResolve" in passes) == bool(visible_panes),
                f"Unexpected SSR or transparency runtime state: {state_path}, {reflection}, {sorted(passes)}")
        require(Path(state["scene"]["primary"]).resolve() == model and state["scene"]["primaryObjectCount"] == 5
                and set(nodes) == set(range(5)) and visible == (0, 1, 2, *visible_panes),
                f"Unexpected primary scene or visibility at {state_path}: {state['scene']}, {visible}")
        row["captures"][label] = dict(image=str(path), build=state["build"], telemetry=str(state_path),
                                      samples=samples, activePasses=sorted(passes), screenReflections=reflection,
                                      cameraProjection=state["camera"]["unjitteredViewProjColumns"],
                                      visibleSourceNodes=visible)
        images[label] = read_linear(path, (WIDTH, HEIGHT))
    return images


def compare(images, receiver_pixel, evidence, expect_legacy):
    x, y = receiver_pixel
    rows = slice(y - 4, y + 5)
    red_channel, green_channel = 0, 1
    delta = {label: images["high"][label] - images["off"][label] for label in FRAMES}
    for label in ("clear1", "clear4"):
        require(float(np.min(delta[label][rows, x - 4, red_channel])) > .15,
                f"{label}: Missing red SSR contribution on the fully reflective control")
        np.testing.assert_allclose(delta[label][rows, x + 4], 0., atol=REFLECTION_TOLERANCE, rtol=0,
                                   err_msg=f"{label}: SSR affected the fully rough material")

    clear = delta["clear4"][rows, x, red_channel]
    mirror_glass = delta["mirror-glass4"][rows, x, red_channel]
    rough_glass = delta["rough-glass4"][rows, x, red_channel]
    expected_green = GLASS_ALPHA * .5
    for label in ("mirror-glass4", "rough-glass4"):
        np.testing.assert_allclose(images["off"][label][rows, x, green_channel], expected_green,
                                   atol=GREEN_TOLERANCE, rtol=0, err_msg=f"{label}: expected half-glass coverage")

    greens = {label: images["high"][label][rows, x, green_channel] for label in ("mirror-glass4", "rough-glass4")}
    mirror_error = float(np.max(np.abs(mirror_glass - (1. - GLASS_ALPHA) * clear)))
    rough_error = float(np.max(np.abs(rough_glass - clear)))
    evidence.update(comparedPixels=len(clear), unoccludedDelta=clear.tolist(), mirrorCoveredDelta=mirror_glass.tolist(),
                    roughCoveredDelta=rough_glass.tolist(), mirrorCoveredMaxError=mirror_error,
                    roughCoveredMaxError=rough_error, greenWithReflections={k: v.tolist() for k, v in greens.items()})
    if expect_legacy:
        require(all(float(np.min(np.abs(green - expected_green))) > .3 for green in greens.values()),
                f"Legacy SSR did not expose a full/missing single-sample glass edge: {evidence}")
    else:
        require(float(np.min(clear)) > .075, f"No visible SSR on the partially reflective control: {evidence}")
        for label, green in greens.items():
            np.testing.assert_allclose(green, expected_green, atol=GREEN_TOLERANCE, rtol=0,
                                       err_msg=f"{label}: SSR changed the glass coverage")
        require(max(mirror_error, rough_error) <= REFLECTION_TOLERANCE,
                f"SSR contribution did not follow the reflective samples: {evidence}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--expect-legacy", action="store_true", help="verify the resolved-depth legacy route")
    args = parser.parse_args()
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
    write_sequence(sequence)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = dict(rendererSha256=None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest(),
                  generatedOnly=args.generate_only, expectedLegacy=args.expect_legacy, fixture=fixture,
                  runs={}, comparisons={}, passed=False)
    try:
        images = {}
        for mode in ("off", "high"):
            row = report["runs"][mode] = {}
            images[mode] = capture(renderer, output, model, sequence, mode, args, row)
        if not args.generate_only:
            projection = report["runs"]["off"]["captures"]["clear4"]["cameraProjection"]
            require(all(sample["cameraProjection"] == projection for row in report["runs"].values()
                        for sample in row["captures"].values()), "Camera changed across SSR captures")
            compare(images, fixture["receiverPixel"], report["comparisons"], args.expect_legacy)
            print(report["comparisons"], flush=True)
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

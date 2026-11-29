"""Check that a Deferred SSR contribution stays with the opaque sample that received it."""

import argparse
from array import array
import hashlib
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

from bim_native_transparency_runtime_regression import sample_path, save
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import capture_command, require
from screen_reflections_runtime_regression import (
    Asset, CARD_CENTER, EYE, FOV, HEIGHT, RASTER_TECHNIQUES, TARGET, WIDTH, analytic_hit, camera_axes, card_point,
    fixture as reflection_fixture, history_trail, project, project_point, read_linear,
)


TECHNIQUE = "deferred-raster"
GLASS_ALPHA = .75
FRAMES = {"clear1": (4, 1, ()), "clear4": (9, 4, ()),
          "mirror-glass4": (13, 4, (3,)), "rough-glass4": (17, 4, (4,))}
GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_SCREEN_REFLECTIONS"
GREEN_TOLERANCE = .004
REFLECTION_TOLERANCE = .012
FOG_DENSITY = .14
SLAB_DENSITY = .6
SLAB_VOXEL = .0625
SLAB_DIMENSIONS = (24, 28, 12)
SLAB_MINIMUM = (-.5, 1.25, 3.25)
GLASS_Z = 2.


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
        return card_point(px, py, GLASS_Z, TARGET)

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


def medium_options(args, output, fixture):
    options = []
    if args.medium in ("fog", "both"):
        options.extend(("--volumetric-fog", "high", "--fog-density", str(FOG_DENSITY),
                        "--fog-albedo", "0", "--fog-distance", "20"))
    if args.medium in ("openvdb", "both"):
        sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "python"))
        from container_openvdb import DenseType, DenseVolume, GridClass, write_dense_array

        source, slab = output / "absorber.cvarr", output / "absorber.vdb"
        cells = math.prod(SLAB_DIMENSIONS)
        voxel = SLAB_VOXEL
        dense = DenseVolume(DenseType.FLOAT32, SLAB_DIMENSIONS, array("f", [1.]) * cells, bytearray([1]) * cells,
                            origin=(0, 0, 0), linear=(voxel, 0., 0., 0., voxel, 0., 0., 0., voxel),
                            translation=tuple(edge + voxel / 2 for edge in SLAB_MINIMUM), grid_name="density",
                            grid_class=GridClass.FOG_VOLUME)
        write_dense_array(source, dense)
        tool = args.tool.resolve(strict=True)
        with (output / "openvdb-tool.log").open("w", encoding="utf-8") as log:
            subprocess.run([str(tool), "--dense-import", str(source), str(slab)], cwd=tool.parent,
                           stdout=log, stderr=subprocess.STDOUT, timeout=60, check=True)
        require(slab.is_file() and slab.stat().st_size > 0, f"OpenVDB tool did not create {slab}")
        # A common foreground slab intersects the tested glass and receiver
        # rays. It never overlaps either surface, so it attenuates both paths.
        upper = np.array(SLAB_MINIMUM) + np.array(SLAB_DIMENSIONS) * SLAB_VOXEL
        x, y = fixture["receiverPixel"]
        for z in (SLAB_MINIMUM[2], upper[2]):
            for dx in (-7, 7):
                for dy in (-7, 7):
                    point = card_point(x + dx, y + dy, z, TARGET)
                    require(np.all(point[:2] > np.array(SLAB_MINIMUM[:2]) + voxel) and
                            np.all(point[:2] < upper[:2] - voxel), f"A control ray misses the VDB slab at {point}")
        fixture["foregroundSlab"] = dict(path=str(slab), minimum=list(SLAB_MINIMUM), maximum=upper.tolist(),
                                         voxel=voxel, extinction=SLAB_DENSITY, nativeSparse=args.native_sparse)
        options.extend(("--vdb-volume", str(slab), "--vdb-grid", "density", "--vdb-resolution", str(max(SLAB_DIMENSIONS)),
                        "--vdb-density", str(SLAB_DENSITY), "--vdb-scattering", "0", "0", "0", "--vdb-emission-scale", "0"))
        if args.native_sparse:
            options.append("--vdb-sparse")
    return options


def capture_linear(renderer, output, model, sequence, name, mode, args, row, *, startup_samples=1,
                   target=TARGET, history=False, ray=False, extra_options=()):
    image = output / f"ssr-{name}.exr"
    log = image.with_suffix(".log")
    command = capture_command(renderer, model, sequence, image, args.technique, startup_samples=startup_samples)
    option_values = {"--width": [WIDTH], "--height": [HEIGHT], "--directional-intensity": [0],
                     "--camera-position": EYE, "--camera-target": target, "--camera-fov": [FOV]}
    for flag, values in option_values.items():
        argument = command.index(flag) + 1
        command[argument:argument + len(values)] = list(map(str, values))
    command += ["--screen-reflections", mode]
    if not history:
        command.append("--no-screen-reflections-history")
    if ray:
        command.remove("--no-ray-query")
        command += ["--screen-reflections-ray-query", "--ray-shadows", "raster"]
    command.extend(extra_options)
    row.update(command=command, log=str(log), captures={})
    if args.generate_only:
        return image

    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if args.layer_dir:
        env["VK_LAYER_PATH"] = str(args.layer_dir.resolve(strict=True))
    with log.open("w", encoding="utf-8") as stream:
        child = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(child.returncode == 0 and not validation_log_error(messages)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages, f"Vulkan capture failed: {log}")
    if "--vdb-volume" in extra_options:
        storage = "native sparse NanoVDB" if args.native_sparse else "dense preview"
        require(f"OpenVDB loaded 1 media, {storage} storage" in messages, f"Expected one {storage} volume: {log}")
        row["volumeStorage"] = storage
    row["validationClean"] = True
    return image


def capture(renderer, output, model, sequence, mode, args, row, *, extra_options=()):
    image = capture_linear(renderer, output, model, sequence, mode, mode, args, row, extra_options=extra_options)
    if args.generate_only:
        return {}

    images = {}
    for label, (frame, samples, visible_panes) in FRAMES.items():
        path = sample_path(image, frame, FRAMES["rough-glass4"][0])
        state_path = path.with_suffix(".telemetry.json")
        state = json.loads(state_path.read_bytes())
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        reflection = state.get("screenReflections") or {}
        nodes = {entry["sourceIndex"]: entry for entry in state["gltfNodeFlags"]["nodes"] if entry["sourceIndex"] >= 0}
        visible = tuple(sorted(src for src, node in nodes.items() if node["effectiveVisible"]))
        require(state["technique"] == args.technique and state["validationEnabled"] and state["msaaSamples"] == samples
                and not state["taa"]["enabled"] and not state["oit"]["overflowed"]
                and ("ScreenReflections" in passes) == (mode != "off")
                and not reflection.get("historyAvailable") and not reflection.get("rayFallbackActive")
                and not reflection.get("unavailableReason")
                and ("OitClear" in passes) == bool(visible_panes) and ("OitResolve" in passes) == bool(visible_panes),
                f"Unexpected SSR or transparency runtime state: {state_path}, {reflection}, {sorted(passes)}")
        if mode != "off":
            require(reflection.get("mode") == (1 if mode == "low" else 2),
                    f"Unexpected SSR quality at {state_path}: {reflection}")
        if not args.expect_legacy or args.medium:
            recorded_samples = 0 if mode == "off" else 1 if args.expect_legacy else samples
            require(reflection.get("recordedSamples", 0) == recorded_samples,
                    f"Unexpected number of SSR samples at {state_path}: {reflection}")
        if args.medium:
            fog = state.get("volumetricFog", {})
            expect_fog = args.medium in ("fog", "both")
            expect_vdb = args.medium in ("openvdb", "both")
            combined = args.medium == "both" and samples > 1 and not args.expect_legacy
            require(("VolumetricFog" in passes) == (expect_fog and not combined)
                    and ("VolumetricFogPrepare" in passes) == combined
                    and bool(fog.get("combined")) == combined and bool(fog.get("active")) == expect_fog
                    and (not expect_fog or math.isclose(fog["density"], FOG_DENSITY, abs_tol=1e-6))
                    and ("OpenVdbVolume" in passes) == expect_vdb,
                    f"Wrong medium passes at {state_path}: {fog}, {sorted(passes)}")
        require(Path(state["scene"]["primary"]).resolve() == model and state["scene"]["primaryObjectCount"] == 5
                and set(nodes) == set(range(5)) and visible == (0, 1, 2, *visible_panes),
                f"Unexpected primary scene or visibility at {state_path}: {state['scene']}, {visible}")
        row["captures"][label] = dict(image=str(path), build=state["build"], telemetry=str(state_path),
                                      samples=samples, activePasses=sorted(passes), screenReflections=reflection,
                                      cameraProjection=state["camera"]["unjitteredViewProjColumns"],
                                      visibleSourceNodes=visible)
        if args.medium:
            row["captures"][label]["volumetricFog"] = fog
        images[label] = read_linear(path, (WIDTH, HEIGHT))
    return images


def compare(images, receiver_pixel, evidence, expect_legacy, quality):
    x, y = receiver_pixel
    rows = slice(y - 4, y + 5)
    red_channel, green_channel = 0, 1
    delta = {label: images[quality][label] - images["off"][label] for label in FRAMES}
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

    greens = {label: images[quality][label][rows, x, green_channel] for label in ("mirror-glass4", "rough-glass4")}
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


def expected_pane_green(medium, x, rows):
    distance = np.array([np.linalg.norm(card_point(x + .5, y + .5, GLASS_Z, TARGET) - EYE) for y in rows])
    optical_depth = np.zeros_like(distance)
    if medium in ("fog", "both"):
        optical_depth += FOG_DENSITY * distance
    if medium in ("openvdb", "both"):
        # Unit voxel density fades from 1 to 0.5 across the two outer half
        # voxels, while the ray traverses the slab at the perspective angle.
        thickness = (SLAB_DIMENSIONS[2] - .25) * SLAB_VOXEL
        optical_depth += SLAB_DENSITY * thickness * distance / (EYE[2] - GLASS_Z)
    return GLASS_ALPHA * np.exp(-optical_depth)


def compare_medium(images, receiver_pixel, evidence, medium, expect_legacy):
    x, y = receiver_pixel
    rows = np.arange(y - 4, y + 5)
    delta = {label: images["high"][label] - images["off"][label] for label in FRAMES}
    for label in ("clear1", "clear4"):
        require(float(np.min(delta[label][rows, x - 4, 0])) > .12,
                f"{label}: missing red SSR on the fully reflective control behind {medium}")
        np.testing.assert_allclose(delta[label][rows, x + 4], 0., atol=REFLECTION_TOLERANCE, rtol=0,
                                   err_msg=f"{label}: SSR affected the fully rough {medium} control")

    # Observe foreground glass in both effects settings. Nearby pixels on the
    # same pane provide the fully covered reference under the common medium.
    pane_coverage = evidence["paneCoverage"] = {}
    for mode in ("off", "high"):
        pane_coverage[mode] = {}
        for label, column in (("mirror-glass4", x - 4), ("rough-glass4", x + 4)):
            glass = images[mode][label] - images[mode]["clear4"]
            full = glass[rows, column, 1]
            edge = glass[rows, x, 1]
            expected_full = expected_pane_green(medium, column, rows)
            require(np.all((full > .06) & (full < .69)), f"{medium}/{mode}/{label}: missing foreground absorption: {full}")
            coverage = edge / full
            pane_coverage[mode][label] = dict(coveredGreen=full.tolist(), expectedGreen=expected_full.tolist(),
                                               edgeGreen=edge.tolist(), normalizedCoverage=coverage.tolist())
            # Scalar fog applied after a scalar VDB surface resolve uses the
            # opaque depth for the already composited glass. That baseline
            # still absorbs light, but cannot supply a pane-depth reference.
            if not (expect_legacy and medium == "both"):
                np.testing.assert_allclose(full, expected_full, atol=.022, rtol=0,
                                           err_msg=f"{medium}/{mode}/{label}: incorrect control transmittance")
            if expect_legacy and (mode == "high" or medium == "both"):
                require(np.all(np.abs(coverage - .5) > .25),
                        f"{medium}/{mode}/{label}: baseline did not lose half-glass coverage: {coverage}")
            else:
                np.testing.assert_allclose(edge, .5 * full, atol=.007, rtol=0,
                                           err_msg=f"{medium}/{mode}/{label}: half-covered glass was lost")

    clear = delta["clear4"][rows, x, 0]
    mirror_glass = delta["mirror-glass4"][rows, x, 0]
    rough_glass = delta["rough-glass4"][rows, x, 0]
    mirror_error = float(np.max(np.abs(mirror_glass - (1. - GLASS_ALPHA) * clear)))
    rough_error = float(np.max(np.abs(rough_glass - clear)))
    evidence.update(comparedPixels=len(clear), unoccludedDelta=clear.tolist(), mirrorCoveredDelta=mirror_glass.tolist(),
                    roughCoveredDelta=rough_glass.tolist(), mirrorCoveredMaxError=mirror_error,
                    roughCoveredMaxError=rough_error)
    if not expect_legacy:
        require(float(np.min(clear)) > .06, f"{medium}: missing partially reflective control: {clear}")
        require(max(mirror_error, rough_error) <= REFLECTION_TOLERANCE,
                f"{medium}: SSR contribution did not follow the matching attenuated samples: {evidence}")


def focus_capture(renderer, output, model, plan, name, mode, args, row, *, target=TARGET, history=False, ray=False):
    sequence = output / f"{name}.sequence.json"
    save(sequence, plan)
    image = capture_linear(renderer, output, model, sequence, name, mode, args, row, startup_samples=4,
                           target=target, history=history, ray=ray)
    if args.generate_only:
        return {}

    images = {}
    mode_id = {"low": 1, "high": 2, "history": 6}[mode]
    for frame in plan["sampleFrames"]:
        path = sample_path(image, frame, plan["frames"])
        telemetry = path.with_suffix(".telemetry.json")
        state = json.loads(telemetry.read_bytes())
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        reflection = state.get("screenReflections", {})
        require(state["technique"] == args.technique and state["validationEnabled"] and state["msaaSamples"] == 4
                and not state["taa"]["enabled"] and "ScreenReflections" in passes
                and reflection.get("recordedSamples") == 4 and reflection.get("mode") == mode_id
                and reflection.get("historyAvailable") == history and reflection.get("rayFallbackRequested") == ray
                and reflection.get("rayFallbackAvailable") == ray and reflection.get("rayFallbackActive") == ray
                and Path(state["scene"]["primary"]).resolve() == model,
                f"Unexpected SSR runtime state: {telemetry}, {reflection}, {sorted(passes)}")
        row["captures"][frame] = dict(image=str(path), build=state["build"], telemetry=str(telemetry),
                                      activePasses=sorted(passes), screenReflections=reflection,
                                      cameraProjection=state["camera"]["unjitteredViewProjColumns"])
        images[frame] = read_linear(path, (WIDTH, HEIGHT))
    return images


def require_same_camera(*runs):
    projections = {json.dumps(sample["cameraProjection"]) for row in runs for sample in row["captures"].values()}
    require(len(projections) == 1, "Camera changed across SSR captures")


def verify_history(renderer, output, args, report, quality):
    model = output / "history-same-material.gltf"
    (x, y), receiver, _, _ = analytic_hit()
    direction = (receiver - EYE) * [1, -1, 1]
    rear = CARD_CENTER + direction / np.linalg.norm(direction) * .045

    def tint_warm(asset, primitive, _):
        primitive["attributes"]["COLOR_0"] = asset.accessor("VEC4", [[.72, .22, .12, 1]] * 4)

    def tint_rear(asset, primitive, _):
        primitive["material"] = asset.model["meshes"][1]["primitives"][0]["material"]
        primitive["attributes"]["COLOR_0"] = asset.accessor("VEC4", [[.56, .34, .20, 1]] * 4)

    reflection_fixture(model, .045, card_color=(1, 1, 1, 1), card_size=(.25, .42), card_setup=tint_warm,
                       blocker=(rear, (.50, .61), 1), blocker_setup=tint_rear)
    asset = json.loads(model.read_bytes())
    require(asset["meshes"][1]["primitives"][0]["material"] == asset["meshes"][2]["primitives"][0]["material"],
            "History fixture must use distinct reflector sources with the same material")

    frames = [1, 4, 5, 6]
    motion = dict(schemaVersion=1, frames=frames[-1], sampleFrames=frames, objectName="Red card",
                  objectTranslation=[dict(frame=1, translation=[0, 0, 0]), dict(frame=4, translation=[0, 0, 0]),
                                     dict(frame=5, translation=[2.5, 0, 0])])
    reset_motion = {**motion, "events": [dict(frame=frame, reset=True) for frame in frames]}
    warm_row = report["runs"][f"{quality}-history-warm"] = {}
    reset_row = report["runs"][f"{quality}-history-reset"] = {}
    warm = focus_capture(renderer, output, model, motion, f"{quality}-history-warm", quality, args, warm_row, history=True)
    reset = focus_capture(renderer, output, model, reset_motion, f"{quality}-history-reset", quality, args, reset_row,
                          history=True)
    if args.generate_only:
        return

    require_same_camera(warm_row, reset_row)
    warm_reprojected = {f: capture["screenReflections"]["historyReprojected"] for f, capture in warm_row["captures"].items()}
    require(warm_reprojected == {1: False, 4: True, 5: True, 6: True} and
            not any(capture["screenReflections"]["historyReprojected"] for capture in reset_row["captures"].values()),
            f"Unexpected history lifecycle for {quality}: {warm_reprojected}")
    require(all(capture["screenReflections"]["historyAllocationBytes"] >= WIDTH * HEIGHT * 32
                for capture in warm_row["captures"].values()), f"Incomplete history allocation for {quality}")
    np.testing.assert_array_equal(warm[1], reset[1], err_msg=f"{quality}: first history frame differs from a reset frame")

    patch = np.s_[y - 4:y + 5, x - 4:x + 5]
    stale_color = {frame: history_trail(reset[4][patch], reset[frame][patch], warm[frame][patch]) for frame in (5, 6)}
    require(all(scores["maxTrailFraction"] < .015 and scores["maxLinearError"] < .006 for scores in stale_color.values()),
            f"{quality}: history leaked from a different object with the same material: {stale_color}")
    report["comparisons"][f"{quality}-history"] = dict(receiverPixel=[x, y], reprojected=warm_reprojected,
                                                      sameMaterialSourceChange=stale_color)


def verify_ray_fallback(renderer, output, args, report, quality):
    model = output / "ray-offscreen-card.gltf"
    center = np.array([.35, 2.8, -1.5])
    target = np.array([0., -.5, 0.])
    card_size = (.45, .30)
    corners_y = [project_point(center + [sx * card_size[0], sy * card_size[1], 0.], target)[1]
                 for sx in (-1, 1) for sy in (-1, 1)]
    require(max(corners_y) < 0, f"Ray target must be entirely off screen: {corners_y}")
    reflection_fixture(model, .045, card_center=center, card_size=card_size)
    frames = [4, 8]
    plan = dict(schemaVersion=1, frames=frames[-1], sampleFrames=frames,
                events=[dict(frame=6, nodeFlags=dict(sourceNode=1, visible=False))])
    screen_row = report["runs"][f"{quality}-screen-only"] = {}
    hybrid_row = report["runs"][f"{quality}-ray-fallback"] = {}
    screen = focus_capture(renderer, output, model, plan, f"{quality}-screen-only", quality, args, screen_row,
                           target=target)
    hybrid = focus_capture(renderer, output, model, plan, f"{quality}-ray-fallback", quality, args, hybrid_row,
                           target=target, ray=True)
    if args.generate_only:
        return

    require_same_camera(screen_row, hybrid_row)
    x, y = project(center * [1, -1, 1], target)
    patch = np.s_[y - 4:y + 5, x - 5:x + 6]
    controls = np.stack([screen[4][patch], screen[8][patch], hybrid[8][patch]])
    ray_patch = hybrid[4][patch]
    ray_red = float(ray_patch[..., 0].mean())
    control_red = controls[..., 0].mean(axis=(1, 2)).tolist()
    require(ray_red > max(control_red) + .25 and ray_red > float(ray_patch[..., 1].mean()) + .25,
            f"{quality}: no ray reflection from the off-screen red source: {ray_red}, {control_red}")
    np.testing.assert_allclose(controls, 0., atol=.012, rtol=0,
                               err_msg=f"{quality}: screen-only or source-removed control leaked light")
    report["comparisons"][f"{quality}-ray"] = dict(receiverPixel=[x, y], cardCornerRows=corners_y,
                                                  rayRed=ray_red, controlRed=control_red)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--technique", choices=RASTER_TECHNIQUES, default=TECHNIQUE)
    parser.add_argument("--quality", choices=("low", "high", "both"), default="high",
                        help="SSR quality for the mirror/glass edge regression")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--expect-legacy", action="store_true", help="verify the resolved-depth legacy route")
    parser.add_argument("--medium", choices=("fog", "openvdb", "both"),
                        help="check SSR and glass under homogeneous fog, an OpenVDB slab, or both")
    parser.add_argument("--tool", type=Path, help="OpenVDB-enabled OpenVdbTool used to author the slab")
    parser.add_argument("--native-sparse", action="store_true", help="render the OpenVDB slab via native NanoVDB storage")
    parser.add_argument("--history", nargs="?", const="high", choices=("high", "low", "both"),
                        help="verify 4× history and rejection of a different source sharing the same material")
    parser.add_argument("--ray", nargs="?", const="high", choices=("high", "low", "both"),
                        help="verify a 4× ray-query reflection from an off-screen source")
    args = parser.parse_args()
    if args.expect_legacy and (args.history or args.ray):
        parser.error("--expect-legacy applies only to the mirror/glass edge regression")
    if args.quality != "high" and (args.expect_legacy or args.medium or args.history or args.ray):
        parser.error("--quality applies to the mirror/glass edge regression without optional media or legacy mode")
    if args.medium and (args.history or args.ray):
        parser.error("--medium applies only to the mirror/glass edge regression")
    if args.medium in ("openvdb", "both") and not args.tool:
        parser.error("An OpenVDB medium requires --tool")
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
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = dict(rendererSha256=None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest(),
                  generatedOnly=args.generate_only, technique=args.technique, expectedLegacy=args.expect_legacy,
                  medium=args.medium,
                  runs={}, comparisons={}, passed=False)
    try:
        for selected, verify in ((args.history, verify_history), (args.ray, verify_ray_fallback)):
            if selected:
                for quality in (("high", "low") if selected == "both" else (selected,)):
                    verify(renderer, output, args, report, quality)
        if not (args.history or args.ray):
            model, sequence = output / "ssr-material-boundary.gltf", output / "capture.json"
            report["fixture"] = write_fixture(model)
            write_sequence(sequence)
            extra_options = medium_options(args, output, report["fixture"]) if args.medium else ()
            qualities = ("low", "high") if args.quality == "both" else (args.quality,)
            images = {}
            for mode in ("off", *qualities):
                row = report["runs"][mode] = {}
                images[mode] = capture(renderer, output, model, sequence, mode, args, row,
                                       extra_options=extra_options)
            if not args.generate_only:
                require_same_camera(*report["runs"].values())
                receiver_pixel = report["fixture"]["receiverPixel"]
                if args.medium:
                    compare_medium(images, receiver_pixel, report["comparisons"], args.medium, args.expect_legacy)
                else:
                    for quality in qualities:
                        evidence = report["comparisons"].setdefault(quality, {}) if len(qualities) > 1 else report["comparisons"]
                        compare(images, receiver_pixel, evidence, args.expect_legacy, quality)
        if not args.generate_only:
            require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["rendererSha256"],
                    "Renderer changed across captures")
            print(report["comparisons"], flush=True)
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

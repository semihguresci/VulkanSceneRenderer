"""Check scene-linear OIT at a 4x MSAA opaque edge or transparent intersection."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from bim_native_transparency_runtime_regression import sample_path, save
from display_capture_test_support import Asset, validation_log_error
from frame_resource_initialization_runtime_regression import TECHNIQUES, capture_command, require
from msaa_attachment_capabilities_runtime_regression import (
    PROFILES, VALIDATION, layer_environment, layer_files, verify_layers,
)


WIDTH, HEIGHT = 768, 576
FRAMES = {"both1": 2, "opaque1": 4, "opaque4": 8, "both4": 11, "glass4": 14, "clear4": 18, "both-restored1": 23}
CROSSING_FRAMES = {"crossing-opaque4": 5, "crossing-glass4": 12}
EDGE_PIXEL = (384, 287)
FULL_OPAQUE = (slice(335, 355), slice(425, 455))
FULL_GLASS = (slice(210, 235), slice(280, 310))
MAX_DEPTH_RESOLVE = 8
GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_TRANSPARENT_EDGE"
RADIANCE_TOLERANCE = .003
FALLBACK_PROFILE = "VP_CONTAINER_no_sample_rate_shading"


def write_model(path, *, crossing=False):
    asset = Asset()
    asset.model["extensionsUsed"] = ["KHR_materials_unlit"]
    if crossing:
        # The startup orthographic frame has 80 pixels per scene unit. Place the
        # crossing halfway across pixel 384 and measure the actual sample split.
        intersection = .5 / 80.
        corners = [(-1, -1), (1, -1), (1, 1), (-1, 1)]
        shapes = [
            (f"{mode} {name} pane", [*rgb, alpha], [(x, y, sign * (x - intersection)) for x, y in corners],
             [0, 1, 2, 0, 2, 3])
            for mode, alpha in (("Opaque", 1.), ("Transparent", .5))
            for name, rgb, sign in (("red", (1, 0, 0), 1), ("blue", (0, 0, 1), -1))
        ]
    else:
        shapes = [
            ("Opaque red diagonal", [1, 0, 0, 1], [(-.75, -.749, 1), (.75, -.749, 1), (.75, .751, 1)], [0, 1, 2]),
            ("Transparent green pane", [0, 1, 0, .75], [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0)],
             [0, 1, 2, 0, 2, 3]),
        ]
    asset.model["nodes"] = [dict(name=shape[0], mesh=i) for i, shape in enumerate(shapes)]
    asset.model["scenes"][0]["nodes"] = list(range(len(shapes)))
    for i, (_, color, positions, indices) in enumerate(shapes):
        material = dict(doubleSided=True, pbrMetallicRoughness=dict(baseColorFactor=color),
                        extensions={"KHR_materials_unlit": {}})
        if color[3] < 1:
            material["alphaMode"] = "BLEND"
        asset.model["materials"].append(material)
        position = asset.accessor("VEC3", positions)
        normals = asset.accessor("VEC3", [(0, 0, 1)] * len(positions))
        index = asset.accessor("SCALAR", indices, 5123, indices=True)
        primitive = dict(attributes=dict(POSITION=position, NORMAL=normals), indices=index, material=i)
        asset.model["meshes"].append(dict(primitives=[primitive]))
    asset.write(path)


def write_sequence(path, *, crossing=False):
    if crossing:
        frames = CROSSING_FRAMES
        events = {
            1: {"orthographic": True, "nodeFlags": {"sourceNode": 2, "visible": False}},
            2: {"nodeFlags": {"sourceNode": 3, "visible": False}},
            6: {"nodeFlags": {"sourceNode": 0, "visible": False}},
            7: {"nodeFlags": {"sourceNode": 1, "visible": False}},
            8: {"nodeFlags": {"sourceNode": 2, "visible": True}},
            9: {"nodeFlags": {"sourceNode": 3, "visible": True}},
        }
    else:
        frames = FRAMES
        events = {
            1: {"orthographic": True},
            3: {"nodeFlags": {"sourceNode": 1, "visible": False}},
            6: {"samples": 4},
            9: {"nodeFlags": {"sourceNode": 1, "visible": True}},
            12: {"nodeFlags": {"sourceNode": 0, "visible": False}},
            16: {"nodeFlags": {"sourceNode": 1, "visible": False}},
            19: {"samples": 1},
            20: {"nodeFlags": {"sourceNode": 0, "visible": True}},
            21: {"nodeFlags": {"sourceNode": 1, "visible": True}},
        }
        for frame in frames.values():
            events[frame] = {"depthProbe": list(EDGE_PIXEL)}
    save(path, {"schemaVersion": 1, "frames": max(frames.values()), "sampleFrames": list(frames.values()),
                "events": [dict(frame=frame, **controls) for frame, controls in sorted(events.items())]})


def read_capture(image, technique, label, row):
    import cv2
    import numpy as np

    telemetry = image.with_suffix(".telemetry.json")
    receipt_path = Path(f"{image}.capture.json")
    state = json.loads(telemetry.read_bytes())
    receipt = json.loads(receipt_path.read_bytes())
    passes = {entry["name"] for entry in state["passes"] if entry["active"]}
    crossing = label.startswith("crossing-")
    glass_visible = label.startswith(("both", "glass", "crossing-glass"))
    samples = int(label[-1])
    projection = state["camera"]["unjitteredViewProjColumns"]
    row.update(image=str(image), telemetry=str(telemetry), receipt=str(receipt_path), build=state["build"],
               samples=samples, depthResolve=state["msaaDepthResolveMode"], cameraProjection=projection, oit=state["oit"],
               activePasses=sorted(passes))
    require(state["technique"] == technique and state["validationEnabled"] and state["msaaSamples"] == samples
            and not state["taa"]["enabled"]
            and (crossing or samples == 1 or state["msaaDepthResolveMode"] == MAX_DEPTH_RESOLVE)
            and ("OitResolve" in passes) == glass_visible and (not glass_visible or "OitClear" in passes)
            and not state["oit"]["overflowed"], f"Unexpected renderer state for {image}: {row}")
    require([column[3] for column in projection] == [0, 0, 0, 1], f"Expected orthographic projection for {image}")
    if not crossing:
        depth = state["depthProbe"]
        expected_depth = 0. if label in ("glass4", "clear4") else (projection[2][2] + projection[3][2])
        row.update(opaqueDepth=depth["opaque"], expectedOpaqueDepth=expected_depth)
        require(depth["pixel"] == list(EDGE_PIXEL) and abs(depth["opaque"] - expected_depth) < 2e-6,
                f"Unexpected opaque edge depth for {image}: {row}")
    require((receipt["width"], receipt["height"], receipt["source"], receipt["colorSpace"], receipt["includesUi"])
            == (WIDTH, HEIGHT, "raster-scene-composite", "linear-sRGB", False) and not receipt["exposureApplied"]
            and not receipt["toneMappingApplied"], f"Expected raw scene-linear EXR for {image}: {receipt}")
    bgr = cv2.imdecode(np.frombuffer(image.read_bytes(), dtype=np.uint8), cv2.IMREAD_UNCHANGED)
    require(bgr is not None and bgr.shape == (HEIGHT, WIDTH, 3) and bgr.dtype == np.float32
            and np.isfinite(bgr).all(), f"Invalid raw scene-linear pixels: {image}")
    return bgr[:, :, ::-1]


def compare(technique, captures, comparison, baseline):
    import numpy as np

    both1, opaque1, opaque4, both4, glass4, clear4, restored1 = (captures[label] for label in FRAMES)
    np.testing.assert_array_equal(restored1, both1, err_msg=f"{technique}: restored 1x scene-linear capture changed")
    y, x = np.indices((HEIGHT, WIDTH))
    diagonal = (x > 240) & (x < 528) & (np.abs(x + y - 671) <= 3)
    foreground = opaque4[FULL_OPAQUE].mean(axis=(0, 1))
    background = clear4[diagonal].mean(axis=0)
    np.testing.assert_allclose(foreground, (1., 0., 0.), atol=RADIANCE_TOLERANCE, rtol=0)
    np.testing.assert_allclose(background, 0., atol=RADIANCE_TOLERANCE, rtol=0)
    coverage = (opaque4[:, :, 0] - background[0]) / (foreground[0] - background[0])
    partial = diagonal & (coverage > .125) & (coverage < .875)
    sample = tuple(reversed(EDGE_PIXEL))
    count = int(np.count_nonzero(partial))
    comparison.update(partiallyCoveredPixels=count, centralOpaqueCoverage=float(coverage[sample]),
                      samples={label: pixels[sample].tolist() for label, pixels in captures.items()})
    require(count > 100 and partial[sample], f"{technique}: partly covered diagonal was not rendered: {comparison}")
    for pixels, expected in ((opaque1[FULL_GLASS], 0.), (both1[FULL_GLASS][:, :, 1], .75),
                             (both4[FULL_OPAQUE] - opaque4[FULL_OPAQUE], 0.), (glass4[partial, 1], .75)):
        np.testing.assert_allclose(pixels, expected, atol=RADIANCE_TOLERANCE, rtol=0)

    # The measured red component gives the fraction of the four opaque samples.
    # Glass must affect the uncovered fraction while preserving opaque radiance.
    expected = opaque4[partial] + (1. - coverage[partial, None]) * (glass4[partial] - clear4[partial])
    errors = np.abs(both4[partial] - expected)
    comparison.update(invisibleGlassPixels=int(np.count_nonzero(np.all(both4[partial] == opaque4[partial], axis=1))),
                      expectedCenter=(opaque4[sample] + (1. - coverage[sample]) *
                                      (glass4[sample] - clear4[sample])).tolist(),
                      maxLinearCompositeError=float(errors.max()))
    if baseline:
        require(comparison["invisibleGlassPixels"] == count and np.min(expected[:, 1] - both4[partial, 1]) > .08,
                f"{technique}: expected uncovered glass to be absent in the baseline: {comparison}")
    else:
        require(np.max(errors) <= RADIANCE_TOLERANCE,
                f"{technique}: 4x edge color must include glass on uncovered samples: {comparison}")


def compare_crossing(technique, captures, comparison):
    import numpy as np

    x, y = EDGE_PIXEL
    region = (slice(y - 10, y + 11), slice(x - 1, x + 2))
    opaque = captures["crossing-opaque4"][region]
    glass = captures["crossing-glass4"][region]
    center = opaque[:, 1]
    tolerance = RADIANCE_TOLERANCE
    require(np.max(np.abs(opaque[:, 0] - [0., 0., 1.])) <= tolerance and
            np.max(np.abs(opaque[:, 2] - [1., 0., 0.])) <= tolerance,
            f"{technique}: crossing controls must show pure blue on the left and pure red on the right")
    require(np.min(center[:, [0, 2]]) >= .25 - tolerance and np.max(np.abs(center[:, 1])) <= tolerance
            and np.max(np.abs(center[:, 0] + center[:, 2] - 1.)) <= tolerance,
            f"{technique}: opaque reference did not measure a mixed sample split in column {x}: {center.tolist()}")
    # Each sample receives .25 of both panes, then .25 more of its nearer pane.
    # The opaque draw supplies the nearer-pane fractions for this device.
    expected = np.array([.25, 0., .25], dtype=np.float32) + .25 * opaque
    error = float(np.max(np.abs(glass - expected)))
    comparison.update(comparedPixels=int(glass.size // 3), opaqueMiddleRow=opaque[10].tolist(),
                      glassMiddleRow=glass[10].tolist(), expectedMiddleRow=expected[10].tolist(),
                      maxLinearCompositeError=error)
    require(error <= tolerance, f"{technique}: crossing glass must resolve in each sample's depth order: {comparison}")


def capture(technique, renderer, model, sequence, output, args, env, profile_libraries, row):
    image = output / f"{technique}.exr"
    log = image.with_suffix(".log")
    command = capture_command(renderer, model, sequence, image, technique, startup_samples=4 if args.crossing else 1)
    command[command.index("--width") + 1] = str(WIDTH)
    command[command.index("--height") + 1] = str(HEIGHT)
    row.update(command=command, log=str(log), captures={})
    if args.generate_only:
        return {}
    with log.open("w", encoding="utf-8") as stream:
        child = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    text = log.read_text(encoding="utf-8", errors="replace")
    require(child.returncode == 0 and not validation_log_error(text)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in text,
            f"Vulkan capture failed: {log}")
    if profile_libraries:
        verify_layers(text, *profile_libraries, profile_name=FALLBACK_PROFILE, simulation="SIMULATE_FEATURES_BIT")
    row["validationClean"] = True
    captures = {}
    projection = None
    frames = CROSSING_FRAMES if args.crossing else FRAMES
    for label, frame in frames.items():
        receipt = row["captures"][label] = {}
        captures[label] = read_capture(sample_path(image, frame, max(frames.values())), technique, label, receipt)
        if projection is None:
            projection = receipt["cameraProjection"]
        require(projection == receipt["cameraProjection"], f"Camera changed during {technique} 4x comparison")
    return captures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path, help="directory containing the Khronos validation layer")
    parser.add_argument("--profiles-layer", type=Path,
                        help="Khronos Profiles layer used to check fallback with sample-rate shading disabled")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true", help="write to a fresh directory under --output")
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    parser.add_argument("--crossing", action="store_true", help="check intersecting sheets, in Forward raster by default")
    parser.add_argument("--expect", choices=("covered-edge", "edge-hole"), default="covered-edge",
                        help="use edge-hole only to check the known behavior on a baseline renderer")
    args = parser.parse_args()
    if args.crossing and args.expect == "edge-hole":
        parser.error("--expect edge-hole applies only to the opaque-edge check")
    if args.profiles_layer and (not args.layer_dir or args.expect != "edge-hole"):
        parser.error("--profiles-layer requires --layer-dir and --expect edge-hole")
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run GPU captures")
        return 77
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    renderer, output = args.renderer.resolve(strict=not args.generate_only), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    print(f"Captures: {output}", flush=True)
    model = output / ("crossing.gltf" if args.crossing else "edge.gltf")
    sequence = output / "events.json"
    write_model(model, crossing=args.crossing)
    write_sequence(sequence, crossing=args.crossing)
    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    profile_libraries = None
    if args.profiles_layer:
        validation, profiles = args.layer_dir.resolve(strict=True), args.profiles_layer.resolve(strict=True)
        profile_libraries = (layer_files(validation, VALIDATION)[0], layer_files(profiles, PROFILES)[0])
        env = layer_environment(output, {}, validation, profiles, profile_name=FALLBACK_PROFILE,
                                feature_overrides={"sampleRateShading": False})
    else:
        (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
        if args.layer_dir:
            env["VK_LAYER_PATH"] = str(args.layer_dir.resolve(strict=True))
    report = {"rendererSha256": None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest(),
              "runs": {}, "comparisons": {}, "generatedOnly": args.generate_only, "expect": args.expect,
              "crossing": args.crossing, "fallbackProfile": FALLBACK_PROFILE if profile_libraries else None,
              "passed": False}
    try:
        default_techniques = ("forward-raster",) if args.crossing else TECHNIQUES
        for technique in args.technique or default_techniques:
            row = report["runs"][technique] = {}
            captures = capture(technique, renderer, model, sequence, output, args, env, profile_libraries, row)
            if not args.generate_only:
                stats = report["comparisons"][technique] = {}
                if args.crossing:
                    compare_crossing(technique, captures, stats)
                else:
                    compare(technique, captures, stats, args.expect == "edge-hole")
                print(f"{technique}: {stats}", flush=True)
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

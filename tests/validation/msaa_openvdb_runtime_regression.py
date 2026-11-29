"""Check OpenVDB and transparent planes at a partially covered 4x MSAA opaque edge."""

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

from bim_native_transparency_runtime_regression import sample_path, save
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import TECHNIQUES, capture_command, require
from msaa_transparent_edge_runtime_regression import (
    EDGE_PIXEL, FULL_GLASS, FULL_OPAQUE, HEIGHT, WIDTH, read_capture, write_model,
)


# Frame, shared capture validation preset, visible glTF source nodes.
PHASES = {
    "front1": (3, "both1", (0, 1)),
    "opaque-cloud4": (9, "opaque4", (0,)),
    "front-opaque4": (12, "both4", (0, 1)),
    "front-clear4": (15, "glass4", (1,)),
    "cloud4": (18, "clear4", ()),
    "rear-clear4": (21, "glass4", (2,)),
    "rear-opaque4": (24, "both4", (0, 2)),
    "front-restored1": (29, "both-restored1", (0, 1)),
}
TOLERANCE = .003
VOXEL_SIZE = .0625
SLAB_DIMENSIONS = (28, 28, 16)
GLASS_ALPHA = .75
GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_OPENVDB"


def write_fixtures(output, tool):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "python"))
    from container_openvdb import DenseType, DenseVolume, GridClass, write_dense_array

    model, sequence, slab = (output / name for name in ("edge.gltf", "capture.json", "blue-slab.vdb"))
    write_model(model)
    gltf = json.loads(model.read_text(encoding="utf-8"))
    gltf["nodes"].append(dict(gltf["nodes"][1], name="Green pane behind volume", translation=[0, 0, -1.5]))
    gltf["scenes"][0]["nodes"].append(2)
    save(model, gltf)

    def visibility(source_node, visible):
        return dict(nodeFlags=dict(sourceNode=source_node, visible=visible))

    events = {1: dict(orthographic=True, **visibility(2, False)), 5: visibility(1, False),
              6: dict(samples=4), 10: visibility(1, True), 13: visibility(0, False),
              16: visibility(1, False), 19: visibility(2, True), 22: visibility(0, True),
              25: visibility(2, False), 26: dict(samples=1), 27: visibility(1, True)}
    frames = [frame for frame, _, _ in PHASES.values()]
    events.update({frame: dict(depthProbe=list(EDGE_PIXEL)) for frame in frames})
    save(sequence, dict(schemaVersion=1, frames=max(frames), sampleFrames=frames,
                        events=[dict(frame=frame, **event) for frame, event in sorted(events.items())]))

    # Centers are half a voxel inside the constant-density slab. The width
    # covers the entire diagonal, but leaves visible glass beyond its edge.
    dimensions = SLAB_DIMENSIONS
    cells = math.prod(dimensions)
    voxel = VOXEL_SIZE
    dense = DenseVolume(DenseType.FLOAT32, dimensions, array("f", [1.]) * cells, bytearray([1]) * cells,
                        origin=(-14, -14, -8), linear=(voxel, 0, 0, 0, voxel, 0, 0, 0, voxel),
                        translation=(.03125, .03125, -.71875), grid_name="density", grid_class=GridClass.FOG_VOLUME)
    source = output / "blue-slab.cvarr"
    write_dense_array(source, dense)
    with (output / "openvdb-tool.log").open("w", encoding="utf-8") as stream:
        subprocess.run([str(tool), "--dense-import", str(source), str(slab)], cwd=tool.parent,
                       stdout=stream, stderr=subprocess.STDOUT, timeout=60, check=True)
    require(slab.is_file() and slab.stat().st_size > 0, f"OpenVDB tool did not create {slab}")
    return model, sequence, slab


def capture(args, renderer, output, model, sequence, slab, technique, row):
    image = output / f"{technique}.exr"
    log = image.with_suffix(".log")
    command = capture_command(renderer, model, sequence, image, technique)
    command[command.index("--width") + 1] = str(WIDTH)
    command[command.index("--height") + 1] = str(HEIGHT)
    command += ["--vdb-volume", str(slab), "--vdb-grid", "density", "--vdb-resolution", str(max(SLAB_DIMENSIONS)),
                "--vdb-density", "0", "--vdb-scattering", "0", "0", "0",
                "--vdb-emission", "0", "0", "1", "--vdb-emission-scale", "1"]
    if args.native_sparse:
        command.append("--vdb-sparse")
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
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages,
            f"Vulkan capture failed: {log}")
    storage = "native sparse NanoVDB" if args.native_sparse else "dense preview"
    require(f"OpenVDB loaded 1 media, {storage} storage" in messages, f"Expected one {storage} volume: {log}")
    row["validationClean"] = True
    row["volumeStorage"] = storage

    captures = {}
    for label, (frame, preset, expected_nodes) in PHASES.items():
        path = sample_path(image, frame, PHASES["front-restored1"][0])
        evidence = row["captures"][label] = {}
        captures[label] = read_capture(path, technique, preset, evidence)
        state = json.loads(path.with_suffix(".telemetry.json").read_bytes())
        scene, camera = state["scene"], state["camera"]
        nodes = {entry["sourceIndex"]: entry for entry in state["gltfNodeFlags"]["nodes"] if entry["sourceIndex"] >= 0}
        visible = tuple(sorted(src for src, node in nodes.items() if node["effectiveVisible"]))
        require(Path(scene["primary"]).resolve() == model and scene["primaryObjectCount"] == 3
                and scene["primaryImportScale"] == 1 and not scene["auxiliaryObjectCount"]
                and set(nodes) == {0, 1, 2} and visible == expected_nodes,
                f"Unexpected primary scene at {path}: {scene}, visible {visible}")
        require(camera["position"] == [0, 0, 6]
                and evidence["cameraProjection"] == row["captures"]["front1"]["cameraProjection"],
                f"Camera changed during {technique} volume comparison: {path}")
        require(technique != "deferred-raster" or "OpenVdbVolume" in evidence["activePasses"],
                f"Deferred volume pass is inactive: {path}")
        evidence["visibleSourceNodes"] = visible
    return captures


def expected_cloud_blue(native_sparse):
    # The slab contains unit density and emission with zero extinction. Its
    # outer half voxels ramp from 0.5 to 1 with zero-background interpolation.
    length = SLAB_DIMENSIONS[2] * VOXEL_SIZE
    target_step = .75 * VOXEL_SIZE
    steps = math.ceil(length / target_step)
    step = target_step if native_sparse else length / steps
    total = 0.
    for index in range(steps):
        start = index * step
        width = min(step, length - start)
        midpoint = start + width / 2.
        density = min(1., .5 + min(midpoint, length - midpoint) / VOXEL_SIZE)
        total += width * density
    return total


def compare(technique, captures, projection, evidence, expect_edge_hole, native_sparse=False):
    import numpy as np

    np.testing.assert_array_equal(captures["front-restored1"], captures["front1"],
                                  err_msg=f"{technique}: restored 1× volume capture changed")
    cloud, opaque = captures["cloud4"], captures["opaque-cloud4"]
    front_clear, rear_clear = captures["front-clear4"], captures["rear-clear4"]
    front, rear = captures["front-opaque4"], captures["rear-opaque4"]
    blue = float(np.median(cloud[FULL_GLASS][:, :, 2]))
    expected_blue = expected_cloud_blue(native_sparse)
    require(math.isclose(blue, expected_blue, rel_tol=0, abs_tol=TOLERANCE),
            f"{technique}: unobstructed slab emission {blue}, expected {expected_blue}")
    cloud_rgb = np.array([0., 0., blue])
    front_rgb = np.array([0., GLASS_ALPHA, (1. - GLASS_ALPHA) * blue])
    rear_rgb = np.array([0., GLASS_ALPHA, blue])
    np.testing.assert_allclose(cloud[FULL_GLASS], np.broadcast_to(cloud_rgb, cloud[FULL_GLASS].shape),
                               atol=TOLERANCE, rtol=0)
    for image in (opaque, front, rear):
        np.testing.assert_allclose(image[FULL_OPAQUE], np.broadcast_to([1., 0., 0.], image[FULL_OPAQUE].shape),
                                   atol=TOLERANCE, rtol=0)

    y, x = np.indices((HEIGHT, WIDTH))
    covered = np.rint(4. * opaque[:, :, 0]) / 4.
    partial = (np.abs(x + y - 671) <= 3) & (x > 240) & (x < 528) & (covered > 0.) & (covered < 1.)
    center = tuple(reversed(EDGE_PIXEL))
    count = int(np.count_nonzero(partial))
    require(count > 100 and partial[center], f"{technique}: missing partially covered diagonal")
    for image, reference in ((cloud, cloud_rgb), (front_clear, front_rgb), (rear_clear, rear_rgb)):
        np.testing.assert_allclose(image[partial], np.broadcast_to(reference, (count, 3)), atol=TOLERANCE, rtol=0)
    red = covered[partial, None] * np.array([1., 0., 0.])
    unoccluded = 1. - covered[partial, None]
    measured = (opaque[partial], front[partial], rear[partial])
    expected = tuple(red + unoccluded * reference for reference in (cloud_rgb, front_rgb, rear_rgb))
    errors = [float(np.max(np.abs(actual - reference))) for actual, reference in zip(measured, expected)]

    # Transparent planes also render when their rays miss the entire slab.
    x_clip, y_clip, _, _ = np.array([0., .95, 0., 1.]) @ np.array(projection)
    outside = (int((1. - y_clip) * HEIGHT / 2), int((1. + x_clip) * WIDTH / 2))
    np.testing.assert_allclose(cloud[outside], [0., 0., 0.], atol=TOLERANCE, rtol=0)
    for image in (front_clear, rear_clear):
        np.testing.assert_allclose(image[outside], [0., GLASS_ALPHA, 0.], atol=TOLERANCE, rtol=0)

    evidence.update(partiallyCoveredPixels=count, coveredAtCenter=float(covered[center]),
                    cloudBlue=blue, expectedCloudBlue=expected_blue,
                    measuredCenter={label: captures[label][center].tolist() for label in PHASES},
                    maxLinearCompositeErrors=dict(zip(("opaque", "front", "rear"), errors)),
                    outsideSlabPixel=list(reversed(outside)), restored1xIdentical=True)
    if expect_edge_hole:
        for actual in measured:
            np.testing.assert_allclose(actual, red, atol=TOLERANCE, rtol=0,
                                       err_msg=f"{technique}: expected the legacy opaque-edge hole")
    else:
        require(max(errors) <= TOLERANCE, f"{technique}: OpenVDB must composite against matching samples: {evidence}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--tool", type=Path, required=True, help="OpenVDB-enabled OpenVdbTool executable")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--native-sparse", action="store_true", help="render the slab through native NanoVDB storage")
    parser.add_argument("--expect-edge-hole", action="store_true", help="verify the resolved-depth legacy route")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run Vulkan captures")
        return 77
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    renderer, output = args.renderer.resolve(strict=not args.generate_only), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    print(f"Captures: {output}", flush=True)

    model, sequence, slab = write_fixtures(output, args.tool.resolve(strict=True))
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = dict(rendererSha256=None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest(),
                  expectedEdgeHole=args.expect_edge_hole, generatedOnly=args.generate_only, nativeSparse=args.native_sparse,
                  runs={}, comparisons={}, passed=False)
    try:
        for technique in args.technique or TECHNIQUES:
            row = report["runs"][technique] = {}
            captures = capture(args, renderer, output, model, sequence, slab, technique, row)
            if not args.generate_only:
                evidence = report["comparisons"][technique] = {}
                compare(technique, captures, row["captures"]["front1"]["cameraProjection"], evidence,
                        args.expect_edge_hole, args.native_sparse)
                print(f"{technique}: {evidence}", flush=True)
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

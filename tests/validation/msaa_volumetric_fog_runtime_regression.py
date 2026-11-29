"""Check that 4x MSAA fog attenuates and composites glass at an opaque edge."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile

from bim_native_transparency_runtime_regression import sample_path, save
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import TECHNIQUES, capture_command, require
from msaa_transparent_edge_runtime_regression import (
    EDGE_PIXEL, FRAMES, FULL_GLASS, FULL_OPAQUE, HEIGHT, WIDTH,
    read_capture, write_model, write_sequence,
)


DENSITY = .2
TOLERANCE = .003
GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_VOLUMETRIC_FOG"


def capture(technique, renderer, model, sequence, output, args, row):
    image = output / f"{technique}.exr"
    log = image.with_suffix(".log")
    command = capture_command(renderer, model, sequence, image, technique)
    command[command.index("--width") + 1] = str(WIDTH)
    command[command.index("--height") + 1] = str(HEIGHT)
    command += ["--volumetric-fog", "high", "--fog-density", str(DENSITY),
                "--fog-albedo", "0", "--fog-distance", "20"]
    row.update(command=command, log=str(log), captures={})
    if args.generate_only:
        return {}

    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if args.layer_dir:
        env["VK_LAYER_PATH"] = str(args.layer_dir.resolve(strict=True))
    with log.open("w", encoding="utf-8") as stream:
        child = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    text = log.read_text(encoding="utf-8", errors="replace")
    require(child.returncode == 0 and not validation_log_error(text)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in text,
            f"Vulkan capture failed: {log}")
    row["validationClean"] = True

    captures = {}
    for label, frame in FRAMES.items():
        evidence = row["captures"][label] = {}
        path = sample_path(image, frame, max(FRAMES.values()))
        captures[label] = read_capture(path, technique, label, evidence)
        state = json.loads(path.with_suffix(".telemetry.json").read_bytes())
        require("VolumetricFog" in evidence["activePasses"] and state["volumetricFog"]["active"],
                f"Expected active fog for {path}")
        require(state["camera"]["position"] == [0, 0, 6], f"Unexpected camera position for {path}")
        require(evidence["cameraProjection"] == row["captures"]["both1"]["cameraProjection"],
                f"Camera projection changed for {path}")
    return captures


def compare(technique, captures, comparison, expect_edge_hole):
    import numpy as np

    both1, opaque4, both4, glass4, clear4, restored1 = (
        captures[label] for label in ("both1", "opaque4", "both4", "glass4", "clear4", "both-restored1"))
    np.testing.assert_array_equal(restored1, both1, err_msg=f"{technique}: restored 1x fog capture changed")
    # Unlit foreground and glass are at z=1 and z=0. The orthographic camera
    # is at z=6 and scattering is disabled, giving Beer–Lambert absorption only.
    opaque_red = math.exp(-DENSITY * 5.)
    glass_green = .75 * math.exp(-DENSITY * 6.)
    np.testing.assert_allclose(opaque4[FULL_OPAQUE][:, :, 0], opaque_red, atol=TOLERANCE, rtol=0)
    np.testing.assert_allclose(both4[FULL_OPAQUE], opaque4[FULL_OPAQUE], atol=TOLERANCE, rtol=0)
    np.testing.assert_allclose(glass4[FULL_GLASS][:, :, 1], glass_green, atol=TOLERANCE, rtol=0)
    np.testing.assert_allclose(both4[FULL_GLASS], glass4[FULL_GLASS], atol=TOLERANCE, rtol=0)
    np.testing.assert_allclose(clear4, 0., atol=TOLERANCE, rtol=0)

    y, x = np.indices((HEIGHT, WIDTH))
    diagonal = (x > 240) & (x < 528) & (np.abs(x + y - 671) <= 3)
    covered = np.rint(4. * opaque4[:, :, 0] / opaque_red) / 4.
    partial = diagonal & (covered > 0.) & (covered < 1.)
    center = tuple(reversed(EDGE_PIXEL))
    count = int(np.count_nonzero(partial))
    require(count > 100 and partial[center], f"{technique}: missing partially covered diagonal")
    np.testing.assert_allclose(opaque4[partial, 0], covered[partial] * opaque_red, atol=TOLERANCE, rtol=0)
    np.testing.assert_allclose(glass4[partial, 1], glass_green, atol=TOLERANCE, rtol=0)
    expected = np.stack((covered[partial] * opaque_red, (1. - covered[partial]) * glass_green,
                         np.zeros(count)), axis=1)
    error = float(np.abs(both4[partial] - expected).max())
    comparison.update(partiallyCoveredPixels=count, measuredCenter=both4[center].tolist(),
                      expectedCenter=[float(covered[center]) * opaque_red,
                                      (1. - float(covered[center])) * glass_green, 0.],
                      maxLinearCompositeError=error)
    if expect_edge_hole:
        np.testing.assert_array_equal(both4[partial], opaque4[partial],
                                      err_msg=f"{technique}: expected the baseline to drop all uncovered glass")
    else:
        require(error <= TOLERANCE, f"{technique}: fog must composite against matching samples: {comparison}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--expect-edge-hole", action="store_true", help="verify the known failure on a baseline renderer")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run GPU captures")
        return 77
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    renderer, output = args.renderer.resolve(strict=not args.generate_only), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    print(f"Captures: {output}", flush=True)
    model, sequence = output / "edge.gltf", output / "events.json"
    write_model(model)
    write_sequence(sequence)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = {"rendererSha256": None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest(),
              "runs": {}, "comparisons": {}, "generatedOnly": args.generate_only,
              "expectedEdgeHole": args.expect_edge_hole, "passed": False}
    try:
        for technique in args.technique or TECHNIQUES:
            row = report["runs"][technique] = {}
            captures = capture(technique, renderer, model, sequence, output, args, row)
            if not args.generate_only:
                stats = report["comparisons"][technique] = {}
                compare(technique, captures, stats, args.expect_edge_hole)
                print(f"{technique}: {stats}", flush=True)
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

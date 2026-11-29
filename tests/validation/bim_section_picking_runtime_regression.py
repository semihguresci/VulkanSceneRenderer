"""Check BIM hover and selection with scripted section and box clipping."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import tempfile

from bim_native_transparency_runtime_regression import (
    HEIGHT, WIDTH, highlight_ifc, record, require, sample_path, save,
)


TECHNIQUES = ("forward-raster", "deferred-raster")
POINTER = [638, 258]
WALL_CONTROL_POINTER = [638, 240]
BACKGROUND = [5, 5]
STROKE_GUID = f"{1:022d}"
WALL_GUID = f"{2:022d}"
SECTION_PLANE = [0, 0, -1, -.25]
SAMPLES = {6: "open", 8: "open-hover", 10: "open-click",
           15: "cut", 17: "cut-hover", 19: "cut-click", 23: "cut-wall-control"}
BOX_SAMPLES = SAMPLES | {25: "cut-cpu-click", 30: "inverted", 32: "inverted-hover",
                         34: "inverted-click", 39: "restored", 41: "restored-click"}
WALL_CLIP_BOX = {"enabled": True, "invert": False, "min": [-10, -10, -.25], "max": [10, 10, -10]}
STROKE = (slice(248, 270), slice(566, 710))
WALL_EDGE = (slice(176, 341), slice(537, 549))


def write_sequence(path, *, box=False):
    def pointer(frame, action, pixel=POINTER):
        return {"frame": frame, "viewportPointer": {"action": action, "pixel": pixel}}

    clipping = {"bimBoxClip": WALL_CLIP_BOX} if box else {"sectionPlane": SECTION_PLANE}
    events = [
        {"frame": 1, "orthographic": True},
        pointer(7, "hover"),
        pointer(9, "select"),
        pointer(11, "select", BACKGROUND),
        pointer(12, "hover", BACKGROUND),
        {"frame": 13, **clipping, "bimAnnotations": {"sectionVisual": False}},
        pointer(16, "hover"),
        pointer(18, "select"),
        pointer(20, "select", BACKGROUND),
        pointer(21, "hover", BACKGROUND),
        pointer(22, "hover", WALL_CONTROL_POINTER),
    ]
    samples = BOX_SAMPLES if box else SAMPLES
    if box:
        events.extend([
            {**pointer(25, "select"), "presentSuboptimal": True},
            pointer(26, "select", BACKGROUND),
            pointer(27, "hover", BACKGROUND),
            {"frame": 28, "bimBoxClip": {**WALL_CLIP_BOX, "invert": True}},
            pointer(31, "hover"),
            pointer(33, "select"),
            pointer(35, "select", BACKGROUND),
            pointer(36, "hover", BACKGROUND),
            {"frame": 37, "bimBoxClip": {"enabled": False, "invert": False,
                                        "min": [0, 0, 0], "max": [0, 0, 0]}},
            pointer(40, "select"),
        ])
    by_frame = {event["frame"]: event for event in events}
    for frame in samples:
        by_frame.setdefault(frame, {"frame": frame})["depthProbe"] = POINTER
    save(path, {"schemaVersion": 1, "frames": max(samples),
                "sampleFrames": list(samples), "events": [by_frame[frame] for frame in sorted(by_frame)]})


def read_capture(image, model, technique, *, gpu_probe="wall"):
    import numpy as np
    from PIL import Image

    state = json.loads(image.with_suffix(".telemetry.json").read_bytes())
    receipt = json.loads(Path(f"{image}.capture.json").read_bytes())
    imported = state["scene"]["import"]
    require(state["technique"] == technique and state["validationEnabled"] and state["msaaSamples"] == 1
            and not state["taa"]["enabled"] and imported["status"] == "Complete"
            and imported["sourceProducts"] == imported["importedProducts"] == 2
            and Path(state["scene"]["auxiliary"]).resolve() == model, f"Unexpected capture state: {image}")
    require((receipt["width"], receipt["height"], receipt["source"], receipt["displayMode"], receipt["includesUi"])
            == (WIDTH, HEIGHT, "viewport", 0, False), f"Wrong capture route: {image}")
    projection = state["camera"]["unjitteredViewProjColumns"]
    require([column[3] for column in projection] == [0, 0, 0, 1]
            and abs(projection[0][0] - .625) < 1e-5 and abs(projection[1][1] - 5 / 6) < 1e-5,
            f"Unexpected camera projection: {image}")
    probe = state["depthProbe"]
    interaction = probe["sceneInteraction"]
    wall = interaction["bim"]
    raw_gpu_id = interaction["rawGpuId"]
    require(probe["pixel"] == POINTER, f"GPU probe moved: {image}: {probe}")
    if gpu_probe == "absent":
        require(raw_gpu_id is not None and wall is None and probe["opaque"] == 0,
                f"Inverted box still shows a rear wall to the GPU: {image}: {probe}")
    elif gpu_probe == "invalidated":
        require(raw_gpu_id is None and wall is None and probe["opaque"] is None and probe["pick"] is None,
                f"Present recovery did not invalidate GPU pick buffers: {image}: {probe}")
    else:
        require(raw_gpu_id is not None and wall and wall["guid"] == WALL_GUID,
                f"Independent GPU probe did not see the rear wall: {image}: {probe}")
    with Image.open(image) as decoded:
        require(decoded.size == (WIDTH, HEIGHT) and decoded.format == "PNG", f"Invalid capture: {image}")
        pixels = np.asarray(decoded.convert("RGB"), dtype=np.int16)
    return pixels, projection, dict(image=str(image), gpuWall=wall, rawGpuId=raw_gpu_id,
                                    opaqueDepth=probe["opaque"], selected=state["gui"]["selectedBimObjectIndex"],
                                    status=state["gui"]["status"])


def cyan_pixels(before, after, region):
    import numpy as np

    delta = (after - before)[region]
    return int(np.count_nonzero(delta[:, :, 2] - delta[:, :, 0] > 5))


def compare(captures, row):
    import numpy as np

    images = {name: capture[0] for name, capture in captures.items()}
    row["samples"] = samples = {name: capture[2] for name, capture in captures.items()}
    require(all(capture[1] == captures["open"][1] for capture in captures.values()), "Camera moved during the cut")
    wall_index = samples["open"]["gpuWall"]["objectIndex"]
    open_selected = samples["open-click"]["selected"]
    require(open_selected >= 0 and open_selected != wall_index and f"[{STROKE_GUID}]" in samples["open-click"]["status"],
            f"Unclipped click did not select the foreground stroke: GPU wall={wall_index}, selected={open_selected}")
    require(samples["open"]["selected"] == samples["cut"]["selected"] == -1,
            "Failed to clear selection before testing hover")
    cut_diff = np.abs(images["cut"][STROKE] - images["open"][STROKE])
    row["clippedStrokePixels"] = int(np.count_nonzero(np.max(cut_diff, axis=2) > 5))
    row["openStrokeHoverPixels"] = cyan_pixels(images["open"], images["open-hover"], STROKE)
    row["cutWallHoverPixels"] = cyan_pixels(images["cut"], images["cut-hover"], WALL_EDGE)
    row["cutWallControlHoverPixels"] = cyan_pixels(images["cut"], images["cut-wall-control"], WALL_EDGE)
    require(row["clippedStrokePixels"] > 100 and row["openStrokeHoverPixels"] > 100,
            "Fixture did not expose the unclipped stroke or clip it")
    require(row["cutWallControlHoverPixels"] > 20, "Pointer control did not highlight the visible rear wall")

    errors = []
    cut_selected = samples["cut-click"]["selected"]
    if cut_selected != wall_index or f"[{WALL_GUID}]" not in samples["cut-click"]["status"]:
        errors.append(f"Click selected BIM object {cut_selected} after the cut while the GPU picked "
                      f"rear wall {wall_index} ({WALL_GUID})")
    if row["cutWallHoverPixels"] != row["cutWallControlHoverPixels"]:
        errors.append(f"Hover did not match the rear wall control after the cut "
                      f"({row['cutWallHoverPixels']} versus {row['cutWallControlHoverPixels']} cyan pixels)")
    print(f"Open stroke {open_selected}, clipped click {cut_selected}, GPU wall {wall_index}, "
          f"cyan stroke pixels {row['openStrokeHoverPixels']}, cut-wall hover pixels {row['cutWallHoverPixels']}",
          flush=True)
    return errors


def compare_box(captures, row):
    import numpy as np

    images = {name: capture[0] for name, capture in captures.items()}
    samples = row["samples"]
    wall_index = samples["cut"]["gpuWall"]["objectIndex"]
    stroke_index = samples["open-click"]["selected"]
    row["invertedStrokeHoverPixels"] = cyan_pixels(images["inverted"], images["inverted-hover"], STROKE)
    errors = []
    for sample, expected, guid in (
            ("cut-cpu-click", wall_index, WALL_GUID),
            ("inverted-click", stroke_index, STROKE_GUID),
            ("restored-click", stroke_index, STROKE_GUID)):
        if samples[sample]["selected"] != expected or f"[{guid}]" not in samples[sample]["status"]:
            errors.append(f"{sample} should select BIM object {expected} ({guid}), got {samples[sample]}")
    if row["invertedStrokeHoverPixels"] < 100:
        errors.append(f"Inverted box did not restore stroke hover ({row['invertedStrokeHoverPixels']} cyan pixels)")
    if not np.array_equal(images["open"], images["restored"]):
        errors.append("Disabling the box did not restore the original view")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--box-only", action="store_true", help="Exercise normal, inverted, and disabled box clipping.")
    parser.add_argument("--managed-output", action="store_true", help="Make a fresh run directory beneath the output.")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_BIM_FLOOR_PLAN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1 to run GPU captures")
        return 77
    renderer, output = args.renderer.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    print(f"Captures: {output}", flush=True)
    model, sequence = output / "section-picker-stroke-and-wall.ifc", output / "events.json"
    highlight_ifc(model, stroke_centers=[(1.06, 1.8)],
                  panels=[("Rear Wall", 1.06, (-.5,), 1., 1.47, 2.13)])
    write_sequence(sequence, box=args.box_only)
    samples = BOX_SAMPLES if args.box_only else SAMPLES
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = {"passed": False, "generatedOnly": args.generate_only, "clip": "box" if args.box_only else "section-plane",
              "lanes": {}, "errors": []}
    if not args.generate_only:
        report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    try:
        for technique in TECHNIQUES:
            target, row = record(renderer, output, technique, model, sequence, "lit", technique, report,
                                 layer_dir=args.layer_dir, generate_only=args.generate_only)
            if not args.generate_only:
                probe = {"inverted": "absent", "inverted-hover": "absent", "inverted-click": "absent",
                         "cut-cpu-click": "invalidated"}
                captures = {name: read_capture(sample_path(target, frame, max(samples)), model, technique,
                                               gpu_probe=probe.get(name, "wall"))
                            for frame, name in samples.items()}
                errors = compare(captures, row)
                if args.box_only:
                    errors.extend(compare_box(captures, row))
                report["errors"].extend(f"{technique}: {error}" for error in errors)
        require(not report["errors"], "\n".join(report["errors"]))
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

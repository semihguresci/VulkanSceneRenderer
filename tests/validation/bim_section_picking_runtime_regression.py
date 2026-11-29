"""Check BIM hover and selection through a scripted section cut."""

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
STROKE = (slice(248, 270), slice(566, 710))
WALL_EDGE = (slice(176, 341), slice(537, 549))


def write_sequence(path):
    def pointer(frame, action, pixel=POINTER):
        return {"frame": frame, "viewportPointer": {"action": action, "pixel": pixel}}

    events = [
        {"frame": 1, "orthographic": True},
        pointer(7, "hover"),
        pointer(9, "select"),
        pointer(11, "select", BACKGROUND),
        pointer(12, "hover", BACKGROUND),
        {"frame": 13, "sectionPlane": SECTION_PLANE,
         "bimAnnotations": {"sectionVisual": False}},
        pointer(16, "hover"),
        pointer(18, "select"),
        pointer(20, "select", BACKGROUND),
        pointer(21, "hover", BACKGROUND),
        pointer(22, "hover", WALL_CONTROL_POINTER),
    ]
    events.extend({"frame": frame, "depthProbe": POINTER} for frame in SAMPLES)
    save(path, {"schemaVersion": 1, "frames": max(SAMPLES),
                "sampleFrames": list(SAMPLES), "events": sorted(events, key=lambda event: event["frame"])})


def read_capture(image, model, technique):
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
    wall = probe["sceneInteraction"]["bim"]
    require(probe["pixel"] == POINTER and wall and wall["guid"] == WALL_GUID,
            f"Independent GPU probe did not see the rear wall: {image}: {probe}")
    with Image.open(image) as decoded:
        require(decoded.size == (WIDTH, HEIGHT) and decoded.format == "PNG", f"Invalid capture: {image}")
        pixels = np.asarray(decoded.convert("RGB"), dtype=np.int16)
    return pixels, projection, dict(image=str(image), gpuWall=wall,
                                    selected=state["gui"]["selectedBimObjectIndex"], status=state["gui"]["status"])


def compare(captures, row):
    import numpy as np

    def cyan_pixels(before, after, region):
        delta = (after - before)[region]
        return int(np.count_nonzero(delta[:, :, 2] - delta[:, :, 0] > 5))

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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--generate-only", action="store_true")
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
    write_sequence(sequence)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = {"passed": False, "generatedOnly": args.generate_only, "lanes": {}, "errors": []}
    if not args.generate_only:
        report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    try:
        for technique in TECHNIQUES:
            target, row = record(renderer, output, technique, model, sequence, "lit", technique, report,
                                 layer_dir=args.layer_dir, generate_only=args.generate_only)
            if not args.generate_only:
                captures = {name: read_capture(sample_path(target, frame, max(SAMPLES)), model, technique)
                            for frame, name in SAMPLES.items()}
                report["errors"].extend(f"{technique}: {error}" for error in compare(captures, row))
        require(not report["errors"], "\n".join(report["errors"]))
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

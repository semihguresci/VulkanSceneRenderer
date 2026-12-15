"""Collect real renderer-authored review state, relocate it and load it with Vulkan.

Opt in with CONTAINER_RUN_GPU_REVIEW_HANDOFF=1. Requires Khronos validation
and a local FFmpeg command (--ffmpeg or CONTAINER_REVIEW_FFMPEG).
"""

import argparse
import math
import os
from pathlib import Path
import subprocess
from tempfile import mkdtemp

from candidate_review import ENDPOINTS, check_ruler
from review_document_commands_runtime_regression import run as replay, steps
from review_handoff_tests import (GUID_A, add_references, check_bcf, invoke, local, models,
                                  read, snapshot, verify_contents)
from review_scene_object_fixtures import fingerprint, require, write_json


def author(renderer, ffmpeg, work):
    folder = work / "original"
    model, bim = models(folder)
    recording = folder / "inspection.mp4"
    subprocess.run([ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                    "testsrc2=size=96x64:rate=5:duration=1", "-c:v", "mpeg4", "-pix_fmt", "yuv420p",
                    recording], check=True, timeout=30)
    project = folder / "coordination.vsrproject"
    edits = steps(recording, False)
    actions = {key: edits[key] for key in ("select", "create", "place", "attach", "edit", "record")}
    actions["ruler"] = dict(reviewObject=dict(action="measureDistance", endpoints=ENDPOINTS))
    actions["save"] = edits["save"]
    replay(renderer, work / "author", ["--model", model, "--bim-model", bim, "--save-review-project", project],
           actions, camera_z=8)
    source = read(project)
    ruler, = source["measurements"]
    check_ruler(ruler, fingerprint(bim))
    primary = next(row for row in source["sources"] if row["key"] == "primary")
    require({d["path"] for d in primary["dependencies"]} == {"host.bin", "textures/label.png"}, primary)
    note, = source["sceneObjects"]["nodes"]
    selection = source["selection"]
    require(selection and selection["sourceKey"] == "primary" and selection["gltfSourceNode"] == 0 and
            note["attachment"]["sourceKey"] == "primary" and note["attachment"]["occurrence"].startswith("gltf/") and
            note["attachment"]["revision"] == selection["fingerprint"] != primary["fingerprint"],
            "Expected an attachment and selection pinned to the whole textured glTF revision")
    # Add a chart and a linked BCF topic without changing native pick or measurement witnesses.
    add_references(folder, source)
    write_json(project, source)
    return project, source


def check_pixels(ffmpeg, capture):
    # At the fixed BCF camera above, the glTF badge spans the frame centre
    # and the authored image is lower left. Neither should sample the blue
    # BCF snapshot, even though all three files share their basename.
    rgb = subprocess.run([ffmpeg, "-loglevel", "error", "-i", capture, "-frames:v", "1",
                          "-pix_fmt", "rgb24", "-f", "rawvideo", "-"], stdout=subprocess.PIPE,
                         timeout=30, check=True).stdout
    require(len(rgb) == 1280 * 800 * 3, "Unexpected handoff capture extent")

    def sample(x, y):
        i = 3 * (1280 * y + x)
        return rgb[i:i + 3]

    red, green, blue = sample(640, 400)
    require(green > max(red, blue) + 35, f"Missing green glTF texture in {capture}")
    red, green, blue = sample(525, 510)
    require(red > max(green, blue) + 35, f"Missing red image attachment in {capture}")


def reopen(renderer, ffmpeg, work, folder, project, full):
    file = folder / "review.vsrproject"
    viewpoint = check_bcf(folder, project)
    states = replay(renderer, work, ["--review-project", file],
                    {"bcf": dict(bimViewpoint=dict(action="import", path=str(viewpoint)))},
                    camera_z=8, interval=16)
    state = states["start"]
    review = state["reviewProject"]
    require(Path(review["path"]).resolve() == file and not review["unresolved"] and
            review["selectedGltfSourceNode"] == 0 and review["selectedGltfPrimitive"] == 0, review)
    expected = {s["key"]: local(folder, s["path"]) for s in project["sources"]}
    require({r["key"]: Path(r["path"]).resolve() for r in review["sources"] if r["status"] == "ready"} == expected,
            review["sources"])
    ruler, = review["measurements"]
    require(ruler["status"] == "Verified" and math.isclose(ruler["value"], 3.0, abs_tol=2e-5) and
            len(ruler["anchors"]) == 2 and
            all(a["sourceKey"] == "bim" and a["status"] == "Verified" for a in ruler["anchors"]), ruler)
    scene = state["authoredSceneObjects"]
    note, image = scene["nodes"]
    saved_note = project["sceneObjects"]["nodes"][0]
    require(note["id"] == saved_note["id"] and note["attachmentStatus"] == "Resolved" and
            note["attachment"] == saved_note["attachment"] and note["text"] == "checked", note)
    assets = {asset["id"]: asset for asset in scene["assets"]}
    for saved in project["sceneObjects"]["assets"]:
        asset = assets[saved["id"]]
        require(asset["sha256"] == saved["fingerprint"]["sha256"] and
                Path(asset["path"]).resolve() == local(folder, saved["path"]), asset)
    require(assets[image["asset"]]["status"] == "Ready" and image["overlayDrawn"], image)
    tile, = states["bcf"]["cameraPlayer"]["tiles"]
    require(tile["assetId"] == project["cameraLayout"]["tiles"][0]["asset"] and
            tile["mediaStatus"] == ("Ready" if full else "Missing"), tile)
    imported = states["bcf"]["reviewProject"]
    require(imported.get("selectedBimGuid") == GUID_A, f"Could not restore collected BCF viewpoint: {imported}")
    check_pixels(ffmpeg, work / "frame.png")
    return dict(review=review, attachment=note["attachment"], mediaStatus=tile["mediaStatus"],
                bcfSelection=imported["selectedBimGuid"], revision=state["build"]["revision"])


def exercise(renderer, validator, ffmpeg, work):
    source, original = author(renderer, ffmpeg, work)
    before = snapshot(source.parent)
    for name, options in [("complete", []), ("partial", ["--exclude-media"])]:
        invoke(validator, *options, "--collect-handoff", source, work / name)
    require(snapshot(source.parent) == before, "Collect modified an input")
    source.parent.rename(work / "unavailable")
    recipient = work / "recipient"
    recipient.mkdir()
    report = {}
    for name in ("complete", "partial"):
        full = name == "complete"
        folder = (work / name).rename(recipient / name)
        project = verify_contents(validator, folder, original, full)
        report[name] = reopen(renderer, ffmpeg, work / ("open-" + name), folder, project, full)
        invoke(validator, "--verify-handoff", folder)
    write_json(work / "report.json", dict(validation="passed", **report))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--validator", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--ffmpeg", default=os.environ.get("CONTAINER_REVIEW_FFMPEG", "ffmpeg"))
    args = parser.parse_args()
    if os.environ.get("CONTAINER_RUN_GPU_REVIEW_HANDOFF") != "1":
        print("Set CONTAINER_RUN_GPU_REVIEW_HANDOFF=1 to replay native review collection and relocation.")
        return 77
    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="handoff-", dir=args.output)).resolve()
    print(f"Native handoff artifacts in {work}", flush=True)
    exercise(args.renderer.resolve(strict=True), args.validator.resolve(strict=True), args.ffmpeg, work)
    print("Native handoff relocation, selection, attachment, measurement, image, BCF and media checks passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

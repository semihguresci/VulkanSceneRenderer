"""Check that section fill and hatching follow BIM owner visibility."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from bim_annotation_runtime_regression import CAP_PLANE, read_capture, section_cap_fixture
from display_capture_test_support import validation_log_error


EXTENT = (512, 384)
TECHNIQUES = ("deferred-raster", "forward-raster")
STAGES = (
    ("all-off", {}, 4294967295, ""),
    ("all-fill", {"capFill": True}, 4294967295, ""),
    ("all-hatch", {"capHatch": True}, 4294967295, ""),
    ("fill-before-hide", {"capFill": True}, 4294967295, ""),
    ("hide-fill-retained", {"capFill": True}, 0, ""),
    ("hide-off", {}, 0, ""),
    ("hide-fill", {"capFill": True}, 0, ""),
    ("hide-hatch", {"capHatch": True}, 0, ""),
    ("restored-fill", {"capFill": True}, 4294967295, ""),
    ("storey-fill-retained", {"capFill": True}, 4294967295, "control-storey"),
    ("storey-off", {}, 4294967295, "control-storey"),
    ("storey-fill", {"capFill": True}, 4294967295, "control-storey"),
    ("storey-hatch", {"capHatch": True}, 4294967295, "control-storey"),
    ("all-restored-fill", {"capFill": True}, 4294967295, ""),
)


def save(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def fixture(path):
    section_cap_fixture(path)
    model = json.loads(path.read_bytes())
    # Keep two independently cut walls from the existing exposed-cap fixture.
    # Remove its covers so the surviving owner is an unobstructed control.
    model["elements"] = [element for element in model["elements"]
                         if element["guid"] in ("clear-wall", "behind-wall")]
    meshes = {element["mesh_id"] for element in model["elements"]}
    model["meshes"] = [mesh for mesh in model["meshes"] if mesh["mesh_id"] in meshes]
    for element, storey in zip(model["elements"], ("victim", "control"), strict=True):
        element.update(storeyName="Repeated storey", storeyId=f"{storey}-storey")
    save(path, model)


def sequence(path):
    frames, events = {}, []
    previous = {}
    for technique in TECHNIQUES:
        for stage, annotations, hidden, storey in STAGES:
            frame = (len(frames) + 1) * 4
            frames[f"{technique}/{stage}"] = frame
            settings = dict(technique=technique, bimAnnotations=annotations,
                            bimHiddenObject=hidden, bimStoreyIdFilter=storey)
            event = dict(frame=frame - 2, **{key: value for key, value in settings.items()
                                           if previous.get(key) != value})
            previous = settings
            if not events:
                event.update(orthographic=True, sectionPlane=CAP_PLANE["front-cut"])
            events.append(event)
    save(path, dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()), events=events))
    return frames


def compare(images, report):
    import numpy as np

    rows = slice(round(.4 * EXTENT[1]), round(.6 * EXTENT[1]))
    regions = {"victim": (rows, slice(round(.06 * EXTENT[0]), round(.19 * EXTENT[0]))),
               "control": (rows, slice(round(.31 * EXTENT[0]), round(.44 * EXTENT[0])))}
    failures = []
    for technique in TECHNIQUES:
        def image(stage):
            return images[f"{technique}/{stage}"].astype(np.int16)

        def changed(on, off, region):
            delta = np.max(np.abs(image(on) - image(off)), axis=2)
            return int(np.count_nonzero(delta[region] > 4))

        checks = report["checks"][technique] = {}
        for style in ("fill", "hatch"):
            for state in ("all", "hide", "storey"):
                checks[f"{state}-{style}"] = scores = {
                    owner: changed(f"{state}-{style}", f"{state}-off", region)
                    for owner, region in regions.items()}
                if scores["control"] < 12:
                    failures.append(f"{technique}/{state}-{style}: surviving control cap missing: {scores}")
                if state == "all" and scores["victim"] < 12:
                    failures.append(f"{technique}/{state}-{style}: victim cap witness missing: {scores}")
                if state != "all" and scores["victim"] != 0:
                    failures.append(f"{technique}/{state}-{style}: hidden owner still contributes {scores['victim']} pixels")
        for state in ("hide", "storey"):
            checks[f"{state}-fill-retained"] = scores = {
                owner: changed(f"{state}-fill-retained", f"{state}-off", region)
                for owner, region in regions.items()}
            if scores["victim"] or scores["control"] < 12:
                failures.append(f"{technique}/{state}-fill-retained: filter-only change left stale/missing caps: {scores}")
        checks["hiddenSurfacePixels"] = changed("all-off", "hide-off", np.s_[:, :EXTENT[0] // 4])
        if checks["hiddenSurfacePixels"] < 40:
            failures.append(f"{technique}: Hide did not remove the owner surface")
        for stage in ("restored-fill", "all-restored-fill"):
            checks[stage] = int(np.count_nonzero(np.any(image(stage) != image("all-fill"), axis=2)))
            if checks[stage]:
                failures.append(f"{technique}/{stage}: restoring visibility changed the initial fixed scene")
        print(f"{technique}: {checks}", flush=True)
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--expected-revision", help="Require this Git revision or revision prefix in every capture")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_BIM_FLOOR_PLAN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1 to run GPU captures")
        return 77
    renderer = args.renderer.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="section-cap-visibility-", dir=args.output.resolve()))
    print(f"Section cap visibility evidence: {output}", flush=True)
    model, playback, screenshot, log = (output / name for name in
                                      ("visibility.bim", "visibility.sequence.json", "visibility.png", "renderer.log"))
    fixture(model)
    frames = sequence(playback)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    command = [str(renderer), "--model", str(model), "--import-scale", "1", "--hidden", "--no-ui", "--validation",
               "--width", str(EXTENT[0]), "--height", str(EXTENT[1]), "--msaa", "1", "--no-taa", "--no-bloom",
               "--no-ddgi", "--no-ray-query", "--tone-map", "neutral", "--render-technique", TECHNIQUES[0],
               "--display-mode", "lit", "--camera-position", ".8", "1", "8", "--camera-target", "0", "1", "0",
               "--camera-fov", "45", "--sky", "plain", "--sky-horizon", "0", "0", "0", "--exposure", "1",
               "--directional-intensity", "2", "--directional-direction", "-.3", "-.2", "-1",
               "--environment-intensity", "0", "--bounce-intensity", ".2", "--fixed-dt", ".016666667",
               "--screenshot-viewport", "--capture-sequence", str(playback), "--screenshot", str(screenshot)]
    report = dict(passed=False, command=command, rendererSha256=hashlib.sha256(renderer.read_bytes()).hexdigest(),
                  frames=frames, checks={}, captures={})
    save(output / "results.json", report)
    if args.generate_only:
        return 0
    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if args.layer_dir:
        env["VK_LAYER_PATH"] = str(args.layer_dir.resolve(strict=True))
    with log.open("wb") as stream:
        process = subprocess.Popen(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        print(f"Native renderer PID: {process.pid}; log: {log}", flush=True)
        try:
            report["exitCode"] = process.wait(timeout=180)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            raise
    text = log.read_text(encoding="utf-8", errors="replace")
    report["validationPassed"] = (not validation_log_error(text) and
                                  'Insert instance layer "VK_LAYER_KHRONOS_validation"' in text and
                                  'Inserted device layer "VK_LAYER_KHRONOS_validation"' in text)
    save(output / "results.json", report)
    if report["exitCode"] or not report["validationPassed"]:
        raise RuntimeError(f"Native capture or Vulkan validation failed: {log}")
    images, projection, revision = {}, None, None
    for label, frame in frames.items():
        path = screenshot if frame == max(frames.values()) else output / f"visibility.frame-{frame:04}.png"
        pixels, state = read_capture(path, label.split("/")[0], extent=EXTENT, mode="lit")
        current = state["camera"]["unjitteredViewProjColumns"]
        if projection is None:
            projection, revision = current, state["build"]
        if current != projection or state["build"] != revision:
            raise RuntimeError(f"Camera or build changed: {path}")
        if args.expected_revision and not state["build"]["revision"].startswith(args.expected_revision):
            raise RuntimeError(f"Unexpected renderer revision in {path}: {state['build']}")
        expected_storey = next(storey for stage, _, _, storey in STAGES if label.endswith(f"/{stage}"))
        if state["bim"]["floorPlan"]["storeyIdFilter"] != expected_storey:
            raise RuntimeError(f"Wrong exact storey filter in {path}: {state['bim']['floorPlan']}")
        if (state["msaaSamples"] != 1 or state["taa"]["enabled"] or not state["validationEnabled"] or
                Path(state["scene"]["auxiliary"]).resolve() != model):
            raise RuntimeError(f"Wrong capture settings or fixture: {path}")
        images[label] = pixels
        report["captures"][label] = dict(image=str(path), build=state["build"],
                                         sectionPlane=state.get("sectionPlane"),
                                         selected=state.get("gui", {}).get("selectedBimObjectIndex"))
    report["build"] = revision
    report["projection"] = projection
    report["failures"] = compare(images, report)
    report["passed"] = not report["failures"]
    save(output / "results.json", report)
    if report["failures"]:
        raise RuntimeError("\n".join(report["failures"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

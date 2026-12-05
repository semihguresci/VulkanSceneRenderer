"""Preserve a real hollow BIM tube's aperture in section fill and hatching."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from bim_annotation_runtime_regression import read_capture
from bim_section_cap_visibility_runtime_regression import save
from display_capture_test_support import validation_log_error
from physics_auxiliary_regression import cube


EXTENT = (512, 384)
TECHNIQUES = ("deferred-raster", "forward-raster")
STAGES = {"off": {}, "fill": {"capFill": True}, "hatch": {"capHatch": True},
          "both": {"capFill": True, "capHatch": True}, "off-again": {}}
PLANE = [0., 0., -1., 0.]
# Interior regions in authored renderer coordinates, deliberately inset from
# every solid/cavity boundary. The annulus strips surround the same aperture.
REGIONS = {
    "aperture": [(-.94, .73), (-.56, 1.27)],
    "annulus-bottom": [(-1.22, .38), (-.28, .56)],
    "annulus-top": [(-1.22, 1.44), (-.28, 1.62)],
    "annulus-left": [(-1.22, .73), (-1.08, 1.27)],
    "annulus-right": [(-.42, .73), (-.28, 1.27)],
    "solid": [(.62, .5), (1.08, 1.5)],
}


def fixture(path):
    outer = [(-.55, -.7), (.55, -.7), (.55, .7), (-.55, .7)]
    inner = [(-.25, -.35), (.25, -.35), (.25, .35), (-.25, .35)]
    points = [(x - .75, y + 1., z) for z in (-.65, .65) for ring in (outer, inner) for x, y in ring]
    indices = []

    def quad(a, b, c, d):
        indices.extend((a, b, c, a, c, d))

    for i in range(4):
        j = (i + 1) % 4
        quad(i, j, j + 8, i + 8)                 # Exterior side.
        quad(i + 4, i + 12, j + 12, j + 4)      # Cavity side, inward normal.
        quad(i + 8, j + 8, j + 12, i + 12)     # Front annulus.
        quad(i, i + 4, j + 4, j)                # Back annulus.
    # Each source edge has exactly two opposite incident faces: the opening is
    # an actual tunnel through a closed solid, not disconnected surface loops.
    edges = {}
    for start in range(0, len(indices), 3):
        tri = indices[start:start + 3]
        for a, b in zip(tri, tri[1:] + tri[:1], strict=True):
            key = tuple(sorted((a, b)))
            edges.setdefault(key, []).append((a, b))
    assert all(len(uses) == 2 and uses[0] == uses[1][::-1] for uses in edges.values())
    solid_points, _, solid_indices = cube()
    solid_points = [(.6 * x + .85, 1.4 * y + 1., 1.3 * z) for x, y, z in solid_points]

    def mesh(mesh_id, vertices, triangles):
        # DotBIM source coordinates are Z-up; renderer coordinates are Y-up.
        return dict(mesh_id=mesh_id, coordinates=[v for x, y, z in vertices for v in (x, -z, y)], indices=triangles)

    elements = [dict(mesh_id=index, guid=guid, type="IfcWall", color=dict(r=185, g=185, b=185, a=255))
                for index, guid in enumerate(("hollow-tube", "solid-control"))]
    save(path, dict(schema_version="1.1.0", meshes=[mesh(0, points, indices), mesh(1, solid_points, solid_indices)],
                    elements=elements))


def sequence(path):
    frames, events = {}, []
    for technique in TECHNIQUES:
        for stage, flags in STAGES.items():
            frame = (len(frames) + 1) * 4
            frames[f"{technique}/{stage}"] = frame
            event = dict(frame=frame - 2, bimAnnotations=flags)
            if stage == "off":
                event["technique"] = technique
            if not events:
                event.update(orthographic=True, sectionPlane=PLANE)
            events.append(event)
    save(path, dict(schemaVersion=1, frames=max(frames.values()), sampleFrames=list(frames.values()), events=events))
    return frames


def compare(images, projection, report):
    import numpy as np

    matrix = np.asarray(projection, dtype=float).T
    np.testing.assert_array_equal(matrix[3], [0., 0., 0., 1.], err_msg="Expected the fixed orthographic camera")
    regions = {}
    for name, corners in REGIONS.items():
        clip = np.array([matrix @ [x, y, 0., 1.] for x, y in corners])
        pixels = (clip[:, :2] / clip[:, 3:4] + 1.) * np.asarray(EXTENT) / 2.
        minimum, maximum = np.ceil(pixels.min(axis=0)).astype(int), np.floor(pixels.max(axis=0)).astype(int)
        assert (minimum >= 0).all() and (maximum < EXTENT).all() and (maximum > minimum).all(), (name, pixels)
        regions[name] = (slice(minimum[1], maximum[1]), slice(minimum[0], maximum[0]))
    report["pixelRegions"] = {name: [[int(area[1].start), int(area[0].start)], [int(area[1].stop), int(area[0].stop)]]
                              for name, area in regions.items()}
    failures = []
    for technique in TECHNIQUES:
        off = images[f"{technique}/off"].astype(np.int16)
        checks = report["checks"][technique] = {"apertureBackgroundMax": int(off[regions["aperture"]].max())}
        if checks["apertureBackgroundMax"] > 2:
            failures.append(f"{technique}: source tunnel is not open to the black background")
        for stage in ("fill", "hatch", "both"):
            delta = np.max(np.abs(images[f"{technique}/{stage}"].astype(np.int16) - off), axis=2)
            checks[stage] = counts = {name: int(np.count_nonzero(delta[area] > 4)) for name, area in regions.items()}
            if counts["aperture"]:
                failures.append(f"{technique}/{stage}: section graphics cover {counts['aperture']} aperture pixels")
            for name, area in regions.items():
                if name == "aperture":
                    continue
                minimum = 12 if stage == "hatch" else .95 * delta[area].size
                if counts[name] < minimum:
                    failures.append(f"{technique}/{stage}: missing {name} graphics: {counts[name]} < {minimum}")
        checks["restoredPixels"] = int(np.count_nonzero(np.any(images[f"{technique}/off-again"] != off, axis=2)))
        if checks["restoredPixels"]:
            failures.append(f"{technique}: disabling section graphics did not restore the source")
        print(f"{technique}: {checks}", flush=True)
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--expected-revision")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_BIM_FLOOR_PLAN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1 to run GPU captures")
        return 77
    renderer = args.renderer.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="section-cap-openings-", dir=args.output.resolve()))
    print(f"Section aperture evidence: {output}", flush=True)
    model, playback, screenshot, log = (output / name for name in
                                      ("hollow.bim", "hollow.sequence.json", "hollow.png", "renderer.log"))
    fixture(model)
    frames = sequence(playback)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    command = [str(renderer), "--model", str(model), "--import-scale", "1", "--hidden", "--no-ui", "--validation",
               "--width", "512", "--height", "384", "--msaa", "1", "--no-taa", "--no-bloom", "--no-ddgi",
               "--no-ray-query", "--tone-map", "neutral", "--render-technique", TECHNIQUES[0], "--display-mode", "lit",
               "--camera-position", "0", "1", "8", "--camera-target", "0", "1", "0", "--camera-fov", "45",
               "--sky", "plain", "--sky-horizon", "0", "0", "0", "--exposure", "1", "--directional-intensity", "2",
               "--directional-direction", "-.3", "-.2", "-1", "--environment-intensity", "0", "--bounce-intensity", ".2",
               "--fixed-dt", ".016666667", "--screenshot-viewport", "--capture-sequence", str(playback),
               "--screenshot", str(screenshot)]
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
    images, projection, build = {}, None, None
    for label, frame in frames.items():
        path = screenshot if frame == max(frames.values()) else output / f"hollow.frame-{frame:04}.png"
        pixels, state = read_capture(path, label.split("/")[0], extent=EXTENT, mode="lit")
        current = state["camera"]["unjitteredViewProjColumns"]
        if projection is None:
            projection, build = current, state["build"]
        if current != projection or state["build"] != build or not state["validationEnabled"]:
            raise RuntimeError(f"Camera, validation, or renderer build changed: {path}")
        if args.expected_revision and not state["build"]["revision"].startswith(args.expected_revision):
            raise RuntimeError(f"Unexpected renderer revision in {path}: {state['build']}")
        if state["msaaSamples"] != 1 or state["taa"]["enabled"] or Path(state["scene"]["auxiliary"]).resolve() != model:
            raise RuntimeError(f"Wrong capture settings or fixture: {path}")
        images[label] = pixels
        report["captures"][label] = str(path)
    report.update(build=build, projection=projection)
    report["failures"] = compare(images, projection, report)
    report["passed"] = not report["failures"]
    save(output / "results.json", report)
    if report["failures"]:
        raise RuntimeError("\n".join(report["failures"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

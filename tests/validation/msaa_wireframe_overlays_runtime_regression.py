"""Verify that technical contours and editor wireframe preserve 4x glass coverage."""

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

from bim_floor_plan_runtime_regression import read_capture
from bim_native_transparency_runtime_regression import sample_path, save
from bim_technical_transparency_runtime_regression import ZONES, fixture
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import TECHNIQUES, capture_command, require
from msaa_attachment_capabilities_runtime_regression import VALIDATION, layer_environment, layer_files, verify_layers
from msaa_oit_diagnostics_runtime_regression import srgb
from msaa_transparent_edge_runtime_regression import WIDTH, HEIGHT, MAX_DEPTH_RESOLVE, write_model


GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_WIREFRAME_OVERLAYS"
TECHNICAL_STYLES = ("technical-depth", "hidden-line", "technical-no-depth")
EDITOR_STYLES = ("wireframe-depth", "wireframe-xray")
STYLE_PHASES = ("off", *TECHNICAL_STYLES, *EDITOR_STYLES, "off-again")
SCALAR_FALLBACK = TECHNICAL_STYLES + EDITOR_STYLES
STANDARD_SAMPLE_POSITIONS = ((.375, .125), (.875, .375), (.125, .625), (.625, .875))
OIT_PASSES = {"OitClear", "OitResolve"}
RGB_TOLERANCE = 2


def combined_fixture(gltf, bim, *, opaque_only):
    write_model(gltf)
    fixture(bim)
    primary = json.loads(gltf.read_bytes())
    translation = (0., -.15, 0.)
    # A slight slope change guarantees exact half coverage at several pixels
    # even after Overview downsamples the source viewport.
    primary["nodes"][0].update(scale=(.82, .9, 1.), translation=translation)
    primary["nodes"][1].update(scale=(.9, .9, 1.), translation=translation)
    auxiliary = json.loads(bim.read_bytes())
    for mesh, element in zip(auxiliary["meshes"], auxiliary["elements"], strict=True):
        if element["type"] == "IfcRoof":
            # Preserve the four-zone occluders around the walls, but leave the
            # lower part of the scene to the independent opaque-edge witness.
            mesh["coordinates"][2] = mesh["coordinates"][5] = 1.1
        if opaque_only:
            element["color"]["a"] = 255
    save(bim, auxiliary)

    def positions(node):
        primitive = primary["meshes"][node["mesh"]]["primitives"][0]
        accessor = primary["accessors"][primitive["attributes"]["POSITION"]]
        view = primary["bufferViews"][accessor["bufferView"]]
        data = base64.b64decode(primary["buffers"][view["buffer"]]["uri"].split(",", 1)[1])
        payload = data[view["byteOffset"]:view["byteOffset"] + view["byteLength"]]
        return [tuple(p * s + t for p, s, t in zip(point, node["scale"], node["translation"], strict=True))
                for point in struct.iter_unpack("<3f", payload)]

    witness = tuple(positions(node) for node in primary["nodes"])
    if opaque_only:
        primary["scenes"][0]["nodes"].remove(1)
        primary["nodes"].pop()
        primary["meshes"].pop()
    save(gltf, primary)
    return witness


def write_sequence(path, phases):
    events = [{"frame": 2, "viewportPointer": {"action": "select", "pixel": [8, 8]}}]
    for index, style in enumerate(phases):
        annotations = {"technical-depth": {"technicalLines": True}, "hidden-line": {"hiddenLines": True},
                       "technical-no-depth": {"technicalLines": False}}.get(style, {})
        wireframe = dict(enabled=style in EDITOR_STYLES, mode="overlay", depthTest=style != "wireframe-xray",
                         color=[1., .04, .92], intensity=1., lineWidth=2.)
        event = dict(frame=4 * index + 1, bimAnnotations=annotations, wireframe=wireframe)
        if index == 0:
            event["orthographic"] = True
        events.append(event)
    save(path, dict(schemaVersion=1, frames=4 * len(phases), sampleFrames=list(range(4, 4 * len(phases) + 1, 4)),
                    events=sorted(events, key=lambda event: event["frame"])))


def record(renderer, folder, model, bim, sequence, technique, env, library, phases, row, *, opaque_only,
           generate_only):
    screenshot = folder / f"{technique}.png"
    log = screenshot.with_suffix(".log")
    command = capture_command(renderer, model, sequence, screenshot, technique, startup_samples=4)
    command.remove("--no-ui")
    for flag, values in (("--width", [WIDTH]), ("--height", [HEIGHT]), ("--display-mode", ["overview"]),
                         ("--camera-position", [0, 1, 8]), ("--camera-target", [0, 1, 0]),
                         ("--sky-horizon", [.15] * 3), ("--directional-intensity", [4]),
                         ("--directional-direction", [-.2, -.25, -1]), ("--environment-intensity", [.5]),
                         ("--bounce-intensity", [.25])):
        start = command.index(flag) + 1
        command[start:start + len(values)] = map(str, values)
    command += ["--bim-model", str(bim), "--tone-map", "neutral"]
    row.update(command=command, log=str(log), captures={})
    save(screenshot.with_suffix(".command.json"), command)
    if generate_only:
        return {}, None

    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                 timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    log_text = log.read_text(encoding="utf-8", errors="replace")
    require(process.returncode == 0 and not validation_log_error(log_text), f"Vulkan capture failed: {log}")
    verify_layers(log_text, library, None)

    images, projection = {}, None
    for index, style in enumerate(phases, start=1):
        path = sample_path(screenshot, 4 * index, 4 * len(phases))
        sample = read_capture(path, 4 * index, technique, extent=(WIDTH, HEIGHT))
        metadata, state = sample["metadata"], sample["state"]
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        camera = state["camera"]["unjitteredViewProjColumns"]
        if projection is None:
            projection = camera
        row["captures"][style] = dict(image=str(path), build=state["build"], samples=state["msaaSamples"],
                                      depthResolve=state["msaaDepthResolveMode"], activePasses=sorted(passes),
                                      camera=camera, oit=state["oit"], decodedSha256=sample["decodedSha256"])
        require(metadata["displayMode"] == 8 and state["msaaSamples"] == 4 and not state["taa"]["enabled"]
                and state["msaaDepthResolveMode"] == MAX_DEPTH_RESOLVE and not state["oit"]["overflowed"],
                f"Wrong renderer settings: {path}")
        scene = state["scene"]
        require(Path(scene["primary"]).resolve() == model and Path(scene["auxiliary"]).resolve() == bim
                and scene["primaryObjectCount"] == (1 if opaque_only else 2)
                and scene["auxiliaryObjectCount"] >= sum(2 + len(covers) for _, _, covers in ZONES),
                f"Incomplete 4x overlay fixture: {path}")
        require(camera == projection and [column[3] for column in camera] == [0, 0, 0, 1],
                f"Wrong orthographic projection: {path}")
        if not opaque_only:
            require(OIT_PASSES <= passes, f"Missing transparent passes: {path}")
        images[style] = sample["pixels"].astype("int16")
    return images, projection


def tile(column, row):
    import numpy as np

    # post_process.slang Overview grid; all comparisons use panel interiors.
    cell_width, cell_height, padding = .96 / 3, .92 / 4, .006
    x0, y0 = .02 + column * cell_width + padding, .04 + row * cell_height + padding
    w, h = cell_width - 2 * padding, cell_height - 2 * padding
    y, x = np.indices((HEIGHT, WIDTH), dtype=np.float64)
    sx, sy = ((x + .5) / WIDTH - x0) / w * WIDTH, ((y + .5) / HEIGHT - y0) / h * HEIGHT
    return sx, sy, (sx > 0.) & (sx < WIDTH) & (sy > 0.) & (sy < HEIGHT)


def project(points, camera):
    import numpy as np

    clip = np.column_stack((points, np.ones(len(points)))) @ np.array(camera)
    return np.column_stack(((1 + clip[:, 0]) * WIDTH / 2, (1 - clip[:, 1]) * HEIGHT / 2))


def revealage_probes(camera, witness):
    import numpy as np

    opaque, glass = (project(points, camera) for points in witness)
    sx, sy, inside = tile(1, 2)
    # The shader floors the source texel and does no diagnostic filtering.
    inside &= (np.abs(sx - np.rint(sx)) > 1.e-4) & (np.abs(sy - np.rint(sy)) > 1.e-4)
    x, y = np.floor(sx), np.floor(sy)
    inside &= (x >= glass[:, 0].min() + 3) & (x <= glass[:, 0].max() - 3)
    inside &= (y >= glass[:, 1].min() + 3) & (y <= glass[:, 1].max() - 3)
    left, right = opaque[0], opaque[2]
    dx, dy = right - left
    inside &= (x >= left[0] + .12 * dx) & (x <= left[0] + .88 * dx)
    distance = np.stack([y + oy - left[1] - (x + ox - left[0]) * dy / dx
                         for ox, oy in STANDARD_SAMPLE_POSITIONS])
    # Stay near the diagonal and far from the other two triangle edges.
    inside &= np.all(np.abs(distance) > .035, axis=0) & (np.abs(distance.mean(axis=0)) < 7)
    blocked = np.count_nonzero(distance > 0., axis=0)
    masks = {"glass": inside & (blocked == 0), "half-glass": inside & (blocked == 2),
             "opaque": inside & (blocked == 4)}
    counts = {name: int(np.count_nonzero(mask)) for name, mask in masks.items()}
    require(counts["half-glass"] >= 2 and min(counts["glass"], counts["opaque"]) >= 8,
            f"Unresolved Overview glass probe geometry: {counts}")
    return masks


def compare_revealage(images, camera, witness, stats, errors, *, expect_legacy):
    import numpy as np

    masks = revealage_probes(camera, witness)
    diagnostics = {"transparency": tile(0, 2)[2], "revealage": tile(1, 2)[2]}
    for style, pixels in images.items():
        legacy_hole = expect_legacy and style in SCALAR_FALLBACK
        expected = {"glass": srgb(.25), "half-glass": 255 if legacy_hole else srgb(.625), "opaque": 255}
        stats[style] = {}
        for name, mask in masks.items():
            values, limit = pixels[mask], expected[name]
            delta = int(np.max(np.abs(values - limit)))
            stats[style][name] = dict(pixelCount=len(values), expectedRgb=[limit] * 3, maxRgbDelta=delta,
                                     actualRgb=np.unique(values, axis=0).tolist())
            if delta > RGB_TOLERANCE:
                errors.append(f"{style}: {name} Revealage {stats[style][name]}")
        if not expect_legacy:
            delta = np.abs(pixels - images["off"])
            for name, mask in diagnostics.items():
                maximum = int(delta[mask].max())
                stats[style][f"{name}TileMaxRgbDelta"] = maximum
                if maximum > RGB_TOLERANCE:
                    errors.append(f"{style}: overlay changed the Overview {name} tile by {maximum}")


def compare_lit_tile(images, camera, witness, stats, errors, *, expect_legacy):
    import numpy as np

    baseline = images["off"]
    if not np.array_equal(images["off-again"], baseline):
        errors.append("Turning linework off left stale Overview pixels")
    sx, sy, lit = tile(0, 0)

    def patch(left, bottom, right, top):
        corners = project([(left, bottom, 0), (right, top, 0)], camera)
        return lit & (sx > corners[0, 0]) & (sx < corners[1, 0]) & (sy < corners[0, 1]) & (sy > corners[1, 1])

    for style in (*TECHNICAL_STYLES, *EDITOR_STYLES):
        delta = images[style] - baseline
        magnitude = np.max(np.abs(delta), axis=-1)
        wireframe = style in EDITOR_STYLES
        output = stats[style] = dict(zones={})
        if wireframe:
            # Editor Overlay includes the triangulation diagonal. Measure it
            # well inside the walls to exclude unrelated cover silhouettes.
            width, bottom, top = .15, 1.31, 2.04
            visible = np.minimum(delta[..., 0] - delta[..., 1], delta[..., 2] - delta[..., 1]) > 8
            primary = project(witness[0], camera)
            primary_area = lit & (sx > primary[:, 0].min() - 4) & (sx < primary[:, 0].max() + 4)
            primary_area &= (sy > primary[:, 1].min() - 4) & (sy < primary[:, 1].max() + 4)
            output["primaryWirePixels"] = int(np.count_nonzero(visible & primary_area))
        else:
            # BIM Technical draws contours, including the wall perimeter.
            width, bottom, top = .27, 1.12, 2.23
            visible = magnitude > 8
        for name, center, _ in ZONES:
            region = patch(center - width, bottom, center + width, top)
            require(region.any(), f"Missing Overview Lit measurement region for {style}/{name}")
            output["zones"][name] = dict(visiblePixels=int(np.count_nonzero(visible & region)),
                                          maxRgbDelta=int(magnitude[region].max()))
        # Outline antialiasing or unrelated shading can differ slightly. Some
        # solid parts of a visible line must still be plainly distinguishable.
        zones = output["zones"]
        clear = zones["clear"]["visiblePixels"]
        if expect_legacy:
            continue
        if clear < 8 or (wireframe and output["primaryWirePixels"] < 8):
            errors.append(f"{style}: visible contour missing {output}")
        if style in ("technical-no-depth", "wireframe-xray"):
            if any(entry["visiblePixels"] < .6 * clear for entry in zones.values()):
                errors.append(f"{style}: no-depth line disappeared behind a cover {zones}")
        else:
            if (zones["rear"]["visiblePixels"] < .6 * clear or zones["front"]["visiblePixels"] > .1 * clear
                    or zones["opaque"]["maxRgbDelta"] > RGB_TOLERANCE):
                errors.append(f"{style}: incorrect front/rear/opaque ordering {zones}")
        if style == "technical-no-depth":
            # Presentation draws can reach a pixel on a rounded Lit boundary.
            allowed = (sx >= -4) & (sx <= WIDTH + 4) & (sy >= -5) & (sy <= HEIGHT + 5)
            output["outsideLitMaxRgbDelta"] = int(magnitude[~allowed].max())
            if output["outsideLitMaxRgbDelta"] > RGB_TOLERANCE:
                errors.append("No-depth Technical escaped the Overview Lit tile")


def compare_opaque_passes(row, errors):
    for style, capture in row["captures"].items():
        actual = OIT_PASSES.intersection(capture["activePasses"])
        expected = OIT_PASSES if style in ("technical-depth", "hidden-line", *EDITOR_STYLES) else set()
        if actual != expected:
            errors.append(f"Opaque-only {style}: expected {sorted(expected)}, got {sorted(actual)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    parser.add_argument("--expect-legacy-edge-hole", action="store_true")
    parser.add_argument("--glass-only", action="store_true", help="Skip the opaque-only scheduling control.")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run GPU captures")
        return 77
    if not args.generate_only and not args.layer_dir:
        parser.error("GPU validation requires --layer-dir")
    renderer = args.renderer.resolve(strict=not args.generate_only)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    print(f"Captures: {output}", flush=True)
    env, library, layer = {}, None, None
    if args.layer_dir:
        layer_dir = args.layer_dir.resolve(strict=True)
        library, layer = layer_files(layer_dir, VALIDATION)
        env = layer_environment(output, {}, layer_dir, None)
    report = dict(passed=False, generatedOnly=args.generate_only, legacy=args.expect_legacy_edge_hole,
                  rendererSha256=None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest(),
                  validationLayer=layer, runs={}, checks={}, failures=[])
    try:
        only_glass = args.glass_only or args.expect_legacy_edge_hole
        for opaque_only in ((False,) if only_glass else (False, True)):
            folder = output / ("opaque-only" if opaque_only else "glass")
            folder.mkdir()
            model, bim, sequence = folder / "edge.gltf", folder / "technical-contours.bim", folder / "events.json"
            witness = combined_fixture(model, bim, opaque_only=opaque_only)
            write_sequence(sequence, STYLE_PHASES)
            for technique in args.technique or TECHNIQUES:
                key = f"{technique}-{folder.name}"
                row = report["runs"][key] = {}
                images, camera = record(renderer, folder, model, bim, sequence, technique, env, library, STYLE_PHASES,
                                        row, opaque_only=opaque_only, generate_only=args.generate_only)
                if args.generate_only:
                    continue
                stats, errors = dict(lit={}), []
                if opaque_only:
                    compare_opaque_passes(row, errors)
                else:
                    compare_revealage(images, camera, witness, stats.setdefault("revealage", {}), errors,
                                      expect_legacy=args.expect_legacy_edge_hole)
                compare_lit_tile(images, camera, witness, stats["lit"], errors,
                                 expect_legacy=args.expect_legacy_edge_hole)
                report["checks"][key] = stats
                report["failures"].extend(f"{key}: {error}" for error in errors)
                print(key, stats, flush=True)
        if not args.generate_only:
            require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["rendererSha256"], "Renderer changed")
            require(not report["failures"], "\n".join(report["failures"]))
            report["passed"] = True
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

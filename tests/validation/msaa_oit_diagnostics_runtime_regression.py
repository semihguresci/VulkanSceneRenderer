"""Check OIT Transparency, Revealage and Overview across a live 4x to 1x switch."""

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


WIDTH, HEIGHT = 768, 576
MODES = {"transparency": 6, "revealage": 7, "overview": 8, "lit": 0}
PHASES = {"multisample": (4, 4, True), "deselected": (8, 4, True),
          "single-sample": (12, 1, True), "inactive": (17, 1, False)}
EDITOR_PHASES = {"baseline": (4, 4, True), "wireframe-overlay": (8, 4, True),
                 "editor-diagnostics": (12, 4, True), "inactive": (16, 4, False)}
WORLD_PROBES = {"opaque": (.43, -.47, 1.), "glass": (-.51, .51, 0.), "dense": (1.35, 1.50, .5)}
RGB_TOLERANCE = 2
GPU_OPT_IN = "CONTAINER_RUN_GPU_MSAA_OIT_DIAGNOSTICS"


def write_model(path):
    asset = Asset()
    asset.model["extensionsUsed"] = ["KHR_materials_unlit"]
    asset.model["nodes"].clear()

    def add_mesh(name, color, positions, indices):
        model = asset.model
        material = dict(doubleSided=True, pbrMetallicRoughness=dict(baseColorFactor=color),
                        extensions={"KHR_materials_unlit": {}})
        if color[3] < 1.:
            material["alphaMode"] = "BLEND"
        mesh = len(model["meshes"])
        model["materials"].append(material)
        primitive = dict(attributes=dict(POSITION=asset.accessor("VEC3", positions),
                                         NORMAL=asset.accessor("VEC3", [(0, 0, 1)] * len(positions))),
                         indices=asset.accessor("SCALAR", indices, 5123, indices=True), material=mesh)
        model["nodes"].append(dict(name=name, mesh=mesh))
        model["meshes"].append(dict(primitives=[primitive]))

    def add_panes(name, color, depths, corners):
        positions = [(x, y, z) for z in depths for x, y in corners]
        indices = [i + base for base in range(0, len(positions), 4) for i in (0, 1, 2, 0, 2, 3)]
        add_mesh(name, color, positions, indices)

    add_mesh("Opaque diagonal", [1., 0., 0., 1.],
             [(-.75, -.749, 1.), (.75, -.749, 1.), (.75, .751, 1.)], [0, 1, 2])
    add_panes("Green pane", [0., 1., 0., .75], [0.], [(-1., -1.), (1., -1.), (1., 1.), (-1., 1.)])

    # Exercise the per-sample 64-node limit in a small patch away from the
    # diagonal. The nearer blue layers fill the list and exclude the red layers.
    corners = [(1.16, 1.32), (1.54, 1.32), (1.54, 1.68), (1.16, 1.68)]
    add_panes("16 farther red panes", [1., 0., 0., .9], [-.01 * i for i in range(16)], corners)
    add_panes("64 nearer blue panes", [0., 0., 1., .02], [1. - .01 * i for i in range(64)], corners)
    asset.model["scenes"][0]["nodes"] = list(range(len(asset.model["nodes"])))
    asset.write(path)


def write_sequence(path, *, editor_overlays=False):
    if editor_overlays:
        wireframe = {"enabled": True, "mode": "overlay", "depthTest": True,
                     "color": [0., 1., 1.], "intensity": 1., "lineWidth": 1.}
        wireframe_off = dict(wireframe, enabled=False)
        diagnostics_off = {"vertices": False, "normalValidation": False}
        save(path, {"schemaVersion": 1, "frames": EDITOR_PHASES["inactive"][0],
                    "sampleFrames": [phase[0] for phase in EDITOR_PHASES.values()],
                    "events": [{"frame": 1, "orthographic": True, "wireframe": wireframe_off,
                                "editorDiagnostics": diagnostics_off},
                               {"frame": 5, "wireframe": wireframe},
                               {"frame": 9, "wireframe": wireframe_off,
                                "editorDiagnostics": {"vertices": True, "normalValidation": True}},
                               {"frame": 13, "wireframe": dict(wireframe, mode="full"),
                                "editorDiagnostics": diagnostics_off}]})
        return
    save(path, {"schemaVersion": 1, "frames": PHASES["inactive"][0],
                "sampleFrames": [phase[0] for phase in PHASES.values()],
                "events": [{"frame": 1, "orthographic": True},
                           {"frame": 5, "viewportPointer": {"action": "select", "pixel": [8, 8]}},
                           {"frame": 9, "samples": 1},
                           *[{"frame": frame, "nodeFlags": {"sourceNode": node, "visible": False}}
                             for frame, node in zip(range(13, 16), range(1, 4))]]})


def capture(renderer, output, model, sequence, env, technique, mode, row, *, editor_overlays, generate_only):
    image = output / f"{technique}-{mode}.png"
    log = image.with_suffix(".log")
    command = capture_command(renderer, model, sequence, image, technique, startup_samples=4)
    if editor_overlays:
        command.remove("--no-ui")
    for flag, value in (("--width", WIDTH), ("--height", HEIGHT), ("--display-mode", mode)):
        command[command.index(flag) + 1] = str(value)
    row.update(command=command, log=str(log), captures={})
    if generate_only:
        return {}

    import numpy as np
    from PIL import Image

    with log.open("w", encoding="utf-8") as stream:
        result = subprocess.run(command, cwd=renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    log_text = log.read_text(encoding="utf-8", errors="replace")
    require(result.returncode == 0 and not validation_log_error(log_text)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in log_text,
            f"Vulkan capture failed: {log}")
    captures = {}
    phases = EDITOR_PHASES if editor_overlays else PHASES
    for label, (frame, samples, active) in phases.items():
        path = sample_path(image, frame, phases["inactive"][0])
        receipt = json.loads(Path(f"{path}.capture.json").read_bytes())
        state = json.loads(path.with_suffix(".telemetry.json").read_bytes())
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        require(state["technique"] == technique and state["validationEnabled"] and state["msaaSamples"] == samples
                and not state["taa"]["enabled"] and not state["oit"]["overflowed"]
                and ("OitClear" in passes) == active and ("OitResolve" in passes) == active,
                f"Unexpected render state for {path}: {state['oit']}, {sorted(passes)}")
        require((receipt["width"], receipt["height"], receipt["displayMode"], receipt["source"], receipt["includesUi"])
                == (WIDTH, HEIGHT, MODES[mode], "viewport", False), f"Wrong capture receipt for {path}")
        selection = state["gui"]["selectedMeshNodeId"]
        require((selection not in (-1, 2 ** 32 - 1)) == (editor_overlays or label == "multisample"),
                f"Unexpected primary selection for {path}: {selection}")
        projection = state["camera"]["unjitteredViewProjColumns"]
        with Image.open(path) as decoded:
            require(decoded.format == "PNG" and decoded.size == (WIDTH, HEIGHT), f"Invalid image: {path}")
            captures[label] = np.asarray(decoded.convert("RGB"), dtype=np.int16)
        row["captures"][label] = dict(image=str(path), build=state["build"], samples=samples, oit=state["oit"],
                                      activePasses=sorted(passes), projection=projection, selectedMeshNodeId=selection)
    return captures


def srgb(linear):
    return round(255 * (linear * 12.92 if linear <= .0031308 else 1.055 * linear ** (1 / 2.4) - .055))


def compare_standalone(captures, projection, report):
    import numpy as np

    require([column[3] for column in projection] == [0, 0, 0, 1], "Expected orthographic projection")
    probes = {"edge": (384, 287), "empty": (8, 8)}
    for name, point in WORLD_PROBES.items():
        x, y, _, _ = np.array([*point, 1.]) @ np.array(projection)
        probes[name] = (int((x + 1.) * WIDTH / 2), int((1. - y) * HEIGHT / 2))

    dense_revealage = .98 ** 64
    revealage = {"edge": .625, "opaque": 1., "glass": .25, "empty": 1., "dense": dense_revealage}
    transparency = {"edge": (0., .375, 0.), "opaque": (0., 0., 0.), "glass": (0., .75, 0.),
                    "empty": (0., 0., 0.), "dense": (0., 0., 1. - dense_revealage)}
    for mode, expected in (("transparency", transparency), ("revealage", revealage)):
        for label, pixels in captures[mode].items():
            checks = report[f"{mode}-{label}"] = {}
            for probe, (x, y) in probes.items():
                if probe == "edge" and label == "single-sample":
                    continue
                linear = expected[probe] if label != "inactive" else (0., 0., 0.)
                rgb = [srgb(v) for v in linear] if isinstance(linear, tuple) else [srgb(linear)] * 3
                actual = pixels[y, x]
                checks[probe] = dict(pixel=[x, y], rgb=actual.tolist(), expected=rgb)
                require(np.max(np.abs(actual - rgb)) <= RGB_TOLERANCE,
                        f"{mode} {label} {probe}: {checks[probe]}")


def compare_overview(captures, report):
    import numpy as np

    # Match the shader's diagnostic panel interiors. Ignore exact texel
    # boundaries where floating-point coordinate rounding can differ.
    pad = .006
    cell_width, cell_height = .96 / 3, .92 / 4
    y, x = np.indices((HEIGHT, WIDTH), dtype=np.float64)
    sy = ((y + .5) / HEIGHT - (.04 + 2 * cell_height + pad)) / (cell_height - 2 * pad) * HEIGHT
    for column, mode in enumerate(("transparency", "revealage")):
        sx = ((x + .5) / WIDTH - (.02 + column * cell_width + pad)) / (cell_width - 2 * pad) * WIDTH
        interior = ((sx > 0.) & (sx < WIDTH) & (sy > 0.) & (sy < HEIGHT)
                    & (np.abs(sx - np.rint(sx)) > 1.e-4) & (np.abs(sy - np.rint(sy)) > 1.e-4))
        sx_pixel, sy_pixel = sx[interior].astype(np.int32), sy[interior].astype(np.int32)
        require(sx_pixel.size > 20_000, f"Missing Overview interior for {mode}")
        for label, overview in captures["overview"].items():
            expected = captures[mode][label][sy_pixel, sx_pixel]
            if label == "multisample":
                mixed_green = srgb(.375 if mode == "transparency" else .625)
                mixed_pixels = np.abs(expected[:, 1] - mixed_green) <= RGB_TOLERANCE
                require(mixed_pixels.any(), f"No partly covered diagnostic pixels in Overview {mode}")
            delta = int(np.max(np.abs(overview[interior] - expected)))
            report[f"overview-{mode}-{label}"] = dict(pixelCount=int(sx_pixel.size), maxRgbDelta=delta)
            require(delta <= RGB_TOLERANCE, f"Overview {mode} {label} differs from the standalone view by {delta}")


def compare_selection(captures, report):
    import numpy as np

    for mode in MODES:
        selected = captures[mode]["multisample"]
        deselected = captures[mode]["deselected"]
        changed = np.max(np.abs(selected - deselected), axis=-1) > RGB_TOLERANCE
        if mode == "overview":
            # The post-process outline is restricted to the Overview Lit tile.
            outside_lit = np.ones((HEIGHT, WIDTH), dtype=bool)
            outside_lit[int(.04 * HEIGHT):int(.27 * HEIGHT) + 1,
                        int(.02 * WIDTH):int(.34 * WIDTH) + 1] = False
            require(not np.any(changed[outside_lit]), "Primary outline escaped the Overview Lit tile")
        red, green, blue = np.moveaxis(selected, -1, 0)
        outline = int(np.count_nonzero(changed & (red > green + 30) & (green > blue + 18)))
        if mode in ("lit", "overview"):
            require(outline >= (50 if mode == "overview" else 150),
                    f"Primary selection disappeared in {mode}: {outline} changed outline pixels")
        else:
            require(not np.any(changed), f"Primary selection changed the standalone {mode} view")
        report[f"selection-{mode}"] = dict(outlinePixels=outline, changedPixels=int(np.count_nonzero(changed)))


def compare_editor_overlays(captures, report):
    import numpy as np

    for mode, images in captures.items():
        for label in ("wireframe-overlay", "editor-diagnostics"):
            delta = int(np.max(np.abs(images[label] - images["baseline"])))
            report[f"{mode}-{label}"]["maxRgbDeltaFromBaseline"] = delta
            require(delta <= RGB_TOLERANCE, f"{mode}: {label} changed the diagnostic view by {delta}")
        require(not np.any(images["inactive"]), f"{mode}: Full wireframe left transparent diagnostic pixels")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--editor-overlays-only", action="store_true",
                        help="verify standalone OIT views with live editor overlays and Full wireframe")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run GPU captures")
        return 77
    renderer, output = args.renderer.resolve(strict=not args.generate_only), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    print(f"Captures: {output}", flush=True)

    model, sequence = output / "diagnostics.gltf", output / "events.json"
    write_model(model)
    write_sequence(sequence, editor_overlays=args.editor_overlays_only)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if args.layer_dir:
        env["VK_LAYER_PATH"] = str(args.layer_dir.resolve(strict=True))
    modes = ("transparency", "revealage") if args.editor_overlays_only else MODES
    results = dict(rendererSha256=None if args.generate_only else hashlib.sha256(renderer.read_bytes()).hexdigest(),
                   generatedOnly=args.generate_only, editorOverlaysOnly=args.editor_overlays_only,
                   runs={}, comparisons={}, passed=False)
    try:
        for technique in args.technique or TECHNIQUES:
            runs = results["runs"][technique] = {mode: {} for mode in modes}
            captures = {}
            for mode, run in runs.items():
                captures[mode] = capture(renderer, output, model, sequence, env, technique, mode, run,
                                         editor_overlays=args.editor_overlays_only, generate_only=args.generate_only)
            if args.generate_only:
                continue
            stats = results["comparisons"][technique] = {}
            baseline = "baseline" if args.editor_overlays_only else "multisample"
            projection = runs["transparency"]["captures"][baseline]["projection"]
            require(all(sample["projection"] == projection for run in runs.values() for sample in run["captures"].values()),
                    f"Camera projection changed during {technique} captures")
            compare_standalone(captures, projection, stats)
            if args.editor_overlays_only:
                compare_editor_overlays(captures, stats)
                print(f"{technique}: standalone OIT diagnostics with editor overlays passed", flush=True)
            else:
                compare_overview(captures, stats)
                compare_selection(captures, stats)
                print(f"{technique}: OIT diagnostics and Lit/Overview selection passed", flush=True)
        results["passed"] = not args.generate_only
    finally:
        save(output / "results.json", results)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

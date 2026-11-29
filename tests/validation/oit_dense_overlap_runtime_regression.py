"""Check dense and exactly coplanar raster transparency in both engines."""

import argparse
import json
import os
from pathlib import Path
import tempfile

from bim_native_transparency_runtime_regression import HEIGHT, WIDTH, panel_node, record, require, save


TECHNIQUES = ("forward-raster", "deferred-raster")
SCENES = ("reference", "near-first", "far-first")
CENTER = (slice(275, 301), slice(367, 401))
BACKGROUND = (slice(275, 301), slice(280, 314))
COPLANAR_REGIONS = {
    "coplanar": (slice(257, 319), slice(353, 415)),
    "red-in-front": (slice(257, 319), slice(137, 199)),
    "blue-in-front": (slice(257, 319), slice(569, 631)),
    "red-only": (slice(42, 72), slice(353, 415)),
    "blue-only": (slice(512, 542), slice(353, 415)),
}
PANEL_COLORS = {"red": [.95, .06, .04], "blue": [.04, .06, .95]}
GPU_OPT_IN = "CONTAINER_RUN_GPU_OIT_DENSE_OVERLAP"


def stack(name, front, count, color, opacity):
    depths = tuple(front - i * .012 for i in range(count))
    panel = panel_node(name, 0., depths, opacity, bottom=1.53, top=1.82)
    attributes = panel["attributes"]
    attributes["bsi::ifc::presentation::diffuseColor"] = color
    for point in attributes["usd::usdgeom::mesh"]["points"]:
        point[0] *= .30
    return panel


def write_fixtures(output):
    near = stack("a-stack", 0., 64, [.5, .5, .5], .02)
    far = stack("z-stack", -1., 16, [.9, .04, .04], .12)
    # Exercise both source document orders. The importer and driver may retain
    # their own draw and fragment order in both cases.
    fixtures = {}
    for name, panels in zip(SCENES, ([near], [near, far], [far, near])):
        path = output / f"{name}.ifcx"
        children = {panel["path"]: panel["path"] for panel in panels}
        save(path, {"data": [{"path": "root", "children": children}, *panels]})
        fixtures[name] = path
    return fixtures


def write_coplanar_fixtures(output):
    fixtures = {}
    for case, colors in (("coplanar-red-first", ("red", "blue")),
                         ("coplanar-blue-first", ("blue", "red"))):
        panels = []
        depths = {
            "coplanar": (0., {"red": 0., "blue": 0.}),
            "red-in-front": (-.9, {"red": .5, "blue": 0.}),
            "blue-in-front": (.9, {"red": 0., "blue": .5}),
        }
        for zone, (center, depth) in depths.items():
            for order, color in zip(("a", "z"), colors):
                # Swap the IFCX paths controlling import order. Keep the
                # geometry, opacity, color and authored IFC identity fixed.
                panel = panel_node(f"{zone}-{order}", center, (depth[color],), .55)
                panel["attributes"]["bsi::ifc::globalId"] = f"{zone}-{color}"
                panel["attributes"]["bsi::ifc::presentation::diffuseColor"] = PANEL_COLORS[color]
                panels.append(panel)
        for color, (bottom, top) in (("red", (2.48, 2.80)), ("blue", (.52, .82))):
            panel = panel_node(f"{color}-only", 0., (0.,), .55, bottom=bottom, top=top)
            panel["attributes"]["bsi::ifc::presentation::diffuseColor"] = PANEL_COLORS[color]
            panels.append(panel)
        path = output / f"{case}.ifcx"
        save(path, {"data": [{"path": "root", "children": {panel["path"]: panel["path"] for panel in panels}},
                              *panels]})
        fixtures[case] = path
    return fixtures


def read_capture(image, model, technique, row, *, expected_objects):
    import numpy as np
    from PIL import Image

    telemetry = image.with_suffix(".telemetry.json")
    receipt_path = Path(f"{image}.capture.json")
    state = json.loads(telemetry.read_bytes())
    receipt = json.loads(receipt_path.read_bytes())
    active_passes = {entry["name"] for entry in state["passes"] if entry["active"]}
    scene = state["scene"]
    projection = state["camera"]["unjitteredViewProjColumns"]
    row.update(image=str(image), telemetry=str(telemetry), captureReceipt=str(receipt_path),
               oit=state["oit"], auxiliaryObjectCount=scene["auxiliaryObjectCount"])
    require(state["technique"] == technique and state["validationEnabled"] and state["msaaSamples"] == 1
            and not state["taa"]["enabled"] and {"OitClear", "OitResolve"} <= active_passes
            and not state["oit"]["overflowed"], f"Unexpected raster/OIT state for {image}: {row['oit']}")
    require(Path(scene["auxiliary"]).resolve() == model and scene["primaryObjectCount"] == 0
            and scene["auxiliaryObjectCount"] == expected_objects,
            f"Wrong IFCX panels loaded for {image}: {scene}")
    require((receipt["width"], receipt["height"], receipt["source"], receipt["displayMode"], receipt["includesUi"])
            == (WIDTH, HEIGHT, "viewport", 0, False), f"Expected a Lit viewport capture for {image}")
    require([column[3] for column in projection] == [0, 0, 0, 1]
            and abs(projection[0][0] - .625) < 1e-5 and abs(projection[1][1] - 5 / 6) < 1e-5,
            f"Expected the fixed orthographic projection for {image}")
    with Image.open(image) as decoded:
        require(decoded.format == "PNG" and decoded.size == (WIDTH, HEIGHT), f"Invalid image: {image}")
        pixels = np.asarray(decoded.convert("RGB"), dtype=np.int16)
    return pixels


def compare(technique, captures, report):
    import numpy as np

    reference = captures["reference"][CENTER]
    contrast = float(reference.min() - captures["reference"][BACKGROUND].max())
    evidence = {"minimumReferenceContrast": contrast}
    report["comparisons"][technique] = evidence
    require(contrast >= 40, f"{technique}: reference stack is missing or too dim ({contrast:g} RGB levels)")
    errors = []
    for name in SCENES[1:]:
        difference = np.abs(captures[name][CENTER] - reference)
        changed_pixels = int(np.count_nonzero(np.any(difference, axis=2)))
        max_delta = int(difference.max())
        evidence[name] = {"changedPixels": changed_pixels, "maxChannelDelta": max_delta}
        if changed_pixels:
            errors.append(f"{technique}/{name}: farther layers displaced nearer fragments in "
                          f"{changed_pixels} pixels, with maximum RGB delta {max_delta}")
    return errors


def compare_coplanar(technique, captures, report):
    import numpy as np

    regions = {}
    colors = {}
    evidence = {"regions": regions, "meanRGB": colors}
    report["coplanarComparisons"][technique] = evidence
    errors = []
    for case, pixels in captures.items():
        means = {name: pixels[area].mean(axis=(0, 1)).tolist() for name, area in COPLANAR_REGIONS.items()}
        colors[case] = means
        red, _, blue = means["coplanar"]
        if red < means["blue-only"][0] + 30 or blue < means["red-only"][2] + 30:
            errors.append(f"{technique}/{case}: both colors must contribute to coplanar overlap: {means}")
        front_red, _, back_blue = means["red-in-front"]
        back_red, _, front_blue = means["blue-in-front"]
        if front_red < back_blue + 30 or front_blue < back_red + 30:
            errors.append(f"{technique}/{case}: depth-separated controls did not favor the nearer color: {means}")

    first, second = captures.values()
    for name, area in COPLANAR_REGIONS.items():
        difference = np.abs(first[area] - second[area])
        changed_pixels = int(np.count_nonzero(np.any(difference, axis=2)))
        max_delta = int(difference.max())
        regions[name] = {"changedPixels": changed_pixels, "maxChannelDelta": max_delta}
        if changed_pixels:
            errors.append(f"{technique}/{name}: IFCX import order changed {changed_pixels} pixels, "
                          f"with maximum RGB delta {max_delta}")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--coplanar-only", action="store_true", help="Run the coplanar and separated-pair checks only.")
    parser.add_argument("--managed-output", action="store_true", help="Make a fresh run directory beneath the output.")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run GPU captures")
        return 77
    renderer, output = args.renderer.resolve(), args.output.resolve()
    layer_dir = args.layer_dir.resolve() if args.layer_dir else None
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    print(f"Captures: {output}", flush=True)

    dense = {} if args.coplanar_only else write_fixtures(output)
    coplanar = write_coplanar_fixtures(output)
    sequence = output / "events.json"
    save(sequence, {"schemaVersion": 1, "frames": 6, "sampleFrames": [6],
                    "events": [{"frame": 1, "orthographic": True}]})
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = {"passed": False, "generatedOnly": args.generate_only, "lanes": {}, "comparisons": {},
              "coplanarComparisons": {}, "errors": []}
    try:
        for technique in TECHNIQUES:
            captures = {}
            for name, model in {**dense, **coplanar}.items():
                image, row = record(renderer, output, f"{name}-{technique}", model, sequence, "lit", technique, report,
                                    layer_dir=layer_dir, generate_only=args.generate_only)
                if not args.generate_only:
                    expected_objects = 8 if name in coplanar else (1 if name == "reference" else 2)
                    captures[name] = read_capture(image, model, technique, row, expected_objects=expected_objects)
            if not args.generate_only:
                if dense:
                    report["errors"].extend(compare(technique, {name: captures[name] for name in dense}, report))
                report["errors"].extend(
                    compare_coplanar(technique, {name: captures[name] for name in coplanar}, report))
        require(not report["errors"], "\n".join(report["errors"]))
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

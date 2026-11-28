"""Check that dense raster transparency keeps the nearest 64 fragments."""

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


def read_capture(image, model, technique, row):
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
            and scene["auxiliaryObjectCount"] == (1 if model.stem == "reference" else 2),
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--generate-only", action="store_true")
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

    fixtures = write_fixtures(output)
    sequence = output / "events.json"
    save(sequence, {"schemaVersion": 1, "frames": 6, "sampleFrames": [6],
                    "events": [{"frame": 1, "orthographic": True}]})
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = {"passed": False, "generatedOnly": args.generate_only, "lanes": {}, "comparisons": {}, "errors": []}
    try:
        for technique in TECHNIQUES:
            captures = {}
            for name, model in fixtures.items():
                image, row = record(renderer, output, f"{name}-{technique}", model, sequence, "lit", technique, report,
                                    layer_dir=layer_dir, generate_only=args.generate_only)
                if not args.generate_only:
                    captures[name] = read_capture(image, model, technique, row)
            if not args.generate_only:
                report["errors"].extend(compare(technique, captures, report))
        require(not report["errors"], "\n".join(report["errors"]))
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

"""Verify physical SVG drawings against a known, translated IFC model."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile
import xml.etree.ElementTree as ET

from display_capture_test_support import Asset, validation_log_error
from ifc_area_profiles_runtime_regression import StepFixture, require, save_json


OPT_IN = "CONTAINER_RUN_GPU_BIM_DRAWING_EXPORT"
SITE = (17.25, 8., -12.75)
STANDARD_SHEET = (146, 78)
CUT_SHEET = (93, 77)
NARROW_SHEET = (86, 78)
SVG = "{http://www.w3.org/2000/svg}"
TOLERANCE_MM = .025


def write_ifc(path):
    step = StepFixture()
    length = step.add("IFCSIUNIT", "*", ".LENGTHUNIT.", ".MILLI.", ".METRE.")
    units = step.add("IFCUNITASSIGNMENT", f"({length})")
    guid_counter = 0

    def guid():
        nonlocal guid_counter
        guid_counter += 1
        return f"'{guid_counter:022d}'"

    def axis3(position):
        # Map renderer XYZ metres to right-handed IFC coordinates in millimetres.
        x, y, z = position
        return step.add("IFCAXIS2PLACEMENT3D", step.point(1000. * x, -1000. * z, 1000. * y), "$", "$")

    def local(parent="$", position=(0., 0., 0.)):
        return step.add("IFCLOCALPLACEMENT", parent, axis3(position))

    context = step.add("IFCGEOMETRICREPRESENTATIONCONTEXT", "$", "'Model'", 3, 1e-5, axis3((0., 0., 0.)), "$")
    project = step.add("IFCPROJECT", guid(), "$", "'Drawing scale'", "$", "$", "$", "$", f"({context})", units)
    building_location = local(position=SITE)
    building = step.add("IFCBUILDING", guid(), "$", "'Translated building'", "$", "$", building_location,
                        "$", "$", ".ELEMENT.", "$", "$", "$")
    step.add("IFCRELAGGREGATES", guid(), "$", "$", "$", project, f"({building})")
    lower_location, upper_location = local(building_location), local(building_location, (0., 2.4, 0.))
    lower = step.add("IFCBUILDINGSTOREY", guid(), "$", "'Lower'", "$", "$", lower_location,
                     "$", "$", ".ELEMENT.", 0.)
    upper = step.add("IFCBUILDINGSTOREY", guid(), "$", "'Upper'", "$", "$", upper_location,
                     "$", "$", ".ELEMENT.", 2400.)
    step.add("IFCRELAGGREGATES", guid(), "$", "$", "$", building, f"({lower},{upper})")

    z_axis = step.direction(0., 0., 1.)
    shape_origin = axis3((0., 0., 0.))

    def product(family, name, placement, x_range, half_thickness, height, predefined):
        x0, x1 = x_range
        center = step.add("IFCAXIS2PLACEMENT2D", step.point(500. * (x0 + x1), 0.), "$")
        profile = step.add("IFCRECTANGLEPROFILEDEF", ".AREA.", "$", center, 1000. * (x1 - x0),
                           2000. * half_thickness)
        extrusion = step.add("IFCEXTRUDEDAREASOLID", profile, shape_origin, z_axis, 1000. * height)
        body = step.add("IFCSHAPEREPRESENTATION", context, "'Body'", "'SweptSolid'", f"({extrusion})")
        shape = step.add("IFCPRODUCTDEFINITIONSHAPE", "$", "$", f"({body})")
        return step.add(family, guid(), "$", f"'{name}'", "$", "$", placement, shape, "$", predefined)

    wall_location = local(lower_location)
    wall = product("IFCWALL", "Two metre wall", wall_location, (-3., 3.), .3, 2., ".STANDARD.")
    through_opening = product("IFCOPENINGELEMENT", "Offset window opening", local(wall_location, (0., .53, 0.)),
                              (-.11, .31), .35, .86, ".OPENING.")
    step.add("IFCRELVOIDSELEMENT", guid(), "$", "$", "$", wall, through_opening)
    upper_wall = product("IFCWALL", "Upper storey witness", local(upper_location), (-.2, .2), .3, .25, ".STANDARD.")
    for storey, contained in ((lower, wall), (upper, upper_wall)):
        step.add("IFCRELCONTAINEDINSPATIALSTRUCTURE", guid(), "$", "$", "$", f"({contained})", storey)

    header = ("ISO-10303-21;\nHEADER;\nFILE_DESCRIPTION(('Drawing export regression'),'2;1');\n"
              "FILE_NAME('drawing.ifc','',(),(),'Container','Container','');\nFILE_SCHEMA(('IFC4'));\n"
              "ENDSEC;\nDATA;\n")
    path.write_text(header + "\n".join(step.elements) + "\nENDSEC;\nEND-ISO-10303-21;\n", encoding="utf-8")


def write_cameras(path):
    asset = Asset()
    # The glTF contributes the camera poses. Its only triangle is far outside the views.
    positions = asset.accessor("VEC3", ((30., 30., 0.), (31., 30., 0.), (30., 31., 0.)))
    asset.model["meshes"] = [dict(primitives=[dict(attributes=dict(POSITION=positions))])]
    asset.model["cameras"] = [
        dict(type="orthographic", orthographic=dict(xmag=4., ymag=3., znear=.1, zfar=50.)),
        dict(type="orthographic", orthographic=dict(xmag=8., ymag=6., znear=.1, zfar=50.)),
        dict(type="perspective", perspective=dict(yfov=.8, znear=.1, zfar=50.)),
    ]
    x, y, z = SITE
    center_y = y + 1.
    half_turn = math.atan2(.6, .8) / 2.
    asset.model["nodes"].extend([
        dict(name="Front", camera=0, translation=[x, center_y, z + 8.]),
        dict(name="Front zoom", camera=1, translation=[x, center_y, z + 8.]),
        dict(name="Right", camera=0, translation=[x + 8., center_y, z], rotation=[0., 2 ** -.5, 0., 2 ** -.5]),
        dict(name="Oblique cut", camera=0, translation=[x + 4.8, center_y, z + 6.4],
             rotation=[0., math.sin(half_turn), 0., math.cos(half_turn)]),
        dict(name="Perspective", camera=2, translation=[x, center_y, z + 8.]),
    ])
    asset.model["scenes"][0]["nodes"].extend(range(1, 6))
    asset.write(path)


def write_sequence(path):
    x, _, z = SITE
    plane = [.6, 0., .8, -(.6 * x + .8 * z)]
    cases = [
        ("front", "elevation", STANDARD_SHEET, dict(bimStoreyFilter="Lower")),
        ("front-zoom", "elevation", STANDARD_SHEET, dict(cameraSelection=dict(sourceNode=2))),
        ("front-clipped", "elevation", NARROW_SHEET, {}),
        ("right", "elevation", STANDARD_SHEET, dict(cameraSelection=dict(sourceNode=3))),
        ("section-disabled", "section", CUT_SHEET,
         dict(cameraSelection=dict(sourceNode=4), sectionPlaneEnabled=False)),
        ("section", "section", CUT_SHEET, dict(sectionPlane=plane)),
        ("section-all-storeys", "section", CUT_SHEET, dict(bimStoreyFilter="")),
        ("plan", "plan", STANDARD_SHEET, dict(sectionPlaneEnabled=False, bimStoreyFilter="Lower")),
        ("legacy-plan", "plan", STANDARD_SHEET, {}),
        ("viewport-front", "elevation", STANDARD_SHEET, dict(cameraSelection=dict(viewport=True), orthographic=True)),
        ("perspective", "elevation", STANDARD_SHEET, dict(cameraSelection=dict(sourceNode=5))),
    ]
    sheets, events, samples = {}, [], {}
    for index, (name, mode, sheet, settings) in enumerate(cases):
        frame = 1 + index * 3
        if settings:
            events.append(dict(frame=frame, **settings))
        request = dict(path=str(path.parent / f"{name}.svg"), mode=mode, paperWidthMm=sheet[0],
                       paperHeightMm=sheet[1])
        if name == "legacy-plan":
            request["modelUnitsPerPaperMm"] = 1.
        else:
            request["scaleDenominator"] = 50.
        if name in ("section-disabled", "perspective"):
            request["expectRejection"] = True
        else:
            sheets[name] = (mode, sheet)
        events.append(dict(frame=frame + 1, bimDrawingExport=request))
        if name in ("front", "front-zoom", "viewport-front", "perspective"):
            samples[name] = frame + 2
    target = [x, SITE[1] + 1., z]
    camera = [dict(frame=1, position=[x, target[1], z + 8.], target=target)]
    save_json(path, dict(schemaVersion=1, frames=max(samples.values()), sampleFrames=list(samples.values()),
                         camera=camera, events=events))
    return sheets, samples


def read_svg(path, mode, sheet, *, metric):
    root = ET.parse(path).getroot()
    require(root.tag == SVG + "svg", f"Missing SVG root element: {path}")
    for dimension, expected in zip(("width", "height"), sheet, strict=True):
        value = root.attrib[dimension]
        require(value.endswith("mm") and float(value[:-2]) == expected, f"Wrong physical {dimension}: {path}")
    require(tuple(map(float, root.attrib["viewBox"].split())) == (0., 0., *sheet), f"Wrong viewBox: {path}")
    if metric:
        require(root.attrib.get("data-view") == mode and float(root.attrib["data-scale-denominator"]) == 50.
                and math.isclose(float(root.attrib["data-meters-per-model-unit"]), 1., rel_tol=1e-6),
                f"Wrong drawing kind or scale: {path}")
        description = root.findtext(SVG + "desc", default="")
        if mode == "elevation":
            expected = "Right elevation" if path.stem == "right" else "Front elevation"
            require(description == f"{expected} at 1:50", f"Wrong elevation name in {path}: {description!r}")
        elif mode == "section":
            require(description == "Active section at 1:50", f"Wrong section name in {path}: {description!r}")
    layers = {}
    for element in root.iter(SVG + "line"):
        x0, y0, x1, y1 = (float(element.attrib[key]) for key in ("x1", "y1", "x2", "y2"))
        require(all(math.isfinite(value) for value in (x0, y0, x1, y1)), f"Non-finite coordinate: {path}")
        if metric:
            require(0. <= x0 <= sheet[0] and 0. <= x1 <= sheet[0] and 0. <= y0 <= sheet[1] and 0. <= y1 <= sheet[1],
                    f"Linework exceeds paper bounds: {path}: {(x0, y0, x1, y1)}")
        layers.setdefault(element.attrib["data-layer"], []).append(((x0, y0), (x1, y1)))
    require(layers, f"No vector linework: {path}")
    return layers


def line_bounds(lines):
    xs, ys = zip(*(point for segment in lines for point in segment), strict=True)
    return min(xs), min(ys), max(xs), max(ys)


def require_bounds(lines, expected, description):
    bounds = line_bounds(lines)
    require(all(abs(actual - target) <= TOLERANCE_MM for actual, target in zip(bounds, expected, strict=True)),
            f"{description} bounds in mm: expected {expected}, got {bounds}")
    return bounds


def require_edge(lines, fixed_axis, fixed, start, end, description):
    moving_axis = 1 - fixed_axis
    intervals = [sorted((a[moving_axis], b[moving_axis])) for a, b in lines
                 if all(abs(p[fixed_axis] - fixed) <= TOLERANCE_MM for p in (a, b))]
    covered = start
    for lo, hi in sorted(intervals):
        if lo > covered + TOLERANCE_MM:
            break
        covered = max(covered, hi)
    require(covered >= end - TOLERANCE_MM, f"Missing {description} edge in mm: {fixed}, {start} to {end}")


def require_rectangle(lines, bounds, description):
    x0, y0, x1, y1 = bounds
    for fixed_axis, fixed, start, end in ((0, x0, y0, y1), (0, x1, y0, y1), (1, y0, x0, x1), (1, y1, x0, x1)):
        require_edge(lines, fixed_axis, fixed, start, end, description)


def intersects_interior(segment, bounds):
    # Restrict the segment parameter to the inset rectangle on each axis.
    left, top, right, bottom = bounds
    enter, exit = 0., 1.
    for a, b, lo, hi in zip(*segment, (left + .3, top + .3), (right - .3, bottom - .3), strict=True):
        if a == b:
            if not lo < a < hi:
                return False
            continue
        lower, upper = sorted(((lo - a) / (b - a), (hi - a) / (b - a)))
        enter, exit = max(enter, lower), min(exit, upper)
    return enter < exit


def verify_drawings(output, sheets):
    files = {name: output / f"{name}.svg" for name in sheets}
    drawings = {name: read_svg(files[name], mode, sheet, metric=name != "legacy-plan")
                for name, (mode, sheet) in sheets.items()}
    for rejected in ("section-disabled", "perspective"):
        require(not (output / f"{rejected}.svg").exists(), f"An invalid {rejected} drawing was saved")

    # Front looks along -Z, with up +Y. At 1:50 the 2 m vertical edges are 40 mm.
    front, clipped, right, viewport = (drawings[name]["elevation-edges"] for name in
                                      ("front", "front-clipped", "right", "viewport-front"))
    require(drawings["front"] == drawings["front-zoom"], "Camera zoom changed the vector linework")
    measurements = {"frontBoundsMm": require_bounds(front, (13., 19., 133., 59.), "Front elevation"),
                    "rightBoundsMm": require_bounds(right, (67., 19., 79., 59.), "Right elevation")}
    require_rectangle(front, (13., 19., 133., 59.), "40 mm front elevation")
    require_rectangle(right, (67., 19., 79., 59.), "40 mm right elevation")
    measurements["viewportFrontBoundsMm"] = require_bounds(viewport, measurements["frontBoundsMm"],
                                                            "Editor orthographic elevation")
    require_rectangle(viewport, (13., 19., 133., 59.), "40 mm editor orthographic elevation")
    measurements["clippedBoundsMm"] = require_bounds(clipped, (0., 19., 86., 59.), "Clipped front elevation")
    for y in (19., 59.):
        require_edge(clipped, 1, y, 0., 86., "sheet-clipped horizontal")

    # On the cut z = -.75*x in building-local coordinates. Camera right (.8, 0, -.6)
    # gives u = 1.25*x along that plane. SVG Y goes down from the sheet center.
    section = drawings["section"]["section-cut"]
    all_storeys = drawings["section-all-storeys"]["section-cut"]
    outside = (36.5, 18.5, 56.5, 58.5)
    opening = (43.75, 30.7, 54.25, 47.9)
    upper = (41.5, 5.5, 51.5, 10.5)
    measurements["sectionBoundsMm"] = require_bounds(section, outside, "Filtered oblique section")
    for lines in (section, all_storeys):
        require_rectangle(lines, outside, "solid cut contour")
        require_rectangle(lines, opening, "IFC void contour")
        require(not any(intersects_interior(line, opening) for line in lines), "Cut line crosses the IFC opening")
    require_rectangle(all_storeys, upper, "upper storey cut contour")
    measurements["openingBoundsMm"] = opening
    measurements["upperStoreyBoundsMm"] = upper

    plan = [line for lines in drawings["plan"].values() for line in lines]
    legacy = [line for lines in drawings["legacy-plan"].values() for line in lines]
    measurements["planBoundsMm"] = require_bounds(plan, (13., 33., 133., 45.), "Metric floor plan")
    measurements["legacyPlanBoundsMm"] = require_bounds(legacy, (87.25, 51.45, 93.25, 52.05), "Legacy floor plan")
    require_rectangle(plan, measurements["planBoundsMm"], "metric plan outline")
    require_rectangle(legacy, measurements["legacyPlanBoundsMm"], "legacy plan outline")
    measurements["svgSha256"] = {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in files.items()}
    return measurements


def verify_camera_captures(target, frames, model):
    projections = {}
    for mode, frame in frames.items():
        image = target if frame == max(frames.values()) else target.with_name(f"{target.stem}.frame-{frame:04d}.png")
        state = json.loads(image.with_suffix(".telemetry.json").read_bytes())
        scene = state["scene"]
        require(state["validationEnabled"] and Path(scene["auxiliary"]).resolve() == model
                and scene["import"]["importedProducts"] == 2, f"Fixture import or validation failed: {image}")
        source_node = {"front": 1, "front-zoom": 2, "viewport-front": -1, "perspective": 5}[mode]
        require(state["gltfAnimation"]["selectedCameraNode"] == source_node, f"Wrong active camera: {image}")
        columns = state["camera"]["unjitteredViewProjColumns"]
        projections[mode] = columns
        if mode in ("front", "front-zoom"):
            xmag, ymag = (4., 3.) if mode == "front" else (8., 6.)
            expected = (1. / xmag, 1. / ymag)
            require(all(abs(actual - target) < 1e-6 for actual, target in zip(
                (columns[0][0], columns[1][1]), expected, strict=True))
                and [column[3] for column in columns] == [0., 0., 0., 1.],
                f"Camera did not use the authored orthographic zoom: {image}")
        elif mode == "viewport-front":
            require([column[3] for column in columns] == [0., 0., 0., 1.],
                    f"Editor viewport did not use its orthographic camera: {image}")
        else:
            require(abs(columns[2][3]) > .9, f"Perspective camera was not selected: {image}")
    return projections


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(OPT_IN) != "1":
        print(f"SKIP: set {OPT_IN}=1 to run the renderer")
        return 77

    renderer, output = args.renderer.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    print(f"Drawing export evidence: {output}", flush=True)
    model, camera, sequence = output / "drawing.ifc", output / "cameras.gltf", output / "events.json"
    target, log = output / "drawing.png", output / "renderer.log"
    write_ifc(model)
    write_cameras(camera)
    sheets, samples = write_sequence(sequence)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    command = [str(renderer), "--model", str(camera), "--gltf-camera-node", "1", "--bim-model", str(model),
               "--import-scale", "1", "--hidden", "--validation", "--width", "768", "--height", "576",
               "--msaa", "1", "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query",
               "--render-technique", "deferred-raster", "--display-mode", "lit", "--tone-map", "neutral",
               "--sky", "plain", "--fixed-dt", ".016666667", "--capture-sequence", str(sequence),
               "--screenshot", str(target), "--screenshot-viewport"]
    save_json(output / "command.json", command)
    report = dict(passed=False, generatedOnly=args.generate_only)
    try:
        if args.generate_only:
            return 0
        report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
        environment = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
        if args.layer_dir:
            environment["VK_LAYER_PATH"] = str(args.layer_dir.resolve())
        with log.open("w", encoding="utf-8") as stream:
            process = subprocess.run(command, cwd=renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                                     timeout=240, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
                                     env=environment)
        report["exitCode"] = process.returncode
        messages = log.read_text(encoding="utf-8", errors="replace")
        require(process.returncode == 0 and not validation_log_error(messages)
                and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages, f"Vulkan capture failed: {log}")
        for diagnostic in ("Enable a BIM section plane", "Choose an orthographic view"):
            require(f"Expected BIM drawing export rejection: {diagnostic}" in messages,
                    f"Missing export diagnostic containing {diagnostic!r}: {log}")
        report["cameraProjectionColumns"] = verify_camera_captures(target, samples, model)
        report["measurements"] = verify_drawings(output, sheets)
        report["passed"] = True
        print("Physical sheet size, 40 mm elevation, oblique IFC void, clipping, zoom and plan output verified.")
        return 0
    finally:
        save_json(output / "results.json", report)


if __name__ == "__main__":
    raise SystemExit(main())

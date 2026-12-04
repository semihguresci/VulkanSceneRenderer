"""Verify native BIM points, line curves and metric strokes in the reference viewport."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from xml.etree import ElementTree

from bim_annotation_runtime_regression import REFERENCE_BACKENDS, REFERENCE_SAMPLES, read_capture
from bim_native_transparency_runtime_regression import (
    fixture, highlight_ifc, highlight_ifcx, highlight_stats, panel_node, primitive_nodes, require,
    sample_path, save, screen_stats,
)
from display_capture_test_support import validation_log_error
from msaa_attachment_capabilities_runtime_regression import VALIDATION, layer_files, verify_layers

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "visual-regression/ddgi"))
from device_matrix_validation import require_sync_validation, validation_environment, write_validation_settings


EXTENT = (512, 384)
TECHNIQUES = ("forward-raster", *REFERENCE_BACKENDS)
OPACITY_TECHNIQUES = ("forward-raster", "deferred-raster", *REFERENCE_BACKENDS)
IFCX_STAGES = {"off": (False, False), "points": (True, False), "curves": (False, True),
               "both": (True, True), "off-again": (False, False)}
STROKE_STAGES = {"off": (False, False), "stroke": (False, True), "off-again": (False, False)}
OPACITY_STAGES = {"off": (False, False), "points": (True, False), "off-again": (False, False)}
POINT_OPACITIES = {"zero": (-1., 0.), "quarter": (0., .25), "full": (1., 1.)}
POINT_ROWS = (1.15, 1.265, 1.38, 1.495)
ROOF_PIXEL = [426, 44]
STROKE_PIXEL, BLANK_PIXEL = [426, 172], [5, 5]
STROKE_GUID = f"{1:022d}"
IFCX_HIGHLIGHT_STAGES = {
    "off": ({}, ROOF_PIXEL, -1, ""),
    "points": ({"bimSelectedObject": 1}, [426, 258], 1, "highlight-points"),
    "lines": ({"bimSelectedObject": 2}, [426, 162], 2, "highlight-lines"),
    "off-again": ({"viewportPointer": {"action": "select", "pixel": BLANK_PIXEL}}, BLANK_PIXEL, -1, ""),
}
IFC_HIGHLIGHT_STAGES = {
    "off": ({}, ROOF_PIXEL, -1, ""),
    "stroke-hover": ({"viewportPointer": {"action": "hover", "pixel": STROKE_PIXEL}}, STROKE_PIXEL, -1, ""),
    "hover-exit": ({"viewportPointer": {"action": "hover", "pixel": BLANK_PIXEL}}, BLANK_PIXEL, -1, ""),
    "stroke": ({"viewportPointer": {"action": "select", "pixel": STROKE_PIXEL}}, STROKE_PIXEL, 4, STROKE_GUID),
    "selected-hover": ({"viewportPointer": {"action": "hover", "pixel": STROKE_PIXEL}}, STROKE_PIXEL, 4, STROKE_GUID),
    "off-again": ({"viewportPointer": {"action": "select", "pixel": BLANK_PIXEL}}, BLANK_PIXEL, -1, ""),
}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def make_sequence(output, model, stages, *, clip):
    frames = {name: 4 + 6 * index for index, name in enumerate(stages)}
    events = []
    clip_enabled = str(clip).lower()
    fingerprint = sha(model)
    for name, frame in frames.items():
        points, curves = (str(value).lower() for value in stages[name])
        view = output / f"{name}.bcfv"
        # A regular BIM viewpoint applies the same layer flags as Scene Controls.
        view.write_text(f"""<VisualizationInfo>
  <ContainerSnapshot MetresPerRendererUnit="1">
    <Camera PositionX="0" PositionY="1.675" PositionZ="8"/>
    <CameraBasis DirectionX="0" DirectionY="0" DirectionZ="-1" UpX="0" UpY="1" UpZ="0"/>
    <Projection Orthographic="true" OrthographicViewHeight="2.4" AspectRatio="1.3333333333333333"/>
    <BimModelSource Sha256="{fingerprint}" ByteSize="{model.stat().st_size}"/>
    <ViewpointPresentation>
      <SectionPlane Enabled="{clip_enabled}" NormalX="1" NormalY="0" NormalZ="0" Offset="0" GridVisible="false"/>
      <FloorPlan Enabled="false"/>
      <Layers PointCloudVisible="{points}" CurvesVisible="{curves}"/>
    </ViewpointPresentation>
  </ContainerSnapshot>
</VisualizationInfo>
""", encoding="utf-8")
        events.extend([{"frame": frame - 3, "bimViewpoint": {"action": "import", "path": str(view)}},
                       {"frame": frame - 1, "bimViewpoint": {
                           "action": "export", "path": str(output / f"{name}-state.bcfv")}},
                       {"frame": frame, "depthProbe": ROOF_PIXEL}])
    sequence = output / "capture.sequence.json"
    save(sequence, {"schemaVersion": 1, "frames": max(frames.values()),
                    "sampleFrames": list(frames.values()), "events": events})
    return sequence, frames


def make_highlight_sequence(output, stages):
    frames = {name: 4 + 5 * index for index, name in enumerate(stages)}
    events = [{"frame": 1, "orthographic": True}]
    for name, (change, pixel, _, _) in stages.items():
        frame = frames[name]
        if change:
            events.append({"frame": frame - 2, **change})
        events.append({"frame": frame, "depthProbe": pixel, "bimViewpoint": {
            "action": "export", "path": str(output / f"{name}-state.bcfv")}})
    sequence = output / "capture.sequence.json"
    save(sequence, {"schemaVersion": 1, "frames": max(frames.values()),
                    "sampleFrames": list(frames.values()), "events": events})
    return sequence, frames


def capture_command(renderer, output, model, sequence, target, technique, *, samples=1, highlights=False):
    width, height = EXTENT
    sky = "0" if highlights else ".15"
    sun, sun_x, sun_y, environment, bounce = (("2", "-.3", "-.2", "0", ".2") if highlights
                                            else ("4", "-.2", "-.25", ".5", ".25"))
    command = [str(renderer), "--model", str(model), "--import-scale", "1", "--hidden", "--validation",
               "--width", str(width), "--height", str(height), "--msaa", str(samples), "--no-taa", "--no-bloom", "--no-ddgi",
               "--render-technique", technique, "--display-mode", "lit", "--camera-position", "0", "1.675", "8",
               "--camera-target", "0", "1.675", "0", "--camera-fov", "45", "--sky", "plain",
               "--sky-horizon", sky, sky, sky, "--tone-map", "neutral", "--exposure", "1",
               "--directional-intensity", sun, "--directional-direction", sun_x, sun_y, "-1",
               "--environment-intensity", environment, "--bounce-intensity", bounce, "--fixed-dt", ".016666667",
               "--screenshot-viewport", "--capture-sequence", str(sequence), "--screenshot", str(target),
               "--asset-cache-dir", str(output / "cache"), "--editor-layout", str(output / "imgui.ini"),
               "--review-recovery-dir", str(output / "recovery")]
    if technique in REFERENCE_BACKENDS:
        command.extend(("--path-spp", "4", "--path-samples", str(REFERENCE_SAMPLES),
                        "--path-bounces", "2", "--path-seed", "23"))
    else:
        command.extend(("--no-ray-query", "--no-native-ray-cache"))
    return command


def verify_checkpoint(image, state, model, stages, name, clip, expected_revision, *, samples, ifcx_object_count):
    scene = state["scene"]
    require(Path(scene["auxiliary"]).resolve() == model and not scene["primary"]
            and state["msaaSamples"] == samples and not state["taa"]["enabled"]
            and state["gui"]["selectedBimObjectIndex"] == -1, f"Unexpected BIM scene or selection in {image}")
    if clip:
        imported = scene["import"]
        require(imported["status"] == "Complete" and imported["importedProducts"] == 2
                and not imported["representationWarnings"], f"Missing authored IFC stroke or roof: {imported}")
    else:
        require(state["bim"]["modelFormat"] == "ifcx" and scene["auxiliaryObjectCount"] == ifcx_object_count,
                f"Missing native IFCX geometry in {image}")
    revision = state["build"]["revision"]
    require(not expected_revision or revision == expected_revision, f"Unexpected renderer revision in {image}: {revision}")

    snapshot = ElementTree.parse(image.parent / f"{name}-state.bcfv.container.xml")
    layers = snapshot.find(".//ViewpointPresentation/Layers").attrib
    actual_flags = tuple(layers[key] for key in ("PointCloudVisible", "CurvesVisible"))
    require(actual_flags == tuple(str(enabled).lower() for enabled in stages[name]),
            f"{image}: editor published incorrect native layer visibility {actual_flags}")
    section = snapshot.find(".//ViewpointPresentation/SectionPlane").attrib
    require(section["Enabled"] == str(clip).lower() and float(section["NormalX"]) == 1.0,
            f"{image}: editor did not apply the fixed clip plane")
    projection = state["camera"]["unjitteredViewProjColumns"]
    require([column[3] for column in projection] == [0, 0, 0, 1]
            and abs(projection[0][0] - .625) < 1e-5 and abs(projection[1][1] - 5 / 6) < 1e-5,
            f"Camera does not project the fixture onto the expected regions: {image}")
    probe = state["depthProbe"]
    roof = probe["sceneInteraction"]["bim"]
    roof_depth = 2 * projection[2][2] + projection[3][2]
    require(probe["pixel"] == ROOF_PIXEL and roof is not None
            and probe["opaque"] is not None and abs(probe["opaque"] - roof_depth) < 2e-6,
            f"Expected an opaque BIM surface in front of the upper primitives in {image}: {probe}")
    return {"image": str(image), "revision": revision, "projection": projection,
            "bimLayerFlags": actual_flags, "bimImport": scene["import"],
            "bimObjectCount": scene["auxiliaryObjectCount"], "roofDepthProbe": probe}


def verify_highlight_checkpoint(image, state, model, name, stage, expected_revision):
    _, pixel, selected, guid = stage
    scene, build = state["scene"], state["build"]
    is_ifc = model.suffix == ".ifc"
    require(Path(scene["auxiliary"]).resolve() == model and not scene["primary"]
            and scene["auxiliaryObjectCount"] == (12 if is_ifc else 5)
            and state["bim"]["modelFormat"] == model.suffix[1:]
            and state["msaaSamples"] == 1 and not state["taa"]["enabled"]
            and not state["bim"]["floorPlan"]["requested"]
            and (not expected_revision or build["revision"] == expected_revision),
            f"Wrong highlight capture state: {image}")
    if is_ifc:
        imported = scene["import"]
        require(imported["status"] == "Complete" and imported["importedProducts"] == 7
                and not imported["representationWarnings"], f"Incomplete IFC stroke fixture: {imported}")
    probe, projection = state["depthProbe"], state["camera"]["unjitteredViewProjColumns"]
    require(probe["pixel"] == pixel and [column[3] for column in projection] == [0, 0, 0, 1]
            and abs(projection[0][0] - .625) < 1e-5 and abs(projection[1][1] - 5 / 6) < 1e-5,
            f"Unexpected highlight camera or pixel: {image}")
    if pixel == ROOF_PIXEL:
        roof_depth = 2 * projection[2][2] + projection[3][2]
        require(probe["sceneInteraction"]["bim"] is not None and probe["opaque"] is not None
                and abs(probe["opaque"] - roof_depth) < 2e-6, f"Missing opaque control in {image}")
    if is_ifc and pixel == STROKE_PIXEL:
        hit = probe["sceneInteraction"]["bim"]
        require(hit is not None and hit["guid"] == f"{2:022d}" and probe["opaque"] is not None and probe["opaque"] > 0,
                f"The established stroke pointer should be in front of the backdrop in {image}: {probe}")

    snapshot = ElementTree.parse(image.parent / f"{name}-state.bcfv.container.xml")
    selection = snapshot.find(".//SelectionState").attrib
    layers = snapshot.find(".//ViewpointPresentation/Layers").attrib
    require(state["gui"]["selectedBimObjectIndex"] == selected
            and int(selection.get("BimObjectIndex") or -1) == selected
            and selection.get("BimGuid", "") == guid
            and (not guid or Path(selection["BimModelPath"]).resolve() == model)
            and layers["PointCloudVisible"] == layers["CurvesVisible"] == "true",
            f"Unexpected BIM selection or layer state in {image}: {selection}")
    return {"image": str(image), "revision": build["revision"], "projection": projection,
            "selectedBimObject": selected, "selectedBimGuid": guid, "depthProbe": probe}


def run_capture(args, output, model, technique, extension, stages, row, validation_library, *,
                clip, samples, ifcx_object_count, highlights=False):
    output.mkdir()
    target, log = output / f"capture.{extension}", output / "renderer.log"
    if highlights:
        sequence, frames = make_highlight_sequence(output, stages)
    else:
        sequence, frames = make_sequence(output, model, stages, clip=clip)
    command = capture_command(args.renderer, output, model, sequence, target, technique,
                              samples=samples, highlights=highlights)
    row.update(command=command, log=str(log), msaaSamples=samples, captures={})
    if args.generate_only:
        return {}
    env = validation_environment({**os.environ, "VK_LOADER_LAYERS_DISABLE": "~implicit~"}, layer_dir=args.layer_dir,
                                 settings_dir=output, force_layer=True)
    write_validation_settings(output)
    with log.open("w", encoding="utf-8") as stream:
        child = subprocess.run(command, cwd=args.renderer.parent, env=env, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(child.returncode == 0 and not validation_log_error(messages), f"Vulkan capture failed: {log}")
    verify_layers(messages, validation_library, None)
    row["syncValidationReports"] = require_sync_validation(messages)

    images = {}
    for name, frame in frames.items():
        image = sample_path(target, frame, max(frames.values()))
        pixels, state = read_capture(image, technique, extent=EXTENT, mode="lit")
        if highlights:
            checkpoint = verify_highlight_checkpoint(image, state, model, name, stages[name], args.expected_revision)
        else:
            checkpoint = verify_checkpoint(image, state, model, stages, name, clip, args.expected_revision,
                                           samples=samples, ifcx_object_count=ifcx_object_count)
        checkpoint["decodedSha256"] = hashlib.sha256(pixels.tobytes()).hexdigest()
        if technique in REFERENCE_BACKENDS:
            path = state["referencePath"]
            checkpoint["reference"] = {key: path[key] for key in ("backend", "attemptedSamples", "historyResets")}
        row["captures"][name] = checkpoint
        baseline = row["captures"]["off"]
        require(checkpoint["projection"] == baseline["projection"]
                and checkpoint.get("reference") == baseline.get("reference"),
                f"Visibility changed the camera or reference accumulation in {image}")
        images[name] = pixels
    return images


def verify_ifcx_previews(images):
    import numpy as np

    off = images["off"]
    stats = {}
    for name, image in images.items():
        counts = screen_stats(image, "lit")
        stats[name] = {**counts["zones"]["clear"],
                       "coveredChangedPixels": int(np.any(image[:EXTENT[1] // 4] != off[:EXTENT[1] // 4], axis=2).sum()),
                       "changedPixels": int(np.any(image != off, axis=2).sum())}
    for name in ("off", "off-again"):
        require(stats[name]["changedPixels"] == stats[name]["cyanPointPixels"] == stats[name]["amberCurvePixels"] == 0,
                f"Hidden native geometry appeared in {name}: {stats[name]}")
    for name, points, curves in (("points", True, False), ("curves", False, True), ("both", True, True)):
        stage = stats[name]
        require((stage["cyanPointPixels"] >= 32 if points else stage["cyanPointPixels"] == 0)
                and (stage["amberCurvePixels"] >= 64 if curves else stage["amberCurvePixels"] == 0)
                and stage["coveredChangedPixels"] == 0,
                f"Wrong native primitive coverage for {name}: {stage}")
    return stats


def verify_stroke_previews(images):
    import numpy as np

    base = images["off"].astype(np.int16)
    delta = np.max(np.abs(images["stroke"].astype(np.int16) - base), axis=2)
    # The 56 mm stroke spans nine pixels in this camera. Stay inside its
    # center six rows and well away from its ends and the x=0 clip boundary.
    interior = delta[169:175, 274:291]
    stats = {"filledInteriorPixels": int(np.count_nonzero(interior > 8)), "interiorPixels": int(interior.size),
             "clippedInteriorChangedPixels": int(np.count_nonzero(delta[169:175, 221:238])),
             "coveredChangedPixels": int(np.count_nonzero(delta[:EXTENT[1] // 4])),
             "hiddenChangedPixels": int(np.any(images["off-again"] != images["off"], axis=2).sum())}
    require(stats["filledInteriorPixels"] >= .85 * stats["interiorPixels"]
            and not any(stats[key] for key in ("clippedInteriorChangedPixels", "coveredChangedPixels",
                                               "hiddenChangedPixels")),
            f"Expected a filled clipped IFC stroke with no bleed through the roof: {stats}")
    return stats


def point_opacity_fixture(path):
    nodes = []
    for label, (center, opacity) in POINT_OPACITIES.items():
        point, _ = primitive_nodes(label, center, point_rows=POINT_ROWS)
        point["attributes"]["bsi::ifc::presentation::opacity"] = opacity
        nodes.append(point)
    # Keep a traced surface above the three point patterns, outside their sky regions.
    nodes.append(panel_node("opaque-cover", 1.06, (2.,), 1., bottom=2.4, top=2.82))
    save(path, {"data": [{"path": "root", "children": {node["path"]: node["path"] for node in nodes}}, *nodes]})


def verify_point_opacity(images):
    import numpy as np

    before = images["off"].astype(np.int16)
    after = images["points"].astype(np.int16)
    require(np.array_equal(before, images["off-again"]), "Turning the point layer off left residual pixels")
    # The unchanged orthographic camera maps a metre to 160 pixels.
    ymin = round(192 - 160 * (max(POINT_ROWS) - 1.675)) - 8
    ymax = round(192 - 160 * (min(POINT_ROWS) - 1.675)) + 8
    stats = {}
    for label, (center, _) in POINT_OPACITIES.items():
        x = round(256 + 160 * center)
        background, visible = (pixels[ymin:ymax, x - 48:x + 48] for pixels in (before, after))
        require(np.all(background == before[ymin, 256]), f"Nonmatching {label} sky control")
        delta = np.abs(visible - background)
        changed = np.any(delta, axis=-1)
        r, g, b = np.moveaxis(visible, -1, 0)
        stats[label] = {"changedPixels": int(changed.sum()),
                        "cyanPixels": int((changed & (g > r + 12) & (b > r + 12)).sum()),
                        "absoluteRgbDelta": int(delta.sum())}
    zero, quarter, full = (stats[name] for name in POINT_OPACITIES)
    require(zero["changedPixels"] == 0, f"Zero-opacity points changed the viewport: {stats}")
    require(full["cyanPixels"] >= 32 and quarter["cyanPixels"] >= 32 and
            .08 * full["absoluteRgbDelta"] < quarter["absoluteRgbDelta"] < .65 * full["absoluteRgbDelta"],
            f"Quarter-opacity points must remain visible and be dimmer than full-opacity points: {stats}")
    return stats


def native_highlight_ifcx(path):
    highlight_ifcx(path)
    document = json.loads(path.read_bytes())
    # Keep the opaque cover and both glass controls, with an unobstructed clear lane.
    document["data"] = [node for node in document["data"] if node["path"] != "clear-backdrop"]
    document["data"][0]["children"].pop("clear-backdrop")
    save(path, document)


def verify_native_highlights(images):
    import numpy as np

    before = images["off"]
    require(np.array_equal(before, images["off-again"]), "Clearing BIM selection left highlight pixels")
    if "stroke" in images:
        require(np.array_equal(before, images["hover-exit"]), "Pointer exit left stroke hover pixels")
        require(np.array_equal(images["stroke"], images["selected-hover"]),
                "Hover changed the highlight of the selected stroke")
    active = ("stroke-hover", "stroke") if "stroke" in images else ("points", "lines")
    stats = {name: highlight_stats(before, images[name], name, "lit") for name in active}
    for name, zones in stats.items():
        require(zones["clear"]["signalPixels"] >= 10 and zones["rear-roof"]["signalPixels"] >= 10
                and zones["opaque-front"]["changedPixels"] == 0,
                f"Expected visible {name} highlight clear and in front of rear glass, with opaque occlusion: {zones}")
    return stats


def run_case(args, model, stages, check_previews, report, validation_library, *,
             clip=False, techniques=TECHNIQUES, ifcx_object_count=11, highlights=False):
    fixture_report = report["fixtures"][model.suffix[1:]] = {"sha256": sha(model), "cases": {}}
    for technique in techniques:
        samples = 1 if technique in REFERENCE_BACKENDS else args.raster_msaa
        output = args.output / f"{model.stem}-{technique}"
        output.mkdir()
        rows = fixture_report["cases"][technique] = {"png": {}}
        png = run_capture(args, output / "png", model, technique, "png", stages, rows["png"],
                          validation_library, clip=clip, samples=samples, ifcx_object_count=ifcx_object_count,
                          highlights=highlights)
        if technique in REFERENCE_BACKENDS:
            rows["exr"] = {}
            exr = run_capture(args, output / "exr", model, technique, "exr", stages, rows["exr"],
                              validation_library, clip=clip, samples=samples, ifcx_object_count=ifcx_object_count,
                              highlights=highlights)
            if not args.generate_only:
                require(float(exr["off"].max()) > .01, f"{technique}: the raw reference is empty")
                for name, pixels in exr.items():
                    require(pixels.tobytes() == exr["off"].tobytes(),
                            f"{technique}: {name} changed the raw scene-linear render")
                    fields = ("projection", "reference", "revision")
                    if highlights:
                        fields += ("selectedBimObject", "selectedBimGuid")
                    for field in fields:
                        require(rows["png"]["captures"][name][field] == rows["exr"]["captures"][name][field],
                                f"{technique}/{name}: PNG and EXR differ in {field}")
                rows["sceneLinearFramesExact"] = len(exr)
        if not args.generate_only:
            rows["previews"] = check_previews(png)
            print(f"{model.suffix} {technique}: {rows['previews']}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="Fresh evidence directory")
    parser.add_argument("--layer-dir", type=Path, help="Directory holding the Khronos validation manifest and library")
    parser.add_argument("--expected-revision", help="Exact native renderer revision in capture receipts")
    parser.add_argument("--generate-only", action="store_true", help="Write fixtures and capture plans without Vulkan")
    cases = parser.add_mutually_exclusive_group()
    cases.add_argument("--point-opacity-only", action="store_true",
                       help="Check authored IFCX point opacity in both raster and reference engines")
    cases.add_argument("--native-highlight-only", action="store_true",
                       help="Check IFCX point and line selection and IFC metric stroke hover and selection")
    parser.add_argument("--raster-msaa", type=int, choices=(1, 4), default=1,
                        help="Raster sample count for --point-opacity-only")
    args = parser.parse_args()
    if args.raster_msaa != 1 and not args.point_opacity_only:
        parser.error("--raster-msaa requires --point-opacity-only")
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_BIM_FLOOR_PLAN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1 to run GPU captures")
        return 77
    if not args.generate_only and not args.layer_dir:
        parser.error("--layer-dir is required for native captures")

    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    args.renderer = args.renderer.resolve(strict=not args.generate_only)
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    report = {"passed": False, "fixtures": {}}
    validation_library = None
    if not args.generate_only:
        validation_library, report["validationLayer"] = layer_files(args.layer_dir.resolve(strict=True), VALIDATION)
        report["rendererSha256"] = sha(args.renderer)
    try:
        if args.point_opacity_only:
            ifcx = args.output / "native-point-opacity.ifcx"
            point_opacity_fixture(ifcx)
            run_case(args, ifcx, OPACITY_STAGES, verify_point_opacity, report, validation_library,
                     techniques=OPACITY_TECHNIQUES, ifcx_object_count=len(POINT_OPACITIES) + 1)
        elif args.native_highlight_only:
            ifcx = args.output / "native-point-line-highlights.ifcx"
            native_highlight_ifcx(ifcx)
            run_case(args, ifcx, IFCX_HIGHLIGHT_STAGES, verify_native_highlights, report, validation_library,
                     highlights=True)
            ifc = args.output / "native-stroke-highlights.ifc"
            highlight_ifc(ifc)
            run_case(args, ifc, IFC_HIGHLIGHT_STAGES, verify_native_highlights, report, validation_library,
                     highlights=True)
        else:
            ifcx = args.output / "native-points-and-lines.ifcx"
            fixture(ifcx)
            run_case(args, ifcx, IFCX_STAGES, verify_ifcx_previews, report, validation_library)
            ifc = args.output / "native-metric-stroke.ifc"
            highlight_ifc(ifc, stroke_centers=((0., 1.8), (1.06, 2.6)),
                          panels=(("opaque-cover", 1.06, (2.,), 1., 2.4, 2.82),))
            run_case(args, ifc, STROKE_STAGES, verify_stroke_previews, report, validation_library, clip=True)
        if not args.generate_only:
            require(sha(args.renderer) == report["rendererSha256"], "Renderer changed during capture")
            report["passed"] = True
        return 0
    finally:
        save(args.output / "results.json", report)


if __name__ == "__main__":
    raise SystemExit(main())

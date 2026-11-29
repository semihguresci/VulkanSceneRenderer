"""Check light-linked BIM and glTF receivers, independent casters, and scene export."""

import argparse
import json
import math
import os
from pathlib import Path
import re
import subprocess
import tempfile

import numpy as np

from bim_floor_plan_runtime_regression import panel
from display_capture_test_support import validation_log_error
from gltf_accessor_runtime_regression import Asset, load_asset, require
from graphics_concurrency_benchmark import file_identity, validation_environment


GPU_OPT_IN = "CONTAINER_RUN_GPU_LIGHT_LINKING"
RASTER = ("deferred-raster", "forward-raster")
BACKENDS = {"path-tracing": "inline-ray-query", "ray-tracing": "vulkan-ray-tracing-pipeline"}
TECHNIQUES = (*RASTER, *BACKENDS)
WIDTH, HEIGHT = 384, 256
SAMPLES, SEED = 64, 7
IES, PUNCTUAL = "EXT_lights_ies", "KHR_lights_punctual"
COLLECTIONS, RECEIVERS, ASSIGNMENT = (
    "containerLightLinking", "containerLightReceiverCollections", "containerLightReceiverCollection")
WEST, EAST = 1, 2
WEST_GUID, EAST_GUID = "0000000000000000000027", "0000000000000000000044"
CASTER_NODE, IES_NODE, SPOT_NODE, AREA_NODE, CAMERA_NODE = range(2, 7)
LIGHT_POSITION = (0., 0., 3.)
SHADOW_PROBE = (-1.45, .68, 0.)
CASTER_POSITION = tuple(np.array(SHADOW_PROBE) * (2 / 3) + np.array(LIGHT_POSITION) / 3)
RECEIVER_BOUNDS = {
    "gltf-west": (-2.55, .17, -.18, 1.58), "gltf-east": (.18, .17, 2.55, 1.58),
    "bim-west": (-2.55, -1.58, -.18, -.17), "bim-east": (.18, -1.58, 2.55, -.17),
}
PROBES = {
    "gltf-west": (-1.45, 1.34, 0.), "gltf-east": (1.45, 1.34, 0.),
    "bim-west": (-1.45, -.78, 0.), "bim-east": (1.45, -.78, 0.),
    "shadow": SHADOW_PROBE, "caster": CASTER_POSITION,
}
# Rotationally symmetric Type C distribution. Both zones are within the flat lobe.
PROFILE = (b"IESNA:LM-63-2002\n[TEST] Fixture with two receiver zones\nTILT=NONE\n"
           b"1 -1 1 3 1 1 2 0 0 0\n1 1 12\n0 60 90\n0\n64 64 0\n")


def save(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def receiver_collections(bim):
    return {"version": 1, "collections": [
        {"id": cid, "name": name, "bimMembers": [{"document": bim.name, "element": f"guid:{guid}"}]}
        for cid, name, guid in ((WEST, "West", WEST_GUID), (EAST, "East", EAST_GUID))
    ]}


def write_bim(path):
    meshes, elements = [], []
    for index, (name, guid) in enumerate((("bim-west", WEST_GUID), ("bim-east", EAST_GUID)), 1):
        meshes.append(panel(index, RECEIVER_BOUNDS[name], 0.))
        elements.append({"mesh_id": index, "guid": guid, "type": "IfcWall", "storeyName": "Lighting level",
                         "color": {"r": 170, "g": 170, "b": 170, "a": 255}})
    save(path, {"schema_version": "1.1.0", "meshes": meshes, "elements": elements})


def write_model(path, *, bim, west=None, east=None):
    asset = Asset()
    model = asset.model
    model["nodes"] = []
    model["materials"] = [dict(doubleSided=True, pbrMetallicRoughness=dict(
        baseColorFactor=[.5, .5, .5, 1.], metallicFactor=0., roughnessFactor=1.))]

    def quad(name, bounds, depth):
        left, bottom, right, top = bounds
        corners = [[x, y, depth] for x, y in ((left, bottom), (right, bottom), (right, top), (left, top))]
        primitive = dict(attributes=dict(POSITION=asset.accessor("VEC3", corners),
                                         NORMAL=asset.accessor("VEC3", [[0, 0, 1]] * 4)),
                         indices=asset.accessor("SCALAR", [0, 1, 2, 0, 2, 3], 5123, indices=True), material=0)
        model["nodes"].append(dict(name=name, mesh=len(model["meshes"])))
        model["meshes"].append(dict(primitives=[primitive]))

    quad("gltf-west", RECEIVER_BOUNDS["gltf-west"], 0.)
    quad("gltf-east", RECEIVER_BOUNDS["gltf-east"], 0.)
    x, y, z = CASTER_POSITION
    half = .175
    quad("unlinked-caster", (x - half, y - half, x + half, y + half), z)
    for name, position, extension in (
            ("West IES", LIGHT_POSITION, {IES: {"light": 0, "color": [1., 0., 0.]}}),
            ("Global spot", LIGHT_POSITION, {PUNCTUAL: {"light": 0}}),
            # Keep the finite emitter behind the punctual fixtures. Reference
            # shadow rays can intersect an area emitter even without mesh geometry.
            ("East rectangle", (0., 0., 3.45), {PUNCTUAL: {"light": 1}})):
        model["nodes"].append(dict(name=name, translation=position, extensions=extension))
    model["extensionsUsed"] = [IES, PUNCTUAL]
    model["extensions"] = {
        IES: {"lights": [{"bufferView": asset.view(PROFILE), "mimeType": "application/x-ies-lm-63"}]},
        PUNCTUAL: {"lights": [
            dict(type="spot", color=[0., 1., 0.], intensity=60., range=8.,
                 spot=dict(innerConeAngle=math.radians(43), outerConeAngle=math.radians(53))),
            dict(type="point", color=[0., 0., 1.], intensity=24., range=8.,
                 extras=dict(areaLight=dict(shape="rect", width=.56, height=.52))),
        ]},
    }
    model["cameras"] = [dict(type="orthographic", orthographic=dict(xmag=3., ymag=2., znear=.1, zfar=25.))]
    model["nodes"].append(dict(name="Fixture camera", camera=0, translation=[0., 0., 5.]))
    model["scenes"][0]["nodes"] = list(range(len(model["nodes"])))
    if west is not None:
        model["extras"] = {COLLECTIONS: receiver_collections(bim)}
        for index, cid in enumerate((WEST, EAST)):
            model["nodes"][index]["extras"] = {RECEIVERS: [cid]}
        model["nodes"][IES_NODE]["extras"] = {ASSIGNMENT: west}
        if east:
            model["nodes"][AREA_NODE]["extras"] = {ASSIGNMENT: east}
    asset.write(path)


def plan_timeline(techniques, *, caster_controls=True):
    frames, events = {}, [{"frame": 1, "localShadowLayerBudget": 24}]
    frame = 2
    for technique in techniques:
        if technique != techniques[0]:
            events.append({"frame": frame, "technique": technique})
            frame += 1
        events.append({"frame": frame, "nodeFlags": {"sourceNode": CASTER_NODE, "visible": True}})
        frames[frame + 5] = (technique, "caster")
        frame += 6
        if caster_controls:
            events.append({"frame": frame, "nodeFlags": {"sourceNode": CASTER_NODE, "visible": False}})
            frames[frame + 5] = (technique, "clear")
            frame += 6
    return frames, events


def plan_edit(technique):
    frames = {7: (technique, "before"), 13: (technique, "assign"),
              19: (technique, "undo"), 25: (technique, "redo"),
              31: (technique, "spot-link"), 37: (technique, "spot-clear"),
              43: (technique, "ies-east"), 49: (technique, "ies-west")}

    def edit(frame, kind, node, collection):
        return {"frame": frame, "lightEdit": {"target": {"type": kind, "source": "imported", "sourceNode": node},
                                            "phase": "commit", "values": {"receiverCollection": collection}}}

    events = [{"frame": 1, "localShadowLayerBudget": 24},
              edit(8, "area", AREA_NODE, EAST), {"frame": 14, "sceneHistory": "undo"},
              {"frame": 20, "sceneHistory": "redo"}, edit(26, "spot", SPOT_NODE, EAST),
              edit(32, "spot", SPOT_NODE, 0), edit(38, "point", IES_NODE, EAST),
              edit(44, "point", IES_NODE, WEST)]
    return frames, events


def read_capture(image, technique, model, bim):
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    import cv2

    telemetry = image.with_suffix(".telemetry.json")
    state = json.loads(telemetry.read_bytes())
    metadata = json.loads(Path(f"{image}.capture.json").read_bytes())
    source = "path-trace-mean" if technique in BACKENDS else "raster-scene-composite"
    require(state["technique"] == technique and state["validationEnabled"] and state["msaaSamples"] == 1
            and not state["taa"]["enabled"], f"Unexpected render state in {telemetry}")
    scene = state["scene"]
    require(Path(scene["primary"]).resolve() == model and Path(scene["auxiliary"]).resolve() == bim
            and scene["primaryObjectCount"] >= 2 and scene["auxiliaryObjectCount"] >= 2
            and state["bim"]["modelFormat"] == "bim", f"Wrong inputs in {telemetry}: {scene}")
    lighting = state["lighting"]
    require(lighting["pointLightCount"] == 2 and lighting["areaLightCount"] == 1
            and lighting["directionalIntensity"] == lighting["environmentIntensity"] == lighting["bounceIntensity"] == 0,
            f"Unexpected direct lights in {telemetry}: {lighting}")
    require(metadata["source"] == source and metadata["colorSpace"] == "linear-sRGB"
            and not any(metadata[key] for key in ("includesUi", "exposureApplied", "toneMappingApplied")),
            f"Wrong screenshot source in {image}: {metadata}")
    if technique in BACKENDS:
        trace, capture = state["referencePath"], metadata["referencePath"]
        require(trace["active"] and trace["backend"] == capture["backend"] == BACKENDS[technique]
                and trace["attemptedSamples"] == capture["attemptedSamplesPerPixel"] == SAMPLES
                and capture["seed"] == SEED and trace["unsupportedSamples"] == trace["rejectedSamples"] == 0,
                f"Invalid reference receipt in {telemetry}: {trace}")
    else:
        require(lighting["activeLocalShadowLayers"] >= 7, f"Missing IES/spot map layers in {telemetry}: {lighting}")
    bgr = cv2.imdecode(np.frombuffer(image.read_bytes(), dtype=np.uint8), cv2.IMREAD_UNCHANGED)
    require(bgr is not None and bgr.dtype == np.float32 and np.isfinite(bgr).all(), f"Invalid float32 image {image}")
    require(state["resolution"] == [metadata["width"], metadata["height"]]
            and bgr.shape == (metadata["height"], metadata["width"], 3), f"Incorrect resolution in {telemetry}")
    return {"image": image, "telemetry": telemetry, "state": state, "pixels": bgr[..., ::-1]}


def record(renderer, output, name, model, bim, plan, args, row, *, export=None, camera=CAMERA_NODE):
    frames, events = plan
    image = output / f"{name}.exr"
    sequence = output / f"{name}.sequence.json"
    save(sequence, {"schemaVersion": 1, "frames": max(frames), "sampleFrames": list(frames), "events": events})
    command = [str(renderer), "--model", str(model), "--bim-model", str(bim), "--import-scale", "1",
               "--bim-import-scale", "1", "--hidden", "--no-ui", "--validation", "--no-taa", "--no-bloom",
               "--no-ddgi", "--msaa", "1", "--width", str(WIDTH), "--height", str(HEIGHT),
               "--gltf-camera-node", str(camera), "--render-technique", next(iter(frames.values()))[0],
               "--display-mode", "lit", "--ray-shadows", "raster", "--area-lighting", "sampled",
               "--environment-intensity", "0", "--directional-intensity", "0", "--bounce-intensity", "0",
               "--sky", "plain", "--sky-horizon", "0", "0", "0", "--path-samples", str(SAMPLES),
               "--path-spp", "16", "--path-bounces", "1", "--path-seed", str(SEED),
               "--capture-sequence", str(sequence), "--fixed-dt", ".016666667", "--screenshot", str(image)]
    if export:
        command.extend(("--save-scene", str(export)))
    log = image.with_suffix(".log")
    row.update(command=command, log=str(log), sequence=str(sequence), captures={})
    if args.generate_only:
        return {}
    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=renderer.parent, env=args.environment, stdout=stream,
                                 stderr=subprocess.STDOUT, timeout=360,
                                 creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(process.returncode == 0 and not validation_log_error(messages)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages, f"Validation or capture failed: {log}")
    if args.validation:
        match = re.search(r'Insert instance layer "VK_LAYER_KHRONOS_validation" \(([^\r\n]+)\)', messages)
        require(match and file_identity(renderer.parent / match[1]) == args.validation["library"],
                f"Wrong Vulkan validation layer: {log}")
    row["validationClean"] = True
    results = {}
    for frame, (technique, case) in frames.items():
        path = image if frame == max(frames) else image.with_name(f"{image.stem}.frame-{frame:04d}.exr")
        sample = read_capture(path, technique, model, bim)
        row["captures"][frame] = dict(technique=technique, case=case, build=sample["state"]["build"],
                                      image=str(path), telemetry=str(sample["telemetry"]))
        results[(technique, case)] = sample
    return results


def measure(sample):
    state = sample["state"]
    width, height = state["resolution"]
    matrix = np.asarray(state["camera"]["unjitteredViewProjColumns"]).T
    values = {}
    for name, point in PROBES.items():
        clip = matrix @ [*point, 1.]
        position = clip[:2] / clip[3]
        x, y = ((position * [.5, -.5] + .5) * [width, height]).astype(int)
        require(4 <= x < width - 4 and 4 <= y < height - 4, f"{name} falls outside {sample['image']}")
        values[name] = sample["pixels"][y - 4:y + 5, x - 4:x + 5].mean(axis=(0, 1))
    return values


def verify_assignments(sample, ies, area, *, spot=0, collections=True):
    edits = sample["state"]["lightEdits"]
    imported = {light["type"]: light.get("receiverCollection")
                for light in edits["lights"] if light["source"] == 1}
    require(imported == {1: ies, 2: spot, 3: area}, f"Unexpected imported light links in {sample['telemetry']}: {imported}")
    actual = {group["id"]: (group["name"], group["memberCount"]) for group in edits["receiverCollections"]}
    expected = {WEST: ("West", 2), EAST: ("East", 2)} if collections else {}
    require(actual == expected, f"Unexpected receiver collections in {sample['telemetry']}: {actual}")


def verify_rendering(technique, legacy, authored, report, *, expect_legacy):
    base, shadowed = (legacy[(technique, case)] for case in ("clear", "caster"))
    clear, caster = (authored[(technique, case)] for case in ("clear", "caster"))
    matrices = [sample["state"]["camera"]["unjitteredViewProjColumns"] for sample in (base, shadowed, clear, caster)]
    require(all(matrix == matrices[0] for matrix in matrices), f"Camera moved in {technique}")
    baseline, baseline_shadow, linked, linked_shadow = map(measure, (base, shadowed, clear, caster))
    report.update({name: {key: values.tolist() for key, values in metrics.items()} for name, metrics in (
        ("legacy", baseline), ("legacyShadowed", baseline_shadow), ("authored", linked), ("authoredShadowed", linked_shadow))})
    tolerance = .10 if technique in BACKENDS else .03
    for probe in RECEIVER_BOUNDS:
        require(np.min(baseline[probe]) > .015, f"{technique}/{probe}: legacy fixture lacks a direct light: {baseline[probe]}")
        expected = baseline[probe].copy()
        if not expect_legacy:
            blocked = 2 if probe.endswith("west") else 0
            expected[blocked] = 0.
        np.testing.assert_allclose(linked[probe], expected, atol=.002, rtol=tolerance,
                                   err_msg=f"{technique}/{probe}: incorrect per-light contribution")
    for visible, hidden in ((baseline_shadow, baseline), (linked_shadow, linked)):
        require(hidden["shadow"][0] > .015 and visible["shadow"][0] < .25 * hidden["shadow"][0],
                f"{technique}: the independent caster failed to shadow its receiver")
        np.testing.assert_allclose(visible["gltf-west"], hidden["gltf-west"], atol=.003, rtol=tolerance,
                                   err_msg=f"{technique}: caster interfered with the unobstructed West control")
    if not expect_legacy:
        for sample in (base, shadowed):
            verify_assignments(sample, 0, 0, collections=False)
        for sample in (clear, caster):
            verify_assignments(sample, WEST, EAST)
        require(baseline_shadow["caster"][0] > .015 and linked_shadow["caster"][1] > .015
                and max(linked_shadow["caster"][[0, 2]]) < .002,
                f"{technique}: an unlinked caster received the restricted lights")


def saved_camera_and_links(path, bim):
    model, _ = load_asset(path)
    require(model.get("extras", {}).get(COLLECTIONS) == receiver_collections(bim),
            f"Export changed receiver collections or BIM GUIDs: {path}")
    nodes = model["nodes"]

    def drawable_memberships(name):
        roots = [index for index, node in enumerate(nodes) if node.get("name") == name]
        require(len(roots) == 1, f"Export changed receiver node {name}: {path}")
        pending = [(roots[0], set())]
        memberships = []
        while pending:
            index, inherited = pending.pop()
            node = nodes[index]
            effective = inherited | set(node.get("extras", {}).get(RECEIVERS, []))
            if "mesh" in node:
                memberships.append(effective)
            pending.extend((child, effective) for child in node.get("children", []))
        return memberships

    for name, expected in (("gltf-west", {WEST}), ("gltf-east", {EAST}), ("unlinked-caster", set())):
        actual = drawable_memberships(name)
        require(actual and all(ids == expected for ids in actual),
                f"Export changed {name} membership: {actual}, expected {expected}")
    ies = [node for node in nodes if IES in node.get("extensions", {})]
    require(len(ies) == 1 and ies[0].get("extras", {}).get(ASSIGNMENT) == WEST, "Export changed the IES assignment")
    lights = model["extensions"][PUNCTUAL]["lights"]
    area = [node for node in nodes if PUNCTUAL in node.get("extensions", {})
            and "areaLight" in lights[node["extensions"][PUNCTUAL]["light"]].get("extras", {})]
    require(len(area) == 1 and area[0].get("extras", {}).get(ASSIGNMENT) == EAST, "Export changed the area assignment")
    spot = [node for node in nodes if PUNCTUAL in node.get("extensions", {})
            and lights[node["extensions"][PUNCTUAL]["light"]]["type"] == "spot"]
    require(len(spot) == 1 and not spot[0].get("extras", {}).get(ASSIGNMENT), "Export changed the spot default")
    camera = [index for index, node in enumerate(nodes) if "camera" in node]
    require(len(camera) == 1, "Export changed the fixture camera")
    return camera[0]


def verify_edit(technique, edited, reopened):
    before, applied, undone, redone = (edited[(technique, name)] for name in ("before", "assign", "undo", "redo"))
    spot_link, spot_clear = (edited[(technique, name)] for name in ("spot-link", "spot-clear"))
    ies_east, ies_west = (edited[(technique, name)] for name in ("ies-east", "ies-west"))
    samples = (before, applied, undone, redone, spot_link, spot_clear, ies_east, ies_west)
    histories = ((0, 0), (1, 0), (0, 1), (1, 0), (2, 0), (3, 0), (4, 0), (5, 0))
    for sample, (undo, redo) in zip(samples, histories, strict=True):
        state = sample["state"]
        history = state.get("sceneEditHistory", {"undo": 0, "redo": 0})
        require(history == {"undo": undo, "redo": redo} and not state["lightEdits"]["error"],
                f"Unexpected light edit history in {sample['telemetry']}: {state['lightEdits']}")
    for sample, collection in ((before, 0), (applied, EAST), (undone, 0),
                               (redone, EAST), (spot_clear, EAST), (ies_west, EAST), (reopened, EAST)):
        verify_assignments(sample, WEST, collection)
    verify_assignments(spot_link, WEST, EAST, spot=EAST)
    verify_assignments(ies_east, EAST, EAST)
    src, dst = measure(before), measure(applied)
    for probe in ("gltf-west", "bim-west"):
        require(src[probe][2] > .015 and dst[probe][2] < .002 and dst[probe][0] > .015,
                f"Area link edit did not isolate the blue light in {probe}: {src[probe]} -> {dst[probe]}")
    spot_limited = measure(spot_link)
    for probe in ("gltf-west", "bim-west"):
        require(dst[probe][1] > .015 and spot_limited[probe][1] < .002 and spot_limited[probe][0] > .015,
                f"Spot link edit did not isolate the green light in {probe}: {dst[probe]} -> {spot_limited[probe]}")
    tolerance = .004 if technique in BACKENDS else .001
    for probe in ("gltf-east", "bim-east"):
        np.testing.assert_allclose(dst[probe], src[probe], atol=tolerance, rtol=.02, err_msg=probe)
        np.testing.assert_allclose(spot_limited[probe], dst[probe], atol=tolerance, rtol=.02, err_msg=probe)
    prior, moved = measure(spot_clear), measure(ies_east)
    mirrored_tolerance = .10 if technique in BACKENDS else .03
    for west, east in (("gltf-west", "gltf-east"), ("bim-west", "bim-east")):
        require(prior[west][0] > .015 and prior[east][0] < .002 and moved[west][0] < .002 and moved[east][0] > .015,
                f"IES edit did not move the red light from {west} to {east}: {prior} -> {moved}")
        np.testing.assert_allclose(moved[east][0], prior[west][0], atol=tolerance, rtol=mirrored_tolerance, err_msg=east)
        for probe in (west, east):
            np.testing.assert_allclose(moved[probe][1:], prior[probe][1:], atol=tolerance, rtol=.02, err_msg=probe)
    for first, second in ((before, undone), (applied, redone), (redone, spot_clear),
                          (spot_clear, ies_west), (ies_west, reopened)):
        a, b = measure(first), measure(second)
        for probe in PROBES:
            np.testing.assert_allclose(a[probe], b[probe], atol=tolerance, rtol=.02, err_msg=probe)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--technique", choices=TECHNIQUES, action="append", help="Limit capture engines")
    parser.add_argument("--validation-manifest", type=Path)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--expect-legacy", action="store_true",
                        help="Verify the original all-receivers behavior, including authored links being ignored")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run Vulkan captures")
        return 77
    techniques = tuple(dict.fromkeys(args.technique or TECHNIQUES))
    renderer = args.renderer.resolve(strict=not args.generate_only)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    print(f"Light linking results: {output / 'results.json'}", flush=True)
    args.environment = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    args.validation = validation_environment(args.validation_manifest, output, args.environment) if args.validation_manifest else None
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    bim, legacy, authored, edit, saved = (output / name for name in (
        "two-zones.bim", "legacy.gltf", "authored.gltf", "edit.gltf", "roundtrip.glb"))
    write_bim(bim)
    write_model(legacy, bim=bim)
    write_model(authored, bim=bim, west=WEST, east=EAST)
    write_model(edit, bim=bim, west=WEST, east=0)

    identity = file_identity(renderer) if not args.generate_only else None
    report = dict(renderer=identity, validation=args.validation, techniques=techniques, generatedOnly=args.generate_only,
                  expectedLegacy=args.expect_legacy, runs={}, measurements={}, passed=False)
    runs = report["runs"]
    try:
        plan = plan_timeline(techniques)
        baseline = record(renderer, output, "legacy", legacy, bim, plan, args, runs.setdefault("legacy", {}))
        linked = record(renderer, output, "authored", authored, bim, plan, args, runs.setdefault("authored", {}))
        if not args.generate_only:
            for technique in techniques:
                verify_rendering(technique, baseline, linked, report["measurements"].setdefault(technique, {}),
                                 expect_legacy=args.expect_legacy)
        if not args.expect_legacy:
            technique = techniques[0]
            edits = record(renderer, output, "edit", edit, bim, plan_edit(technique), args, runs.setdefault("edit", {}),
                           export=saved)
            if not args.generate_only:
                camera = saved_camera_and_links(saved, bim)
                reopened = record(renderer, output, "reopened", saved, bim,
                                  ({7: (technique, "saved")}, [{"frame": 1, "localShadowLayerBudget": 24}]),
                                  args, runs.setdefault("reopened", {}), camera=camera)
                verify_edit(technique, edits, reopened[(technique, "saved")])
                report["export"] = file_identity(saved)
        if not args.generate_only:
            require(file_identity(renderer) == identity, "Renderer changed during capture")
            report["passed"] = True
            print(f"PASS {', '.join(techniques)}", flush=True)
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

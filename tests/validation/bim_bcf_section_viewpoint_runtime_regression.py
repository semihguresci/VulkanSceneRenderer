"""Verify restored IFC sections against a native framebuffer and an independent BCF reader."""

import argparse
from dataclasses import dataclass
import hashlib
import json
import math
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET
from uuid import UUID

import numpy as np

from bim_native_transparency_runtime_regression import require, sample_path, save
from display_capture_test_support import Asset, validation_log_error
from frame_resource_initialization_runtime_regression import capture_command
from ifc_area_profiles_runtime_regression import StepFixture
from ifc_spherical_edge_loops_runtime_regression import placement
from msaa_attachment_capabilities_runtime_regression import (
    VALIDATION, layer_environment, layer_files, verify_layers,
)


WIDTH, HEIGHT = 480, 360
IMPORT_SCALE = 2
CAMERA = (0, 1, 16)
TARGET = (0, 1, 0)
CENTER = [WIDTH // 2, HEIGHT // 2]
BEAM, BLOCKER, FIN, REAR = (f"{index:022d}" for index in (1, 2, 3, 4))
WITNESSES = {
    BEAM: (0., 1., -1.1),
    BLOCKER: (0., 1., 1.1),
    FIN: (1.34, 1., -.85),
    REAR: (-1.34, 1., -1.1),
}
SECTION = [0, 0, -1, -.5]
REVERSED_SECTION = [0, 0, 1, .5]
BOX = {"enabled": True, "invert": False, "min": [-1.17, .45, -2.5], "max": [1.17, 1.55, -.5]}
NO_BOX = {**BOX, "enabled": False}
PLAN = {"enabled": True, "elevation": "source-elevation", "depthTest": False,
        "color": [.9, .12, .7], "opacity": .78, "lineWidth": 2.}
ANNOTATIONS = {"capFill": True, "capHatch": True}
TECHNIQUES = ("deferred-raster", "forward-raster")
OPT_IN = "CONTAINER_RUN_GPU_BIM_VIEWPOINTS"


def write_ifc(path):
    step = StepFixture()
    unit = step.add("IFCSIUNIT", "*", ".LENGTHUNIT.", ".MILLI.", ".METRE.")
    units = step.add("IFCUNITASSIGNMENT", f"({unit})")
    x_axis, z_axis = (1., 0., 0.), (0., 0., 1.)
    frame = placement(step, (0., 0., 0.), z_axis, x_axis)
    context = step.add("IFCGEOMETRICREPRESENTATIONCONTEXT", "$", "'Model'", 3, 1e-6, frame, "$")
    step.add("IFCPROJECT", "'0000000000000000000009'", "$", "'Section witness'", "$", "$", "$", "$",
             f"({context})", units)
    local = step.add("IFCLOCALPLACEMENT", "$", frame)

    def solid(kind, guid, name, low, high, color):
        # The bounds are expressed in renderer units for the test probes.
        # Author the geometry in millimetre, Z-up IFC coordinates.
        mm = 1000. / IMPORT_SCALE
        minimum = (mm * low[0], -mm * high[2], mm * low[1])
        maximum = (mm * high[0], -mm * low[2], mm * high[1])
        center = tuple((a + b) / 2 for a, b in zip(minimum, maximum))
        size = tuple(b - a for a, b in zip(minimum, maximum))
        profile = step.add("IFCRECTANGLEPROFILEDEF", ".AREA.", "$", step.profile_placement(center[:2]), *size[:2])
        bottom = placement(step, (0., 0., minimum[2]), z_axis, x_axis)
        extrusion = step.add("IFCEXTRUDEDAREASOLID", profile, bottom, step.direction(*z_axis), size[2])
        rgb = step.add("IFCCOLOURRGB", "$", *color)
        shade = step.add("IFCSURFACESTYLESHADING", rgb, 0.)
        style = step.add("IFCSURFACESTYLE", "$", ".BOTH.", f"({shade})")
        step.add("IFCSTYLEDITEM", extrusion, f"({style})", "$")
        representation = step.add("IFCSHAPEREPRESENTATION", context, "'Body'", "'SweptSolid'", f"({extrusion})")
        shape = step.add("IFCPRODUCTDEFINITIONSHAPE", "$", "$", f"({representation})")
        step.add(kind, f"'{guid}'", "$", f"'{name}'", "$", "$", local, shape, "$", "$")

    solid("IFCBEAM", BEAM, "Selected rear beam", (-1.06, .75, -1.3), (1.06, 1.25, -.9), (.11, .56, .82))
    solid("IFCWALL", BLOCKER, "Foreground blocker", (-1.1, .50, .9), (1.1, 1.50, 1.3), (.81, .17, .12))
    # This solid crosses the section and sits outside the test section box.
    solid("IFCWALL", FIN, "Lateral section fin", (1.22, .65, -1.3), (1.47, 1.35, 1.3), (.20, .78, .28))
    # No foreground geometry covers this rear witness. A reversed cut must
    # remove it, while an unsectioned view must display it.
    solid("IFCWALL", REAR, "Rear side witness", (-1.47, .65, -1.3), (-1.22, 1.35, -.9), (.67, .33, .73))
    header = ("ISO-10303-21;\nHEADER;\nFILE_DESCRIPTION(('ViewDefinition [DesignTransferView]'),'2;1');\n"
              "FILE_NAME('beam-section.ifc','2026-11-29T00:00:00',(''),(''),'Container','','');\n"
              "FILE_SCHEMA(('IFC4'));\nENDSEC;\nDATA;\n")
    path.write_text(header + "\n".join(step.elements) + "\nENDSEC;\nEND-ISO-10303-21;\n", encoding="ascii")


def sequence(path, samples, actions):
    frames = {}
    for frame, changes in actions.items():
        frames.setdefault(frame, {}).update(changes)
    for frame, (_, pixel) in samples.items():
        frames.setdefault(frame, {})["depthProbe"] = pixel
    save(path, {"schemaVersion": 1, "frames": max(samples), "sampleFrames": sorted(samples),
                "events": [dict(frame=frame, **entries) for frame, entries in sorted(frames.items())]})


def viewpoint(action, path=None):
    event = {"action": action}
    if path is not None:
        event["path"] = str(path)
    return {"bimViewpoint": event}


def original_sequence(path, exports):
    samples = {7: ("section", CENTER), 11: ("changed", CENTER), 15: ("local-restore", CENTER),
               21: ("reversed", CENTER), 28: ("box", CENTER), 34: ("open", CENTER),
               40: ("sidecar-reimport", CENTER), 45: ("hatching-off", CENTER)}
    pick = {"viewportPointer": {"action": "select", "pixel": CENTER}}
    overlays_off = {"bimFloorPlan": {**PLAN, "enabled": False}, "bimAnnotations": {}}
    sequence(path, samples, {
        1: {"orthographic": True, "sectionPlane": SECTION, "bimFloorPlan": PLAN,
            "bimAnnotations": ANNOTATIONS},
        3: pick,
        4: viewpoint("capture"),
        6: viewpoint("export", exports["section"]),
        8: {"orthographic": False, "sectionPlaneEnabled": False, **overlays_off},
        10: pick,
        13: viewpoint("restore"),
        17: {"sectionPlane": REVERSED_SECTION, **overlays_off},
        19: pick,
        20: viewpoint("export", exports["reversed"]),
        23: {"sectionPlaneEnabled": False, "bimBoxClip": BOX},
        25: pick,
        27: viewpoint("export", exports["box"]),
        30: {"bimBoxClip": NO_BOX},
        32: pick,
        33: viewpoint("export", exports["open"]),
        36: viewpoint("import", exports["section"]),
        42: {"bimAnnotations": {"capFill": True}},
    })
    return samples


def run(renderer, model_path, spec, output, technique, layer_env, *, camera_model=None, msaa=1):
    image = output / "viewport.png"
    command = capture_command(renderer, camera_model or model_path, spec, image, technique, startup_samples=msaa)
    command.remove("--no-ui")
    if camera_model is None:
        command[command.index("--import-scale") + 1] = str(IMPORT_SCALE)
    else:
        command.extend(["--bim-model", str(model_path), "--bim-import-scale", str(IMPORT_SCALE)])
    for flag, values in (("--width", (WIDTH,)),
                         ("--height", (HEIGHT,)), ("--camera-position", CAMERA), ("--camera-target", TARGET),
                         ("--environment-intensity", (.4,))):
        start = command.index(flag) + 1
        command[start:start + len(values)] = list(map(str, values))
    command.extend(["--tone-map", "neutral"])
    save(output / "command.json", command)
    log = output / "renderer.log"
    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=renderer.parent, stdout=stream, stderr=subprocess.STDOUT, env=layer_env,
                                 timeout=180, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    return image, log, process.returncode


def validate_run(output, validation_layer):
    _, log, exit_code = output
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(exit_code == 0 and not validation_log_error(messages), f"Vulkan capture failed ({exit_code}): {log}")
    verify_layers(messages, validation_layer, None)


def captures(target, frames, technique, model, *, camera_model=None, msaa=1, include_camera_sources=False):
    from PIL import Image

    result = {}
    for frame, (name, pixel) in frames.items():
        image = sample_path(target, frame, max(frames))
        state = json.loads(image.with_suffix(".telemetry.json").read_bytes())
        receipt = json.loads(Path(f"{image}.capture.json").read_bytes())
        require(state["technique"] == technique and state["validationEnabled"] and state["msaaSamples"] == msaa
                and not state["taa"]["enabled"] and Path(state["scene"]["auxiliary"]).resolve() == model.resolve(),
                f"Unexpected renderer state: {image}")
        imported = state["scene"]["import"]
        require(imported["status"] == "Complete" and imported["sourceProducts"] == imported["importedProducts"] == 4,
                f"Incomplete IFC fixture import: {imported}")
        require((receipt["width"], receipt["height"], receipt["source"], receipt["includesUi"]) ==
                (WIDTH, HEIGHT, "viewport", False), f"Unexpected capture route: {receipt}")
        probe = state["depthProbe"]
        require(probe["pixel"] == pixel and probe["sceneInteraction"]["rawGpuId"] is not None,
                f"Missing independent GPU query: {probe}")
        hit = probe["sceneInteraction"]["bim"]
        with Image.open(image) as png:
            require(png.format == "PNG" and png.size == (WIDTH, HEIGHT), f"Invalid capture: {image}")
            rgb = np.asarray(png.convert("RGB"))
        result[name] = {"image": str(image), "pixels": rgb, "camera": state["camera"],
                        "hit": hit, "selected": state["gui"]["selectedBimObjectIndex"],
                        "floorPlan": state["bim"]["floorPlan"]}
        if camera_model is not None:
            require(Path(state["scene"]["primary"]).resolve() == camera_model.resolve(), f"Wrong primary model: {image}")
            result[name].update(sourceCamera=state["gltfAnimation"]["selectedCameraNode"], build=receipt["build"])
        if include_camera_sources:
            sources = state["gltfCameraAuthoring"]
            require(not sources["truncated"], f"Incomplete camera sources: {image}")
            result[name]["cameraSources"] = {key: sources[key] for key in ("revision", "publications", "authored", "evaluated", "rests")}
    return result


def matching_camera(first, second):
    for key in ("position", "unjitteredViewProjColumns"):
        np.testing.assert_allclose(first[key], second[key], rtol=0., atol=2.e-5, err_msg=f"Viewpoint changed {key}")


def matching_view(first, second, compare_pixels=True):
    matching_camera(first["camera"], second["camera"])
    require(first["hit"]["guid"] == second["hit"]["guid"], f"Viewpoint changed clip result: {second['image']}")
    if compare_pixels:
        delta = np.abs(first["pixels"].astype(np.int16) - second["pixels"].astype(np.int16))
        require(np.count_nonzero(np.max(delta, axis=-1) > 2) <= WIDTH * HEIGHT * .002,
                f"Viewpoint changed visible coverage or editor presentation: {second['image']}")


def require_hit(sample, guid, selected=False):
    hit = sample["hit"]
    require((hit["guid"] if hit else None) == guid,
            f"Wrong geometry at viewpoint probe: {sample['image']}: {hit}")
    if selected:
        require(hit["objectIndex"] == sample["selected"],
                f"BCF or local restore lost selected IFC GUID {guid}: {sample['image']}")


def vec(element, path):
    result = np.array([float(element.findtext(f"{path}/{axis}", "nan")) for axis in ("X", "Y", "Z")])
    require(np.isfinite(result).all(), f"Incomplete BCF coordinates in {path}")
    return result


def renderer_to_bcf(point, *, direction=False):
    # The IFC axes are X right, Y along renderer -Z and Z along renderer Y.
    # IMPORT_SCALE world units per physical metre is independent of STEP's millimetre authoring.
    x, y, z = point
    return np.array([x, -z, y]) / (1. if direction else IMPORT_SCALE)


def expected_planes(kind):
    if kind == "section":
        return [((0., -1., 0.), -.25)]
    if kind == "reversed":
        return [((0., 1., 0.), .25)]
    if kind == "box":
        lower = (-.585, .25, .225)
        upper = (.585, 1.25, .775)
        return [(tuple(np.eye(3)[axis] * sign), limit)
                for axis in range(3) for sign, limit in ((-1, -lower[axis]), (1, upper[axis]))]
    return []


def standard_xml(path, kind, sample, schema=None, hidden=()):
    if schema is not None:
        from lxml import etree

        parser = etree.XMLParser(no_network=True, resolve_entities=False)
        xsd = etree.XMLSchema(etree.parse(str(schema), parser))
        xsd.assertValid(etree.parse(str(path), parser))
    root = ET.parse(path).getroot()
    require(root.tag == "VisualizationInfo" and str(UUID(root.attrib["Guid"])) == root.attrib["Guid"],
            f"Missing standard BCF viewpoint GUID: {path}")
    camera = root.find("OrthogonalCamera")
    require(camera is not None, f"Missing standard orthographic camera: {path}")
    np.testing.assert_allclose(vec(camera, "CameraViewPoint"), renderer_to_bcf(sample["camera"]["position"]),
                               rtol=0., atol=2.e-5)
    np.testing.assert_allclose(vec(camera, "CameraDirection"), (0., 1., 0.), rtol=0., atol=2.e-5)
    np.testing.assert_allclose(vec(camera, "CameraUpVector"), (0., 0., 1.), rtol=0., atol=2.e-5)
    world_height = 2. / np.linalg.norm(np.asarray(sample["camera"]["unjitteredViewProjColumns"])[:3, 1])
    np.testing.assert_allclose(float(camera.findtext("ViewToWorldScale")), world_height / IMPORT_SCALE,
                               rtol=1.e-5, atol=0.)
    np.testing.assert_allclose(float(camera.findtext("AspectRatio")), WIDTH / HEIGHT, rtol=1.e-5, atol=0.)
    selected = tuple(item.attrib.get("IfcGuid") for item in root.findall("Components/Selection/Component"))
    require(selected == (sample["hit"]["guid"],), f"Standard BCF lost selected IFC GUID: {path}: {selected}")
    visibility = root.find("Components/Visibility")
    require(visibility is not None and visibility.attrib["DefaultVisibility"] == "true",
            f"Wrong standard BCF visibility mode: {path}")
    exceptions = {node.attrib["IfcGuid"] for node in visibility.findall("Exceptions/Component")}
    require(exceptions == set(hidden), f"Wrong standard BCF visibility exceptions: {path}: {exceptions}")
    planes = []
    for node in root.findall("ClippingPlanes/ClippingPlane"):
        location, direction = vec(node, "Location"), vec(node, "Direction")
        length = np.linalg.norm(direction)
        require(length > 0. and math.isfinite(length), f"Invalid BCF clipping direction: {path}")
        direction /= length
        planes.append((direction, float(np.dot(direction, location))))
    expected = expected_planes(kind)
    require(len(planes) == len(expected), f"Wrong BCF clipping plane count: {path}: {len(planes)}")
    for direction, offset in expected:
        require(any(np.allclose(actual, direction, rtol=0., atol=2.e-5) and math.isclose(limit, offset, abs_tol=2.e-5)
                    for actual, limit in planes), f"Wrong BCF plane direction or IFC metre offset: {path}: {planes}")
    kept = {guid for guid, point in WITNESSES.items()
            if all(np.dot(direction, renderer_to_bcf(point)) <= limit for direction, limit in planes)}
    kept_expected = {"section": {BEAM, FIN, REAR}, "reversed": {BLOCKER}, "box": {BEAM}, "open": set(WITNESSES)}
    require(kept == kept_expected[kind], f"Independent BCF reader retained the wrong IFC half-space: {path}: {kept}")
    return {"selected": list(selected), "retainedWitnesses": sorted(kept),
            "planes": [[*direction, limit] for direction, limit in planes], "visibilityExceptions": sorted(exceptions)}


def project_witness(camera, guid):
    matrix = np.asarray(camera["unjitteredViewProjColumns"]).T
    clip = matrix @ [*WITNESSES[guid], 1.]
    x, y = clip[:2] / clip[3]
    require(abs(x) < .98 and abs(y) < .98, f"Fixture witness {guid} is outside the viewport: {(x, y)}")
    return [math.floor((x * .5 + .5) * WIDTH), math.floor((.5 - y * .5) * HEIGHT)]


def partner_sequence(path, exported, copies, lateral, rear):
    samples = {5: ("relocated", CENTER), 10: ("standard-section", CENTER), 11: ("section-fin", lateral),
               16: ("standard-reversed", CENTER), 17: ("reversed-rear", rear),
               21: ("standard-box", CENTER), 22: ("box-fin", lateral),
               26: ("standard-open", CENTER), 27: ("open-rear", rear), 32: ("standard-hidden", CENTER),
               33: ("hidden-fin", lateral)}
    sequence(path, samples, {
        2: viewpoint("import", exported["section"]),
        7: viewpoint("import", copies["section"]),
        13: viewpoint("import", copies["reversed"]),
        18: viewpoint("import", copies["box"]),
        23: viewpoint("import", copies["open"]),
        29: viewpoint("import", copies["hidden"]),
        31: viewpoint("export", copies["reexported"]),
    })
    return samples


def run_witness(renderer, output, technique, validation_bin, schema, generate_only):
    model = output / "beam-section.ifc"
    original = output / "original"
    original.mkdir()
    write_ifc(model)
    spec = original / "sequence.json"
    exported = {kind: original / f"{kind}.bcfv" for kind in ("section", "reversed", "box", "open")}
    phases = original_sequence(spec, exported)
    report = {"fixture": str(model), "technique": technique, "passed": False, "generateOnly": generate_only}
    if generate_only:
        return report
    validation_layer, layer_receipt = layer_files(validation_bin, VALIDATION)
    layer_env = layer_environment(output, {}, validation_bin, None)
    report["validationLayer"] = layer_receipt
    report["bimSha256"] = hashlib.sha256(model.read_bytes()).hexdigest()
    report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    first = run(renderer, model, spec, original, technique, layer_env)
    validate_run(first, validation_layer)
    local = captures(first[0], phases, technique, model)
    require_hit(local["section"], BEAM, selected=True)
    require_hit(local["changed"], BLOCKER, selected=True)
    require_hit(local["local-restore"], BEAM, selected=True)
    require_hit(local["reversed"], BLOCKER, selected=True)
    require_hit(local["box"], BEAM, selected=True)
    require_hit(local["open"], BLOCKER, selected=True)
    require_hit(local["sidecar-reimport"], BEAM, selected=True)
    require(not np.allclose(local["section"]["camera"]["unjitteredViewProjColumns"],
                            local["changed"]["camera"]["unjitteredViewProjColumns"]),
            "The intervening view did not change the camera projection")
    baseline_plan = local["section"]["floorPlan"]
    require(baseline_plan["requested"] and not local["changed"]["floorPlan"]["requested"],
            "The intervening view did not change the floor-plan presentation")
    for key in ("local-restore", "sidecar-reimport"):
        matching_view(local["section"], local[key])
        require(local[key]["floorPlan"] == baseline_plan, f"{key} did not restore floor-plan settings")
    matching_view(local["section"], local["hatching-off"], compare_pixels=False)
    require_hit(local["hatching-off"], BEAM, selected=True)
    reference_pixels = local["section"]["pixels"].astype(np.int16)
    hatching_delta = np.abs(reference_pixels - local["hatching-off"]["pixels"].astype(np.int16))
    hatch_mask = np.max(hatching_delta, axis=-1) > 5
    report["hatchingWitnessPixels"] = int(np.count_nonzero(hatch_mask))
    require(report["hatchingWitnessPixels"] > 8, "The section fixture did not expose cap hatching")

    def require_hatching(sample):
        delta = np.abs(reference_pixels[hatch_mask] - sample["pixels"][hatch_mask].astype(np.int16))
        require(np.mean(np.max(delta, axis=-1) <= 2) >= .9, f"Viewpoint did not restore cap hatching: {sample['image']}")

    for key in ("local-restore", "sidecar-reimport"):
        require_hatching(local[key])
    report["standard"] = {kind: standard_xml(path, kind, local[kind], schema) for kind, path in exported.items()}

    partner = output / "partner"
    partner.mkdir()
    relocated = partner / "relocated.ifc"
    shutil.copyfile(model, relocated)
    require(hashlib.sha256(relocated.read_bytes()).hexdigest() == report["bimSha256"],
            "Relocated fixture is not byte-identical")
    # Hand only the standard documents to the independent reader. The
    # visibility witness is authored without Container's project metadata.
    copies = {kind: partner / f"{kind}.bcfv" for kind in exported}
    for kind, path in exported.items():
        shutil.copyfile(path, copies[kind])
    copies["hidden"], copies["reexported"] = (partner / f"{name}.bcfv" for name in ("hidden", "reexported"))
    hidden = ET.parse(copies["section"])
    visibility = hidden.find("Components/Visibility")
    ET.SubElement(ET.SubElement(visibility, "Exceptions"), "Component", {"IfcGuid": FIN})
    hidden.write(copies["hidden"], encoding="utf-8", xml_declaration=True)
    standard_xml(copies["hidden"], "section", local["section"], schema, hidden=(FIN,))
    partner_spec = partner / "sequence.json"
    lateral = project_witness(local["section"]["camera"], FIN)
    rear = project_witness(local["section"]["camera"], REAR)
    phases = partner_sequence(partner_spec, exported, copies, lateral, rear)
    second = run(renderer, relocated, partner_spec, partner, technique, layer_env)
    validate_run(second, validation_layer)
    restored = captures(second[0], phases, technique, relocated)
    matching_view(local["section"], restored["relocated"])
    require_hit(restored["relocated"], BEAM, selected=True)
    require_hatching(restored["relocated"])
    for kind in exported:
        sample = restored[f"standard-{kind}"]
        matching_view(local[kind], sample, compare_pixels=False)
        require_hit(sample, local[kind]["hit"]["guid"], selected=True)
    matching_view(local["section"], restored["standard-hidden"], compare_pixels=False)
    require_hit(restored["standard-hidden"], BEAM, selected=True)
    for key, expected in (("section-fin", FIN), ("reversed-rear", None), ("box-fin", None),
                          ("open-rear", REAR), ("hidden-fin", None)):
        require_hit(restored[key], expected)
    report["standard"]["reexported"] = standard_xml(copies["reexported"], "section", restored["standard-hidden"],
                                                   schema, hidden=(FIN,))

    revision = output / "incompatible"
    revision.mkdir()
    revision_spec = revision / "sequence.json"
    sequence(revision_spec, {8: ("must-not-capture", CENTER)}, {2: viewpoint("import", exported["section"])})
    # Exercise a new revision at the very same path, even with all IFC GUIDs
    # still present, and preserve the original generated fixture afterwards.
    data = model.read_bytes()
    try:
        model.write_bytes(data.replace(b"'Section witness'", b"'Changed IFC revision'", 1))
        require(model.read_bytes() != data, "Fixture bytes did not change")
        third = run(renderer, model, revision_spec, revision, technique, layer_env)
        error = third[1].read_text(encoding="utf-8", errors="replace").lower()
        require(third[2] != 0 and not third[0].exists() and "viewpoint" in error
                and any(word in error for word in ("incompatib", "match", "revision", "fingerprint", "different model")),
                f"Incompatible model was not explicitly rejected before capture: {third[1]}")
    finally:
        model.write_bytes(data)
    report["incompatibleRevisionRejected"] = True
    for label, lane in (("local", local), ("partner", restored)):
        report[label] = {key: {k: v for k, v in sample.items() if k != "pixels"}
                         for key, sample in lane.items()}
    report["xsdValidated"] = schema is not None
    report["passed"] = True
    return report


def authored_camera_asset():
    asset = Asset()
    position = asset.accessor("VEC3", [(99, -1, 0), (101, -1, 0), (100, 1, 0)])
    indices = asset.accessor("SCALAR", [0, 1, 2], 5123, indices=True)
    asset.model["meshes"] = [{"primitives": [{"attributes": {"POSITION": position}, "indices": indices}]}]
    asset.model["nodes"].append({"name": "Away from BIM", "camera": 0, "translation": [100, 0, 8]})
    asset.model["scenes"][0]["nodes"].append(1)
    asset.model["cameras"] = [{"type": "perspective", "perspective": {"yfov": 0.7, "znear": 0.1, "zfar": 200}}]
    return asset


def write_authored_camera(path):
    authored_camera_asset().write(path)


def run_authored_camera_witness(renderer, output, technique, validation_bin, schema, generate_only):
    model = output / "beam-section.ifc"
    camera = output / "authored-camera.gltf"
    write_ifc(model)
    write_authored_camera(camera)
    local, partner = output / "local", output / "standard"
    local.mkdir()
    partner.mkdir()
    original, standard = local / "viewport.bcfv", partner / "viewport.bcfv"
    style = {**PLAN, "depthTest": True, "color": [1., 0., 1.], "opacity": 1., "lineWidth": 3.}
    plan_off = {**style, "enabled": False}
    authored = {"cameraSelection": {"sourceNode": 1}, "bimFloorPlan": plan_off}
    pick = {"viewportPointer": {"action": "select", "pixel": CENTER}}
    local_samples = {4: "off", 8: "reference", 12: "authored-before-local", 16: "local-restore",
                     20: "authored-before-companion", 24: "companion-restore", 28: "manual-viewport-control"}
    local_spec = local / "sequence.json"
    sequence(local_spec, {frame: (label, CENTER) for frame, label in local_samples.items()}, {
        1: {"orthographic": True, "sectionPlane": SECTION, "bimFloorPlan": plan_off, "bimAnnotations": {}},
        3: pick, 5: {"bimFloorPlan": style}, 6: viewpoint("capture"), 7: viewpoint("export", original),
        9: authored, 11: pick, 13: viewpoint("restore"), 17: authored, 19: pick,
        21: viewpoint("import", original), 25: {"cameraSelection": {"viewport": True}},
    })
    partner_samples = {4: "authored-before-standard", 9: "standard-restore", 14: "standard-plan-on"}
    partner_spec = partner / "sequence.json"
    # A standard file does not describe the Container floor-plan style. Re-enable it only after checking the restored view.
    sequence(partner_spec, {frame: (label, CENTER) for frame, label in partner_samples.items()}, {
        1: authored, 3: pick, 6: viewpoint("import", standard), 11: {"bimFloorPlan": style},
    })
    report = {"fixture": str(model), "cameraFixture": str(camera), "technique": technique,
              "msaaSamples": 4, "generateOnly": generate_only, "passed": False}
    if generate_only:
        return report
    validation_layer, layer_receipt = layer_files(validation_bin, VALIDATION)
    layer_env = layer_environment(output, {}, validation_bin, None)
    report["validationLayer"] = layer_receipt
    report["bimSha256"] = hashlib.sha256(model.read_bytes()).hexdigest()
    report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    first = run(renderer, model, local_spec, local, technique, layer_env, camera_model=camera, msaa=4)
    validate_run(first, validation_layer)
    samples = captures(first[0], {frame: (label, CENTER) for frame, label in local_samples.items()},
                       technique, model, camera_model=camera, msaa=4)
    reference = samples["reference"]
    require_hit(reference, BEAM, selected=True)
    report["standardBcf"] = standard_xml(original, "section", reference, schema)
    require(Path(f"{original}.container.xml").is_file(), "The companion restore needs Container's actual BCF sidecar")
    shutil.copyfile(original, standard)
    second = run(renderer, model, partner_spec, partner, technique, layer_env, camera_model=camera, msaa=4)
    validate_run(second, validation_layer)
    samples.update(captures(second[0], {frame: (label, CENTER) for frame, label in partner_samples.items()},
                            technique, model, camera_model=camera, msaa=4))

    baseline = reference["pixels"].astype(np.int16)
    plan_off_pixels = samples["off"]["pixels"].astype(np.int16)
    ink = (np.minimum(baseline[:, :, 0] - baseline[:, :, 1], baseline[:, :, 2] - baseline[:, :, 1]) > 25) & (
        np.max(np.abs(baseline - plan_off_pixels), axis=-1) > 10)
    require(np.count_nonzero(ink) >= 40 and reference["floorPlan"]["depthTest"]
            and reference["floorPlan"]["recordedPipeline"] == "bim-floor-plan-oit-msaa"
            and not samples["off"]["floorPlan"]["requested"],
            "The reference did not produce visible depth-tested floor-plan ink")
    for label, sample in samples.items():
        delta = np.max(np.abs(baseline - sample["pixels"].astype(np.int16)), axis=-1)
        sample["pixelsDifferentFromReference"] = int(np.count_nonzero(delta > 2))
        sample["matchingInkPixels"] = int(np.count_nonzero(ink & (delta <= 2)))
    report["depthTestedInkPixels"] = int(np.count_nonzero(ink))
    report["captures"] = {label: {key: value for key, value in sample.items() if key != "pixels"}
                          for label, sample in samples.items()}
    save(output / "results.json", report)
    for label in ("authored-before-local", "authored-before-companion", "authored-before-standard"):
        sample = samples[label]
        require(sample["sourceCamera"] == 1 and sample["matchingInkPixels"] == 0
                and sample["camera"]["position"] == [100., 0., 8.],
                f"The authored camera control did not visibly leave the BIM view: {sample['image']}")
    for label in ("local-restore", "companion-restore", "standard-restore", "standard-plan-on", "manual-viewport-control"):
        sample = samples[label]
        require(sample["sourceCamera"] == -1, f"{label} left the authored camera active: {sample['image']}")
        require_hit(sample, BEAM, selected=True)
        matching_view(reference, sample, compare_pixels=label != "standard-restore")
        if label == "standard-restore":
            require(not sample["floorPlan"]["requested"], "A standard BCF unexpectedly supplied a Container floor-plan style")
        else:
            require(sample["floorPlan"] == reference["floorPlan"]
                    and sample["matchingInkPixels"] >= .98 * report["depthTestedInkPixels"],
                    f"{label} lost the visible depth-tested floor plan: {sample['image']}")
    report["passed"] = True
    return report


@dataclass(frozen=True)
class AuthoredCaptureCamera:
    kind: str
    eye: tuple[float, float, float]
    yaw: float
    roll: float
    aspect: float
    near: float
    far: float
    vertical: float

    @property
    def name(self):
        return "infinite-perspective" if math.isinf(self.far) else self.kind

    def axes(self):
        yaw, roll = map(math.radians, (self.yaw, self.roll))
        sy, cy, sr, cr = math.sin(yaw), math.cos(yaw), math.sin(roll), math.cos(roll)
        right = (cy * cr, sr, -sy * cr)
        up = (-cy * sr, cr, sy * sr)
        forward = (-sy, 0., -cy)
        return right, up, forward

    def view_projection(self, *, standard=False):
        right, up, forward = self.axes()
        view = np.eye(4)
        view[:3, :3] = [right, up, -np.asarray(forward)]
        view[:3, 3] = -view[:3, :3] @ self.eye
        perspective = self.kind == "perspective"
        vertical_scale = 1. / (math.tan(self.vertical / 2.) if perspective else self.vertical)
        aspect = self.aspect
        if standard:
            aspect = WIDTH / HEIGHT
            vertical_scale /= max(1., self.aspect / aspect)
        depth_scale = self.near if perspective else 1.
        if math.isinf(self.far):
            depth_slope, depth_offset = 0., self.near
        else:
            depth_range = self.far - self.near
            depth_slope, depth_offset = depth_scale / depth_range, depth_scale * self.far / depth_range
        projection = np.array([
            [vertical_scale / aspect, 0., 0., 0.],
            [0., vertical_scale, 0., 0.],
            [0., 0., depth_slope, depth_offset],
            [0., 0., -1., 0.] if perspective else [0., 0., 0., 1.],
        ])
        return (projection @ view).T


CAPTURE_CAMERAS = (
    AuthoredCaptureCamera("perspective", (.25, 1.15, 8.), 2., 17., 1.2, .15, 48., .62),
    AuthoredCaptureCamera("orthographic", (-.15, 1.08, 9.), -1., -23., 1.75, .35, 55., 1.6),
    AuthoredCaptureCamera("perspective", (-.3, 1.05, 7.), -2., 11., 1.6, .18, math.inf, .68),
)


def write_capture_cameras(path):
    asset = authored_camera_asset()
    nodes, cameras = (asset.model[key] for key in ("nodes", "cameras"))
    parent_translation = (4., .75, -2.)
    parent = len(nodes) + len(CAPTURE_CAMERAS)
    children = []
    for camera in CAPTURE_CAMERAS:
        yaw, roll = map(math.radians, (camera.yaw / 2., camera.roll / 2.))
        sy, cy, sr, cr = math.sin(yaw), math.cos(yaw), math.sin(roll), math.cos(roll)
        lens = {"znear": camera.near}
        if not math.isinf(camera.far):
            lens["zfar"] = camera.far
        if camera.kind == "perspective":
            lens.update(yfov=camera.vertical, aspectRatio=camera.aspect)
        else:
            lens.update(xmag=camera.vertical * camera.aspect, ymag=camera.vertical)
        children.append(len(nodes))
        nodes.append({"name": camera.name, "camera": len(cameras), "rotation": [sy * sr, sy * cr, cy * sr, cy * cr],
                      "translation": [a - b for a, b in zip(camera.eye, parent_translation, strict=True)]})
        cameras.append({"type": camera.kind, camera.kind: lens})
    nodes.append({"name": "Camera mount", "translation": list(parent_translation), "children": children})
    asset.model["scenes"][0]["nodes"].append(parent)
    asset.write(path)


def exported_authored_camera(path, settings, schema):
    root = ET.parse(path).getroot()
    if schema is not None:
        from lxml import etree

        etree.XMLSchema(etree.parse(str(schema))).assertValid(etree.parse(str(path)))
    perspective = settings.kind == "perspective"
    tag = "PerspectiveCamera" if perspective else "OrthogonalCamera"
    lens_tag = "FieldOfView" if perspective else "ViewToWorldScale"
    camera = root.find(tag)
    require(root.tag == "VisualizationInfo" and camera is not None
            and len(root.findall("PerspectiveCamera")) + len(root.findall("OrthogonalCamera")) == 1,
            f"Expected exactly one authored {tag} in {path}")
    _, up, forward = settings.axes()
    expected = {"CameraViewPoint": renderer_to_bcf(settings.eye), "CameraDirection": renderer_to_bcf(forward, direction=True),
                "CameraUpVector": renderer_to_bcf(up, direction=True)}
    actual = {field: vec(camera, field) for field in expected}
    for field in expected:
        np.testing.assert_allclose(actual[field], expected[field], atol=2.e-6, rtol=0., err_msg=f"{path} {field}")
    lens = float(camera.findtext(lens_tag, "nan"))
    aspect = float(camera.findtext("AspectRatio", "nan"))
    expected_lens = math.degrees(settings.vertical) if perspective else 2. * settings.vertical / IMPORT_SCALE
    require(math.isclose(lens, expected_lens, rel_tol=2.e-6) and math.isclose(aspect, settings.aspect, rel_tol=2.e-6)
            and {child.tag for child in camera} == {*expected, lens_tag, "AspectRatio"},
            f"Wrong authored lens, aspect or standard BCF fields in {path}")
    return {"file": str(path), "type": tag, "aspect": aspect, "lens": lens,
            **{name: value.tolist() for name, value in actual.items()}}


def require_infinite_perspective(sample, camera):
    clip_z = np.asarray(sample["camera"]["unjitteredViewProjColumns"])[:, 2]
    require(np.all(clip_z[:3] == 0.) and math.isclose(clip_z[3], camera.near, rel_tol=2.e-6),
            f"Infinite reversed-Z perspective changed its exact depth slope or near plane: {sample['image']}")


def run_authored_capture_witness(renderer, output, technique, validation_bin, schema, generate_only):
    model, camera_model = output / "beam-section.ifc", output / "authored-capture-cameras.gltf"
    write_ifc(model)
    write_capture_cameras(camera_model)
    paired, standard = output / "paired", output / "detached"
    paired.mkdir()
    standard.mkdir()
    style = {**PLAN, "depthTest": True, "color": [1., 0., 1.], "opacity": 1., "lineWidth": 3.}
    plan_off = {**style, "enabled": False}
    away = {"cameraSelection": {"sourceNode": 1}, "bimFloorPlan": plan_off}
    actions = {1: {"sectionPlane": SECTION, "bimAnnotations": {}}}
    samples, standard_actions, standard_samples = {}, {}, {}
    for profile_index, camera in enumerate(CAPTURE_CAMERAS):
        start = 24 * profile_index
        path = paired / f"{camera.name}.bcfv"
        for offset, label in ((4, "off"), (8, "reference"), (12, "away"), (16, "local")):
            samples[start + offset] = (f"{camera.name}-{label}", CENTER)
        actions.setdefault(start + 1, {}).update({"cameraSelection": {"sourceNode": profile_index + 2},
                                                  "bimFloorPlan": plan_off})
        actions.update({start + 5: {"bimFloorPlan": style}, start + 6: viewpoint("capture"), start + 7: viewpoint("export", path),
                        start + 9: away, start + 13: viewpoint("restore")})
        # A fresh renderer has never captured either lens or clip range locally.
        standard_actions.update({start + 1: away, start + 4: viewpoint("import", standard / path.name),
                                 start + 9: away, start + 12: viewpoint("import", path)})
        standard_samples[start + 3] = (f"{camera.name}-detached-away", CENTER)
        standard_samples[start + 7] = (f"{camera.name}-standard", CENTER)
        standard_samples[start + 16] = (f"{camera.name}-companion", CENTER)
    spec, standard_spec = paired / "sequence.json", standard / "sequence.json"
    sequence(spec, samples, actions)
    sequence(standard_spec, standard_samples, standard_actions)
    report = {"fixture": str(model), "cameraFixture": str(camera_model), "technique": technique,
              "msaaSamples": 4, "generateOnly": generate_only, "passed": False}
    if generate_only:
        return report
    validation_layer, report["validationLayer"] = layer_files(validation_bin, VALIDATION)
    layer_env = layer_environment(output, {}, validation_bin, None)
    report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    first = run(renderer, model, spec, paired, technique, layer_env, camera_model=camera_model, msaa=4)
    validate_run(first, validation_layer)
    captured = captures(first[0], samples, technique, model, camera_model=camera_model, msaa=4, include_camera_sources=True)
    report["captures"] = {label: {key: value for key, value in sample.items() if key != "pixels"}
                          for label, sample in captured.items()}
    save(output / "results.json", report)
    report["exports"] = {}
    for camera in CAPTURE_CAMERAS:
        path = paired / f"{camera.name}.bcfv"
        require(Path(f"{path}.container.xml").is_file(), f"Missing companion for {path}")
        report["exports"][camera.name] = exported_authored_camera(path, camera, schema)
        shutil.copyfile(path, standard / path.name)
    second = run(renderer, model, standard_spec, standard, technique, layer_env, camera_model=camera_model, msaa=4)
    validate_run(second, validation_layer)
    detached = captures(second[0], standard_samples, technique, model, camera_model=camera_model, msaa=4,
                        include_camera_sources=True)
    report["captures"].update({label: {key: value for key, value in sample.items() if key != "pixels"}
                               for label, sample in detached.items()})
    save(output / "results.json", report)
    for data in (captured, detached):
        initial = next(iter(data.values()))["cameraSources"]
        require(len(initial["authored"]) == len(CAPTURE_CAMERAS) + 1 and initial["publications"] == 0
                and all(sample["cameraSources"] == initial for sample in data.values()),
                "Restoring a BIM viewpoint modified the glTF camera sources")
    for profile_index, camera in enumerate(CAPTURE_CAMERAS):
        prefix = camera.name
        off, reference, away_sample, local_sample = [captured[f"{prefix}-{label}"] for label in ("off", "reference", "away", "local")]
        viewport = reference["pixels"].astype(np.int16)
        ink = (np.minimum(viewport[:, :, 0] - viewport[:, :, 1], viewport[:, :, 2] - viewport[:, :, 1]) > 25) & (
            np.max(np.abs(viewport - off["pixels"].astype(np.int16)), axis=-1) > 10)
        ink_count = int(np.count_nonzero(ink))
        require(off["sourceCamera"] == reference["sourceCamera"] == profile_index + 2
                and away_sample["sourceCamera"] == detached[f"{prefix}-detached-away"]["sourceCamera"] == 1
                and np.any(viewport != away_sample["pixels"])
                and not off["floorPlan"]["requested"] and ink_count >= 40 and reference["floorPlan"]["depthTest"]
                and reference["floorPlan"]["recordedPipeline"] == "bim-floor-plan-oit-msaa",
                f"The {prefix} authored view did not produce distinctive depth-tested floor-plan ink")
        matching_camera(reference["camera"], off["camera"])
        np.testing.assert_allclose(reference["camera"]["unjitteredViewProjColumns"], camera.view_projection(), rtol=0., atol=2.e-5)
        if math.isinf(camera.far):
            require_infinite_perspective(reference, camera)
        report["captures"][f"{prefix}-reference"]["depthTestedInkPixels"] = ink_count
        for label, sample in (("local", local_sample), ("companion", detached[f"{prefix}-companion"])):
            matching_camera(reference["camera"], sample["camera"])
            if math.isinf(camera.far):
                require_infinite_perspective(sample, camera)
            delta = np.max(np.abs(viewport - sample["pixels"].astype(np.int16)), axis=-1)
            matching_ink = int(np.count_nonzero(ink & (delta <= 2)))
            changed = int(np.count_nonzero(delta > 2))
            require(sample["sourceCamera"] == -1 and sample["floorPlan"] == reference["floorPlan"]
                    and matching_ink >= .98 * ink_count and changed <= WIDTH * HEIGHT * .002,
                    f"The {prefix} {label} restore did not reproduce the authored view and plan: {sample['image']}")
            report["captures"][f"{prefix}-{label}"].update(matchingInkPixels=matching_ink,
                                                           pixelsDifferentFromReference=changed)
        state = detached[f"{prefix}-standard"]
        require(state["sourceCamera"] == -1 and not state["floorPlan"]["requested"],
                f"Bare standard restore did not apply the viewport camera independently: {state['image']}")
        np.testing.assert_allclose(state["camera"]["position"], camera.eye, rtol=0., atol=2.e-5)
        axes = [0, 1, 3]  # Standard BCF supplies optical framing and orientation, with local camera clip planes.
        np.testing.assert_allclose(np.asarray(state["camera"]["unjitteredViewProjColumns"])[:, axes],
                                   camera.view_projection(standard=True)[:, axes], rtol=0., atol=2.e-5)
    report["passed"] = True
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--validation-layer", "--layer-dir", type=Path)
    parser.add_argument("--bcf-schema", type=Path, help="Offline buildingSMART 3.0 visinfo.xsd alongside shared-types.xsd")
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    authored = parser.add_mutually_exclusive_group()
    authored.add_argument("--authored-camera", action="store_true", help="Test viewport restoration from a selected glTF camera")
    authored.add_argument("--authored-camera-capture", action="store_true", help="Save and restore active authored camera views")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(OPT_IN) != "1":
        print(f"SKIP: set {OPT_IN}=1 to run GPU captures")
        return 77
    if not args.generate_only and (args.renderer is None or args.validation_layer is None):
        parser.error("--renderer and --validation-layer are required for GPU captures")
    renderer = args.renderer.resolve(strict=True) if args.renderer else None
    validation = args.validation_layer.resolve(strict=True) if args.validation_layer else None
    schema = args.bcf_schema.resolve(strict=True) if args.bcf_schema else None
    args.output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="run-", dir=args.output.resolve()))
    witness = run_witness
    if args.authored_camera_capture:
        witness = run_authored_capture_witness
    elif args.authored_camera:
        witness = run_authored_camera_witness
    for technique in args.technique or TECHNIQUES:
        lane = output / technique
        lane.mkdir()
        try:
            report = witness(renderer, lane, technique, validation, schema, args.generate_only)
        except Exception:
            print(f"{technique} evidence: {lane}", flush=True)
            raise
        save(lane / "results.json", report)
        print(f"{technique}: {lane / 'results.json'}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

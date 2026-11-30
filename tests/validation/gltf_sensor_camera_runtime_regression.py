"""Verify calibrated glTF datasets with independent projected-plane checks."""

import argparse
from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile

from bim_sensor_camera_runtime_regression import HEIGHT, INTRINSICS, WIDTH, read_exr, write_json
from display_capture_test_support import validation_log_error


BACKGROUND = (0, 0)
CASE_CLASS, CAP_CLASS = 0xF0090021, 0xC7FF0001
CHANNELS = {"B": 2, "ClassID": 0, "G": 2, "InstanceID": 0, "R": 2, "Z": 2}
NORMAL_CHANNELS = ("N.X", "N.Y", "N.Z")
INSTANCING = "EXT_mesh_gpu_instancing"
MATERIAL_VARIANTS = "KHR_materials_variants"
BLENDED_SURFACE_ERROR = "does not support active alpha-blended or transmissive surfaces"
TICK_RATE = 12
BASE_POSES = (((0.0, 0.0, 0.0), 0.0), ((0.18, 0.16, 0.08), 0.09))
GLB_METRES_PER_UNIT = 0.25


@dataclass(frozen=True)
class Panel:
    name: str
    center: tuple[float, float, float]
    half_width: float
    half_height: float
    ids: tuple[int, int]


# Authored surfaces and the analytic camera tests share metric REP-103 values.
# The film plane is normal to world +X. A separate near plate occludes part of
# the first repeated mesh, even though it is absent from the semantic sidecar.
FIRST = Panel("first instance", (3.0, 0.60, -0.12), 0.32, 0.31, (0xF0123401, CASE_CLASS))
SECOND = Panel("second instance", (3.0, -0.60, -0.14), 0.32, 0.31, (0xF0123403, CAP_CLASS))
PLAIN = Panel("plain repeated node", (4.0, 0.0, 0.75), 0.32, 0.31, (0xF0123405, CASE_CLASS))
OCCLUDER = Panel("unlabelled occluder", (1.8, 0.36, -0.07), 0.115, 0.16, BACKGROUND)
PANELS = (FIRST, SECOND, PLAIN, OCCLUDER)


def y_up(forward, left, up):
    return -left, up, -forward


def write_fixture(path, *, blend=False, meters_per_source_unit=1):
    data = bytearray()
    views, accessors = [], []

    def position(*metric):
        return tuple(value / meters_per_source_unit for value in y_up(*metric))

    def accessor(values, *, vectors, indices=False, bounds=False):
        data.extend(bytes((-len(data)) % 4))
        offset = len(data)
        flat = [component for row in values for component in row] if vectors else values
        item_format = "H" if indices else "f"
        data.extend(struct.pack(f"<{len(flat)}{item_format}", *flat))
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(data) - offset}
        if indices:
            view["target"] = 34963
        item = {"bufferView": len(views), "componentType": 5123 if indices else 5126,
                "count": len(values), "type": "VEC3" if vectors else "SCALAR"}
        if bounds:
            item["min"] = list(map(min, zip(*values, strict=True)))
            item["max"] = list(map(max, zip(*values, strict=True)))
        accessors.append(item)
        views.append(view)
        return len(accessors) - 1

    def mesh(panel, material, *primitive_indices):
        w, h = panel.half_width, panel.half_height
        vertices = [position(0, left, up) for left, up in [(w, -h), (-w, -h), (-w, h), (w, h)]]
        attributes = {
            "POSITION": accessor(vertices, vectors=True, bounds=True),
            "NORMAL": accessor([(0, 0, 1)] * 4, vectors=True),
        }
        return {"primitives": [{"attributes": attributes, "material": material,
                                "indices": accessor(indices, vectors=False, indices=True)}
                               for indices in primitive_indices]}

    def material(color, alpha):
        return {"alphaMode": "OPAQUE" if alpha == 1 else "BLEND",
                "emissiveFactor": color,
                "pbrMetallicRoughness": {"baseColorFactor": [0, 0, 0, alpha], "metallicFactor": 0}}

    # Each half of a labelled quad has its own primitive and draw object.
    meshes = [mesh(FIRST, 0, (0, 1, 2), (0, 2, 3)), mesh(OCCLUDER, 1, (0, 1, 2, 0, 2, 3))]
    meshes[1]["primitives"][0]["extensions"] = {MATERIAL_VARIANTS: {"mappings": [{"material": 2, "variants": [0]}]}}
    translated = accessor([position(*panel.center) for panel in (FIRST, SECOND)], vectors=True)
    model = {
        "asset": {"version": "2.0", "generator": "Container calibrated glTF fixture"},
        "extras": {"fixtureRevision": 1},
        "scene": 0,
        "scenes": [{"nodes": [0, 1, 2]}, {"nodes": [0, 2]}],
        "nodes": [
            {"name": "Repeated panel", "mesh": 0,
             "extensions": {INSTANCING: {"attributes": {"TRANSLATION": translated}}}},
            {"name": "Repeated panel", "mesh": 0, "translation": position(*PLAIN.center)},
            {"name": "Occluder", "mesh": 1, "translation": position(*OCCLUDER.center)},
        ],
        "extensions": {MATERIAL_VARIANTS: {"variants": [{"name": "Opaque occluder" if blend else "Blended occluder"}]}},
        "extensionsUsed": [INSTANCING, MATERIAL_VARIANTS],
        "extensionsRequired": [INSTANCING],
        "meshes": meshes,
        "materials": [material([1, 0, 0], 1), material([0, 1, 0], 0.5 if blend else 1),
                      material([0, 1, 0], 1 if blend else 0.5)],
        "bufferViews": views,
        "accessors": accessors,
    }
    # Leave an unused byte range to mutate in the source-dependency test.
    data.extend(b"REV1")
    buffer = {"byteLength": len(data)}
    model["buffers"] = [buffer]
    dependencies = []
    if path.suffix == ".glb":
        encode = json.dumps(model, separators=(",", ":")).encode("utf-8")
        encode += b" " * ((-len(encode)) % 4)
        data.extend(bytes((-len(data)) % 4))
        path.write_bytes(struct.pack("<4sII", b"glTF", 2, 28 + len(encode) + len(data))
                         + struct.pack("<I4s", len(encode), b"JSON") + encode
                         + struct.pack("<I4s", len(data), b"BIN\0") + data)
    else:
        binary = path.with_suffix(".bin")
        binary.write_bytes(data)
        buffer["uri"] = binary.name
        write_json(path, model)
        dependencies = [binary]
    return dependencies


def fingerprint(path):
    payload = path.read_bytes()
    return {"sha256": hashlib.sha256(payload).hexdigest(), "byteSize": len(payload)}


def write_sidecar(path, model, dependencies, *, meters_per_source_unit=1):
    def instance(node, row, panel):
        return {"nodeIndex": node, "instanceIndex": row,
                "instanceId": panel.ids[0], "semanticId": panel.ids[1]}

    sidecar = {
        "schema": "container.gltf-sensor-labels",
        "version": 1,
        "backgroundId": 0,
        "source": {
            "primary": fingerprint(model),
            "dependencies": [{"path": dependency.name, **fingerprint(dependency)} for dependency in dependencies],
            "metersPerSourceUnit": meters_per_source_unit,
            "sceneIndex": 0,
        },
        "classes": [{"semanticId": CASE_CLASS, "name": "Case"}, {"semanticId": CAP_CLASS, "name": "Cap"}],
        "instances": [instance(0, 0, FIRST), instance(0, 1, SECOND), instance(1, None, PLAIN)],
    }
    write_json(path, sidecar)
    return sidecar


def pose_matrix(pose):
    (x, y, z), yaw = pose
    sine, cosine = math.sin(yaw), math.cos(yaw)
    return ((sine, -cosine, 0, 0), (0, 0, 1, 0), (-cosine, -sine, 0, 0), (x, y, z, 1))


def pixel_hit(u, v, pose, *, include_occluder=True):
    right, up, back, origin = pose
    dx, dy = (u - INTRINSICS["cx"]) / INTRINSICS["fx"], (INTRINSICS["cy"] - v) / INTRINSICS["fy"]
    direction = tuple(-back[k] + dx * right[k] + dy * up[k] for k in range(3))
    nearest, depth = None, float("inf")
    for panel in PANELS if include_occluder else PANELS[:-1]:
        x, y, z = panel.center
        distance = (x - origin[0]) / direction[0]
        left, high = origin[1] + distance * direction[1], origin[2] + distance * direction[2]
        if (INTRINSICS["nearMeters"] <= distance <= INTRINSICS["farMeters"] and distance < depth
                and abs(left - y) <= panel.half_width and abs(high - z) <= panel.half_height):
            nearest, depth = panel, distance
    return (nearest, depth) if nearest else (None, 0.0)


def verify_frame(directory, index, tick, authored_pose, normals):
    stem = directory / f"frame-{index:08}"
    frame = json.loads(stem.with_suffix(".json").read_bytes())
    assert (frame["schema"], frame["version"], frame["sourceKind"]) == ("container.sensor-camera-frame", 2, "gltf"), frame
    assert frame["intrinsics"] == INTRINSICS and (frame["sampleIndex"], frame["tick"]) == (index, tick), frame
    assert math.isclose(frame["seconds"], tick / TICK_RATE, abs_tol=1e-12), frame
    assert frame["worldFrame"] == "REP-103 metres" and frame["matrixLayout"] == "column-major", frame
    assert frame["imageOrigin"] == "top-left" and frame["pixelCenters"] == "i+0.5,j+0.5", frame
    assert frame["backgroundId"] == frame["unmappedPixelCount"] == frame["rangeRejectedPixelCount"] == 0, frame
    expected_pose = pose_matrix(authored_pose)
    for actual, expected in zip(frame["worldFromCamera"], expected_pose, strict=True):
        assert all(math.isclose(a, b, abs_tol=1e-10) for a, b in zip(actual, expected, strict=True)), (frame, expected)
    if normals:
        assert frame["normalSpace"] == "REP-103 world", frame
    else:
        assert "normalSpace" not in frame, frame
    channels = CHANNELS | dict.fromkeys(NORMAL_CHANNELS, 2) if normals else CHANNELS
    planes = read_exr(stem.with_suffix(".exr"), expected_channels=channels)

    counts = {"background": 0, **{panel.name: 0 for panel in PANELS}}
    ids = {panel.ids for panel in PANELS}
    unlabelled, blocked = 0, 0
    for row in range(HEIGHT):
        for col in range(WIDTH):
            location = stem, col, row
            depth = planes["Z"][row][col]
            rgb = tuple(planes[channel][row][col] for channel in "RGB")
            labels = planes["InstanceID"][row][col], planes["ClassID"][row][col]
            normal = tuple(planes[name][row][col] for name in NORMAL_CHANNELS) if normals else ()
            assert all(map(math.isfinite, (depth, *rgb, *normal))) and labels in ids, (location, depth, labels)
            if labels == BACKGROUND and depth > 0:
                unlabelled += 1

            u, v = col + 0.5, row + 0.5
            panel, expected_depth = pixel_hit(u, v, expected_pose)
            # Ignore only silhouette-adjacent samples in the reference
            # comparison. Every EXR sample is still checked for valid types.
            if any(pixel_hit(u + dx, v + dy, expected_pose)[0] is not panel
                   for dx, dy in ((-0.75, 0), (0.75, 0), (0, -0.75), (0, 0.75))):
                continue
            counts[panel.name if panel else "background"] += 1
            assert labels == (panel.ids if panel else BACKGROUND), (location, panel, labels)
            assert math.isclose(depth, expected_depth, abs_tol=0.0003), (location, depth, expected_depth)
            if normals:
                expected_normal = (-1.0, 0.0, 0.0) if panel else (0.0, 0.0, 0.0)
                assert all(math.isclose(n, expected, abs_tol=0.003)
                           for n, expected in zip(normal, expected_normal, strict=True)), (location, normal, expected_normal)
            if not panel:
                assert max(map(abs, rgb)) < 0.04, (location, rgb)
            elif panel is OCCLUDER:
                assert rgb[1] > 0.8 and max(rgb[0], rgb[2]) < 0.04, (location, rgb)
                if pixel_hit(u, v, expected_pose, include_occluder=False)[0] is FIRST:
                    blocked += 1
            else:
                assert rgb[0] > 0.8 and max(rgb[1:]) < 0.04, (location, rgb)

    assert min(counts.values()) >= 25 and blocked >= 15, (stem, counts, blocked)
    assert unlabelled >= counts[OCCLUDER.name], (stem, unlabelled, counts)
    return planes, {"checkedPixels": counts, "occludedFirstInstancePixels": blocked,
                    "unlabelledSurfacePixels": unlabelled}


def verify_dataset(directory, sidecar, poses, normals, variant=None):
    dataset = json.loads((directory / "dataset.json").read_bytes())
    assert (dataset["schema"], dataset["version"], dataset["sourceKind"]) == ("container.sensor-camera-dataset", 2, "gltf"), dataset
    assert dataset["frameCount"] == len(poses) and dataset["labels"] == "labels.json", dataset
    assert dataset["colorSpace"] == "linear-sRGB" and dataset["depthUnits"] == "metres", dataset
    assert dataset["surfacePolicy"] == "opaque-and-alpha-mask", dataset
    assert dataset["materialVariantIndex"] == variant, dataset
    assert all(dataset["sceneSource"][key] == value for key, value in sidecar["source"].items()), dataset["sceneSource"]
    labels = json.loads((directory / dataset["labels"]).read_bytes())
    assert (labels["schema"], labels["version"], labels["backgroundId"]) == ("container.gltf-sensor-labels", 1, 0), labels
    assert labels["source"] == sidecar["source"], labels
    assert {row["semanticId"]: row["name"] for row in labels["classes"]} == {
        row["semanticId"]: row["name"] for row in sidecar["classes"]}, labels
    assert {(row["nodeIndex"], row.get("instanceIndex"), row["instanceId"], row["semanticId"])
            for row in labels["instances"]} == {(row["nodeIndex"], row["instanceIndex"], row["instanceId"], row["semanticId"])
                                                 for row in sidecar["instances"]}, labels
    return [verify_frame(directory, index, index, pose, normals) for index, pose in enumerate(poses)]


def run_validated(renderer, work, arguments, name, failure=None):
    log = work / f"{name}.log"
    with log.open("w", encoding="utf-8") as stream:
        result = subprocess.run([str(renderer), *arguments], cwd=renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                                env=dict(os.environ, VK_LAYER_SETTINGS_PATH=str(work), VK_LOADER_DEBUG="layer"),
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), timeout=150)
    contents = log.read_text(encoding="utf-8", errors="replace")
    assert not validation_log_error(contents), f"Vulkan validation failed in {log}"
    if failure:
        assert result.returncode != 0 and failure.lower() in contents.lower(), log
    else:
        assert result.returncode == 0, log
        assert 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in contents, log
        assert 'Inserted device layer "VK_LAYER_KHRONOS_validation"' in contents, log


def capture(renderer, work, model, sidecar, settings, name, *, normals=False,
            trajectory=None, import_scale=1, variant=None, scene=None, failure=None):
    output = work / name
    command = ["--model", str(model), "--import-scale", str(import_scale), "--hidden", "--no-ui", "--validation",
               "--render-technique", "deferred-raster", "--msaa", "1", "--no-taa", "--no-bloom",
               "--no-ray-query", "--no-ddgi", "--sky", "plain", "--sky-horizon", "0", "0", "0",
               "--environment-intensity", "0", "--directional-intensity", "0", "--bounce-intensity", "0",
               "--sensor-camera", str(settings), "--sensor-gltf-labels", str(sidecar), "--sensor-output", str(output)]
    if normals:
        command.append("--sensor-normals")
    if trajectory:
        command.extend(("--sensor-trajectory", str(trajectory)))
    if variant is not None:
        command.extend(("--gltf-variant", str(variant)))
    if scene is not None:
        command.extend(("--gltf-scene", str(scene)))
    run_validated(renderer, work, command, name, failure)
    if failure:
        assert not (output / "dataset.json").exists(), f"Rejected dataset was published: {output}"
        assert not list(output.glob("frame-*")), f"Rejected dataset left a frame: {output}"
    return output


def verify_template(renderer, work, model, source, identities, *, scene=None):
    name = f"{model.stem}-template" if scene is None else f"{model.stem}-template-scene-{scene}"
    path = work / f"label-{name}.json"
    arguments = ["--model", str(model), "--import-scale", "1", "--hidden", "--no-ui", "--validation",
                 "--no-ray-query", "--no-ddgi", "--write-sensor-gltf-labels", str(path)]
    if scene is not None:
        arguments.extend(("--gltf-scene", str(scene)))
    run_validated(renderer, work, arguments, name)
    saved = path.read_bytes()
    template = json.loads(saved)
    assert (template["schema"], template["version"], template["backgroundId"]) == (
        "container.gltf-sensor-labels", 1, 0), template
    assert template["source"] == source, template["source"]
    rows = template["instances"]
    assert template["classes"] == [{"semanticId": 1, "name": "part"}], template
    assert {(row["nodeIndex"], row.get("instanceIndex")) for row in rows} == identities, rows
    assert sorted(row["instanceId"] for row in rows) == list(range(1, len(identities) + 1)), rows
    assert {row["semanticId"] for row in rows} == {1}, rows
    if scene is None:
        run_validated(renderer, work, arguments, f"existing-{name}", failure="publishing a new destination failed")
        assert path.read_bytes() == saved, "Rejected template publication overwrote the existing mapping"
    return rows


def verify_stale(renderer, work, model, sidecar, settings):
    dependency = model.with_suffix(".bin")
    for path, replacement, name in (
        (model, lambda contents: contents.replace(b'"fixtureRevision": 1', b'"fixtureRevision": 2', 1), "stale-primary"),
        (dependency, lambda contents: contents[:-4] + b"REV2", "stale-dependency"),
    ):
        original = path.read_bytes()
        changed = replacement(original)
        assert changed != original and len(changed) == len(original), path
        try:
            path.write_bytes(changed)
            capture(renderer, work, model, sidecar, settings, name, failure="stale")
        finally:
            path.write_bytes(original)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_SENSOR_CAMERA") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SENSOR_CAMERA=1 to run the glTF camera capture")
        return 77
    renderer, work = args.renderer.resolve(), args.output.resolve()
    work.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        work = Path(tempfile.mkdtemp(prefix="gltf-camera-", dir=work))
    print(f"glTF camera regression artifacts: {work}", flush=True)
    model, model_binary, blended = (work / name for name in ("assembly.gltf", "assembly.glb", "blended.gltf"))
    labels, labels_binary, labels_blended = (work / name for name in ("assembly.labels.json", "binary.labels.json",
                                                                    "blended.labels.json"))
    mapping = write_sidecar(labels, model, write_fixture(model))
    # A binary-exact import scale also gives an independent units witness.
    binary_dependencies = write_fixture(model_binary, meters_per_source_unit=GLB_METRES_PER_UNIT)
    binary_mapping = write_sidecar(labels_binary, model_binary, binary_dependencies, meters_per_source_unit=GLB_METRES_PER_UNIT)
    blended_mapping = write_sidecar(labels_blended, blended, write_fixture(blended, blend=True))
    spec = {"schema": "container.sensor-camera", "version": 1, "intrinsics": INTRINSICS,
            "baseFromCamera": {"xyz": [0, 0, 0]}}
    static, moving, trajectory = (work / name for name in ("static.json", "moving.json", "trajectory.json"))
    write_json(static, spec)
    write_json(moving, {**spec, "timing": {"ticksPerSecond": TICK_RATE, "framesPerSecondMilliHz": TICK_RATE * 1000,
                                           "firstTick": 0, "lastTick": 1}})
    write_json(trajectory, {"schema": "container.bim-robotics-simulation", "version": 1,
                            "coordinateConvention": "ROS REP-103", "ticksPerSecond": TICK_RATE,
                            "history": [{"tick": tick, "seconds": tick / TICK_RATE,
                                         "base": {"position": xyz, "yaw": yaw}}
                                        for tick, (xyz, yaw) in enumerate(BASE_POSES)]})
    if args.generate_only:
        return 0
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")

    identities = {(0, 0), (0, 1), (2, None)}
    generated = verify_template(renderer, work, model, mapping["source"], identities | {(1, None)})
    selected = verify_template(renderer, work, model, dict(mapping["source"], sceneIndex=1), identities, scene=1)
    capture(renderer, work, model, labels, static, "stale-scene", scene=1,
            failure="the selected glTF scene differs")
    baseline = capture(renderer, work, model, labels, static, "static", normals=True)
    baseline_image, baseline_stats = verify_dataset(baseline, mapping, BASE_POSES[:1], normals=True)[0]
    replay = capture(renderer, work, model, labels, moving, "moving", normals=True, trajectory=trajectory)
    sequence = verify_dataset(replay, mapping, BASE_POSES, normals=True)
    assert baseline_image == sequence[0][0], "Reopening glTF changed the matched first frame"
    assert sequence[0][0]["InstanceID"] != sequence[1][0]["InstanceID"], "Moving the camera did not change coverage"
    assert (baseline / "labels.json").read_bytes() == (replay / "labels.json").read_bytes()

    binary = capture(renderer, work, model_binary, labels_binary, static, "binary", import_scale=GLB_METRES_PER_UNIT)
    binary_image, binary_stats = verify_dataset(binary, binary_mapping, BASE_POSES[:1], normals=False)[0]
    assert binary_image == {name: baseline_image[name] for name in CHANNELS}, "GLB or normals toggle changed shared channels"
    verify_stale(renderer, work, model, labels, static)
    verify_template(renderer, work, blended, blended_mapping["source"], identities | {(1, None)})
    capture(renderer, work, blended, labels_blended, static, "rejected-blend", failure=BLENDED_SURFACE_ERROR)
    capture(renderer, work, model, labels, static, "rejected-blend-variant", variant=0, failure=BLENDED_SURFACE_ERROR)
    opaque_variant = capture(renderer, work, blended, labels_blended, static, "opaque-variant", normals=True, variant=0)
    variant_image, variant_stats = verify_dataset(opaque_variant, blended_mapping, BASE_POSES[:1], normals=True, variant=0)[0]
    assert variant_image == baseline_image, "Selecting the opaque material did not restore the same calibrated frame"

    write_json(work / "results.json", {"passed": True, "ids": [panel.ids for panel in PANELS],
                                      "templateInstances": generated, "selectedSceneTemplateInstances": selected,
                                      "static": baseline_stats,
                                      "moving": [stats for _, stats in sequence], "binary": binary_stats,
                                      "opaqueVariant": variant_stats})
    print("PASS glTF and GLB calibrated RGB, metric depth, integer IDs, normals, occlusion, replay, stale mapping and variants",
          flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

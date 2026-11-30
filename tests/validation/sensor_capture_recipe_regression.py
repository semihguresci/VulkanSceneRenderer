"""Validate portable capture plans and compare actual glTF replay output."""

import argparse
from copy import deepcopy
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from bim_sensor_camera_runtime_regression import INTRINSICS, read_exr, write_json
from display_capture_test_support import validation_log_error
from gltf_sensor_camera_runtime_regression import (
    CASE_CLASS, CAP_CLASS, CHANNELS, FIRST, NORMAL_CHANNELS, PLAIN, SECOND, fingerprint, pose_matrix,
    write_fixture, write_sidecar,
)


RUNNER = Path(__file__).resolve().parents[2] / "tools" / "run_sensor_capture_recipe.py"


def stage_recipe(directory, multiple_sources=False):
    assets = directory / "assets"
    assets.mkdir(parents=True)
    model, labels = assets / "assembly.gltf", assets / "assembly.labels.json"
    dependencies = write_fixture(model)
    gltf = json.loads(model.read_bytes())
    variant = gltf["materials"][2]
    variant.update(alphaMode="OPAQUE", emissiveFactor=[0, 0, 1])
    variant["pbrMetallicRoughness"]["baseColorFactor"][-1] = 1
    write_json(model, gltf)
    sidecar = write_sidecar(labels, model, dependencies)
    write_json(directory / "classes.json", {
        "schema": "container.sensor-class-map", "version": 1, "classes": sidecar["classes"],
    })
    source = {
        "id": "part", "group": "assembly", "asset": "assets/assembly.gltf",
        "labels": "assets/assembly.labels.json", "sceneIndex": 0,
        "metersPerSourceUnit": 1, "sampleCount": 2, "materialVariants": [-1, 0],
        "objectPoses": [{"nodeIndex": 0,
                         "xyz": [[0.01, 0.03], [0, 0], [0, 0]], "rpy": [[0, 0]] * 3}],
    }
    recipe = {
        "schema": "container.sensor-capture-recipe", "version": 1,
        "units": {"length": "meters", "angle": "radians", "worldFrame": "REP-103"},
        "seed": "123", "classMap": "classes.json",
        "camera": {"intrinsics": INTRINSICS, "worldFromBase": {
            "xyz": [[0, 0.15], [0.04, 0.15], [0.02, 0.07]],
            "rpy": [[0, 0], [0, 0], [0.018, 0.04]],
        }},
        "channels": ["RGB", "Z", "InstanceID", "ClassID", "N"],
        "sources": [source], "splits": {"assembly": "train" if multiple_sources else "validation"},
        "appearance": {
            "lighting": [{"name": "studio", "direction": [1, 0, 0], "color": [1, 1, 1],
                          "intensity": 2, "environmentIntensity": 0}],
            "backgrounds": [[0.125, 0.25, 0.375], [0.25, 0.375, 0.5]],
        },
    }
    if multiple_sources:
        model, labels = assets / "separate.glb", assets / "separate.labels.json"
        write_sidecar(labels, model, write_fixture(model))
        recipe["sources"].extend((
            {**source, "id": "adjacent", "sampleCount": 1},
            {**source, "id": "separate", "group": "separate", "asset": "assets/separate.glb",
             "labels": "assets/separate.labels.json", "sampleCount": 1, "materialVariants": [-1]},
        ))
        recipe["splits"]["separate"] = "validation"
    path = directory / "recipe.json"
    write_json(path, recipe)
    return path, recipe


def run_cli(work, name, *args, failure=None):
    result = subprocess.run(
        [sys.executable, "-B", str(RUNNER), *map(str, args)],
        cwd=work, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        env=dict(os.environ, VK_LAYER_SETTINGS_PATH=str(work), VK_LOADER_DEBUG="layer"),
        encoding="utf-8", errors="replace", timeout=150,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
    )
    log = work / f"{name}.log"
    log.write_text(result.stdout, encoding="utf-8")
    if failure is None:
        assert result.returncode == 0, f"{log}: {result.stdout}"
    else:
        assert result.returncode != 0 and failure.casefold() in result.stdout.casefold(), (
            log, failure, result.stdout)
    return result.stdout


def plan(work, name, recipe):
    document = json.loads(run_cli(work, name, "plan", recipe))
    assert (document["schema"], document["version"]) == ("container.sensor-capture-plan", 1), document
    rows = document["samples"]
    samples = {row["sampleId"]: row for row in rows}
    assert len(rows) == len(samples), rows
    return samples


def expected_seed(domain, seed, label):
    material = b"container.sensor-capture-recipe.v1\0" + domain + b"\0" + seed.to_bytes(8, "big")
    digest = hashlib.sha256(material + label.encode("ascii")).digest()
    return int.from_bytes(digest[:8], "big")


def verify_noise_plan(work, recipe, contents, baseline):
    noisy = deepcopy(contents)
    ranges = {"depthNoise": {"stdDevMeters": [0.001, 0.002], "dropoutProbability": [0.05, 0.1]},
              "rgbNoise": {"stdDevLinear": [0.01, 0.02]}}
    noisy["camera"].update(ranges)
    write_json(recipe, noisy)
    samples = plan(work, "noisy-plan", recipe)
    assert samples.keys() == baseline.keys()
    for sample_id, sample in samples.items():
        assert sample["sampleSeed"] == baseline[sample_id]["sampleSeed"], sample
        assert sample["channels"] == [*baseline[sample_id]["channels"], "GroundTruthZ"], sample
        for component, fields in ranges.items():
            noise = sample["camera"][component]
            assert noise["seed"] == expected_seed(b"noise", int(sample["sampleSeed"]), component), noise
            for field, (lower, upper) in fields.items():
                assert lower <= noise[field] <= upper, noise
        assert sample["camera"]["depthNoise"]["seed"] != sample["camera"]["rgbNoise"]["seed"], sample

    noisy["camera"]["depthNoise"]["dropoutProbability"] = [0, 1.1]
    write_json(recipe, noisy)
    run_cli(work, "invalid-dropout", "validate", recipe, failure="dropoutProbability")


def verify_cpu(work):
    recipe, contents = stage_recipe(work / "recipe", multiple_sources=True)
    run_cli(work, "validate", "validate", recipe)
    baseline = plan(work, "plan", recipe)
    assert set(baseline) == {"part:0", "part:1", "adjacent:0", "separate:0"}, baseline
    for sample_id, row in baseline.items():
        assert row["sampleSeed"] == str(expected_seed(b"sample", 123, sample_id)), row
        assert row["recipe"]["version"] == 1 and row["recipe"]["sha256"] == fingerprint(recipe)["sha256"], row
        assert row["classMap"] == {"path": "classes.json", **fingerprint(recipe.parent / "classes.json")}, row
        assert row["source"]["id"] == sample_id.split(":")[0], row
        group, split = ("separate", "val") if sample_id == "separate:0" else ("assembly", "train")
        assert (row["source"]["group"], row["split"]) == (group, split), row
    assert len({row["sampleSeed"] for row in baseline.values()}) == len(baseline)
    part = baseline["part:0"]["source"]
    assert part["asset"] == {"path": "assets/assembly.gltf",
                             **fingerprint(recipe.parent / "assets/assembly.gltf")}, part
    assert part["dependencies"] == [{"path": "assembly.bin",
                                     **fingerprint(recipe.parent / "assets/assembly.bin")}], part

    # A copied recipe can resolve its original assets from an unrelated working directory.
    relocated = work / "another directory" / "moved recipe"
    shutil.copytree(recipe.parent, relocated)
    assert plan(work, "relocated", relocated / recipe.name) == baseline

    reversed_recipe = relocated / "reordered.json"
    reordered = {**contents, "sources": list(reversed(contents["sources"]))}
    write_json(reversed_recipe, reordered)
    reversed_plan = plan(work, "reordered", reversed_recipe)
    for sample_id, row in baseline.items():
        alternate = reversed_plan[sample_id]
        assert alternate["recipe"]["sha256"] != row["recipe"]["sha256"], alternate
        assert {k: v for k, v in alternate.items() if k != "recipe"} == {
            k: v for k, v in row.items() if k != "recipe"}, alternate

    verify_noise_plan(work, relocated / "noise.json", contents, baseline)

    changed = deepcopy(contents)
    changed["camera"]["worldFromBase"]["xyz"][0] = [0.15, 0]
    invalid = relocated / "invalid.json"
    write_json(invalid, changed)
    output = work / "invalid capture"
    run_cli(work, "invalid-range", "capture-sample", invalid, "part:0",
            "--renderer", sys.executable, "--output", output, failure="worldFromBase.xyz")
    assert not output.exists(), output

    changed = deepcopy(contents)
    changed["units"]["length"] = "millimeters"
    write_json(invalid, changed)
    run_cli(work, "invalid-units", "validate", invalid, failure="units")

    changed = {**contents, "seed": str((1 << 64) - 1)}
    write_json(invalid, changed)
    maximum_seed = plan(work, "maximum-seed", invalid)
    assert set(maximum_seed) == set(baseline), maximum_seed
    assert all(row["sampleSeed"] != baseline[sample_id]["sampleSeed"]
               for sample_id, row in maximum_seed.items()), maximum_seed
    changed["seed"] = str(1 << 64)
    write_json(invalid, changed)
    run_cli(work, "overflow-seed", "validate", invalid, failure="seed")

    changed = deepcopy(contents)
    changed["sources"][1]["group"] = "different"
    changed["splits"]["different"] = "test"
    write_json(invalid, changed)
    run_cli(work, "group-leak", "validate", invalid, failure="group")

    changed = deepcopy(contents)
    poses = changed["sources"][0]["objectPoses"]
    poses.append({key: value for key, value in poses[0].items() if key != "nodeIndex"})
    write_json(invalid, changed)
    run_cli(work, "overlapping-poses", "validate", invalid, failure="objectPoses")

    dependency = relocated / "assets" / "assembly.bin"
    dependency.write_bytes(dependency.read_bytes()[:-1] + b"\0")
    run_cli(work, "stale-dependency", "validate", relocated / recipe.name, failure="labels.source.dependencies")


def verify_object_depth(planes, matrix, instance, forward_shift):
    intrinsics = INTRINSICS
    right, up, back, origin = matrix
    count = 0
    for row, ids in enumerate(planes["InstanceID"]):
        for column, instance_id in enumerate(ids):
            if instance_id != instance.ids[0]:
                continue
            horizontal = (column + 0.5 - intrinsics["cx"]) / intrinsics["fx"]
            vertical = (intrinsics["cy"] - row - 0.5) / intrinsics["fy"]
            ray_x = -back[0] + horizontal * right[0] + vertical * up[0]
            expected_depth = (instance.center[0] + forward_shift - origin[0]) / ray_x
            actual_depth = planes["Z"][row][column]
            assert math.isclose(actual_depth, expected_depth, abs_tol=0.001), (
                instance.name, (column, row), actual_depth, expected_depth)
            count += 1
    assert count > 50, (instance.name, count)


def native_capture(work, name, renderer, recipe, planned, output, prior_receipt=None):
    sample_id = planned["sampleId"]
    extra = ("--expect-receipt", prior_receipt) if prior_receipt else ()
    log = run_cli(work, name, "capture-sample", recipe, sample_id, "--renderer", renderer,
                  "--output", output, "--validation", *extra)
    assert 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in log, name
    assert 'Inserted device layer "VK_LAYER_KHRONOS_validation"' in log, name
    assert not validation_log_error(log), name
    frame = output / "frame-00000000.exr"
    dataset = json.loads((output / "dataset.json").read_bytes())
    metadata = json.loads(frame.with_suffix(".json").read_bytes())
    receipt = json.loads((output / "sample.json").read_bytes())
    assert (receipt["schema"], receipt["version"]) == ("container.sensor-capture-sample", 1), receipt
    assert {key: receipt[key] for key in planned} == planned, receipt
    assert set(receipt["renderer"]["build"]) == {"revision", "configuration", "compiler"}, receipt
    assert all(receipt["renderer"]["build"].values()), receipt
    assert receipt["renderer"]["build"] == dataset["build"], receipt
    for key, value in fingerprint(renderer).items():
        assert receipt["renderer"][key] == value, receipt
    names = ("dataset.json", "labels.json", frame.name, frame.with_suffix(".json").name)
    assert receipt["outputs"] == {name: fingerprint(output / name) for name in names}, receipt
    assert dataset["frameCount"] == 1 and dataset["sourceKind"] == "gltf", dataset
    assert dataset["splits"] == {planned["split"]: [0]}, dataset
    assert metadata["intrinsics"] == INTRINSICS and metadata["worldFrame"] == "REP-103 metres", metadata
    camera = planned["camera"]["worldFromBase"]
    expected_matrix = pose_matrix((camera["xyz"], camera["rpy"][2]))
    for actual, expected in zip(metadata["worldFromCamera"], expected_matrix, strict=True):
        assert all(math.isclose(a, e, abs_tol=1e-10)
                   for a, e in zip(actual, expected, strict=True)), metadata
    variant = planned["materialVariant"]
    assert dataset["materialVariantIndex"] == (None if variant == -1 else variant), dataset
    channels = {**CHANNELS, **dict.fromkeys(NORMAL_CHANNELS, 2)}
    planes = read_exr(frame, expected_channels=channels)
    assert {pixel for row in planes["ClassID"] for pixel in row} == {0, CASE_CLASS, CAP_CLASS}, frame
    assert all(math.isfinite(pixel) for channel in ("R", "G", "B", "Z")
               for row in planes[channel] for pixel in row), frame
    assert planes["Z"][0][0] == 0, frame
    background = tuple(planes[channel][0][0] for channel in "RGB")
    assert all(math.isclose(a, e, abs_tol=0.003)
               for a, e in zip(background, planned["background"], strict=True)), (frame, background)
    dominant = "B" if variant == 0 else "G"
    other = "G" if variant == 0 else "B"
    assert any(planes[dominant][row][column] - planes[other][row][column] > 0.5
               for row, ids in enumerate(planes["InstanceID"])
               for column, identifier in enumerate(ids) if identifier == 0 and planes["Z"][row][column] > 0), frame
    object_pose, = planned["objectPose"]["poses"]
    target = object_pose.get("nodeIndex")
    assert target in (None, 0), object_pose
    shift = object_pose["xyz"][0]
    verify_object_depth(planes, metadata["worldFromCamera"], FIRST, shift)
    verify_object_depth(planes, metadata["worldFromCamera"], SECOND, shift)
    verify_object_depth(planes, metadata["worldFromCamera"], PLAIN, shift if target is None else 0)
    return receipt, dataset, metadata, frame.read_bytes()


def verify_gpu(work, renderer):
    recipe, contents = stage_recipe(work / "recipe")
    planned = plan(work, "native-plan", recipe)
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    serial = {}
    serial_dirs = {}
    for position, (sample_id, sample) in enumerate(planned.items()):
        name = f"serial-{position}"
        serial_dirs[sample_id] = work / name
        serial[sample_id] = native_capture(work, name, renderer, recipe, sample, serial_dirs[sample_id])
    assert len({record[-1] for record in serial.values()}) == len(serial), "Distinct samples rendered identically"
    for position, (sample_id, sample) in enumerate(reversed(planned.items())):
        name = f"reordered-{position}"
        reordered = native_capture(work, name, renderer, recipe, sample, work / name)
        assert reordered == serial[sample_id], f"Capture changed when reordered for {sample_id}"
    relocated = work / "relocated recipe"
    shutil.copytree(recipe.parent, relocated)
    sample_id = "part:1"
    replay = native_capture(work, "replay", renderer, relocated / recipe.name, planned[sample_id],
                           work / "replay", prior_receipt=serial_dirs[sample_id] / "sample.json")
    assert replay == serial[sample_id], f"Single relocated replay changed {sample_id}"

    sys.path.insert(0, str(RUNNER.parent))
    from sensor_annotation_source import load_recorded_dataset

    annotated = load_recorded_dataset(work / "replay")
    assert [frame.split for frame in annotated.frames] == ["val"], annotated

    root_recipe = recipe.parent / "root-pose.json"
    contents["sources"][0]["sampleCount"] = 1
    contents["sources"][0]["objectPoses"] = [{"xyz": [[0.2, 0.2], [0, 0], [0, 0]], "rpy": [[0, 0]] * 3}]
    write_json(root_recipe, contents)
    whole_assembly = plan(work, "root-pose-plan", root_recipe)["part:0"]
    native_capture(work, "root-pose", renderer, root_recipe, whole_assembly, work / "root-pose")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    if args.renderer and os.environ.get("CONTAINER_RUN_GPU_SENSOR_CAMERA") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SENSOR_CAMERA=1 to run native recipe capture")
        return 77
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="capture-recipe-", dir=output))
    print(f"Capture recipe regression artifacts: {work}", flush=True)
    if args.renderer:
        verify_gpu(work, args.renderer.resolve())
    else:
        verify_cpu(work)
    return 0


if __name__ == "__main__":
    sys.exit(main())

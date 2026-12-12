"""Validate, plan and capture individual samples from a portable camera recipe."""

import argparse
from contextlib import nullcontext
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from render_queue import renderer_process_options
from sensor_capture_recipe import fingerprint, load_recipe
from vulkan_diagnostics import validation_environment, validation_failure


DATASET_FILES = ("labels.json", "frame-00000000.json", "frame-00000000.exr", "dataset.json")


def read_object(path):
    with path.open(encoding="utf-8") as stream:
        document = json.load(stream)
    if not isinstance(document, dict):
        raise ValueError(f"{path}: expected a JSON object")
    return document


def write_json(path, document):
    with path.open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(document, stream, ensure_ascii=False, allow_nan=False, indent=2)
        stream.write("\n")


def write_plan(recipe, stream):
    stream.write('{"schema":"container.sensor-capture-plan","version":1,"samples":[\n')
    separator = ""
    for sample_id in recipe.sample_ids():
        stream.write(separator)
        json.dump(recipe.sample(sample_id).receipt, stream, ensure_ascii=True, allow_nan=False)
        separator = ",\n"
    stream.write("\n]}\n")


def renderer_args(renderer, sample, staged_labels, camera, pose, output, validation, headless=False):
    arguments = [
        str(renderer), "--model", str(sample.asset_path), "--gltf-scene", str(sample.scene_index),
        "--import-scale", str(sample.meters_per_source_unit), "--gltf-variant", str(sample.material_variant),
        "--sensor-camera", str(camera), "--sensor-gltf-labels", str(staged_labels),
        "--sensor-output", str(output), "--render-technique", "deferred-raster", "--msaa", "1", "--no-taa",
        # Use the renderer's procedural environment so the sample has no implicit HDR file input.
        "--sky", "gradient", "--validation" if validation else "--no-validation",
    ]
    if headless:
        arguments.append("--sensor-headless")
    if sample.include_normals:
        arguments.append("--sensor-normals")
    if sample.object_pose_spec is not None:
        arguments.extend(("--sensor-gltf-object-pose", str(pose)))
    if sample.background is not None:
        arguments.extend(("--background-color", *map(str, sample.background)))
    lighting = sample.lighting
    if "direction" in lighting:
        x, y, z = lighting["direction"]
        arguments.extend(("--directional-direction", str(-y), str(z), str(-x)))
    if "color" in lighting:
        arguments.extend(("--directional-color", *map(str, lighting["color"])))
    if "intensity" in lighting:
        arguments.extend(("--directional-intensity", str(lighting["intensity"])))
    if "environmentIntensity" in lighting:
        arguments.extend(("--environment-intensity", str(lighting["environmentIntensity"])))
    return arguments


def verify_dataset(manifest, sample, headless=False):
    if (manifest.get("schema"), manifest.get("version"), manifest.get("sourceKind"),
            manifest.get("frameCount"), manifest.get("labels")) != (
                "container.sensor-camera-dataset", 2, "gltf", 1, "labels.json"):
        raise ValueError("renderer did not produce a one-frame glTF dataset")
    if manifest.get("captureTarget", "window") != ("offscreen" if headless else "window"):
        raise ValueError("rendered capture target differs from the requested target")
    sources = []
    for source in (manifest.get("sceneSource"), sample.scene_source):
        if not isinstance(source, dict) or not isinstance(source.get("dependencies"), list) or not all(
                isinstance(entry, dict) and isinstance(entry.get("path"), str) for entry in source["dependencies"]):
            raise ValueError("renderer dataset has an invalid scene source receipt")
        # The native filesystem's path order can differ from the portable recipe order.
        sources.append({**source, "dependencies": sorted(source["dependencies"], key=lambda entry: entry["path"])})
    if sources[0] != sources[1]:
        raise ValueError("rendered source fingerprints, scene index or units differ from the recipe")
    variant = None if sample.material_variant == -1 else sample.material_variant
    if ("materialVariantIndex" not in manifest or manifest["materialVariantIndex"] != variant or
            ("normals" in manifest) != sample.include_normals):
        raise ValueError("rendered material variant or normals differ from the recipe")
    build = manifest.get("build")
    if not isinstance(build, dict) or not all(isinstance(build.get(key), str) and build[key]
                                               for key in ("revision", "configuration", "compiler")):
        raise ValueError("dataset has no renderer build metadata; build the current VulkanSceneRenderer")
    return build


def sample_input_receipt(sample, headless=False):
    receipt = {"schema": "container.sensor-capture-sample", "version": 1, **sample.receipt}
    if headless:
        receipt["captureTarget"] = "offscreen"
    return receipt


def dataset_files(path, names):
    canonical = path.parent.resolve(strict=True) / path.name
    if path.is_symlink() or not path.is_dir() or path.resolve(strict=True) != canonical:
        raise ValueError(f"{path}: expected a real sample directory inside its parent")
    files = {entry.name: entry for entry in canonical.iterdir()}
    if files.keys() != set(names):
        raise ValueError(f"{path}: sample has missing or unexpected files")
    for name, file in files.items():
        if file.is_symlink() or not file.is_file() or file.resolve(strict=True) != canonical / name:
            raise ValueError(f"{file}: expected a regular file inside the sample")
    return files


def verify_published_sample(path, sample, executable, headless=False):
    """Verify every artifact and the complete receipt before reusing a committed sample."""
    files = dataset_files(path, (*DATASET_FILES, "sample.json"))
    receipt = read_object(files["sample.json"])
    inputs = {key: value for key, value in receipt.items() if key not in ("renderer", "outputs")}
    if inputs != sample_input_receipt(sample, headless):
        raise ValueError(f"{path}: published sample inputs differ from the recipe")
    manifest = read_object(files["dataset.json"])
    build = verify_dataset(manifest, sample, headless)
    if receipt.get("renderer") != {"build": build, **executable}:
        raise ValueError(f"{path}: published sample renderer differs from the current renderer")
    if manifest.get("splits") != {sample.receipt["split"]: [0]}:
        raise ValueError(f"{path}: published dataset split differs from the recipe")
    outputs = receipt.get("outputs")
    if not isinstance(outputs, dict) or outputs.keys() != set(DATASET_FILES):
        raise ValueError(f"{path}: published sample has an invalid output fingerprint table")
    for name in DATASET_FILES:
        if outputs[name] != fingerprint(files[name]):
            raise ValueError(f"{files[name]}: published output fingerprint does not match the receipt")
    return receipt


def run_renderer(arguments, renderer, validation, log=None):
    # Batch jobs already own a log. A validated single sample needs one too,
    # even when its caller inherits the renderer's console output.
    relay = validation and log is None
    if relay:
        destination = tempfile.NamedTemporaryFile(prefix="sensor-capture-", suffix=".log", delete=False)
        log = Path(destination.name)
    else:
        destination = log.open("wb") if log is not None else nullcontext()
    try:
        with destination as stream:
            result = subprocess.run(arguments, cwd=renderer.parent, stdout=stream,
                                    stderr=subprocess.STDOUT if stream is not None else None,
                                    env=validation_environment() if validation else None,
                                    check=False, **renderer_process_options())
    except OSError:
        if relay:
            log.unlink(missing_ok=True)
        raise
    error = f"renderer exited with status {result.returncode}" if result.returncode else None
    if validation:
        failure = validation_failure(log, require_layers=True)
        if failure:
            error = f"{error}\n{failure}" if error else failure
    if relay:
        if hasattr(sys.stdout, "buffer"):
            with log.open("rb") as records:
                shutil.copyfileobj(records, sys.stdout.buffer)
        else:
            with log.open(encoding="utf-8", errors="replace") as records:
                shutil.copyfileobj(records, sys.stdout)
        if error is not None:
            raise ValueError(f"{error}\nRenderer log: {log}")
        log.unlink()
    if error is None:
        return
    if log is not None:
        with log.open("rb") as records:
            records.seek(max(0, log.stat().st_size - 4096))
            tail = records.read(4096).decode("utf-8", "replace").strip()
        if tail and error not in tail:
            error = f"{error}\n{tail}"
    raise ValueError(error)


def publish_sample(staging, output):
    # Exclusive directory creation protects existing and concurrent captures. The receipt is the
    # completion marker and is installed only once the complete dataset is in place.
    output.mkdir()
    published = []
    try:
        for name in (*DATASET_FILES, "sample.json"):
            target = output / name
            (staging / name).rename(target)
            published.append(target)
    except OSError:
        for target in reversed(published):
            target.unlink()
        output.rmdir()
        raise


def stage_sample(sample, renderer, staging_dir, validation=False, executable=None, log=None,
                 expected_receipt=None, *, headless=False):
    """Render and verify one sample in the caller's private staging directory."""
    renderer = renderer.resolve(strict=True)
    actual_executable = fingerprint(renderer)
    if executable is not None and executable != actual_executable:
        raise ValueError("renderer executable changed before capture")
    executable = actual_executable
    receipt = sample_input_receipt(sample, headless)
    expected = read_object(expected_receipt) if expected_receipt is not None else None
    if expected is not None:
        expected_input = {key: value for key, value in expected.items() if key not in ("renderer", "outputs")}
        expected_renderer = expected.get("renderer")
        if (expected_input != receipt or not isinstance(expected_renderer, dict) or
                any(expected_renderer.get(key) != value for key, value in executable.items())):
            raise ValueError("replay receipt does not match the sampled inputs or renderer executable")
    work = staging_dir.resolve(strict=True)
    camera = work / "camera.json"
    pose = work / "object-pose.json"
    staged_labels = work / "input-labels.json"
    dataset = work / "dataset"
    write_json(camera, sample.camera_spec)
    if sample.object_pose_spec is not None:
        write_json(pose, sample.object_pose_spec)
    shutil.copyfile(sample.labels_path, staged_labels)
    label_receipt = sample.receipt["source"]["labels"]
    if fingerprint(staged_labels) != {"sha256": label_receipt["sha256"], "byteSize": label_receipt["byteSize"]}:
        raise ValueError("source label sidecar changed after recipe validation")
    arguments = renderer_args(renderer, sample, staged_labels, camera, pose, dataset, validation, headless)
    try:
        run_renderer(arguments, renderer, validation, log)
    except ValueError as error:
        raise ValueError(f"{sample.receipt['sampleId']}: {error}") from error
    files = dataset_files(dataset, DATASET_FILES)
    manifest_path = files["dataset.json"]
    manifest = read_object(manifest_path)
    build = verify_dataset(manifest, sample, headless)
    if fingerprint(renderer) != executable:
        raise ValueError("renderer executable changed during capture")
    # Keep the frame in its recipe split when opened by existing dataset readers.
    manifest["splits"] = {sample.receipt["split"]: [0]}
    manifest_path.unlink()
    write_json(manifest_path, manifest)
    receipt["renderer"] = {"build": build, **executable}
    receipt["outputs"] = {name: fingerprint(files[name]) for name in DATASET_FILES}
    if expected is not None and expected != receipt:
        raise ValueError("replay output or renderer build differs from the recorded sample")
    write_json(dataset / "sample.json", receipt)
    return receipt


def capture_sample(sample, renderer, output, validation=False, expected_receipt=None, *, headless=False):
    """Render a sampled job and publish it only after its provenance has been verified."""
    output = output.absolute()
    output = output.parent.resolve(strict=True) / output.name
    if output.exists() or output.is_symlink():
        raise FileExistsError(f"output directory already exists: {output}")
    with tempfile.TemporaryDirectory(prefix=".sensor-capture-", dir=output.parent) as directory:
        work = Path(directory)
        receipt = stage_sample(sample, renderer, work, validation, expected_receipt=expected_receipt, headless=headless)
        publish_sample(work / "dataset", output)
    return receipt


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("validate", help="validate the recipe and all referenced input files")
    commands.add_parser("plan", help="write sampled jobs as JSON to stdout")
    capture = commands.add_parser("capture-sample", help="render one stable sample ID into a new directory")
    for command in commands.choices.values():
        command.add_argument("recipe", type=Path)
    capture.add_argument("sample_id")
    capture.add_argument("--renderer", type=Path, required=True)
    capture.add_argument("--output", type=Path, required=True)
    capture.add_argument("--validation", action="store_true", help="enable Vulkan validation")
    capture.add_argument("--headless", action="store_true", help="capture without a window system or swapchain")
    capture.add_argument("--expect-receipt", type=Path, help="verify inputs and output bytes against a prior sample.json")
    args = parser.parse_args(argv)

    try:
        recipe = load_recipe(args.recipe)
        if args.command == "validate":
            print("Capture recipe is valid.")
        elif args.command == "plan":
            write_plan(recipe, sys.stdout)
        else:
            capture_sample(recipe.sample(args.sample_id), args.renderer, args.output,
                           args.validation, args.expect_receipt, headless=args.headless)
    except (OSError, ValueError) as error:
        print(f"Capture recipe: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

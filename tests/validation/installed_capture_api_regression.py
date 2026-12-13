"""Verify that relocated capture packages produce identical headless batches."""

import argparse
from contextlib import nullcontext
from copy import deepcopy
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from bim_sensor_camera_runtime_regression import INTRINSICS, read_exr, write_json
from gltf_sensor_camera_runtime_regression import (
    CAP_CLASS, CASE_CLASS, CHANNELS, FIRST, NORMAL_CHANNELS, PLAIN, SECOND, fingerprint,
)
from sensor_capture_batch_regression import FRAME, read_json, sample_log, sample_relative, verify_result
from sensor_capture_recipe_regression import stage_recipe


SAMPLES = ("part:0", "part:1")
PACKAGED_SAMPLES = ("assembly:0",)
SUFFIX = ".exe" if os.name == "nt" else ""
CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def isolated_environment():
    excluded = {
        "DISPLAY", "WAYLAND_DISPLAY", "MIR_SOCKET", "XAUTHORITY", "XDG_SESSION_TYPE",
        "CONTAINER_CAPTURE_CLI", "CONTAINER_CAPTURE_RENDERER", "CONTAINER_TRUSTED_METADATA", "CMAKE_PREFIX_PATH",
        "CMAKE_TOOLCHAIN_FILE", "CMAKE_PROJECT_TOP_LEVEL_INCLUDES", "CONTAINERCAPTURE_DIR",
        "CONTAINERCAPTURE_ROOT", "VCPKG_ROOT", "VCPKG_DEFAULT_TRIPLET", "VCPKG_DEFAULT_HOST_TRIPLET",
    }
    return {key: value for key, value in os.environ.items()
            if key.upper() not in excluded and not key.upper().startswith("PYTHON")}


def invoke(work, name, command, *, status=0, env=None, timeout=300):
    log = work / "logs" / name
    result = subprocess.run(
        list(map(str, command)), cwd=work / "foreign cwd",
        env=isolated_environment() if env is None else env, stdin=subprocess.DEVNULL,
        capture_output=True, encoding="utf-8", errors="replace", timeout=timeout,
        creationflags=CREATE_NO_WINDOW,
    )
    log.with_suffix(".stdout").write_text(result.stdout, encoding="utf-8")
    log.with_suffix(".stderr").write_text(result.stderr, encoding="utf-8")
    assert result.returncode == status, (log, result.returncode, result.stdout, result.stderr)
    return result


def find_only(root, filename):
    matches = [path for path in root.rglob(filename) if path.is_file()]
    assert len(matches) == 1, (root, filename, matches)
    return matches[0]


def install_package(work, cmake, build, config):
    original = work / "original install"
    invoke(work, "install", (cmake, "--install", build, "--config", config,
                             "--component", "Capture", "--prefix", original))
    installed = work / "relocated install"
    # Windows can briefly hold newly installed executables open after CMake exits.
    for attempt in range(10):
        try:
            original.rename(installed)
            break
        except PermissionError:
            if os.name != "nt" or attempt == 9:
                raise
            time.sleep(0.25)
    runtime = find_only(installed, f"ContainerCapture{SUFFIX}")
    renderer = find_only(installed, f"VulkanSceneRenderer{SUFFIX}")
    assert runtime.parent == renderer.parent, (runtime, renderer)
    assert any((renderer.parent / "spv_shaders").rglob("*.spv")), renderer
    assert (renderer.parent / "materials").is_dir(), renderer
    example = find_only(installed, "capture_example.py")
    assert find_only(installed, "__init__.py").parent.name == "container_capture", installed
    options = find_only(installed, "renderer_launch_options.json")
    assert options.read_bytes() == (Path(__file__).resolve().parents[2] / "tools" / options.name).read_bytes(), options

    # Keep the installed example intact. In its test copy, exercise a real
    # cancelBatch marker when resuming an already published final sample.
    source = shutil.copytree(example.parent, work / "SDK consumer source")
    main = source / "main.cpp"
    code = main.read_text(encoding="utf-8")
    stop = "    if (cancelAfter && progress.completed >= cancelAfter) cancel.request_stop();"
    assert code.count(stop) == 1, main
    main.write_text(code.replace(stop, """    if (cancelAfter && progress.completed >= cancelAfter) {
      if (mode == capture::RunMode::Resume && progress.state == "running" && progress.completed == progress.total) {
        if (!capture::cancelBatch(output)) throw std::runtime_error("Final cancellation marker was rejected");
      } else {
        cancel.request_stop();
      }
    }"""), encoding="utf-8")

    # MSBuild's file tracker can exceed MAX_PATH in nested CMake try-compile directories.
    build_directory = (tempfile.TemporaryDirectory(prefix="capture-build-") if os.name == "nt"
                       else nullcontext(work / "example build"))
    with build_directory as directory:
        consumer = Path(directory)
        configure = (cmake, "-S", source, "-B", consumer, f"-DCMAKE_PREFIX_PATH={installed}",
                     f"-DCMAKE_BUILD_TYPE={config}", f"-DCMAKE_TRY_COMPILE_CONFIGURATION={config}",
                     "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF",
                     "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF")
        invoke(work, "configure-example", configure)
        invoke(work, "build-example", (cmake, "--build", consumer, "--config", config))
        executable = find_only(consumer, f"capture_example{SUFFIX}")
        if os.name == "nt":
            executable = Path(shutil.copy2(executable, work / executable.name))
    clients = {
        "cli": (runtime,),
        "cpp": (executable,),
        "python": (sys.executable, "-I", "-B", example),
    }
    return clients, renderer


def expect_error(work, name, client, command, code, message, *, env=None):
    result = invoke(work, name, (*client, *command), status=1, env=env)
    if name.startswith("cpp-"):
        observed, separator, diagnostic = result.stderr.partition(" — ")
        assert separator, (name, result.stderr)
    else:
        error = json.loads(result.stderr)
        if name.startswith("cli-"):
            assert (error["schema"], error["version"]) == ("container.capture-api-error", 1), error
        observed, diagnostic = error["code"], error["message"]
    assert observed == code and message.casefold() in diagnostic.casefold(), (name, observed, diagnostic)


def verify_validation(work, clients, renderer, recipe, contents):
    bad_schema = recipe.parent / "new-schema.json"
    write_json(bad_schema, dict(contents, version=2))
    missing_asset = recipe.parent / "missing-asset.json"
    missing = deepcopy(contents)
    missing["sources"][0]["asset"] = "assets/nonexistent.gltf"
    write_json(missing_asset, missing)
    cases = (
        ("recipe-version", bad_schema, (), "incompatible-version", "version 1"),
        ("api-version", recipe, ("--api-version", "2"), "incompatible-version", "capture API"),
        ("missing-asset", missing_asset, (), "invalid-recipe", "nonexistent.gltf"),
    )
    batch = None
    for name, client in clients.items():
        validated = invoke(work, f"{name}-validate", (*client, "validate", recipe))
        manifest = json.loads(validated.stdout)
        assert (manifest["schema"], manifest["version"]) == ("container.sensor-capture-batch", 1), manifest
        assert manifest["sampleCount"] == len(SAMPLES) and manifest["captureTarget"] == "offscreen", manifest
        assert manifest["recipe"]["sha256"] == fingerprint(recipe)["sha256"], manifest
        assert manifest["renderer"]["executable"] == fingerprint(renderer), manifest
        assert manifest["renderer"]["shaderFiles"], manifest
        if batch is None:
            batch = manifest
        assert manifest == batch, name
        for case, path, extra, code, message in cases:
            log = f"{name}-{case}"
            output = work / log
            expect_error(work, log, client, ("run", path, "--output", output, *extra), code, message)
            assert not output.exists(), output
    large = recipe.parent / "large-recipe.json"
    large.write_bytes(recipe.read_bytes().ljust(16 * 1024 * 1024 + 1))
    expect_error(work, "cli-large-recipe-default", clients["cli"], ("validate", large),
                 "invalid-recipe", "--trusted-metadata")
    result = invoke(work, "cli-large-recipe-trusted", (*clients["cli"], "validate", large, "--trusted-metadata"))
    assert json.loads(result.stdout)["recipe"]["sha256"] == fingerprint(large)["sha256"]
    large.unlink()
    return batch


def checkpoint(work, log, client, output, states, state, completed, *, samples=SAMPLES):
    response = invoke(work, log, (*client, "inspect", output, "--samples"))
    report = json.loads(response.stdout)
    progress = report["progress"]
    assert report["batch"]["sampleCount"] == len(samples) and report["batch"]["captureTarget"] == "offscreen", report
    assert progress == read_json(output / "progress.json"), report
    assert (progress["schema"], progress["version"]) == ("container.sensor-capture-batch-progress", 1), progress
    assert (progress["state"], progress["completed"], progress["current"]) == (state, completed, None), progress
    assert report["cancelRequested"] is False, report
    assert [(row["id"], row["state"]) for row in report["samples"]] == list(zip(samples, states, strict=True)), report
    for row in report["samples"]:
        sample = row["id"]
        assert row["path"] == sample_relative(sample).as_posix(), row
        assert row["log"] == sample_log(output, sample).relative_to(output).as_posix(), row
        assert (output / row["path"]).is_dir() == (row["state"] == "complete"), row
    assert not [entry for entry in output.glob(".capture-*") if entry.name != ".capture-control.lock"], output
    assert not list(output.glob(".cancel-*")), output
    return progress


def run_capture(work, log, client, action, recipe, output, expected, *, status=0, extra=(), sample_count=len(SAMPLES)):
    result = invoke(work, log, (*client, action, recipe, "--output", output, *extra), status=status)
    events = [json.loads(line) for line in result.stdout.splitlines()]
    assert tuple(event["current"] for event in events if event["current"] is not None) == expected, events
    assert all(event["sampleCount"] == sample_count for event in events), events
    assert events[-1]["state"] == ("cancelled" if status == 130 else "complete"), events
    assert events[-1]["completed"] == (1 if status == 130 else sample_count), events


def capture_files(output):
    # Logs contain timings and temporary paths. Compare every published file, including the checkpoints.
    files = {path.relative_to(output).as_posix(): fingerprint(path)
             for path in (output / "samples").rglob("*") if path.is_file()}
    for key in ("batch.json", "progress.json"):
        files[key] = fingerprint(output / key)
    return files


def verify_progress_limits(work, cli, recipe, manifest):
    output = work / "checkpoint limits"
    output.mkdir()
    write_json(output / "batch.json", manifest)
    checkpoint_path = output / "progress.json"

    def encode(metadata):
        # Extra renderer metadata exercises parser limits without changing the progress schema.
        progress = {"schema": "container.sensor-capture-batch-progress", "version": 1,
                    "state": "cancelled", "completed": 1, "current": None, "diagnostic": None,
                    "rendererBuild": {"revision": "test", "configuration": "Release",
                                      "compiler": "test", "metadata": metadata}}
        return json.dumps(progress, separators=(",", ":")).encode("utf-8")

    def snapshot():
        return capture_files(output), {p.name: p.stat().st_mtime_ns for p in output.iterdir()}

    def inspect_ok(name, payload, *flags, env=None):
        before = snapshot()
        result = invoke(work, name, (*cli, "inspect", output, *flags), env=env)
        assert json.loads(result.stdout)["progress"] == json.loads(payload), name
        assert snapshot() == before, name

    # Equal keys in sibling objects are valid. Only the duplicate inside one object must fail.
    siblings = encode([{"id": 1}, {"id": 2}])
    padded = siblings.ljust(64 * 1024)
    # Two objects and one array (six delimiters), eleven keys and nine scalar values.
    values = [0] * (4096 - 26)
    nested = 0
    for _ in range(64 - 2):  # The root and rendererBuild already enclose metadata.
        nested = [nested]
    for case, payload in (("bytes", padded), ("events", encode(values)), ("depth", encode(nested))):
        checkpoint_path.write_bytes(payload)
        inspect_ok(f"cli-inspect-limit-{case}", payload)

    trusted_env = dict(isolated_environment(), CONTAINER_TRUSTED_METADATA="1")
    invalid = (
        ("bytes", padded + b" "),
        ("events", encode(values + [0])),
        ("depth", encode([nested])),
        ("duplicate", siblings.replace(b'"id":2', b'"id":1,"id":2')),
        ("nul", siblings + b"\0{}"),
        ("trailing", siblings + b"{}"),
    )
    # Resume must reject the first progress read before creating a control lock.
    # Omit the writer lock so a regression cannot launch a capture on this CPU-only path.
    for case, payload in invalid:
        checkpoint_path.write_bytes(payload)
        before = snapshot()
        for command in (("inspect", output), ("resume", recipe, "--output", output)):
            name = f"cli-{command[0]}-invalid-progress-{case}"
            expect_error(work, name, cli, command, "invalid-result", "progress.json")
            assert snapshot() == before, name
        if case in ("bytes", "events"):
            inspect_ok(f"cli-inspect-trusted-{case}", payload, env=trusted_env)
            if case == "bytes":
                inspect_ok("cli-inspect-trusted-flag", payload, "--trusted-metadata")
        else:
            name = f"cli-inspect-trusted-invalid-{case}"
            expect_error(work, name, cli, ("inspect", output), "invalid-result", "progress.json", env=trusted_env)
            assert snapshot() == before, name


def verify_completed(work, name, client, output, manifest, renderer):
    progress = checkpoint(work, f"{name}-complete", client, output, ("complete", "complete"), "complete", len(SAMPLES))
    assert progress["diagnostic"] is None, progress
    assert read_json(output / "batch.json") == manifest, output
    for sample, receipt in verify_result(output, SAMPLES, renderer):
        reopened = invoke(work, f"{name}-sample-{sample.split(':')[1]}", (*client, "sample", output, sample))
        assert json.loads(reopened.stdout) == receipt, (name, sample)
        assert (receipt["schema"], receipt["version"], receipt["captureTarget"]) == (
            "container.sensor-capture-sample", 1, "offscreen"), receipt
        directory = output / sample_relative(sample)
        dataset = read_json(directory / "dataset.json")
        labels = read_json(directory / "labels.json")
        frame = read_json(directory / Path(FRAME).with_suffix(".json"))
        assert (dataset["schema"], dataset["version"], dataset["sourceKind"], dataset["captureTarget"]) == (
            "container.sensor-camera-dataset", 2, "gltf", "offscreen"), dataset
        assert dataset["frameCount"] == 1 and dataset["splits"] == {receipt["split"]: [0]}, dataset
        assert dataset["build"] == progress["rendererBuild"] == receipt["renderer"]["build"], dataset
        assert (labels["schema"], labels["version"], labels["backgroundId"]) == (
            "container.gltf-sensor-labels", 1, 0), labels
        assert (frame["schema"], frame["version"], frame["intrinsics"]) == (
            "container.sensor-camera-frame", 2, INTRINSICS), frame
        planes = read_exr(directory / FRAME, expected_channels=CHANNELS | dict.fromkeys(NORMAL_CHANNELS, 2))
        assert {value for row in planes["ClassID"] for value in row} == {0, CAP_CLASS, CASE_CLASS}, directory
        assert {value for row in planes["InstanceID"] for value in row} == {
            0, FIRST.ids[0], SECOND.ids[0], PLAIN.ids[0]}, directory
        assert sample_log(output, sample).stat().st_size > 0, output
    files = capture_files(output)
    assert len(files) == 2 + len(SAMPLES) * 5, files
    assert len({digest["sha256"] for key, digest in files.items() if key.endswith(".exr")}) == len(SAMPLES), files
    write_json(work / f"{name}-published-files.json", files)
    return files


def verify_final_sample_cancel(work, clients, renderer):
    example = Path(__file__).resolve().parents[2] / "examples" / "dataset"
    recipe = shutil.copytree(example, work / "packaged recipe") / "capture.json"
    output = work / "one-sample cancelled batch"
    cli, sdk = clients["cli"], clients["cpp"]
    sample_id, = PACKAGED_SAMPLES
    run_capture(work, "final-sample-cancel", cli, "run", recipe, output, PACKAGED_SAMPLES,
                status=130, extra=("--cancel-after", "1"), sample_count=1)
    checkpoint(work, "final-sample-cancelled", cli, output, ("complete",), "cancelled", 1, samples=PACKAGED_SAMPLES)
    (_, receipt), = verify_result(output, PACKAGED_SAMPLES, renderer)
    reopened = invoke(work, "final-sample-receipt", (*cli, "sample", output, sample_id))
    assert json.loads(reopened.stdout) == receipt, output

    sample = output / sample_relative(sample_id)
    published = {entry: (entry.stat().st_mtime_ns, fingerprint(entry)) for entry in sample.iterdir()}
    # A fully committed cancelled batch can be resumed without another render.
    # Request a real marker from the SDK callback before its terminal checkpoint.
    run_capture(work, "final-sample-marker", sdk, "resume", recipe, output, (),
                status=130, extra=("--cancel-after", "1"), sample_count=1)
    checkpoint(work, "final-sample-marker-cancelled", cli, output, ("complete",), "cancelled", 1,
               samples=PACKAGED_SAMPLES)
    run_capture(work, "final-sample-resume", cli, "resume", recipe, output, (), sample_count=1)
    completed = checkpoint(work, "final-sample-resumed", cli, output, ("complete",), "complete", 1,
                           samples=PACKAGED_SAMPLES)
    expect_error(work, "cli-final-sample-cancel-completed", cli, ("cancel", output), "conflict", "batch is not running")
    assert checkpoint(work, "final-sample-after-rejected-cancel", cli, output, ("complete",), "complete", 1,
                      samples=PACKAGED_SAMPLES) == completed, output
    reopened = invoke(work, "final-sample-resumed-receipt", (*cli, "sample", output, sample_id))
    assert json.loads(reopened.stdout) == receipt, output
    assert published == {entry: (entry.stat().st_mtime_ns, fingerprint(entry)) for entry in sample.iterdir()}, output

    # Simulate the durable state after a process died between publishing the
    # final sample and recording that publication in its checkpoint.
    interrupted = shutil.copytree(output, work / "interrupted final sample")
    predecessor = "1" * 32
    write_json(interrupted / "progress.json", {
        **completed, "state": "running", "completed": 0, "current": sample_id,
        "rendererBuild": None, "runToken": predecessor,
    })
    (interrupted / f".cancel-{predecessor}").touch(exist_ok=False)
    dead = invoke(work, "interrupted-final-sample", (*cli, "inspect", interrupted, "--samples"))
    assert json.loads(dead.stdout)["progress"]["state"] == "interrupted", interrupted
    expect_error(work, "cancel-abandoned-final-sample", cli, ("cancel", interrupted), "conflict", "batch is not running")
    run_capture(work, "cancel-recovered-final-sample", sdk, "resume", recipe, interrupted, (),
                status=130, extra=("--cancel-after", "1"), sample_count=1)
    checkpoint(work, "recovered-final-sample-cancelled", cli, interrupted, ("complete",), "cancelled", 1,
               samples=PACKAGED_SAMPLES)
    run_capture(work, "resume-recovered-final-sample", cli, "resume", recipe, interrupted, (), sample_count=1)
    checkpoint(work, "recovered-final-sample-complete", cli, interrupted, ("complete",), "complete", 1,
               samples=PACKAGED_SAMPLES)
    recovered = interrupted / sample_relative(sample_id)
    assert {sample / entry.name: (entry.stat().st_mtime_ns, fingerprint(entry)) for entry in recovered.iterdir()} == published
    control = interrupted / ".capture-control.lock"
    control.unlink()
    run_capture(work, "verify-completed-legacy-batch", cli, "resume", recipe, interrupted, (), sample_count=1)
    assert not control.exists(), interrupted


def verify_gpu(work, clients, renderer, recipe, manifest):
    verify_final_sample_cancel(work, clients, renderer)
    baseline = work / "baseline batch"
    run_capture(work, "baseline-run", clients["cli"], "run", recipe, baseline, SAMPLES)
    expected = verify_completed(work, "baseline", clients["cli"], baseline, manifest, renderer)
    moved = shutil.copytree(recipe.parent, work / "moved recipe") / recipe.name
    tampered = shutil.copytree(baseline, work / "tampered batch")
    frame = tampered / sample_relative(SAMPLES[0]) / FRAME
    payload = bytearray(frame.read_bytes())
    payload[-1] ^= 1
    frame.write_bytes(payload)

    no_icd = isolated_environment()
    absent = str(work / "nonexistent-icd.json")
    no_icd.update(VK_DRIVER_FILES=absent, VK_ICD_FILENAMES=absent)
    no_icd.pop("VK_ADD_DRIVER_FILES", None)
    for name, client in clients.items():
        print(f"Checking {name} installed capture, cancellation and resume", flush=True)
        output = work / f"{name} resumed batch"
        run_capture(work, f"{name}-cancel", client, "run", recipe, output, SAMPLES[:1],
                    status=130, extra=("--cancel-after", "1"))
        checkpoint(work, f"{name}-cancelled", client, output, ("complete", "pending"), "cancelled", 1)
        expect_error(work, f"{name}-pending-sample", client, ("sample", output, SAMPLES[1]),
                     "invalid-result", "not committed")
        first = output / sample_relative(SAMPLES[0]) / "sample.json"
        saved = first.stat().st_mtime_ns, fingerprint(first)
        run_capture(work, f"{name}-resume", client, "resume", moved, output, SAMPLES[1:])
        assert saved == (first.stat().st_mtime_ns, fingerprint(first)), first
        assert verify_completed(work, name, client, output, manifest, renderer) == expected, name
        expect_error(work, f"{name}-tampered-sample", client, ("sample", tampered, SAMPLES[0]),
                     "invalid-result", "fingerprint mismatch")

        missing = work / f"{name} missing Vulkan ICD"
        expect_error(work, f"{name}-missing-icd", client, ("run", recipe, "--output", missing),
                     "unavailable-runtime", "renderer exited", env=no_icd)
        failed = checkpoint(work, f"{name}-failed", client, missing, ("failed", "pending"), "failed", 0)
        diagnostic = failed["diagnostic"]
        assert diagnostic["sampleId"] == SAMPLES[0], failed
        log = sample_log(missing, SAMPLES[0])
        assert diagnostic["log"] == log.relative_to(missing).as_posix() and log.stat().st_size > 0, failed
        assert not list(missing.rglob(FRAME)), missing


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cmake", default="cmake", help="CMake executable")
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--config", default="Release")
    parser.add_argument("--output", required=True, type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--cpu-only", action="store_true", help="skip the headless Vulkan capture checks")
    mode.add_argument("--gpu", action="store_true", help="run the headless Vulkan capture checks")
    mode.add_argument("--require-gpu-env", action="store_true", help="skip the entire test unless Vulkan is opted in")
    mode.add_argument("--final-cancel-only", action="store_true", help="run only the installed final sample cancellation check")
    args = parser.parse_args()
    enabled = os.environ.get("CONTAINER_RUN_GPU_SENSOR_CAMERA_HEADLESS") == "1"
    if args.require_gpu_env and not enabled:
        print("Skipped installed Vulkan regression. Set CONTAINER_RUN_GPU_SENSOR_CAMERA_HEADLESS=1.")
        return 77
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="capture-", dir=root))
    (work / "foreign cwd").mkdir()
    (work / "logs").mkdir()
    print(f"Installed capture API regression artifacts: {work}", flush=True)
    clients, renderer = install_package(work, args.cmake, args.build_dir.resolve(), args.config)
    if args.final_cancel_only:
        verify_final_sample_cancel(work, clients, renderer)
        return 0
    recipe, contents = stage_recipe(work / "fixture recipe")
    manifest = verify_validation(work, clients, renderer, recipe, contents)
    verify_progress_limits(work, clients["cli"], recipe, manifest)
    if not args.cpu_only and (args.gpu or enabled):
        verify_gpu(work, clients, renderer, recipe, manifest)
    else:
        print("Skipped Vulkan capture checks. Set CONTAINER_RUN_GPU_SENSOR_CAMERA_HEADLESS=1 or pass --gpu.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

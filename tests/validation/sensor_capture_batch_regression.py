"""Exercise batch interruption, writer exclusion and reproducible publication."""

import argparse
from contextlib import contextmanager
import errno
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import threading
from types import SimpleNamespace
from unittest.mock import patch

from bim_sensor_camera_runtime_regression import read_exr, write_json
from display_capture_test_support import validation_log_error
from gltf_sensor_camera_runtime_regression import CAP_CLASS, CASE_CLASS, CHANNELS, NORMAL_CHANNELS, fingerprint
from sensor_capture_recipe_regression import stage_recipe


HERE = Path(__file__).resolve()
TOOLS = HERE.parents[2] / "tools"
BATCH_CLI = TOOLS / "run_sensor_capture_batch.py"
FRAME = "frame-00000000.exr"
BUILD = {"revision": "cpu-fixture", "configuration": "test", "compiler": "none"}
CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
TIMEOUT = 180


def read_json(path):
    return json.loads(path.read_bytes())


def sample_relative(sample_id):
    source, index = sample_id.split(":")
    return Path("samples") / f"source-{source}" / f"{int(index):08d}"


def sample_log(output, sample_id):
    return output / "logs" / sample_relative(sample_id).relative_to("samples").with_suffix(".log")


def command(args, worker=None, gate=None):
    entry = [HERE, "--worker", worker, gate or "-"] if worker else [BATCH_CLI]
    return [sys.executable, "-B", *map(str, (*entry, *args))]


def environment(work):
    return dict(os.environ, VK_LAYER_SETTINGS_PATH=str(work), VK_LOADER_DEBUG="layer")


def invoke(work, name, *args, worker=None, code=0, error=None):
    result = subprocess.run(command(args, worker), cwd=work, env=environment(work),
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, encoding="utf-8",
                            errors="replace", timeout=TIMEOUT, creationflags=CREATE_NO_WINDOW)
    stdout, stderr = work / f"{name}.stdout", work / f"{name}.stderr"
    stdout.write_text(result.stdout, encoding="utf-8")
    stderr.write_text(result.stderr, encoding="utf-8")
    assert result.returncode == code, (result.returncode, stdout, stderr, result.stdout, result.stderr)
    if error:
        assert error.casefold() in (result.stdout + result.stderr).casefold(), (error, stdout, stderr)
    return result.stdout


@contextmanager
def launch_gated(work, name, worker, *args):
    gate = work / name
    with (work / f"{name}.stdout").open("wb") as stdout, (work / f"{name}.stderr").open("wb") as stderr:
        process = subprocess.Popen(command(args, worker, gate), cwd=work, env=environment(work),
                                   stdout=stdout, stderr=stderr, creationflags=CREATE_NO_WINDOW)
        try:
            end = time.monotonic() + TIMEOUT
            while not gate.with_suffix(".entered").exists():
                assert process.poll() is None, ("Worker exited before the write gate", name, process.returncode)
                assert time.monotonic() < end, ("Write gate timed out", name)
                time.sleep(0.025)
            yield process, gate
        finally:
            gate.with_suffix(".release").touch(exist_ok=True)
            try:
                process.wait(timeout=TIMEOUT)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                raise


def hold_writer(gate, staged_file):
    entering = gate.with_suffix(".entering")
    entering.write_text(str(staged_file), encoding="utf-8")
    entering.rename(gate.with_suffix(".entered"))
    expires = time.monotonic() + TIMEOUT
    while not gate.with_suffix(".release").exists():
        if time.monotonic() >= expires:
            raise TimeoutError("Test did not release the writer gate")
        time.sleep(0.025)


def fake_renderer(gate):
    invocation = 0

    def render(arguments, **options):
        nonlocal invocation
        invocation += 1
        dataset = Path(arguments[arguments.index("--sensor-output") + 1])
        staged_labels = Path(arguments[arguments.index("--sensor-gltf-labels") + 1])
        camera = Path(arguments[arguments.index("--sensor-camera") + 1])
        variant = int(arguments[arguments.index("--gltf-variant") + 1])
        dataset.mkdir()
        # Keep a real, incomplete file open during cancellation. Only the renderer is simulated.
        with (dataset / FRAME).open("xb") as frame:
            frame.write(b"\x76\x2f\x31\x01")
            frame.flush()
            if gate and invocation == 2:
                hold_writer(gate, dataset / FRAME)
            frame.write(camera.read_bytes())
        shutil.copyfile(staged_labels, dataset / "labels.json")
        write_json(dataset / "frame-00000000.json", {"camera": read_json(camera)})
        manifest = {"schema": "container.sensor-camera-dataset", "version": 2, "sourceKind": "gltf",
                    "frameCount": 1, "labels": "labels.json", "build": BUILD,
                    "sceneSource": read_json(staged_labels)["source"],
                    "materialVariantIndex": None if variant == -1 else variant}
        if "--sensor-normals" in arguments:
            manifest["normals"] = {}
        write_json(dataset / "dataset.json", manifest)
        stream = options.get("stdout")
        if hasattr(stream, "write"):
            stream.write(b"CPU fixture renderer completed\n")
        return SimpleNamespace(returncode=0)

    return render


def publish_fault(original, mode):
    def rename(source, destination, *args, **kwargs):
        target = Path(destination)
        if target.parts[-3:] == ("samples", "source-part", "00000000") and Path(source).is_dir():
            rename.attempts += 1
            if mode == "disk-full":
                raise OSError(errno.ENOSPC, "Injected disk full while publishing sample")
            if mode == "sharing" and rename.attempts == 1:
                raise OSError(errno.EACCES, "Injected transient sharing error", str(source), 5)
            if mode == "crash":
                original(source, destination, *args, **kwargs)
                os._exit(73)  # Die after the complete directory is visible, before progress advances.
        return original(source, destination, *args, **kwargs)

    rename.attempts = 0
    return rename


def worker_main(mode, gate, args):
    # Keep fault injection out of the production CLI. This process owns the real batch lock.
    sys.path.insert(0, str(TOOLS))
    import run_sensor_capture_batch as batch
    import run_sensor_capture_recipe as recipe_runner

    if mode == "resume-reconcile-gate":
        from sensor_capture_batch_state import BatchState
        reconcile = BatchState.reconcile
        render = fake_renderer(None)

        def record_render(*arguments, **options):
            gate.with_suffix(".rendered").touch()
            return render(*arguments, **options)

        def delayed_reconcile(owner, recipe):
            hold_writer(gate, owner.root / "progress.json")
            return reconcile(owner, recipe)

        with patch.object(recipe_runner.subprocess, "run", side_effect=record_render), \
                patch.object(BatchState, "reconcile", new=delayed_reconcile):
            return batch.main(args)
    if mode == "must-not-render":
        with patch.object(recipe_runner.subprocess, "run", side_effect=AssertionError("Resume rendered a committed sample")):
            return batch.main(args)
    if mode in ("final-marker", "final-signal"):
        from sensor_capture_batch_state import request_cancel
        report = batch.report_progress

        def cancel_final(committed):
            report(committed)
            if committed.progress["state"] == "running" and committed.progress["completed"] == committed.manifest["sampleCount"]:
                if mode == "final-marker":
                    assert request_cancel(committed.root), "The final committed checkpoint refused cancellation"
                else:
                    signal.raise_signal(signal.SIGINT)

        with patch.object(recipe_runner.subprocess, "run", side_effect=fake_renderer(None)), \
                patch.object(batch, "report_progress", side_effect=cancel_final):
            return batch.main(args)

    if mode == "native-gate":
        stage_sample = batch.stage_sample

        def pause_after_capture(sample, renderer, staging_dir, **options):
            receipt = stage_sample(sample, renderer, staging_dir, **options)
            if sample.receipt["sampleId"] == "part:1":
                hold_writer(gate, staging_dir / "dataset" / FRAME)
            return receipt

        with patch.object(batch, "stage_sample", side_effect=pause_after_capture):
            return batch.main(args)
    with patch.object(recipe_runner.subprocess, "run", side_effect=fake_renderer(gate)):
        if mode in ("disk-full", "crash", "sharing"):
            fault = publish_fault(os.rename, mode)
            with patch.object(os, "rename", side_effect=fault):
                result = batch.main(args)
            if mode == "sharing":
                assert fault.attempts >= 2, "The Windows sharing failure did not exercise a retry"
            return result
        return batch.main(args)


def batch_args(action, recipe, renderer, output, validation=False):
    options = ("--validation",) if validation else ()
    return action, recipe, "--renderer", renderer, "--output", output, *options


def inspect(work, name, output):
    return json.loads(invoke(work, name, "inspect", output, "--samples"))


def verify_result(output, ordered_ids, renderer):
    receipts = []
    executable = fingerprint(renderer)
    assert len(list((output / "samples").glob("*/*/sample.json"))) == len(ordered_ids), output
    for sample_id in ordered_ids:
        path = output / sample_relative(sample_id)
        receipt = read_json(path / "sample.json")
        assert receipt["sampleId"] == sample_id, receipt
        assert all(receipt["renderer"][key] == value for key, value in executable.items()), receipt
        expected_files = {"labels.json", "dataset.json", "frame-00000000.json", FRAME}
        assert {file.name for file in path.iterdir()} == {"sample.json", *expected_files}, path
        assert receipt["outputs"] == {name: fingerprint(path / name) for name in expected_files}, receipt
        receipts.append((sample_id, receipt))
    return receipts


def verify_cancel_and_resume(work, recipe, renderer, ordered_ids, native=False):
    baseline, interrupted = work / "baseline", work / "interrupted"
    fake = None if native else "cpu"
    first, active, *pending = ordered_ids
    baseline_output = invoke(work, "baseline", *batch_args("run", recipe, renderer, baseline, native), worker=fake)
    events = [json.loads(line) for line in baseline_output.splitlines() if line.strip()]
    assert [event["current"] for event in events if event["state"] == "running" and event["current"]] == list(ordered_ids), events
    assert (events[-1]["state"], events[-1]["completed"]) == ("complete", len(ordered_ids)), events[-1]

    with launch_gated(work, "writer", "native-gate" if native else "cpu-gate",
                      *batch_args("run", recipe, renderer, interrupted, native)) as (child, gate):
        file = Path(gate.with_suffix(".entered").read_text(encoding="utf-8"))
        assert file.is_file() and file.is_relative_to(interrupted), file
        if not native:
            assert file.stat().st_size == 4, file
        status = inspect(work, "active-status", interrupted)
        progress = status["progress"]
        assert (progress["state"], progress["completed"], progress["current"]) == ("running", 1, active), status
        assert status["cancelRequested"] is False, status
        first_receipt = interrupted / sample_relative(first) / "sample.json"
        first_mtime = first_receipt.stat().st_mtime_ns
        assert not (interrupted / sample_relative(active)).exists(), interrupted
        assert all(not (interrupted / sample_relative(item)).exists() for item in pending), interrupted
        invoke(work, "duplicate-run", *batch_args("run", recipe, renderer, interrupted, native), worker=fake, code=1,
               error="exists")
        invoke(work, "conflicting-writer", *batch_args("resume", recipe, renderer, interrupted, native),
               worker=fake, code=1, error="another process")
        assert child.poll() is None, child.returncode
        invoke(work, "cancel", "cancel", interrupted)
        assert inspect(work, "cancel-pending", interrupted)["cancelRequested"] is True

    assert child.returncode == 130, (child.returncode, work / "writer.stderr")
    status = inspect(work, "cancelled", interrupted)
    assert (status["progress"]["state"], status["progress"]["completed"]) == ("cancelled", 2), status
    assert [row["id"] for row in status["samples"]] == list(ordered_ids), status
    states = ["complete"] * 2 + ["pending"] * len(pending)
    assert [row["state"] for row in status["samples"]] == states, status
    for row in status["samples"]:
        assert row["path"] == sample_relative(row["id"]).as_posix(), row
        assert row["log"] == sample_log(interrupted, row["id"]).relative_to(interrupted).as_posix(), row
    assert (interrupted / sample_relative(active) / "sample.json").is_file(), interrupted
    assert all(not (interrupted / sample_relative(item)).exists() for item in pending), status

    if not native:
        verify_incompatible_resume(work, interrupted, recipe, renderer, first)
    moved = shutil.copytree(recipe.parent, work / "relocated recipe") / recipe.name
    invoke(work, "resume", *batch_args("resume", moved, renderer, interrupted, native), worker=fake)
    assert first_receipt.stat().st_mtime_ns == first_mtime, first_receipt
    result = verify_result(interrupted, ordered_ids, renderer)
    assert result == verify_result(baseline, ordered_ids, renderer), "Resumed batch disagrees with uninterrupted batch"
    for name in ("batch.json", "progress.json"):
        assert (interrupted / name).read_bytes() == (baseline / name).read_bytes(), name
    if native:
        for sample_id in ordered_ids:
            sample = interrupted / sample_relative(sample_id)
            pixels = read_exr(sample / FRAME, expected_channels={**CHANNELS, **dict.fromkeys(NORMAL_CHANNELS, 2)})
            classes = {value for row in pixels["ClassID"] for value in row}
            assert 0 in classes and classes & {CAP_CLASS, CASE_CLASS}, (sample_id, classes)
            log = sample_log(interrupted, sample_id).read_text(encoding="utf-8", errors="replace")
            assert 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in log, sample_id
            assert 'Inserted device layer "VK_LAYER_KHRONOS_validation"' in log, sample_id
            assert not validation_log_error(log), sample_id
    return baseline


def verify_incompatible_resume(work, output, recipe, renderer, first):
    saved = (output / "progress.json").read_bytes()
    alternative = work / "changed-renderer.exe"
    alternative.write_bytes(b"Different executable fingerprint")
    alternative.chmod(0o755)
    invoke(work, "changed-renderer", *batch_args("resume", recipe, alternative, output), worker="cpu", code=1,
           error="renderer")
    shaders = renderer.parent / "spv_shaders" / "fixture.spv"
    original = shaders.read_bytes()
    try:
        shaders.write_bytes(original + b"!")
        invoke(work, "changed-shader", *batch_args("resume", recipe, renderer, output), worker="cpu", code=1,
               error="renderer")
    finally:
        shaders.write_bytes(original)
    document = read_json(recipe)
    changed = recipe.with_name("changed.json")
    write_json(changed, {**document, "seed": "42"})
    invoke(work, "changed-recipe", *batch_args("resume", changed, renderer, output), worker="cpu", code=1,
           error="recipe")
    dependency = recipe.parent / "assets" / "assembly.bin"
    original = dependency.read_bytes()
    try:
        dependency.write_bytes(original + b"!")
        invoke(work, "changed-input", *batch_args("resume", recipe, renderer, output), worker="cpu", code=1,
               error=dependency.name)
    finally:
        dependency.write_bytes(original)
    frame = output / sample_relative(first) / FRAME
    original = frame.read_bytes()
    try:
        frame.write_bytes(original + b"!")
        invoke(work, "damaged-sample", *batch_args("resume", recipe, renderer, output), worker="cpu", code=1,
               error=FRAME)
    finally:
        frame.write_bytes(original)
    assert (output / "progress.json").read_bytes() == saved, output


def verify_disk_and_crash(work, recipe, renderer, ordered_ids, baseline):
    for mode in ("disk-full", "crash"):
        output = work / mode
        crash = mode == "crash"
        invoke(work, mode, *batch_args("run", recipe, renderer, output), worker=mode,
               code=73 if crash else 1, error=None if crash else "disk full")
        first, second = (output / sample_relative(sample_id) for sample_id in ordered_ids[:2])
        first_mtime = (first / "sample.json").stat().st_mtime_ns
        assert second.exists() == crash, output
        second_mtime = (second / "sample.json").stat().st_mtime_ns if crash else None
        progress = inspect(work, f"{mode}-inspect", output)["progress"]
        if not crash:
            assert (progress["state"], progress["completed"], progress["diagnostic"]["sampleId"]) == (
                "failed", 1, "part:0"), progress
        invoke(work, f"{mode}-resume", *batch_args("resume", recipe, renderer, output), worker="cpu")
        assert (first / "sample.json").stat().st_mtime_ns == first_mtime, first
        if crash:
            assert (second / "sample.json").stat().st_mtime_ns == second_mtime, second
        assert verify_result(output, ordered_ids, renderer) == verify_result(baseline, ordered_ids, renderer), mode
    if os.name == "nt":
        output = work / "sharing"
        invoke(work, "sharing", *batch_args("run", recipe, renderer, output), worker="sharing")
        assert verify_result(output, ordered_ids, renderer) == verify_result(baseline, ordered_ids, renderer), output


def verify_final_cancellation(work, renderer, original_recipe):
    recipe = shutil.copytree(original_recipe.parent, work / "final-recipe") / original_recipe.name
    document = read_json(recipe)
    document["sources"] = [source for source in document["sources"] if source["id"] == "part"]
    document["sources"][0]["sampleCount"] = 1
    group = document["sources"][0]["group"]
    document["splits"] = {group: document["splits"][group]}
    write_json(recipe, document)
    for mode in ("final-marker", "final-signal"):
        output = work / mode
        invoke(work, mode, *batch_args("run", recipe, renderer, output), worker=mode, code=130)
        status = inspect(work, f"{mode}-status", output)
        assert (status["progress"]["state"], status["progress"]["completed"],
                status["progress"]["current"], status["cancelRequested"]) == ("cancelled", 1, None, False), status
        assert status["samples"][0]["state"] == "complete", status
        before = verify_result(output, ("part:0",), renderer)
        sample = output / sample_relative("part:0")
        times = {path.name: path.stat().st_mtime_ns for path in sample.iterdir()}
        checkpoint = (output / "progress.json").read_bytes()
        assert not list(output.glob(".cancel-*")), output
        invoke(work, f"{mode}-late-cancel", "cancel", output, code=1, error="not running")
        assert (output / "progress.json").read_bytes() == checkpoint
        invoke(work, f"{mode}-resume", *batch_args("resume", recipe, renderer, output), worker="must-not-render")
        assert verify_result(output, ("part:0",), renderer) == before
        assert {path.name: path.stat().st_mtime_ns for path in sample.iterdir()} == times
        status = inspect(work, f"{mode}-resumed", output)
        assert (status["progress"]["state"], status["progress"]["completed"]) == ("complete", 1), status
        checkpoint = (output / "progress.json").read_bytes()
        invoke(work, f"{mode}-complete-late-cancel", "cancel", output, code=1, error="not running")
        assert (output / "progress.json").read_bytes() == checkpoint
        (output / ".capture-control.lock").unlink()
        invoke(work, f"{mode}-complete-resume", *batch_args("resume", recipe, renderer, output), worker="must-not-render")
        assert not (output / ".capture-control.lock").exists(), output
        assert (output / "progress.json").read_bytes() == checkpoint
    verify_cancel_control_race(work / "final-marker", recipe, renderer)


def verify_cancel_control_race(output, recipe_path, renderer):
    # Pause a request after it observed a running token but before it acquires
    # the short native-compatible control lock. Completion/restart must win.
    sys.path.insert(0, str(TOOLS))
    import run_sensor_capture_batch as runner
    import sensor_capture_batch_state as state
    from sensor_capture_recipe import load_recipe

    manifest = runner.batch_manifest(load_recipe(recipe_path), runner.RendererInputs(renderer))
    lock = state._control_lock
    for restart in (False, True):
        entered, release = threading.Event(), threading.Event()
        outcome, failures = [], []

        @contextmanager
        def gated(root):
            if threading.current_thread() is request:
                entered.set()
                if not release.wait(10):
                    raise TimeoutError("Cancellation control gate was not released")
            with lock(root):
                yield

        def cancel():
            try:
                outcome.append(state.request_cancel(output))
            except BaseException as error:
                failures.append(error)

        request = threading.Thread(target=cancel)
        with state.open_batch(output, manifest) as batch, patch.object(state, "_control_lock", side_effect=gated):
            batch.start()
            token = batch.progress["runToken"]
            request.start()
            try:
                assert entered.wait(10), "Cancellation never reached the control transition"
                batch.finish("complete")
                if restart:
                    batch.start()
                    assert batch.progress["runToken"] != token
            finally:
                release.set()
                request.join(10)
            assert not request.is_alive() and not failures, failures
            assert outcome == [False] and not list(output.glob(".cancel-*")), (restart, outcome)
            if restart:
                batch.finish("complete")


def verify_successor_cancellation(work, recipe, renderer):
    output = work / "successor-cancel"
    invoke(work, "abandoned-run", *batch_args("run", recipe, renderer, output), worker="crash", code=73)
    abandoned = read_json(output / "progress.json")
    assert (abandoned["state"], abandoned["completed"], abandoned["current"]) == ("running", 1, "part:0"), abandoned
    damaged = shutil.copytree(output, work / "successor-invalid-prefix")
    frame = damaged / sample_relative("adjacent:0") / FRAME
    frame.write_bytes(frame.read_bytes() + b"Damaged published prefix")
    old_marker = output / f".cancel-{abandoned['runToken']}"
    old_marker.touch()
    prefix = {str(path.relative_to(output)): fingerprint(path)
              for path in (output / "samples").rglob("*") if path.is_file()}
    with launch_gated(work, "successor-reconcile", "resume-reconcile-gate",
                      *batch_args("resume", recipe, renderer, output)) as (successor, gate):
        observed = read_json(output / "progress.json")
        assert observed["runToken"] != abandoned["runToken"] and not old_marker.exists(), observed
        assert (observed["state"], observed["completed"], observed["current"], observed["rendererBuild"]) == (
            "running", abandoned["completed"], None, abandoned["rendererBuild"]), observed
        cancellation = json.loads(invoke(work, "successor-cancel-request", "cancel", output))
        assert cancellation == {"cancelRequested": True}, cancellation
        marker = output / f".cancel-{observed['runToken']}"
        assert marker.is_file() and successor.poll() is None, (marker, successor.returncode)
        assert list(output.glob(".cancel-*")) == [marker], output
        pending = inspect(work, "successor-cancel-pending", output)
        assert pending["cancelRequested"], pending
    final = read_json(output / "progress.json")
    evidence = {"abandonedProgress": abandoned, "reconcileProgress": observed,
                "acknowledgedAgainstAbandonedToken": observed["runToken"] == abandoned["runToken"],
                "cancelResponse": cancellation, "pending": pending, "acknowledgedMarker": str(marker),
                "successorExitCode": successor.returncode, "finalProgress": final,
                "markerRemoved": not marker.exists(), "preservedPrefix": prefix,
                "renderedAfterClaim": gate.with_suffix(".rendered").exists(),
                "publishedSamples": sorted(str(path.relative_to(output))
                                           for path in (output / "samples").glob("*/*/sample.json"))}
    write_json(work / "successor-cancel-evidence.json", evidence)
    assert all(fingerprint(output / relative) == expected for relative, expected in prefix.items()), evidence
    assert successor.returncode == 130 and final["state"] == "cancelled", evidence
    assert final["completed"] == 2 and not list(output.glob(".cancel-*")), evidence
    assert not evidence["renderedAfterClaim"], evidence
    verify_result(output, ("adjacent:0", "part:0"), renderer)

    # Verification failure takes precedence over an acknowledged cancellation,
    # and a failed checkpoint can be inspected/retried without losing diagnostics.
    with launch_gated(work, "successor-failure-reconcile", "resume-reconcile-gate",
                      *batch_args("resume", recipe, renderer, damaged)) as (successor, gate):
        claimed = read_json(damaged / "progress.json")
        assert claimed["runToken"] != abandoned["runToken"], claimed
        invoke(work, "successor-failure-cancel", "cancel", damaged)
        assert (damaged / f".cancel-{claimed['runToken']}").is_file(), claimed
    failed = read_json(damaged / "progress.json")
    write_json(work / "successor-failure-evidence.json", {"claimedProgress": claimed, "finalProgress": failed,
                                                       "exitCode": successor.returncode})
    assert successor.returncode == 1 and failed["state"] == "failed", failed
    assert failed["completed"] == 1 and failed["current"] is None and "runToken" not in failed, failed
    assert FRAME in failed["diagnostic"]["message"] and failed["diagnostic"]["sampleId"] is None, failed
    assert not list(damaged.glob(".cancel-*")) and not gate.with_suffix(".rendered").exists(), damaged
    checkpoint = (damaged / "progress.json").read_bytes()
    invoke(work, "successor-failure-retry", *batch_args("resume", recipe, renderer, damaged),
           worker="must-not-render", code=1, error=FRAME)
    assert (damaged / "progress.json").read_bytes() == checkpoint, damaged


def verify_cpu(work, successor_only=False):
    recipe, sample_recipe = stage_recipe(work / "recipe", multiple_sources=True)
    renderer = work / "renderer" / "fixture.exe"
    shader = renderer.parent / "spv_shaders" / "fixture.spv"
    shader.parent.mkdir(parents=True)
    shader.write_bytes(b"Captured shader build input")
    renderer.write_bytes(b"Captured executable build input")
    renderer.chmod(0o755)
    manifest = json.loads(invoke(work, "validate", "validate", recipe, "--renderer", renderer))
    assert manifest["sampleCount"] == 4, manifest
    assert manifest["renderer"] == {"executable": fingerprint(renderer),
                                    "shaderFiles": [{"path": "spv_shaders/fixture.spv", **fingerprint(shader)}]}, manifest
    if successor_only:
        verify_successor_cancellation(work, recipe, renderer)
        return
    invalid = recipe.with_name("invalid.json")
    sample_recipe["camera"]["intrinsics"]["width"] = 0
    write_json(invalid, sample_recipe)
    output = work / "invalid-batch"
    invoke(work, "invalid", *batch_args("run", invalid, renderer, output), worker="cpu", code=1, error="width")
    assert not output.exists(), output
    ordered_ids = ("adjacent:0", "part:0", "part:1", "separate:0")
    baseline = verify_cancel_and_resume(work, recipe, renderer, ordered_ids)
    verify_disk_and_crash(work, recipe, renderer, ordered_ids, baseline)
    verify_final_cancellation(work, renderer, recipe)
    verify_successor_cancellation(work, recipe, renderer)


def verify_gpu(work, renderer):
    recipe, sample_recipe = stage_recipe(work / "recipe")
    sample_recipe["sources"][0]["sampleCount"] = 3
    write_json(recipe, sample_recipe)
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    verify_cancel_and_resume(work, recipe, renderer, ("part:0", "part:1", "part:2"), native=True)


def main():
    if sys.argv[1:2] == ["--worker"]:
        _, mode, gate, *args = sys.argv[1:]
        return worker_main(mode, None if gate == "-" else Path(gate), args)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--successor-cancel-only", action="store_true",
                        help="Check accepted cancellation while a crashed run's successor reconciles its prefix")
    args = parser.parse_args()
    if args.renderer and args.successor_cancel_only:
        parser.error("--successor-cancel-only uses the deterministic CPU renderer")
    if args.renderer and os.environ.get("CONTAINER_RUN_GPU_SENSOR_CAMERA") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SENSOR_CAMERA=1 to run native batch capture")
        return 77
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="capture-batch-", dir=output))
    print(f"Capture batch regression artifacts: {work}", flush=True)
    if args.renderer:
        verify_gpu(work, args.renderer.resolve())
    else:
        verify_cpu(work, args.successor_cancel_only)
    return 0


if __name__ == "__main__":
    sys.exit(main())

"""Run, inspect and resume a local dataset capture batch with one renderer in flight."""

import argparse
from contextlib import contextmanager
from itertools import islice
import json
import os
from pathlib import Path
import signal
import sys
import tempfile

from run_sensor_capture_recipe import stage_sample
from sensor_capture_batch_state import (cancellation_pending, log_path, open_batch,
                                        read_batch, request_cancel, sample_path)
from sensor_capture_recipe import fingerprint, load_recipe


class RendererInputs:
    """The executable and adjacent compiled shaders that a renderer invocation uses."""

    def __init__(self, path):
        self.path = path.resolve(strict=True)
        if not self.path.is_file() or not os.access(self.path, os.X_OK):
            raise ValueError(f"renderer must be an executable file: {self.path}")
        self._shader_dir = self.path.parent / "spv_shaders"
        paths, self._stamp = self._shader_snapshot()
        self.identity = {"executable": fingerprint(self.path), "shaderFiles": self._shader_receipts(paths)}
        if self._shader_snapshot()[1] != self._stamp:
            raise ValueError("renderer shader files changed while validating the batch")

    def _shader_snapshot(self):
        paths = sorted(self._shader_dir.glob("*.spv"), key=lambda path: path.name)
        stamp = []
        for path in paths:
            if not path.is_file():
                raise ValueError(f"compiled renderer shader must be a regular file: {path}")
            info = path.stat()
            stamp.append((path.name, info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns))
        return paths, stamp

    def _shader_receipts(self, paths):
        return [{"path": path.relative_to(self.path.parent).as_posix(), **fingerprint(path)} for path in paths]

    def check_shaders(self):
        paths, stamp = self._shader_snapshot()
        if stamp != self._stamp:
            if self._shader_receipts(paths) != self.identity["shaderFiles"] or self._shader_snapshot()[1] != stamp:
                raise ValueError("renderer shader files changed during capture")
            self._stamp = stamp


def batch_manifest(recipe, renderer, headless=False):
    manifest = {"schema": "container.sensor-capture-batch", "version": 1,
                **recipe.batch_inputs(), "renderer": renderer.identity}
    if headless:
        manifest["captureTarget"] = "offscreen"
    return manifest


@contextmanager
def cancel_on_signal():
    requested = False

    def cancel(*_):
        nonlocal requested
        requested = True

    signals = [signal.SIGINT, signal.SIGTERM]
    if hasattr(signal, "SIGBREAK"):
        signals.append(signal.SIGBREAK)
    previous = {number: signal.signal(number, cancel) for number in signals}
    try:
        yield lambda: requested
    finally:
        for number, handler in previous.items():
            signal.signal(number, handler)


def report_progress(batch):
    progress = {**batch.progress, "sampleCount": batch.manifest["sampleCount"]}
    progress.pop("runToken", None)
    sample_id = progress["current"]
    if sample_id is not None:
        progress["path"] = sample_path(batch.root, sample_id).relative_to(batch.root).as_posix()
        progress["log"] = log_path(batch.root, sample_id).relative_to(batch.root).as_posix()
    print(json.dumps(progress, ensure_ascii=True), flush=True)


def run_batch(recipe, renderer, output, create, validation, headless=False):
    manifest = batch_manifest(recipe, renderer, headless)
    with cancel_on_signal() as signalled, open_batch(output, manifest, create=create) as batch:
        sample_id = None
        log = None
        try:
            batch.reconcile(recipe)
            if batch.progress["state"] == "complete":
                report_progress(batch)
                return 0
            if batch.progress["state"] != "running":
                batch.start()
            report_progress(batch)
            for sample_id in islice(recipe.sample_ids(), batch.progress["completed"], None):
                if signalled() or batch.cancel_requested():
                    batch.finish("cancelled")
                    report_progress(batch)
                    return 130
                log = log_path(batch.root, sample_id)
                batch.start_sample(sample_id)
                report_progress(batch)
                log = batch.prepare_log(sample_id)
                renderer.check_shaders()
                # A force-terminated parent can leave a renderer writing to its private stage.
                # A new attempt uses a different directory and only reads published samples.
                with tempfile.TemporaryDirectory(prefix=".capture-", dir=batch.root) as directory:
                    stage = Path(directory)
                    receipt = stage_sample(recipe.sample(sample_id), renderer.path, stage,
                                           validation=validation, executable=renderer.identity["executable"],
                                           log=log, headless=headless)
                    renderer.check_shaders()
                    batch.publish_sample(stage / "dataset", sample_path(batch.root, sample_id), receipt)
                    batch.commit_sample(receipt)
                report_progress(batch)
                log = None
                sample_id = None
            batch.finish("complete", signalled=signalled)
        except (OSError, ValueError) as error:
            if batch.progress["state"] != "running":
                raise
            diagnostic = {"sampleId": sample_id, "message": str(error)[:4096],
                          "log": log.relative_to(batch.root).as_posix() if log and log.is_file() else None}
            try:
                batch.finish("failed", diagnostic=diagnostic)
                report_progress(batch)
            except (OSError, ValueError) as checkpoint_error:
                # Leave the last durable checkpoint available for resume, even if the disk is full.
                raise ValueError(f"{error}; could not write batch diagnostics: {checkpoint_error}") from error
            raise
        report_progress(batch)
    return 130 if batch.progress["state"] == "cancelled" else 0


def inspect_batch(output, include_samples, stream):
    output = output.resolve(strict=True)
    manifest, progress = read_batch(output)
    requested = cancellation_pending(output, progress)
    progress.pop("runToken", None)
    document = {
        "batch": {"sampleCount": manifest["sampleCount"], "sourceCount": len(manifest["sources"]),
                  "recipe": manifest["recipe"], "renderer": manifest["renderer"]["executable"],
                  "captureTarget": manifest.get("captureTarget", "window")},
        "progress": progress, "cancelRequested": requested,
    }
    if not include_samples:
        json.dump(document, stream, ensure_ascii=True)
        stream.write("\n")
        return
    # Stream individual statuses so inspection does not allocate one object per frame.
    stream.write(json.dumps(document, ensure_ascii=True)[:-1])
    stream.write(',"samples":[\n')
    completed = progress["completed"]
    current = progress["current"]
    failed = (progress["diagnostic"] or {}).get("sampleId") if progress["state"] == "failed" else None
    ordinal = 0
    for source in manifest["sources"]:
        for index in range(source["sampleCount"]):
            sample_id = f"{source['id']}:{index}"
            if ordinal < completed:
                state = "complete"
            elif sample_id == current:
                state = progress["state"]
            elif sample_id == failed:
                state = "failed"
            else:
                state = "pending"
            if ordinal:
                stream.write(",\n")
            json.dump({"id": sample_id, "state": state, "split": source["split"],
                       "path": sample_path(output, sample_id).relative_to(output).as_posix(),
                       "log": log_path(output, sample_id).relative_to(output).as_posix()}, stream, ensure_ascii=True)
            ordinal += 1
    stream.write("\n]}\n")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    validate = commands.add_parser("validate", help="check recipe and renderer inputs and print the batch manifest")
    run = commands.add_parser("run", help="create a new batch and start capturing samples")
    resume = commands.add_parser("resume", help="verify an existing batch and continue its remaining samples")
    inspect = commands.add_parser("inspect", help="read job status without changing the job")
    cancel = commands.add_parser("cancel", help="ask a running batch to drain the current capture and stop")
    for command in (validate, run, resume):
        command.add_argument("recipe", type=Path)
        command.add_argument("--renderer", type=Path, required=True)
        command.add_argument("--headless", action="store_true", help="capture without a window system or swapchain")
    for command in (run, resume):
        command.add_argument("--output", type=Path, required=True)
        command.add_argument("--validation", action="store_true", help="enable Vulkan validation for each capture")
    for command in (inspect, cancel):
        command.add_argument("output", type=Path)
    inspect.add_argument("--samples", action="store_true", help="include one row per sample in stable capture order")
    args = parser.parse_args(argv)

    try:
        if args.command == "inspect":
            inspect_batch(args.output, args.samples, sys.stdout)
            return 0
        if args.command == "cancel":
            if not request_cancel(args.output):
                raise ValueError("batch is not running")
            print(json.dumps({"cancelRequested": True}))
            return 0
        recipe = load_recipe(args.recipe)
        renderer = RendererInputs(args.renderer)
        if args.command == "validate":
            print(json.dumps(batch_manifest(recipe, renderer, args.headless), ensure_ascii=True))
            return 0
        return run_batch(recipe, renderer, args.output, args.command == "run", args.validation, args.headless)
    except (OSError, ValueError) as error:
        print(f"Capture batch: {error}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())

"""Persist a bounded sensor capture batch and its verified sample prefix."""

from contextlib import ExitStack, contextmanager, nullcontext
import errno
import json
import os
from pathlib import Path
import re
import stat
import tempfile
import time
import uuid

from render_queue import unique_fields
from run_sensor_capture_recipe import DATASET_FILES, verify_published_sample


BATCH_SCHEMA = "container.sensor-capture-batch"
PROGRESS_SCHEMA = "container.sensor-capture-batch-progress"
VERSION = 1
LOCK_NAME = ".capture.lock"
CONTROL_LOCK_NAME = ".capture-control.lock"
_SOURCE_ID = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}")
_SAMPLE_INDEX = re.compile(r"0|[1-9][0-9]{0,5}")
_DIRECTORY_INDEX = re.compile(r"[0-9]{8}")
_RUN_TOKEN = re.compile(r"[0-9a-f]{32}")
_STATES = ("ready", "running", "cancelled", "failed", "complete")


class BatchLocked(ValueError):
    """Another writer owns the job directory."""


def _sample_parts(sample_id):
    if not isinstance(sample_id, str):
        raise ValueError("sample ID must be a string")
    source, _, index = sample_id.partition(":")
    if not _SOURCE_ID.fullmatch(source) or not _SAMPLE_INDEX.fullmatch(index):
        raise ValueError(f"invalid sample ID: {sample_id!r}")
    return source, int(index)


def sample_path(root, sample_id):
    source, index = _sample_parts(sample_id)
    return Path(root) / "samples" / f"source-{source}" / f"{index:08d}"


def log_path(root, sample_id):
    source, index = _sample_parts(sample_id)
    return Path(root) / "logs" / f"source-{source}" / f"{index:08d}.log"


def _plain_path(path, directory):
    """Require an ordinary entry, including on Windows with directory junctions."""
    details = path.lstat()
    reparse = getattr(details, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0)
    correct = stat.S_ISDIR(details.st_mode) if directory else stat.S_ISREG(details.st_mode)
    if reparse or not correct:
        raise ValueError(f"expected an ordinary {'directory' if directory else 'file'}: {path}")


def _root_path(path):
    absolute = Path(path).absolute()
    return absolute.parent.resolve(strict=True) / absolute.name


def _read_json(path):
    _plain_path(path, directory=False)
    with path.open(encoding="utf-8") as stream:
        document = json.load(stream, object_pairs_hook=unique_fields)
    if not isinstance(document, dict):
        raise ValueError(f"expected a JSON object: {path}")
    return document


def _sync_directory(path):
    if os.name != "nt":
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


def _retry_windows_rename(rename, source, destination):
    for attempt in range(26):
        try:
            rename(source, destination)
            return
        except OSError as error:
            if os.name != "nt" or getattr(error, "winerror", None) not in (5, 32, 33) or attempt == 25:
                raise
            # Windows readers can briefly keep a snapshot or staged artifact open.
            time.sleep(0.02)


def _write_json(path, document):
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n", delete=False,
                                     dir=path.parent, prefix=f".{path.name}-", suffix=".tmp") as stream:
        temporary = Path(stream.name)
        try:
            json.dump(document, stream, ensure_ascii=False, indent=2, allow_nan=False)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
            stream.close()
            _retry_windows_rename(os.replace, temporary, path)
            _sync_directory(path.parent)
        finally:
            stream.close()
            temporary.unlink(missing_ok=True)


@contextmanager
def _writer_lock(root, create=False):
    path = root / LOCK_NAME
    if not create or os.path.lexists(path):
        _plain_path(path, directory=False)
    with path.open("a+b" if create else "rb") as lock:
        try:
            if os.name == "nt":
                import msvcrt

                lock.seek(0)
                msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl

                fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as error:
            if error.errno in (errno.EACCES, errno.EAGAIN, errno.EDEADLK):
                raise BatchLocked(f"another process is writing this batch: {root}") from error
            raise
        yield


@contextmanager
def _control_lock(root):
    """Serialize short transitions with native and Python v1 batch clients."""
    path = root / CONTROL_LOCK_NAME
    if os.path.lexists(path):
        _plain_path(path, directory=False)
    with path.open("a+b") as lock:
        _plain_path(path, directory=False)
        if os.name == "nt":
            import msvcrt

            # LK_LOCK has a ten-retry limit. Retry the exclusive byte-zero
            # operation ourselves so a native LockFileEx owner is truly waited
            # for, including when publication is delayed by a Windows reader.
            while True:
                try:
                    lock.seek(0)
                    msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
                    break
                except OSError as error:
                    if error.errno not in (errno.EACCES, errno.EAGAIN, errno.EDEADLK):
                        raise
                    time.sleep(0.02)
        else:
            import fcntl

            fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
        yield


def _source_ranges(manifest):
    if (manifest.get("schema") != BATCH_SCHEMA or type(manifest.get("version")) is not int or
            manifest["version"] != VERSION or not isinstance(manifest.get("sources"), list) or
            not isinstance(manifest.get("recipe"), dict) or not isinstance(manifest.get("classMap"), dict) or
            manifest.get("captureTarget", "window") not in ("window", "offscreen") or
            not isinstance(manifest.get("renderer"), dict) or
            not isinstance(manifest["renderer"].get("executable"), dict) or
            not isinstance(manifest["renderer"].get("shaderFiles"), list)):
        raise ValueError("unsupported or invalid batch manifest")
    ranges = {}
    offset = 0
    previous = ""
    for source in manifest["sources"]:
        if not isinstance(source, dict):
            raise ValueError("invalid batch source")
        source_id, size = source.get("id"), source.get("sampleCount")
        if (not isinstance(source_id, str) or not _SOURCE_ID.fullmatch(source_id) or source_id <= previous or
                source.get("split") not in ("train", "val", "test") or
                type(size) is not int or not 1 <= size <= 1_000_000):
            raise ValueError("invalid batch source order, split or sample count")
        ranges[source_id] = (offset, size)
        previous = source_id
        offset += size
    if type(manifest.get("sampleCount")) is not int or manifest["sampleCount"] != offset or not 1 <= offset <= 1_000_000:
        raise ValueError("invalid total batch sample count")
    return ranges


def _ordinal(ranges, sample_id):
    source, index = _sample_parts(sample_id)
    offset, count = ranges.get(source, (0, 0))
    if index >= count:
        raise ValueError(f"sample {sample_id!r} is outside this batch")
    return offset + index


def _initial_progress():
    return {"schema": PROGRESS_SCHEMA, "version": VERSION, "state": "ready", "completed": 0,
            "current": None, "rendererBuild": None, "diagnostic": None}


def _check_progress(progress, manifest, ranges):
    state = progress.get("state")
    allowed = set(_initial_progress()) | ({"runToken"} if state == "running" else set())
    if (progress.keys() != allowed or progress["schema"] != PROGRESS_SCHEMA or
            type(progress["version"]) is not int or progress["version"] != VERSION or state not in _STATES):
        raise ValueError("unsupported or invalid batch progress")
    completed, total = progress["completed"], manifest["sampleCount"]
    build = progress["rendererBuild"]
    if (type(completed) is not int or not 0 <= completed <= total or
            (state == "ready" and completed != 0) or (state == "complete" and completed != total) or
            (completed == 0 and build is not None) or
            (completed > 0 and (not isinstance(build, dict) or not all(
                isinstance(build.get(key), str) and build[key] for key in ("revision", "configuration", "compiler"))))):
        raise ValueError("invalid completed sample count or renderer build in batch progress")
    current = progress["current"]
    if current is not None and (state != "running" or _ordinal(ranges, current) != completed):
        raise ValueError("batch progress current sample does not match the next sample")
    if state == "running" and (not isinstance(progress["runToken"], str) or not _RUN_TOKEN.fullmatch(progress["runToken"])):
        raise ValueError("invalid batch writer token")
    diagnostic = progress["diagnostic"]
    if diagnostic is not None:
        if (state != "failed" or not isinstance(diagnostic, dict) or diagnostic.keys() != {"sampleId", "message", "log"} or
                not isinstance(diagnostic["message"], str) or len(diagnostic["message"]) > 4096):
            raise ValueError("invalid batch progress diagnostic")
        sample_id = diagnostic["sampleId"]
        if sample_id is not None:
            _ordinal(ranges, sample_id)
        expected = log_path(Path(), sample_id).as_posix() if sample_id is not None else None
        if diagnostic["log"] is not None and diagnostic["log"] != expected:
            raise ValueError("batch diagnostic log path does not match its sample")


def _read_manifest(root):
    return _read_json(root / "batch.json")


def _read_progress(root, manifest, ranges):
    progress = _read_json(root / "progress.json")
    _check_progress(progress, manifest, ranges)
    return progress


def read_batch(output):
    root = _root_path(output)
    _plain_path(root, directory=True)
    manifest = _read_manifest(root)
    ranges = _source_ranges(manifest)
    progress = _read_progress(root, manifest, ranges)
    if progress["state"] == "running":
        try:
            with _writer_lock(root):
                progress = _read_progress(root, manifest, ranges)
                if progress["state"] == "running":
                    progress["state"] = "interrupted"
                    del progress["runToken"]
        except BatchLocked:
            pass
    return manifest, progress


def request_cancel(output):
    root = _root_path(output)
    _, observed = read_batch(root)
    if observed["state"] != "running":
        return False
    token = observed["runToken"]
    with _control_lock(root):
        _, progress = read_batch(root)
        if progress["state"] != "running" or progress["runToken"] != token:
            return False
        marker = root / f".cancel-{token}"
        try:
            marker.touch(exist_ok=False)
        except FileExistsError:
            _plain_path(marker, directory=False)
        return True


def cancellation_pending(output, progress):
    token = progress.get("runToken")
    if progress["state"] != "running" or not isinstance(token, str) or not _RUN_TOKEN.fullmatch(token):
        return False
    marker = Path(output) / f".cancel-{token}"
    try:
        _plain_path(marker, directory=False)
    except FileNotFoundError:
        return False
    return True


def _rename_new(source, destination):
    if os.path.lexists(destination):
        raise FileExistsError(f"batch sample already exists: {destination}")
    os.rename(source, destination)


class BatchState:
    """A batch while this process holds the exclusive writer lock."""

    def __init__(self, root, manifest, progress):
        self.root, self.manifest, self.progress = root, manifest, progress
        self._ranges = _source_ranges(manifest)

    def _advance(self, **changes):
        progress = {**self.progress, **changes}
        if progress["state"] != "running":
            progress.pop("runToken", None)
        _check_progress(progress, self.manifest, self._ranges)
        _write_json(self.root / "progress.json", progress)
        self.progress = progress

    def start(self):
        with _control_lock(self.root):
            self._start_locked()

    def _start_locked(self):
        # The caller holds the control lock as well as this batch's writer lease.
        previous = self.progress.get("runToken")
        self._advance(state="running", current=None, diagnostic=None, runToken=uuid.uuid4().hex)
        if previous is not None:
            (self.root / f".cancel-{previous}").unlink(missing_ok=True)

    def start_sample(self, sample_id):
        if self.progress["state"] != "running" or self.progress["current"] is not None:
            raise ValueError("the batch is not ready to start a sample")
        if _ordinal(self._ranges, sample_id) != self.progress["completed"]:
            raise ValueError("sample does not match the next in the batch")
        self._advance(current=sample_id)

    def cancel_requested(self):
        return cancellation_pending(self.root, self.progress)

    def prepare_log(self, sample_id):
        if self.progress["state"] != "running" or self.progress["current"] != sample_id:
            raise ValueError("log does not match the running batch sample")
        log = log_path(self.root, sample_id)
        for parent in (log.parent.parent, log.parent):
            parent.mkdir(exist_ok=True)
            _plain_path(parent, directory=True)
        if os.path.lexists(log):
            _plain_path(log, directory=False)
        return log

    def finish(self, state, diagnostic=None, *, signalled=None):
        if state not in ("complete", "cancelled", "failed"):
            raise ValueError(f"invalid terminal batch state: {state}")
        with _control_lock(self.root):
            if state == "complete" and ((signalled and signalled()) or self.cancel_requested()):
                state = "cancelled"
            token = self.progress.get("runToken")
            self._advance(state=state, current=None, diagnostic=diagnostic)
            if token is not None:
                (self.root / f".cancel-{token}").unlink(missing_ok=True)

    def _published_count(self):
        samples = self.root / "samples"
        if not os.path.lexists(samples):
            return 0
        _plain_path(samples, directory=True)
        source_counts = {f"source-{name}": count for name, (_, count) in self._ranges.items()}
        count = 0
        for source in samples.iterdir():
            _plain_path(source, directory=True)
            if source.name not in source_counts:
                raise ValueError(f"unexpected source output in batch: {source}")
            for directory in source.iterdir():
                _plain_path(directory, directory=True)
                if not _DIRECTORY_INDEX.fullmatch(directory.name) or int(directory.name) >= source_counts[source.name]:
                    raise ValueError(f"unexpected sample output in batch: {directory}")
                count += 1
        return count

    def reconcile(self, recipe):
        completed, total = self.progress["completed"], self.manifest["sampleCount"]
        observed = self._published_count()
        recoverable = self.progress["state"] in ("running", "failed") and completed < total
        if not completed <= observed <= completed + int(recoverable):
            raise ValueError("published samples do not match the checkpointed batch prefix")
        build = self.progress["rendererBuild"]
        executable = self.manifest["renderer"]["executable"]
        headless = self.manifest.get("captureTarget") == "offscreen"
        for index, sample_id in zip(range(observed), recipe.sample_ids()):
            output = sample_path(self.root, sample_id)
            if not output.is_dir():
                raise ValueError(f"missing sample in the published batch prefix: {sample_id}")
            receipt = verify_published_sample(output, recipe.sample(sample_id), executable, headless)
            actual = receipt["renderer"]["build"]
            if index == completed and completed == 0:
                build = actual
            elif actual != build:
                raise ValueError(f"renderer build changed in published sample {sample_id}")
        if observed > completed:
            self._advance(completed=observed, current=None, rendererBuild=build)

    def _receipt_build(self, receipt):
        if self.progress["state"] != "running" or receipt["sampleId"] != self.progress["current"]:
            raise ValueError("sample receipt does not match the running batch sample")
        build = receipt["renderer"]["build"]
        prior = self.progress["rendererBuild"]
        if prior is not None and build != prior:
            raise ValueError("renderer build changed during batch capture")
        return build

    def publish_sample(self, staging, output, receipt):
        self._receipt_build(receipt)
        if output != sample_path(self.root, receipt["sampleId"]):
            raise ValueError("sample output does not match the running batch sample")
        _plain_path(staging, directory=True)
        if {entry.name for entry in staging.iterdir()} != {*DATASET_FILES, "sample.json"}:
            raise ValueError("staged sample contains unexpected or missing files")
        for name in (*DATASET_FILES, "sample.json"):
            _plain_path(staging / name, directory=False)
            with (staging / name).open("r+b") as stream:
                os.fsync(stream.fileno())
        _sync_directory(staging)
        for parent in (output.parent.parent, output.parent):
            try:
                parent.mkdir()
            except FileExistsError:
                pass
            else:
                _sync_directory(parent.parent)
            _plain_path(parent, directory=True)
        # All batch publishers serialize under the job lock. A single rename
        # makes the verified dataset and its receipt visible together.
        _retry_windows_rename(_rename_new, staging, output)
        _sync_directory(output.parent)

    def commit_sample(self, receipt):
        build = self._receipt_build(receipt)
        _plain_path(sample_path(self.root, receipt["sampleId"]) / "sample.json", directory=False)
        self._advance(completed=self.progress["completed"] + 1, current=None, rendererBuild=build)


@contextmanager
def open_batch(output, manifest, *, create=False):
    root = _root_path(output)
    if create:
        root.mkdir()
    _plain_path(root, directory=True)
    complete = False
    if not create and os.path.lexists(root / "progress.json"):
        complete = _read_json(root / "progress.json").get("state") == "complete"
    # Complete is terminal in the public API; inspecting a completed resume must
    # not require creating a control lock in an otherwise read-only job.
    control = nullcontext() if create or complete else _control_lock(root)
    with ExitStack() as lease:
        with control:
            try:
                lease.enter_context(_writer_lock(root, create=create))
                ranges = _source_ranges(manifest)
                if create:
                    progress = _initial_progress()
                    _write_json(root / "progress.json", progress)
                    _write_json(root / "batch.json", manifest)
                    _sync_directory(root.parent)
                else:
                    recorded = _read_manifest(root)
                    if recorded.get("captureTarget", "window") != manifest.get("captureTarget", "window"):
                        raise ValueError("batch capture target differs from the recorded batch; use the same --headless setting")
                    if recorded != manifest:
                        raise ValueError("batch recipe, input fingerprints, or renderer build differ from the recorded batch")
                    progress = _read_progress(root, manifest, ranges)
                batch = BatchState(root, manifest, progress)
                if not create and progress["state"] == "running":
                    if complete:
                        raise ValueError("batch state changed from complete to running during resume")
                    # Publish ownership before releasing control or verifying the
                    # prefix, so cancellation can only acknowledge this writer.
                    batch._start_locked()
            except BaseException:
                lease.close()
                raise
        yield batch

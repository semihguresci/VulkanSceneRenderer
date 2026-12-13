#!/usr/bin/env python3
"""Run a local queue of stills, turntables and optional video exports through the renderer CLI."""

import argparse
from collections import defaultdict
from dataclasses import dataclass
from itertools import chain
import json
import math
import os
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile

if __package__:
    from .vulkan_diagnostics import validation_environment, validation_failure
else:
    # File-based imports and isolated Python launches can omit the script directory.
    tools_dir = str(Path(__file__).resolve().parent)
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    from vulkan_diagnostics import validation_environment, validation_failure


# These are the techniques supported by the queue's sampling and receipt checks.
RENDERERS = ("forward-raster", "deferred-raster", "path-tracing")
LAUNCH_OPTIONS = Path(__file__).resolve().with_name("renderer_launch_options.json")
IMAGE_SIGNATURES = {".png": b"\x89PNG\r\n\x1a\n", ".exr": b"\x76\x2f\x31\x01"}
VIDEO_SUFFIXES = {"h264Mp4": ".mp4", "ffv1Matroska": ".mkv"}


def renderer_process_options():
    """Isolate the renderer from terminal signals and pass Windows log handles."""
    if os.name == "nt":
        return {"stdin": subprocess.DEVNULL, "creationflags": subprocess.CREATE_NO_WINDOW}
    return {"stdin": subprocess.DEVNULL, "start_new_session": True}


def unique_fields(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("duplicate JSON field")
    return result


def fields(value, label, required, optional=()):
    if not isinstance(value, dict):
        raise ValueError(f"{label} must be an object")
    missing = set(required) - value.keys()
    extra = value.keys() - set(required) - set(optional)
    if missing:
        raise ValueError(f"{label} needs {', '.join(sorted(missing))}")
    if extra:
        raise ValueError(f"{label} has unknown fields {', '.join(sorted(extra))}")


def integer(value, name, lower, upper):
    if type(value) is not int or not lower <= value <= upper:
        raise ValueError(f"{name} must be an integer in [{lower}, {upper}]")
    return value


def number(value, name, lower, upper):
    if type(value) not in (int, float) or not lower <= value <= upper:
        raise ValueError(f"{name} must be finite and in [{lower}, {upper}]")
    return float(value)


def path_from(base, name, value):
    if not isinstance(value, str) or not value.strip() or "\0" in value:
        raise ValueError(f"{name} must be a nonempty file path")
    # Resolve directory aliases for collision detection. Keep the final name
    # so a dangling symlink at an output destination is still a collision.
    path = base / value
    return path.parent.resolve() / path.name


def read_launch_options():
    """Load the native parser's generated description without starting a renderer."""
    try:
        description = json.loads(LAUNCH_OPTIONS.read_bytes(), object_pairs_hook=unique_fields)
        if (not isinstance(description, dict) or description.get("schema") != "container.renderer-launch-options"
                or type(description.get("version")) is not int or description["version"] != 1
                or not isinstance(description.get("options"), list)):
            raise ValueError("unsupported renderer launch description")
        options = {}
        for option in description["options"]:
            if not isinstance(option, dict) or not isinstance(option.get("aliases"), list):
                raise ValueError("invalid renderer option descriptor")
            for name in (option.get("name"), *option["aliases"]):
                if not isinstance(name, str) or not name.startswith("-") or name in options:
                    raise ValueError(f"invalid or duplicate renderer option {name!r}")
                options[name] = option
        return options
    except (OSError, ValueError) as error:
        raise ValueError(f"cannot load {LAUNCH_OPTIONS}: {error}") from error


def launch_argument(options, name, kind="flag", value=None):
    """Check the queue's emitted spelling, type and value against the native contract."""
    option = options.get(name)
    arity = int(value is not None)
    if (option is None or option.get("type") != kind or type(option.get("arity")) is not int
            or option["arity"] != arity):
        raise ValueError(f"{LAUNCH_OPTIONS.name} does not describe {name} as {kind} with arity {arity}")
    if kind == "flag":
        return [name]
    token = str(value)
    if kind == "path" and ((not token and option.get("allowEmpty") is not True)
                           or token.startswith("--") or "\0" in token):
        raise ValueError(f"{name} requires a valid path")
    if kind in ("uint", "float"):
        if kind == "uint" and (type(value) is not int or value < 0):
            raise ValueError(f"{name} requires an unsigned integer")
        try:
            numeric = float(value)
            if kind == "float":
                # The renderer consumes single-precision values.
                struct.pack("!f", numeric)
        except (TypeError, ValueError, OverflowError) as error:
            raise ValueError(f"{name} requires a finite number") from error
        for bound in ("minimum", "maximum"):
            if bound in option and type(option[bound]) not in (int, float):
                raise ValueError(f"invalid {bound} for {name} in {LAUNCH_OPTIONS.name}")
        if (not math.isfinite(numeric)
                or not option.get("minimum", -math.inf) <= numeric <= option.get("maximum", math.inf)):
            raise ValueError(f"{name} value {value} exceeds the range in {LAUNCH_OPTIONS.name}")
    if "choices" in option or kind == "technique":
        choices = option.get("choices")
        if not isinstance(choices, list) or (value not in choices and token not in choices):
            raise ValueError(f"{name} value {value} is unavailable in {LAUNCH_OPTIONS.name}")
    return [name, token]


def sampling_options(renderer, settings):
    if renderer == "path-tracing":
        fields(settings, "sampling", (), ("samples", "samplesPerFrame", "bounces", "seed"))
        samples = integer(settings.get("samples", 64), "samples", 1, 16777216)
        batch = integer(settings.get("samplesPerFrame", 4), "samplesPerFrame", 1, 64)
        bounces = integer(settings.get("bounces", 8), "bounces", 1, 32)
        seed = integer(settings.get("seed", 1), "seed", 0, 2**32 - 1)
        options = ["--no-ddgi", "--path-samples", str(samples), "--path-spp", str(batch),
                   "--path-bounces", str(bounces), "--path-seed", str(seed)]
        return options, (samples + batch - 1) // batch, 1, False, samples

    fields(settings, "sampling", (), ("msaa", "taa", "warmupFrames"))
    msaa = settings.get("msaa", 1)
    if type(msaa) is not int or msaa not in (1, 2, 4, 8, 16, 32, 64):
        raise ValueError("msaa must be a Vulkan sample count")
    taa = settings.get("taa", False)
    if type(taa) is not bool or (taa and msaa != 1):
        raise ValueError("taa must be a boolean and requires msaa=1 when enabled")
    warmup = integer(settings.get("warmupFrames", 0), "warmupFrames", 0, 9999)
    options = ["--no-ddgi", "--no-ray-query", "--ray-shadows", "raster"]
    return options, warmup + 1, msaa, taa, None


@dataclass
class Job:
    settings: dict
    scene: Path
    output: Path
    launch_options: dict
    feature_options: list
    capture_frame: int
    msaa: int
    taa: bool
    samples: int | None
    video_output: Path | None = None

    @property
    def name(self):
        return self.settings["name"]

    @property
    def frame_count(self):
        return self.settings["orbit"]["frames"] if "orbit" in self.settings else 1

    def destination(self, frame):
        if "orbit" not in self.settings:
            return self.output
        return self.output.with_name(f"{self.output.stem}.{frame:04d}{self.output.suffix}")

    def orbit_angle(self, frame):
        return math.tau * (frame - 1) / self.frame_count

    def common_arguments(self, staged, validation):
        args = []

        def emit(*values):
            args.extend(launch_argument(self.launch_options, *values))

        emit("--model", "path", self.scene)
        emit("--import-scale", "float", "1")
        emit("--hidden")
        emit("--no-ui")
        emit("--frames-in-flight", "uint", 1)
        emit("--width", "uint", self.settings["width"])
        emit("--height", "uint", self.settings["height"])
        emit("--render-technique", "technique", self.settings["renderer"])
        emit("--fixed-dt", "float", ".016666667")
        emit("--warmup-frames", "uint", 0)
        emit("--capture-frame", "uint", self.capture_frame)
        emit("--validation" if validation else "--no-validation")
        emit("--msaa", "uint", self.msaa)
        emit("--taa" if self.taa else "--no-taa")
        emit("--screenshot", "path", staged)
        if staged.suffix.lower() == ".png":
            emit("--screenshot-viewport")
        return args

    def camera_options(self, frame):
        if "orbit" not in self.settings:
            return ["--gltf-camera-node", str(self.settings["cameraNode"])]
        orbit = self.settings["orbit"]
        x, y, z = orbit["target"]
        angle = self.orbit_angle(frame)
        position = (x + orbit["radius"] * math.cos(angle), y + orbit["height"],
                    z + orbit["radius"] * math.sin(angle))
        return ["--camera-position", *map(str, position),
                "--camera-target", *map(str, orbit["target"]),
                "--camera-fov", str(orbit.get("fov", 45))]


def video_output_path(base, job, output):
    if "video" not in job:
        return None
    video = job["video"]
    fields(video, "video", ("output", "encoding", "timeBase", "frameRate"),
           ("bitrate", "orientation", "encoderBackend", "encoderDevice"))
    if output.suffix.lower() != ".png":
        raise ValueError("video export requires PNG render outputs")
    destination = path_from(base, "video output", video["output"])
    encoding = video["encoding"]
    if not isinstance(encoding, str) or encoding not in VIDEO_SUFFIXES:
        raise ValueError("video.encoding must be h264Mp4 or ffv1Matroska")
    if destination.suffix.lower() != VIDEO_SUFFIXES[encoding]:
        raise ValueError(f"{encoding} video output must end in {VIDEO_SUFFIXES[encoding]}")
    width, height = job["width"], job["height"]
    if (width > 8192 or height > 8192 or width * height > 16_777_216 or
            encoding == "h264Mp4" and (width % 2 or height % 2)):
        raise ValueError("invalid video output dimensions; H.264 requires even width and height")
    if "bitrate" in video:
        if encoding != "h264Mp4":
            raise ValueError("video.bitrate is available only for h264Mp4")
        integer(video["bitrate"], "video.bitrate", 10_000, 100_000_000)
    if "encoderBackend" in video or "encoderDevice" in video:
        if encoding != "h264Mp4":
            raise ValueError("video.encoderBackend and video.encoderDevice are available only for h264Mp4")
        backend = video.get("encoderBackend")
        if "encoderBackend" in video and backend not in ("software", "auto", "vulkan", "cuda"):
            raise ValueError("video.encoderBackend must be software, auto, vulkan or cuda")
        if "encoderDevice" in video:
            if backend not in ("auto", "vulkan", "cuda"):
                raise ValueError("video.encoderDevice requires an explicit auto, vulkan or cuda encoderBackend")
            integer(video["encoderDevice"], "video.encoderDevice", 0, 255)
    if video.get("orientation", "topLeft") not in ("topLeft", "flipVertical"):
        raise ValueError("video.orientation must be topLeft or flipVertical")
    for key in ("timeBase", "frameRate"):
        fields(video[key], f"video.{key}", ("numerator", "denominator"))
        for component in ("numerator", "denominator"):
            integer(video[key][component], f"video.{key}.{component}", 1, 2**31 - 1)
    time_base, rate = video["timeBase"], video["frameRate"]
    if (time_base["denominator"] * rate["denominator"]) % (time_base["numerator"] * rate["numerator"]):
        raise ValueError("video.timeBase must represent each frame duration exactly")
    return destination


def parse_job(base, job, launch_options):
    fields(job, "job", ("name", "scene", "renderer", "width", "height", "output"),
           ("cameraNode", "orbit", "sampling", "video"))
    if not isinstance(job["name"], str) or not job["name"].strip():
        raise ValueError("job needs a nonempty name")
    if job["renderer"] not in RENDERERS:
        raise ValueError(f"renderer must be one of {', '.join(RENDERERS)}")
    integer(job["width"], "width", 1, 16384)
    integer(job["height"], "height", 1, 16384)
    if ("cameraNode" in job) == ("orbit" in job):
        raise ValueError("set exactly one of cameraNode and orbit")
    scene = path_from(base, "scene", job["scene"])
    output = path_from(base, "output", job["output"])
    if output.suffix.lower() not in IMAGE_SIGNATURES:
        raise ValueError("output must end in .png or .exr")
    if "cameraNode" in job:
        integer(job["cameraNode"], "cameraNode", 0, 2**31 - 1)
        if scene.suffix.lower() not in (".gltf", ".glb"):
            raise ValueError("authored cameraNode requires a glTF or GLB scene")
    else:
        orbit = job["orbit"]
        fields(orbit, "orbit", ("target", "radius", "height", "frames"), ("fov",))
        target = orbit["target"]
        if not isinstance(target, list) or len(target) != 3:
            raise ValueError("orbit.target must contain three coordinates")
        for coordinate in target:
            number(coordinate, "orbit.target coordinate", -1e8, 1e8)
        number(orbit["radius"], "orbit.radius", 0.001, 1e8)
        number(orbit["height"], "orbit.height", -1e8, 1e8)
        integer(orbit["frames"], "orbit.frames", 1, 10000)
        number(orbit.get("fov", 45), "orbit.fov", 1, 179)
    options = sampling_options(job["renderer"], job.get("sampling", {}))
    return Job(job, scene, output, launch_options, *options, video_output_path(base, job, output))


def read_queue(source, validation=False):
    queue = json.loads(source.read_bytes(), object_pairs_hook=unique_fields)
    fields(queue, "queue", ("schemaVersion", "jobs"))
    integer(queue["schemaVersion"], "schemaVersion", 1, 1)
    if not isinstance(queue["jobs"], list) or not queue["jobs"]:
        raise ValueError("jobs must be a nonempty list")
    launch_options = read_launch_options()
    jobs = []
    for index, item in enumerate(queue["jobs"], 1):
        try:
            job = parse_job(source.parent, item, launch_options)
            # Check every job before creating directories, staging files or launching the first frame.
            job.common_arguments(job.output, validation)
            jobs.append(job)
        except ValueError as error:
            raise ValueError(f"job {index}: {error}") from error
    return jobs


def capture_files(image):
    # Match Application.cpp: publish the primary image after its sidecars.
    return Path(f"{image}.capture.json"), image.with_suffix(".telemetry.json"), image


def video_files(movie):
    return Path(f"{movie}.video.json"), movie


def preflight(jobs):
    errors = defaultdict(set)
    destinations = defaultdict(list)
    for index, job in enumerate(jobs):
        if not job.scene.is_file():
            errors[index].add(f"scene is unavailable: {job.scene}")
        outputs = (output for frame in range(1, job.frame_count + 1)
                   for output in capture_files(job.destination(frame)))
        extra_outputs = video_files(job.video_output) if job.video_output is not None else ()
        for output in chain(outputs, extra_outputs):
            key = os.path.normcase(str(output))
            destinations[key].append((index, output))
            if os.path.lexists(output):
                errors[index].add(f"output already exists: {output}")
    for matches in destinations.values():
        if len(matches) > 1:
            for index, output in matches:
                errors[index].add(f"output is shared by queued jobs: {output}")
    return errors


def create_new(source, destination):
    if os.name == "nt":
        # os.rename on Windows fails if the target already exists.
        source.rename(destination)
    else:
        os.link(source, destination)


def save_queue(jobs, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    entries = []
    for job in jobs:
        entry = {**job.settings, "scene": str(job.scene), "output": str(job.output)}
        if job.video_output is not None:
            entry["video"] = {**entry["video"], "output": str(job.video_output)}
        entries.append(entry)
    queue = {"schemaVersion": 1, "jobs": entries}
    with tempfile.TemporaryDirectory(prefix=".render-queue-", dir=destination.parent) as temp:
        staged = Path(temp) / "queue.json"
        staged.write_text(json.dumps(queue, indent=2, allow_nan=False) + "\n", encoding="utf-8")
        create_new(staged, destination)


def publish_frame(staged, destination):
    published = []
    try:
        for source, target in zip(capture_files(staged), capture_files(destination)):
            identity = source.stat()
            create_new(source, target)
            published.append((target, identity))
    except OSError:
        for target, identity in reversed(published):
            try:
                if os.path.samestat(target.lstat(), identity):
                    target.unlink()
            except FileNotFoundError:
                pass
        raise


def receipt_object(value, name):
    if not isinstance(value, dict):
        raise ValueError(f"{name} must be an object")
    return value


def verify_capture(image, job):
    metadata, telemetry, _ = capture_files(image)
    with image.open("rb") as stream:
        signature = IMAGE_SIGNATURES[image.suffix.lower()]
        if stream.read(len(signature)) != signature or not stream.read(1):
            raise ValueError(f"renderer wrote an invalid {image.suffix} image")
    info = receipt_object(json.loads(metadata.read_bytes()), "capture metadata")
    state = receipt_object(json.loads(telemetry.read_bytes()), "capture telemetry")
    taa = receipt_object(state.get("taa"), "TAA telemetry")
    dims = [job.settings["width"], job.settings["height"]]
    technique = job.settings["renderer"]
    source = "viewport" if image.suffix.lower() == ".png" else (
        "raster-scene-composite" if job.samples is None else "path-trace-mean"
    )
    if ([info.get("width"), info.get("height")] != dims or
            info.get("source") != source or info.get("includesUi") is not False or
            state.get("resolution") != dims or state.get("technique") != technique or
            state.get("msaaSamples") != job.msaa or taa.get("enabled") is not job.taa):
        raise ValueError("capture metadata or telemetry differs from requested render settings")
    if job.video_output is not None and info.get("colorSpace") != "sRGB":
        raise ValueError("video export requires display-referred sRGB captures")
    if "cameraNode" in job.settings:
        animation = receipt_object(state.get("gltfAnimation"), "glTF camera telemetry")
        if animation.get("selectedCameraNode") != job.settings["cameraNode"]:
            raise ValueError("capture did not use the requested authored camera")
    if job.samples is not None:
        path = receipt_object(info.get("referencePath"), "reference capture metadata")
        sampling = job.settings.get("sampling", {})
        if (path.get("attemptedSamplesPerPixel") != job.samples or
                path.get("sampleLimit") != job.samples or
                path.get("samplesPerFrame") != sampling.get("samplesPerFrame", 4) or
                path.get("maxBounces") != sampling.get("bounces", 8) or
                path.get("seed") != sampling.get("seed", 1) or
                path.get("unsupportedSamples") != 0 or path.get("rejectedSamples") != 0):
            raise ValueError("reference capture did not use the requested settings and clean sample count")


def run_renderer(renderer, command, log, check_cancel, *, validation=False):
    check_cancel()
    # Keep terminal Ctrl+C in the queue so it can terminate and reap its child.
    with log.open("wb") as stream:
        child = subprocess.Popen(command, cwd=renderer.parent, stdout=stream,
                                 stderr=subprocess.STDOUT, env=validation_environment() if validation else None,
                                 **renderer_process_options())
        try:
            while True:
                check_cancel()
                try:
                    status = child.wait(timeout=0.25)
                    break
                except subprocess.TimeoutExpired:
                    continue
        except KeyboardInterrupt:
            if child.poll() is None:
                child.kill()
            child.wait()
            raise
    check_cancel()
    return status


def renderer_error(log, error):
    with log.open("rb") as stream:
        stream.seek(max(0, log.stat().st_size - 4096))
        tail = stream.read().decode("utf-8", "replace").strip()
    return ValueError(f"{error}\n{tail}".rstrip())


def run_capture(renderer, job, frame, staged, validation, check_cancel):
    # Display, lighting, path-tracer and camera options remain feature-specific.
    command = [str(renderer), *job.common_arguments(staged, validation),
               "--display-mode", "lit", *job.feature_options, *job.camera_options(frame)]
    log = staged.parent / "renderer.log"
    status = run_renderer(renderer, command, log, check_cancel, validation=validation)
    try:
        failures = []
        if status:
            failures.append(f"renderer exited with status {status}")
        if validation:
            if message := validation_failure(log, require_layers=True):
                failures.append(message)
        if failures:
            raise ValueError("\n".join(failures))
        verify_capture(staged, job)
    except (OSError, ValueError) as error:
        failure = renderer_error(log, error)
        if validation:
            # Preserve the original bytes before the private frame staging directory is removed.
            try:
                directory = Path(tempfile.mkdtemp(prefix="render-validation-", dir=job.output.parent))
                retained = log.rename(directory / log.name)
            except OSError as reason:
                raise ValueError(f"{failure}\nCould not retain renderer log: {reason}") from error
            raise ValueError(f"{failure}\nRenderer log: {retained}") from error
        raise failure from error


def export_job_video(renderer, job, temporary, check_cancel):
    video = job.settings["video"]
    rate = video["frameRate"]
    frames = []
    for frame_index in range(1, job.frame_count + 1):
        check_cancel()
        published = job.destination(frame_index)
        verify_capture(published, job)
        entry = {"path": str(published), "tick": frame_index - 1, "frameIndex": frame_index, "includesUi": False}
        if "orbit" in job.settings:
            entry["angleDegrees"] = math.degrees(job.orbit_angle(frame_index))
        else:
            entry["cameraNode"] = job.settings["cameraNode"]
        frames.append(entry)
    manifest = temporary / "video-input.json"
    manifest.write_text(json.dumps({
        "version": 1, "timeBase": {"numerator": rate["denominator"], "denominator": rate["numerator"]},
        "frames": frames,
    }, allow_nan=False) + "\n", encoding="utf-8")
    request = temporary / "video-job.json"
    request.write_text(json.dumps({
        **video, "version": 1, "source": "renderQueue", "input": str(manifest),
        "output": str(job.video_output), "width": job.settings["width"], "height": job.settings["height"],
        "timing": "cfr", "orientation": video.get("orientation", "topLeft"),
        "color": "displaySrgb", "includesUi": False,
    }, allow_nan=False) + "\n", encoding="utf-8")

    job.video_output.parent.mkdir(parents=True, exist_ok=True)
    log = temporary / "video-export.log"
    status = run_renderer(renderer, [str(renderer), "--export-video", str(request)], log, check_cancel)
    try:
        if status:
            raise ValueError(f"video exporter exited with status {status}")
        receipt, movie = video_files(job.video_output)
        metadata = receipt_object(json.loads(receipt.read_bytes()), "video receipt")
        if (not movie.is_file() or metadata.get("framesWritten") != job.frame_count or
                metadata.get("droppedQueueFrames") != 0 or metadata.get("missingSourceFrames") != 0 or
                metadata.get("stopReason") != "complete" or metadata.get("includesUi") is not False):
            raise ValueError("video exporter did not publish the complete render queue")
    except (OSError, ValueError) as error:
        raise renderer_error(log, error) from error


def run_queue(jobs, renderer, validation):
    errors = preflight(jobs)
    failed = False
    interrupted = False
    cancelled = False

    def request_cancel(*_):
        nonlocal cancelled
        cancelled = True

    def check_cancel():
        if cancelled:
            raise KeyboardInterrupt

    previous = signal.signal(signal.SIGINT, request_cancel)
    try:
        for index, job in enumerate(jobs):
            print(f"[{index + 1}/{len(jobs)}] {job.name}", flush=True)
            if errors[index]:
                failed = True
                print(f"  failed: {'; '.join(sorted(errors[index]))}", file=sys.stderr, flush=True)
                continue
            try:
                check_cancel()
                job.output.parent.mkdir(parents=True, exist_ok=True)
                with tempfile.TemporaryDirectory(prefix=".render-queue-", dir=job.output.parent) as temp:
                    for frame in range(1, job.frame_count + 1):
                        destination = job.destination(frame)
                        staged = Path(temp) / destination.name
                        print(f"  rendering {frame}/{job.frame_count}: {destination.name}", flush=True)
                        run_capture(renderer, job, frame, staged, validation, check_cancel)
                        check_cancel()
                        publish_frame(staged, destination)
                        print(f"  saved {frame}/{job.frame_count}: {destination}", flush=True)
                    if job.video_output is not None:
                        export_job_video(renderer, job, Path(temp), check_cancel)
                        print(f"  saved video: {job.video_output}", flush=True)
            except KeyboardInterrupt:
                interrupted = True
                cancelled = False
                print(f"  cancelled: {job.name}", file=sys.stderr, flush=True)
            except (OSError, ValueError) as error:
                failed = True
                print(f"  failed: {job.name}: {error}", file=sys.stderr, flush=True)
    finally:
        signal.signal(signal.SIGINT, previous)
    return 130 if interrupted or cancelled else int(failed)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    validate = commands.add_parser("validate", help="Check a versioned job list")
    validate.set_defaults(validation=False)
    validate.add_argument("queue", type=Path)
    validate.add_argument("--save-as", type=Path, help="Save a copy with absolute paths")
    run = commands.add_parser("run", help="Render the jobs in order")
    run.add_argument("queue", type=Path)
    run.add_argument("--renderer", type=Path, required=True, help="Path to VulkanSceneRenderer")
    run.add_argument("--validation", action="store_true", help="Enable renderer Vulkan validation")
    args = parser.parse_args(argv)
    try:
        jobs = read_queue(args.queue.resolve(strict=True), args.validation)
        if args.command == "run":
            renderer = args.renderer.resolve(strict=True)
            if not renderer.is_file():
                raise ValueError("renderer must be an executable file")
            return run_queue(jobs, renderer, args.validation)
        if args.save_as:
            save_queue(jobs, path_from(Path.cwd(), "save-as", str(args.save_as)))
        print(f"Validated {len(jobs)} jobs")
        return 0
    except (OSError, ValueError) as error:
        print(f"render queue: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())

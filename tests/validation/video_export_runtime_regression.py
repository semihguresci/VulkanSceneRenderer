"""Verify headless video export timing, pixels, and optional hardware encoding with FFmpeg."""

import argparse
from fractions import Fraction
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import struct
import subprocess
import sys
import time

from PIL import Image

from video_pts_fixtures import HEIGHT, PALETTE, WIDTH, make_chart, pixel_id


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from bim_live_robot_sensors import write_snapshot


MILLISECOND = {"numerator": 1, "denominator": 1000}
RATE_25 = {"numerator": 25, "denominator": 1}
TIMED_TICKS = (310, 350, 430, 460)
TIMED_PTS = (0, 40, 120, 150)
TIMED_DURATIONS = (40, 80, 30, 50)


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    return path


def hashes(paths):
    return {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in paths}


def make_job(source, input_path, output, **settings):
    return {
        "version": 1, "source": source, "input": str(input_path), "output": str(output),
        "width": WIDTH, "height": HEIGHT, "encoding": "ffv1Matroska",
        "timing": "vfr", "timeBase": MILLISECOND, "finalDurationPts": TIMED_DURATIONS[-1],
        "orientation": "topLeft", "color": "displaySrgb", **settings,
    }


def run_export(renderer, location, name, job, *, fail=False, env=None):
    request = write_json(location / f"{name}.json", job)
    log = location / f"{name}.log"
    with log.open("wb") as stream:
        result = subprocess.run([str(renderer), "--export-video", str(request)], stdout=stream,
                                stderr=subprocess.STDOUT, cwd=renderer.parent, timeout=40, env=env)
    if fail:
        assert result.returncode, log
    elif result.returncode:
        raise AssertionError(f"Native video export failed ({result.returncode}): {log.read_text(errors='replace')}")
    return log


def cli(executable, *args):
    result = subprocess.run([str(executable), *map(str, args)], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, timeout=40)
    if result.returncode:
        raise AssertionError(f"{executable.name}: {result.stderr.decode('utf-8', errors='replace')}")
    return result.stdout


def check_movie(movie, ffmpeg, ffprobe, *, codec, ticks, frame_indices, pts, durations,
                source="renderQueue", flip=False, stop="complete", missing=0, angle=None, camera=None):
    receipt = json.loads(movie.with_suffix(movie.suffix + ".video.json").read_bytes())
    assert receipt["framesWritten"] == len(ticks), receipt
    assert receipt["droppedQueueFrames"] == 0 and receipt["missingSourceFrames"] == missing, receipt
    assert receipt["stopReason"] == stop and receipt["source"] == source, receipt
    assert receipt["encoding"] == ("h264Mp4" if codec == "h264" else "ffv1Matroska"), receipt
    assert receipt["orientation"] == ("flipVertical" if flip else "topLeft"), receipt
    assert receipt["color"] == ("linearToSrgb" if source == "recordedCamera" else "displaySrgb"), receipt
    assert receipt["includesUi"] is False, receipt
    assert (receipt["width"], receipt["height"]) == (WIDTH, HEIGHT), receipt
    if source == "liveRgb":
        assert receipt["overflowPolicy"] == "dropNewest" and receipt["liveQueueFrames"] == 4, receipt
        assert receipt["session"] == "local-video-export-fixture" and receipt["robotId"] == "fixture/robot", receipt
    receipt_base = Fraction(receipt["timeBase"]["numerator"], receipt["timeBase"]["denominator"])
    assert receipt["sourceTimeBase"] == MILLISECOND and receipt["firstSourceTick"] == ticks[0], receipt
    assert receipt["durationPts"] * receipt_base == Fraction(sum(durations), 1000), receipt
    assert [row["sourceTick"] for row in receipt["frames"]] == list(ticks), receipt
    assert [row["frameIndex"] for row in receipt["frames"]] == list(frame_indices), receipt
    assert [row["outputPts"] * receipt_base for row in receipt["frames"]] == [Fraction(t, 1000) for t in pts], receipt
    assert [row["durationPts"] * receipt_base for row in receipt["frames"]] == [
        Fraction(t, 1000) for t in durations], receipt
    if angle is not None:
        assert [row["angleDegrees"] for row in receipt["frames"]] == angle, receipt
    if camera is not None:
        assert [row["cameraNode"] for row in receipt["frames"]] == camera, receipt

    media = json.loads(cli(ffprobe, "-v", "error", "-select_streams", "v:0", "-show_streams",
                           "-show_frames", "-show_format", "-of", "json", movie))
    stream, = media["streams"]
    assert stream["codec_name"] == codec and (stream["width"], stream["height"]) == (WIDTH, HEIGHT), media
    base = Fraction(stream["time_base"])
    assert [int(frame["pts"]) * base for frame in media["frames"]] == [Fraction(t, 1000) for t in pts], media
    length = Fraction(media["format"]["duration"])
    assert abs(length - Fraction(sum(durations), 1000)) <= base, media

    rgb = cli(ffmpeg, "-v", "error", "-noautorotate", "-i", movie, "-map", "0:v:0",
              "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt", "rgb24", "-")
    stride = WIDTH * HEIGHT * 3
    assert len(rgb) == stride * len(pts), (movie, len(rgb))
    limit = 14 if codec == "h264" else 0
    visible_ids = []
    for frame_index in range(len(pts)):
        def sample(x, y):
            image_y = HEIGHT - 1 - y if flip else y
            start = frame_index * stride + (image_y * WIDTH + x) * 3
            return rgb[start:start + 3]

        visible_ids.append(pixel_id(sample))
        for x, y, expected in PALETTE:
            actual = sample(x, y)
            assert max(abs(value - target) for value, target in zip(actual, expected, strict=True)) <= limit, (
                movie, frame_index, x, y, actual, expected)
    assert visible_ids == list(range(len(pts))), (movie, visible_ids)
    return {"receipt": receipt, "decodedFrameCount": len(visible_ids), "decodedVisibleFrameIds": visible_ids,
            "streamTimeBase": str(base), "durationSeconds": str(length), "maximumAllowedRgbError": limit}


def render_queue_source(location):
    images = [location / f"chart-{index:03d}.png" for index in range(len(TIMED_TICKS))]
    for index, path in enumerate(images):
        make_chart(path, index)
    return images


def render_queue_manifest(path, pngs, ticks, *, camera=False):
    def frame(index, png, tick):
        identity = {"cameraNode": 4} if camera else {"angleDegrees": index * 90.0}
        return {"path": png.name, "tick": tick, "frameIndex": index + 1, "includesUi": False, **identity}

    return write_json(path, {"version": 1, "timeBase": MILLISECOND,
                             "frames": [frame(i, png, tick)
                                        for i, (png, tick) in enumerate(zip(pngs, ticks, strict=True))]})


def encode_render_queue(renderer, ffmpeg, ffprobe, work, h264):
    pngs = render_queue_source(work)
    original = hashes(pngs)
    frames = range(1, len(pngs) + 1)
    manifest = render_queue_manifest(work / "render-input.json", pngs, TIMED_TICKS)
    video = work / "queue-vfr.mkv"
    job = make_job("renderQueue", manifest, video, includesUi=False, orientation="flipVertical")
    run_export(renderer, work, "queue-vfr-job", job)
    proof = {"vfrQueue": check_movie(video, ffmpeg, ffprobe, codec="ffv1", ticks=TIMED_TICKS,
                                     frame_indices=frames, pts=TIMED_PTS, durations=TIMED_DURATIONS, flip=True,
                                     angle=[0.0, 90.0, 180.0, 270.0])}
    if h264:
        cfr_ticks = (100, 140, 180, 220)
        cfr = render_queue_manifest(work / "cfr-input.json", pngs, cfr_ticks, camera=True)
        mp4 = work / "queue-cfr.mp4"
        request = make_job("renderQueue", cfr, mp4, includesUi=False, encoding="h264Mp4",
                           bitrate=2_000_000, timing="cfr", frameRate=RATE_25)
        del request["finalDurationPts"]
        run_export(renderer, work, "queue-cfr-job", request)
        proof["cfrQueue"] = check_movie(mp4, ffmpeg, ffprobe, codec="h264", ticks=cfr_ticks, frame_indices=frames,
                                        pts=(0, 40, 80, 120), durations=(40, 40, 40, 40), camera=[4] * 4)

    partial = json.loads(manifest.read_bytes())
    partial["frames"][-1]["path"] = "missing-final-frame.png"
    failed_input = write_json(work / "failed-input.json", partial)
    failed = work / "missing-final-frame.mkv"
    run_export(renderer, work, "missing-final-frame-job", make_job("renderQueue", failed_input, failed, includesUi=False),
               fail=True)
    assert not failed.exists() and not Path(f"{failed}.video.json").exists(), failed
    overlays = json.loads(manifest.read_bytes())
    overlays["frames"][-1]["includesUi"] = True
    uncertain_input = write_json(work / "overlay-mismatch.json", overlays)
    uncertain = work / "overlay-mismatch.mkv"
    run_export(renderer, work, "overlay-mismatch-job",
               make_job("renderQueue", uncertain_input, uncertain, includesUi=False), fail=True)
    assert not uncertain.exists() and not Path(f"{uncertain}.video.json").exists(), uncertain
    assert not list(work.glob(".container-video-*")), work
    prior = hashes([video, Path(f"{video}.video.json")])
    run_export(renderer, work, "no-clobber-job", job, fail=True)
    assert hashes([video, Path(f"{video}.video.json")]) == prior
    assert hashes(pngs) == original
    proof["missingFramePublishesNothing"] = True
    proof["preservedCompletedExport"] = True
    return proof, pngs


def known_queued_image_view_leak(messages):
    """Partition only #931's exact four-frame, six-view teardown diagnostic."""
    pattern = re.compile(
        r"(?m)^Validation Error: \[ VUID-vkDestroyDevice-device-05137 \] \| MessageID = 0x[0-9a-fA-F]+\r?\n"
        r"vkDestroyDevice\(\): VkDevice 0x[0-9a-fA-F]+ has 6 leaked objects that have not been destroyed\.\r?\n"
        r"(?P<views>VkImageView 0x[0-9a-fA-F]+(?:, VkImageView 0x[0-9a-fA-F]+){5})\r?\n"
        r"The Vulkan spec states: All child objects created on device that can be destroyed or freed must have been "
        r"destroyed or freed prior to destroying device "
        r"\(https://docs\.vulkan\.org/spec/latest/chapters/devsandqueues\.html#VUID-vkDestroyDevice-device-05137\)\r?\n")
    matches = list(pattern.finditer(messages))
    if len(matches) != 1 or len(set(matches[0]["views"].split(", "))) != 6:
        return messages, []
    match, = matches
    return messages[:match.start()] + messages[match.end():], [match.group()]


def verify_vulkan_profile_validation(args, renderer, ffmpeg, ffprobe, work):
    from display_capture_test_support import validation_log_error
    from live_camera_rtsp_runtime_regression import inspect_native_validation, native_validation_environment

    pngs = render_queue_source(work)
    original = hashes(pngs)
    ticks = (100, 140, 180, 220)
    manifest = render_queue_manifest(work / "vulkan-profile-input.json", pngs, ticks, camera=True)
    movie = work / "vulkan-profile.mp4"
    job = make_job("renderQueue", manifest, movie, includesUi=False, encoding="h264Mp4", bitrate=2_000_000,
                   timing="cfr", frameRate=RATE_25, encoderBackend="vulkan", encoderDevice=0)
    del job["finalDurationPts"]
    environment = native_validation_environment(argparse.Namespace(output=work, validation_layer_dir=args.validation_layer_dir))
    environment.update(CONTAINER_VIDEO_ENCODE="vulkan", CONTAINER_VIDEO_ENCODE_DEVICE="0")
    report = {"passed": False, "renderer": str(renderer), "rendererSha256": hashes([renderer])[renderer.name],
              "job": job, "functionalPassed": False, "allowQueuedImageViewLeak": args.allow_queued_image_view_leak}
    try:
        log = run_export(renderer, work, "vulkan-profile-job", job, env=environment)
        messages = log.read_text(encoding="utf-8", errors="replace")
        validation = inspect_native_validation(log, args.validation_layer_dir, args.validation_layer_library)
        remaining, leaks = known_queued_image_view_leak(messages)
        validation.update(validationClean=validation["passed"],
                          knownQueuedImageViewLeakMessages=leaks,
                          knownQueuedImageViewLeakAccepted=bool(args.allow_queued_image_view_leak and leaks),
                          unacceptedValidationErrors=validation_log_error(
                              remaining if args.allow_queued_image_view_leak else messages),
                          # Retain every native message even when #931 is explicitly allowed.
                          allNativeMessages=messages)
        report["vulkanValidation"] = validation
        proof = check_movie(movie, ffmpeg, ffprobe, codec="h264", ticks=ticks, frame_indices=range(1, 5),
                            pts=(0, 40, 80, 120), durations=(40, 40, 40, 40), camera=[4] * 4)
        hardware = proof["receipt"]["encodeHardware"]
        assert hardware["backend"] == "vulkan" and hardware["device"] and 0 < hardware["surfaceLimit"] <= 64 \
            and not hardware["reason"], hardware
        assert hashes(pngs) == original and not list(work.glob(".container-video-*")), work
        report.update(functionalPassed=True, movieSha256=hashes([movie])[movie.name], **proof)
        assert validation["instanceLayerLoaded"] and validation["deviceLayerLoaded"], validation
        assert not validation["unacceptedValidationErrors"], (
            "Vulkan encode validation failed; see retained messages and native log", validation["uniqueVuids"], log)
        report["passed"] = True
        return report
    except BaseException as error:
        report["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write_json(work / "results.json", report)


def active_encode_receipt(contents):
    """Read only complete mappings flushed after successful encoder.append calls."""
    header, separator, rows = contents.partition(',\n"frames":[\n')
    if not separator:
        return None
    try:
        metadata = json.loads(header + "}")
    except json.JSONDecodeError:
        return None
    mappings = []
    for line in rows.splitlines():
        try:
            row = json.loads(line.rstrip(","))
        except json.JSONDecodeError:
            continue
        if isinstance(row, dict) and {"frameIndex", "outputPts", "durationPts"} <= row.keys():
            mappings.append(row)
    if len(mappings) < 8:
        return None
    return {"metadata": metadata, "admittedFrames": len(mappings),
            "firstMapping": mappings[0], "lastMapping": mappings[-1]}


def verify_active_vulkan_cancellation(args, renderer, work):
    from display_capture_test_support import validation_log_error
    from live_camera_rtsp_runtime_regression import inspect_native_validation, native_validation_environment

    work.mkdir()
    pngs = render_queue_source(work)
    original = hashes(pngs)
    # This bounded ordinary queue outlasts the observer even on a fast encoder.
    # The observer interrupts after the first flushed mappings, not after a timer.
    count = 65_536
    manifest = write_json(work / "cancel-input.json", {
        "version": 1, "timeBase": MILLISECOND,
        "frames": [{"path": pngs[index % len(pngs)].name, "tick": 100 + 40 * index,
                    "frameIndex": index + 1, "includesUi": False, "cameraNode": 4} for index in range(count)],
    })
    movie = work / "cancelled.mp4"
    job = make_job("renderQueue", manifest, movie, includesUi=False, encoding="h264Mp4", bitrate=2_000_000,
                   timing="cfr", frameRate=RATE_25, encoderBackend="vulkan", encoderDevice=0)
    del job["finalDurationPts"]
    request = write_json(work / "cancel-job.json", job)
    environment = native_validation_environment(argparse.Namespace(output=work, validation_layer_dir=args.validation_layer_dir))
    environment.update(CONTAINER_VIDEO_ENCODE="vulkan", CONTAINER_VIDEO_ENCODE_DEVICE="0")
    group = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if os.name == "nt" else {"start_new_session": True}
    log = work / "cancel-job.log"
    report = {"passed": False, "job": job, "nativeLog": str(log), "sourceFrameCount": count}
    process = None
    try:
        with log.open("wb") as stream:
            process = subprocess.Popen([str(renderer), "--export-video", str(request)], stdout=stream,
                                       stderr=subprocess.STDOUT, cwd=renderer.parent, env=environment, **group)
            deadline = time.monotonic() + 30
            while True:
                assert process.poll() is None, f"Export completed before active cancellation: {log}"
                witness = None
                for partial in work.glob(".container-video-*/receipt.json"):
                    try:
                        contents = partial.read_text(encoding="utf-8")
                    except (OSError, UnicodeDecodeError):
                        continue
                    witness = active_encode_receipt(contents)
                    if witness:
                        break
                if witness:
                    hardware = witness["metadata"]["encodeHardware"]
                    assert hardware["backend"] == "vulkan" and hardware["device"] \
                        and 0 < hardware["surfaceLimit"] <= 64 and not hardware["reason"], hardware
                    assert 8 <= witness["admittedFrames"] < count, witness
                    assert not movie.exists() and not Path(f"{movie}.video.json").exists(), movie
                    retained = work / "active-encode-receipt.txt"
                    retained.write_text(contents, encoding="utf-8")
                    witness.update(retainedReceipt=str(retained), stagedReceipt=str(partial),
                                   stagedMovieBytes=(partial.parent / "movie.mp4").stat().st_size)
                    report["activeEncoder"] = witness
                    assert process.poll() is None, "The active encoder completed before its targeted interrupt"
                    break
                assert time.monotonic() < deadline, f"No active Vulkan encoder receipt: {log}"
                time.sleep(.01)
            process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
            code = process.wait(30)
        report["exitCode"] = code
        validation = inspect_native_validation(log, args.validation_layer_dir, args.validation_layer_library)
        validation.update(allNativeMessages=log.read_text(encoding="utf-8", errors="replace"),
                          validationClean=validation["passed"])
        report["vulkanValidation"] = validation
        assert code == 130, f"Active offline encode did not report cancellation (exit 130): {code}, {log}"
        assert not movie.exists() and not Path(f"{movie}.video.json").exists(), movie
        assert not list(work.glob(".container-video-*")), "Cancelled encode retained staging artifacts"
        assert hashes(pngs) == original, "Cancelled encoding changed the source charts"
        assert validation["passed"] and not validation["uniqueVuids"] and not validation_log_error(
            validation["allNativeMessages"]), (
                "Vulkan encode cancellation validation failed; see retained native log",
                validation["uniqueVuids"], log)
        report.update(passed=True, outputPublished=False, receiptPublished=False, stagingRemoved=True)
        return report
    except BaseException as error:
        report["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        if process is not None and process.poll() is None:
            process.kill()
            process.wait(10)
        write_json(work / "results.json", report)


def verify_vulkan_teardown_validation(args, renderer, ffmpeg, ffprobe, work):
    report = {"passed": False, "renderer": str(renderer), "rendererSha256": hashes([renderer])[renderer.name],
              "completedExports": []}
    try:
        for index in range(3):
            directory = work / f"completed-{index + 1}"
            directory.mkdir()
            encoding = verify_vulkan_profile_validation(args, renderer, ffmpeg, ffprobe, directory)
            report["completedExports"].append(encoding)
            assert encoding["vulkanValidation"]["validationClean"] and not encoding["vulkanValidation"]["uniqueVuids"], (
                "Vulkan encode completion validation failed; see retained native log", directory)
        report["activeCancellation"] = verify_active_vulkan_cancellation(args, renderer, work / "active-cancellation")
        report["passed"] = True
        return report
    except BaseException as error:
        report["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write_json(work / "results.json", report)


def verify_backend_overrides(renderer, ffmpeg, ffprobe, work):
    pngs = render_queue_source(work)
    original = hashes(pngs)
    ticks = (100, 140, 180, 220)
    manifest = render_queue_manifest(work / "encoder-input.json", pngs, ticks, camera=True)
    report = {"rendererSha256": hashes([renderer])[renderer.name], "encodes": {}, "rejections": {}}

    def job(name, encoding="h264Mp4", **settings):
        suffix = ".mp4" if encoding == "h264Mp4" else ".mkv"
        movie = work / f"{name}{suffix}"
        request = make_job("renderQueue", manifest, movie, includesUi=False, encoding=encoding,
                           timing="cfr", frameRate=RATE_25, **settings)
        del request["finalDurationPts"]
        if encoding == "h264Mp4":
            request["bitrate"] = 2_000_000
        return request, movie

    def process(backend, device="0"):
        return dict(os.environ, CONTAINER_VIDEO_ENCODE=backend, CONTAINER_VIDEO_ENCODE_DEVICE=device)

    def encode(name, process_backend, expected, *, device="0", encoding="h264Mp4", fallback=None, **settings):
        request, movie = job(name, encoding, **settings)
        log = run_export(renderer, work, name, request, env=process(process_backend, device))
        proof = check_movie(movie, ffmpeg, ffprobe, codec="h264" if encoding == "h264Mp4" else "ffv1",
                            ticks=ticks, frame_indices=range(1, 5), pts=(0, 40, 80, 120),
                            durations=(40, 40, 40, 40), camera=[4] * 4)
        hardware = proof["receipt"]["encodeHardware"]
        assert hardware["backend"] == expected, (name, hardware)
        if expected == "vulkan":
            assert hardware["device"] and hardware["surfaceLimit"] > 0 and not hardware["reason"], (name, hardware)
        elif fallback:
            assert fallback in hardware["reason"].lower(), (name, hardware)
        elif encoding == "ffv1Matroska":
            assert "FFV1 uses software encoding" in hardware["reason"], (name, hardware)
        else:
            assert hardware["reason"] == "Software encoding selected.", (name, hardware)
        report["encodes"][name] = dict(processBackend=process_backend, processDevice=device,
                                     job=request, log=str(log), movieSha256=hashes([movie])[movie.name], **proof)

    encode("inherit-software", "software", "software")
    encode("inherit-vulkan", "vulkan", "vulkan")
    encode("vulkan-over-software", "software", "vulkan", encoderBackend="vulkan", encoderDevice=0)
    encode("software-over-vulkan", "vulkan", "software", encoderBackend="software")
    encode("auto-over-software", "software", "vulkan", encoderBackend="auto", encoderDevice=0)
    # An explicit recipe uses its own ordinal independently of the process ordinal.
    encode("device-over-process", "vulkan", "vulkan", device="255", encoderBackend="vulkan", encoderDevice=0)
    encode("vulkan-device-fallback", "vulkan", "software", fallback="vulkan device 255",
           encoderBackend="vulkan", encoderDevice=255)
    encode("cuda-device-fallback", "vulkan", "software", fallback="cuda", encoderBackend="cuda", encoderDevice=255)
    encode("ffv1-remains-software", "vulkan", "software", encoding="ffv1Matroska")

    for name, encoding, settings, error in (
            ("unknown-backend", "h264Mp4", {"encoderBackend": "nvenc"}, "encoderBackend accepts"),
            ("non-string-backend", "h264Mp4", {"encoderBackend": False}, "encoderBackend accepts"),
            ("device-without-backend", "h264Mp4", {"encoderDevice": 0}, "encoderDevice requires"),
            ("device-with-software", "h264Mp4", {"encoderBackend": "software", "encoderDevice": 0}, "encoderDevice requires"),
            ("negative-device", "h264Mp4", {"encoderBackend": "vulkan", "encoderDevice": -1}, "Invalid video export value for encoderDevice"),
            ("device-above-limit", "h264Mp4", {"encoderBackend": "vulkan", "encoderDevice": 256}, "Invalid video export value for encoderDevice"),
            ("fractional-device", "h264Mp4", {"encoderBackend": "auto", "encoderDevice": 0.5}, "Invalid video export value for encoderDevice"),
            ("string-device", "h264Mp4", {"encoderBackend": "vulkan", "encoderDevice": "0"}, "Invalid video export value for encoderDevice"),
            ("ffv1-backend", "ffv1Matroska", {"encoderBackend": "software"}, "Only H.264 accepts"),
            ("ffv1-device", "ffv1Matroska", {"encoderDevice": 0}, "Only H.264 accepts")):
        request, movie = job(name, encoding, **settings)
        log = run_export(renderer, work, name, request, fail=True, env=process("vulkan"))
        message = log.read_text(encoding="utf-8", errors="replace")
        assert error in message, (name, message)
        assert not movie.exists() and not Path(f"{movie}.video.json").exists(), movie
        report["rejections"][name] = {"log": str(log), "expectedDiagnostic": error}
    assert hashes(pngs) == original and not list(work.glob(".container-video-*")), work
    return report


def linear(value):
    normalized = value / 255
    return normalized / 12.92 if normalized <= .04045 else ((normalized + .055) / 1.055) ** 2.4


def write_sensor_exr(path, png):
    with Image.open(png) as chart:
        rgb = chart.convert("RGB").tobytes()
    channels = [("B", 2), ("G", 2), ("InstanceID", 0), ("R", 2), ("SemanticID", 0), ("Z", 2)]

    def attribute(name, kind, value):
        return name.encode("ascii") + b"\0" + kind.encode("ascii") + b"\0" + struct.pack("<I", len(value)) + value

    channel_list = b"".join(name.encode("ascii") + b"\0" + struct.pack("<iB3xii", pixel_type, 0, 1, 1)
                            for name, pixel_type in channels) + b"\0"
    box = struct.pack("<4i", 0, 0, WIDTH - 1, HEIGHT - 1)
    header = (struct.pack("<II", 20000630, 2) + attribute("channels", "chlist", channel_list)
              + attribute("compression", "compression", b"\0") + attribute("dataWindow", "box2i", box)
              + attribute("displayWindow", "box2i", box) + attribute("lineOrder", "lineOrder", b"\0")
              + attribute("pixelAspectRatio", "float", struct.pack("<f", 1.0))
              + attribute("screenWindowCenter", "v2f", struct.pack("<2f", 0, 0))
              + attribute("screenWindowWidth", "float", struct.pack("<f", 1.0)) + b"\0")
    row_bytes = WIDTH * 4 * len(channels)
    offset = len(header) + 8 * HEIGHT
    table = struct.pack(f"<{HEIGHT}Q", *(offset + y * (row_bytes + 8) for y in range(HEIGHT)))
    lut = tuple(linear(value) for value in range(256))
    with path.open("wb") as stream:
        stream.write(header + table)
        for row in range(HEIGHT):
            stream.write(struct.pack("<ii", row, row_bytes))
            for name, _ in channels:
                if name in "RGB":
                    start = row * WIDTH * 3 + "RGB".index(name)
                    stream.write(struct.pack(f"<{WIDTH}f", *(lut[value] for value in rgb[start:start + WIDTH * 3:3])))
                elif name == "Z":
                    # Including missing depth ensures RGB export is never a depth mask.
                    stream.write(struct.pack(f"<{WIDTH}f", *([0.0] * WIDTH)))
                else:
                    stream.write(struct.pack(f"<{WIDTH}I", *([0] * WIDTH)))


def encode_recorded(renderer, ffmpeg, ffprobe, work, pngs):
    dataset = work / "recorded-sensor"
    dataset.mkdir()
    write_json(dataset / "dataset.json", {
        "schema": "container.sensor-camera-dataset", "version": 1, "sourceKind": "bim",
        "frameCount": len(pngs), "frameImagePattern": "frame-%08d.exr",
        "frameMetadataPattern": "frame-%08d.json", "labels": "labels.json",
        "colorSpace": "linear-sRGB", "depthUnits": "metres", "pixelOrigin": "top-left",
        "surfacePolicy": "opaque-and-alpha-mask", "timing": {"ticksPerSecond": 1000},
    })
    write_json(dataset / "labels.json", {
        "schema": "container.bim-sensor-labels", "version": 1, "backgroundId": 0,
        "sourceNamespace": "video-export-fixture", "metersPerRendererUnit": 1.0, "classes": [], "instances": [],
    })
    for index, (tick, png) in enumerate(zip(TIMED_TICKS, pngs, strict=True)):
        prefix = dataset / f"frame-{index:08d}"
        write_sensor_exr(prefix.with_suffix(".exr"), png)
        write_json(prefix.with_suffix(".json"), {
            "schema": "container.sensor-camera-frame", "version": 1, "sourceKind": "bim",
            "imageOrigin": "top-left", "backgroundId": 0, "sampleIndex": index, "tick": tick, "seconds": tick / 1000,
            "intrinsics": {"width": WIDTH, "height": HEIGHT, "fx": 120, "fy": 120,
                           "cx": WIDTH / 2, "cy": HEIGHT / 2, "nearMeters": .05, "farMeters": 20},
            "channels": {**dict.fromkeys("RGB", "scene-linear FLOAT"), "Z": "axial metres FLOAT",
                         "SemanticID": "UINT", "InstanceID": "UINT"},
        })
    sources = tuple(dataset.iterdir())
    before = hashes(sources)
    output = work / "recorded-vfr.mkv"
    run_export(renderer, work, "recorded-vfr-job",
               make_job("recordedCamera", dataset, output, color="linearToSrgb", sourceTimeBase=MILLISECOND))
    proof = check_movie(output, ffmpeg, ffprobe, codec="ffv1", source="recordedCamera", ticks=TIMED_TICKS,
                        frame_indices=range(len(pngs)), pts=TIMED_PTS, durations=TIMED_DURATIONS)
    assert hashes(sources) == before and set(dataset.iterdir()) == set(sources)
    return proof


def live_packet(image, sequence, tick):
    header = {
        "schema": "container.live-robot-sensors", "version": 1, "sequence": sequence,
        "tick": tick, "ticksPerSecond": 1000, "width": WIDTH, "height": HEIGHT,
        "fx": 120.0, "fy": 120.0, "cx": WIDTH / 2, "cy": HEIGHT / 2, "nearMeters": .05, "farMeters": 20.0,
        "worldFromCamera": [[0, -1, 0, 0], [0, 0, 1, 0], [-1, 0, 0, 0], [5, 0, 2, 1]],
        "positionMeters": [5.0, 0.0, 1.2], "yawRadians": 0.0,
        "linearMetersPerSecond": 0.0, "angularRadiansPerSecond": 0.0,
        "lidarRangesMeters": [], "lidarAngleMinRadians": 0.0, "lidarAngleIncrementRadians": 0.0,
        "session": "local-video-export-fixture", "robotId": "fixture/robot",
        "sourceNamespace": "video-export-fixture", "contact": None,
        "sceneSource": {"layers": [{"sha256": "a" * 64, "byteSize": 20}], "metersPerUnscaledRendererUnit": 1.0},
    }
    with Image.open(image) as chart:
        return (json.dumps(header).encode("utf-8") + b"\n" + chart.convert("RGB").tobytes()
                + struct.pack("<f", 1.0) * (WIDTH * HEIGHT))


def wait_for_live_export(process, log, ready, description):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise AssertionError(f"Live RGB export exited while waiting for {description}: "
                                 f"{log.read_text(errors='replace')}")
        if ready():
            return
        time.sleep(.02)
    raise AssertionError(f"Timed out waiting for {description}: {log.read_text(errors='replace')}")


def wait_for_live_encoder(process, log, work):
    # The receipt is opened only once the initial packet has reached the encoder.
    wait_for_live_export(process, log, lambda: any(work.glob(".container-video-*/receipt.json")),
                         "the initial packet to reach the encoder")


def publish_locked_packet(process, log, snapshot, packet, output):
    from bim_equipment_windows_runtime_regression import deny_snapshot_reads

    retry_message = "Live RGB snapshot temporarily unavailable. Retrying."
    pending = snapshot.with_suffix(".pending")
    pending.write_bytes(packet)
    initial_time = snapshot.stat().st_mtime_ns
    assert pending.stat().st_mtime_ns != initial_time, "The locked packet needs a new timestamp"
    with deny_snapshot_reads(pending):
        pending.replace(snapshot)
        published = snapshot.stat()
        assert published.st_size == len(packet), published
        wait_for_live_export(process, log, lambda: retry_message in log.read_text(errors="replace"),
                             "the producer to attempt reading the locked packet")
        assert not output.exists() and not output.with_suffix(output.suffix + ".video.json").exists(), output
    assert snapshot.stat().st_mtime_ns == published.st_mtime_ns and snapshot.read_bytes() == packet, snapshot
    return {"sha256": hashlib.sha256(packet).hexdigest(), "mtimeNanoseconds": published.st_mtime_ns,
            "readAttemptLog": str(log), "retryDiagnostic": retry_message}


def encode_live(renderer, ffmpeg, ffprobe, work, pngs, interrupt=False, *, verify_locked=False):
    snapshot = work / "live.sensors"
    sequences = (7, 8) if verify_locked else (7, 8, 10)
    ticks = TIMED_TICKS[:len(sequences)]
    output = work / "live-vfr.mkv"
    job = make_job("liveRgb", snapshot, output, liveQueueFrames=4)
    if not interrupt:
        job["liveMaxFrames"] = len(sequences)
    request = write_json(work / "live-job.json", job)
    log = work / "live-job.log"
    inputs = [live_packet(image, sequence, tick) for image, sequence, tick in zip(pngs, sequences, ticks)]
    write_snapshot(snapshot, inputs[0])
    process_group = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if os.name == "nt" else {
        "start_new_session": True}
    with log.open("wb") as stream:
        process = subprocess.Popen([str(renderer), "--export-video", str(request)], stdout=stream,
                                   stderr=subprocess.STDOUT, cwd=renderer.parent, **process_group)
        try:
            if verify_locked:
                wait_for_live_encoder(process, log, work)
                locked = publish_locked_packet(process, log, snapshot, inputs[1], output)
            else:
                for packet in inputs[1:]:
                    time.sleep(.5)
                    assert process.poll() is None, log
                    write_snapshot(snapshot, packet)
            if interrupt:
                time.sleep(.5)
                process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
            code = process.wait(25)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(10)
    assert code == 0, log
    proof = check_movie(output, ffmpeg, ffprobe, codec="ffv1", source="liveRgb", ticks=ticks,
                        frame_indices=sequences, pts=TIMED_PTS[:len(sequences)],
                        durations=(*TIMED_DURATIONS[:len(sequences) - 1], TIMED_DURATIONS[-1]),
                        stop="stopped" if interrupt else "sourceLimit", missing=0 if verify_locked else 1)
    if verify_locked:
        assert snapshot.stat().st_mtime_ns == locked["mtimeNanoseconds"] and snapshot.read_bytes() == inputs[1], snapshot
        proof["lockedSnapshot"] = locked
    return proof


def verify_malformed_live_packet(renderer, work, image):
    work.mkdir()
    snapshot, output = work / "live.sensors", work / "invalid-live.mkv"
    write_snapshot(snapshot, live_packet(image, 7, TIMED_TICKS[0]))
    request = write_json(work / "job.json", make_job("liveRgb", snapshot, output, liveMaxFrames=2))
    log = work / "renderer.log"
    with log.open("wb") as stream:
        process = subprocess.Popen([str(renderer), "--export-video", str(request)], stdout=stream,
                                   stderr=subprocess.STDOUT, cwd=renderer.parent)
        try:
            wait_for_live_encoder(process, log, work)
            write_snapshot(snapshot, b"broken\n")
            code = process.wait(10)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(10)
    reason = "Live robot sensors header must be a JSON object"
    assert code != 0 and reason in log.read_text(errors="replace"), log
    assert not output.exists() and not output.with_suffix(output.suffix + ".video.json").exists(), output
    assert not any(work.glob(".container-video-*")), "The failed export left staged output"
    return {"error": reason, "log": str(log), "publishedOutput": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--ffmpeg", type=Path, required=True, help="Independent FFmpeg CLI used only to decode results")
    parser.add_argument("--ffprobe", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--skip-h264", action="store_true", help="Run the FFV1 profile only")
    parser.add_argument("--backend-overrides", action="store_true",
                        help="Verify recipe overrides using OpenH264 and working Vulkan Video H.264 encoders")
    parser.add_argument("--vulkan-profile-validation", action="store_true",
                        help="Run only the four-frame Vulkan H.264 profile check with pinned strict validation")
    parser.add_argument("--vulkan-teardown-validation", action="store_true",
                        help="Strictly validate repeated Vulkan H.264 exports and active offline cancellation")
    parser.add_argument("--validation-layer-dir", type=Path,
                        help="Khronos validation layer directory required by --vulkan-profile-validation")
    parser.add_argument("--allow-queued-image-view-leak", action="store_true",
                        help="Explicitly allow only #931's exact six-VkImageView teardown leak; retain it as validationClean=false")
    parser.add_argument("--interrupt-live", action="store_true",
                        help="Gracefully stop live capture with a targeted console interrupt instead of a source limit")
    parser.add_argument("--verify-locked-live-input", action="store_true",
                        help="Also verify recovery from a Windows sharing lock and reject a malformed live packet")
    parser.add_argument("--cancellation-probe", type=Path,
                        help="Run the native cancellation probe against the generated calibrated capture")
    args = parser.parse_args()
    if args.vulkan_profile_validation or args.vulkan_teardown_validation:
        if (not args.validation_layer_dir or args.skip_h264 or args.backend_overrides or args.interrupt_live
                or args.verify_locked_live_input or args.cancellation_probe
                or (args.vulkan_profile_validation and args.vulkan_teardown_validation)):
            parser.error("Select one Vulkan validation suite with --validation-layer-dir and H.264 enabled")
        if args.vulkan_teardown_validation and args.allow_queued_image_view_leak:
            parser.error("--vulkan-teardown-validation does not accept the queued image-view leak")
        try:
            args.validation_layer_dir = args.validation_layer_dir.resolve(strict=True)
            layer = json.loads((args.validation_layer_dir / "VkLayer_khronos_validation.json").read_bytes())["layer"]
            args.validation_layer_library = (args.validation_layer_dir / layer["library_path"]).resolve(strict=True)
            if layer["name"] != "VK_LAYER_KHRONOS_validation" or not args.validation_layer_library.is_file():
                raise ValueError("Invalid Khronos validation layer manifest")
        except (OSError, KeyError, TypeError, ValueError) as error:
            parser.error(f"Could not select the Khronos validation layer: {error}")
    elif args.validation_layer_dir or args.allow_queued_image_view_leak:
        parser.error("--validation-layer-dir and --allow-queued-image-view-leak require a Vulkan validation suite")
    if args.verify_locked_live_input and os.name != "nt":
        parser.error("--verify-locked-live-input requires a native Windows filesystem")
    if args.backend_overrides and (args.skip_h264 or args.interrupt_live or args.verify_locked_live_input
                                   or args.cancellation_probe):
        parser.error("--backend-overrides runs a separate suite with H.264 enabled")
    renderer = args.renderer.resolve(strict=True)
    ffmpeg, ffprobe = args.ffmpeg.resolve(strict=True), args.ffprobe.resolve(strict=True)
    cancellation_probe = args.cancellation_probe.resolve(strict=True) if args.cancellation_probe else None
    work = args.output.resolve()
    work.mkdir(parents=True, exist_ok=False)
    if args.vulkan_teardown_validation:
        verify_vulkan_teardown_validation(args, renderer, ffmpeg, ffprobe, work)
        print(f"Repeated Vulkan H.264 exports and active cancellation passed with clean validation in {work}")
        return
    if args.vulkan_profile_validation:
        report = verify_vulkan_profile_validation(args, renderer, ffmpeg, ffprobe, work)
        qualifier = " with the explicitly accepted #931 image-view leak" if not report["vulkanValidation"]["validationClean"] else ""
        print(f"Vulkan H.264 profile and independent frame verification passed{qualifier} in {work}")
        return
    if args.backend_overrides:
        write_json(work / "results.json", verify_backend_overrides(renderer, ffmpeg, ffprobe, work))
        print(f"Native video backend overrides and independent frame verification passed in {work}")
        return
    report, pngs = encode_render_queue(renderer, ffmpeg, ffprobe, work, not args.skip_h264)
    report["recordedCamera"] = encode_recorded(renderer, ffmpeg, ffprobe, work, pngs)
    if cancellation_probe:
        dataset = work / "recorded-sensor"
        before = hashes(dataset.iterdir())
        report["recordedCancellation"] = json.loads(cli(cancellation_probe, work / "recorded-vfr-job.json",
                                                        work / "cancelled-recorded-video"))
        assert hashes(dataset.iterdir()) == before, "Cancellation changed the recorded camera source"
    report["liveRgb"] = encode_live(renderer, ffmpeg, ffprobe, work, pngs, args.interrupt_live)
    if args.verify_locked_live_input:
        lock_output = work / "locked-live"
        lock_output.mkdir()
        report["lockedLiveRgb"] = encode_live(renderer, ffmpeg, ffprobe, lock_output, pngs, verify_locked=True)
        report["malformedLiveRgb"] = verify_malformed_live_packet(renderer, work / "malformed-live", pngs[0])
    write_json(work / "results.json", report)
    print(f"Native video export and independent frame verification passed in {work}")


if __name__ == "__main__":
    main()

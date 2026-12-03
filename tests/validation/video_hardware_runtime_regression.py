#!/usr/bin/env python3
"""Compare concurrent native playback and video export across hardware policies."""

import argparse
from contextlib import ExitStack
import ctypes
from ctypes import wintypes
from dataclasses import dataclass
from fractions import Fraction
import json
import math
import os
from pathlib import Path
import subprocess
from tempfile import mkdtemp
import time

from PIL import Image

from camera_session_runtime_regression import make_numbered_chart, read_chart
from camera_workspace_windows_runtime_regression import PANEL, Workspace, build_probe as camera_probe, working_set
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import replace_once
from review_project_windows_runtime_regression import REPO
from review_scene_objects_windows_runtime_regression import fingerprint, require, write_json
from video_pts_fixtures import HEIGHT, PALETTE, WIDTH


RATE = (15, 24, 20, 30)
SCALE = 4
BASE = {"numerator": 1, "denominator": 60_000}
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
HARDWARE_KEYS = ("CONTAINER_VIDEO_DECODE", "CONTAINER_VIDEO_ENCODE",
                 "CONTAINER_VIDEO_DECODE_DEVICE", "CONTAINER_VIDEO_ENCODE_DEVICE")


@dataclass(frozen=True)
class Track:
    number: int
    name: str
    clip: Path
    queue: Path
    rate: int
    first_id: int
    count: int
    timestamps: tuple[Fraction, ...]


def command(args, *, env=None, timeout=60, creationflags=NO_WINDOW):
    result = subprocess.run(args, capture_output=True, env=env, timeout=timeout, creationflags=creationflags)
    require(result.returncode == 0, f"{Path(args[0]).name} failed: {result.stderr.decode(errors='replace')}")
    return result.stdout


def read_frames(ffprobe, path):
    report = json.loads(command([ffprobe, "-v", "error", "-select_streams", "v:0", "-show_streams", "-show_frames", "-of", "json", path]))
    stream, = report["streams"]
    base = Fraction(stream["time_base"])
    return stream, report["frames"], tuple(int(row["pts"]) * base for row in report["frames"])


def visible_frames(ffmpeg, path, count, tolerance=24):
    pixels = command([ffmpeg, "-nostdin", "-v", "error", "-hwaccel", "none", "-i", path, "-map", "0:v:0",
                      "-vf", f"scale={WIDTH}:{HEIGHT}:flags=neighbor", "-fps_mode", "passthrough", "-threads", "1",
                      "-pix_fmt", "rgb24", "-f", "rawvideo", "-"])
    stride = WIDTH * HEIGHT * 3
    require(len(pixels) == count * stride, f"Independent decoding returned the wrong frame count for {path.name}")
    ids, colors = [], []
    for offset in range(0, len(pixels), stride):
        def sample(x, y):
            at = offset + 3 * (y * WIDTH + x)
            return tuple(pixels[at:at + 3])
        ids.append(read_chart(sample, f"{path.name} at decoded frame {offset // stride}", tolerance))
        colors.append([sample(x, y) for x, y, _ in PALETTE])
    return ids, colors


def make_tracks(args, work):
    options = ["-nostdin", "-hide_banner", "-v", "error", "-y"]
    tracks = []
    width, height = WIDTH * SCALE, HEIGHT * SCALE
    charts = work / "charts"
    charts.mkdir()
    for number, rate in enumerate(RATE, start=1):
        first_id = (number - 1) * 160
        directory = charts / f"feed-{number}"
        directory.mkdir()
        for index in range(args.frames):
            path = directory / f"frame-{index:04d}.png"
            make_numbered_chart(directory, first_id + index)
            compact = directory / f"chart-{first_id + index:03d}.png"
            with Image.open(compact) as image:
                image.resize((width, height), Image.Resampling.NEAREST).save(path)
            compact.unlink()
        clip = work / f"camera-{number}.mp4"
        reorder = number in (2, 4)
        command([args.x264, *options, "-framerate", str(rate), "-i", directory / "frame-%04d.png",
                 "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p", "-threads", "1", "-an", "-c:v", "libx264",
                 "-preset", "veryfast", "-crf", "14", "-profile:v", "high" if reorder else "baseline",
                 "-bf", "2" if reorder else "0", "-g", str(rate), "-sc_threshold", "0", "-colorspace", "bt709",
                 "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv", clip])
        stream, frames, pts = read_frames(args.ffprobe, clip)
        must_pts = tuple(Fraction(tick, rate) for tick in range(args.frames))
        require(stream["codec_name"] == "h264" and stream["pix_fmt"] == "yuv420p"
                and (stream["width"], stream["height"]) == (width, height) and pts == must_pts
                and any(frame["pict_type"] == "B" for frame in frames) == reorder,
                f"Invalid timing, coded profile or dimensions in the source clip {clip.name}")
        ids, _ = visible_frames(args.ffmpeg, clip, args.frames)
        require(ids == list(range(first_id, first_id + args.frames)), f"Unexpected visible source counters in {clip.name}")
        queue = directory / "render-queue.json"
        write_json(queue, {"version": 1, "timeBase": {"numerator": 1, "denominator": rate}, "frames": [
            {"path": f"frame-{index:04d}.png", "tick": index, "frameIndex": index + 1, "includesUi": False}
            for index in range(args.frames)
        ]})
        tracks.append(Track(number, clip.name, clip, queue, rate, first_id, args.frames, pts))
    file444 = work / "unsupported-high444.mp4"
    command([args.x264, *options, "-i", tracks[0].clip, "-an", "-c:v", "libx264", "-threads", "1", "-crf", "10",
             "-pix_fmt", "yuv444p", "-profile:v", "high444", "-colorspace", "bt709", "-color_range", "tv", file444])
    converted, _, pts = read_frames(args.ffprobe, file444)
    require(converted["profile"].startswith("High 4:4:4") and converted["pix_fmt"] == "yuv444p"
            and pts == tracks[0].timestamps, "Unsupported probe did not encode the High 4:4:4 track")
    ids, _ = visible_frames(args.ffmpeg, file444, tracks[0].count)
    require(ids == list(range(tracks[0].first_id, tracks[0].first_id + tracks[0].count)), "The unsupported-profile fixture lost chart IDs")
    return tracks, file444


def make_cropped_track(args, work):
    # Put the numbered chart strictly inside the intended picture. Any retained
    # left or top padding changes the chart's position and expected colors.
    path = work / "cropped-fixture"
    path.mkdir()
    count, rate, first = 12, 25, 800
    for index in range(count):
        make_numbered_chart(path, first + index)
        chart = path / f"chart-{first + index:03d}.png"
        input_frame = Image.new("RGB", (320, 240), (226, 32, 217))
        with Image.open(chart) as image:
            input_frame.paste(image.resize((256, 224), Image.Resampling.NEAREST), (64, 16))
        input_frame.save(path / f"frame-{index:03d}.png")
    source, cropped = path / "coded.mp4", path / "crop-left64-top16.mp4"
    options = ["-nostdin", "-hide_banner", "-v", "error", "-y"]
    command([args.x264, *options, "-framerate", str(rate), "-i", path / "frame-%03d.png", "-an", "-c:v", "libx264",
             "-threads", "1", "-crf", "10", "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p",
             "-color_range", "tv", "-colorspace", "bt709", "-profile:v", "high", source])
    command([args.ffmpeg, *options, "-i", source, "-an", "-c:v", "copy", "-bsf:v",
             "h264_metadata=crop_left=64:crop_top=16", cropped])
    coded, _, _ = read_frames(args.ffprobe, source)
    display, _, pts = read_frames(args.ffprobe, cropped)
    require((coded["width"], coded["height"]) == (320, 240) and (display["width"], display["height"]) == (256, 224)
            and pts == tuple(Fraction(index, rate) for index in range(count)), "The SPS crop fixture has wrong geometry or PTS")
    ids, _ = visible_frames(args.ffmpeg, cropped, count)
    require(ids == list(range(first, first + count)), "The CPU decoder did not show the chart inside the cropped picture")
    return Track(1, cropped.name, cropped, path / "unused-queue.json", rate, first, count, pts)


def hardware_settings(decode, encode, *, vk_icd=None):
    settings = {name: value for name, value in os.environ.items() if name not in HARDWARE_KEYS}
    settings.update({"CONTAINER_VIDEO_DECODE": decode, "CONTAINER_VIDEO_ENCODE": encode,
                     "VK_LOADER_LAYERS_DISABLE": "~implicit~"})
    if vk_icd:
        settings["VK_DRIVER_FILES"] = str(vk_icd)
    return settings


def cpu_seconds(process):
    get_times = ctypes.windll.kernel32.GetProcessTimes
    get_times.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(wintypes.FILETIME)] * 4
    get_times.restype = wintypes.BOOL
    creation, exit_time, kernel, user = (wintypes.FILETIME() for _ in range(4))
    if not get_times(int(process._handle), *(ctypes.byref(value) for value in (creation, exit_time, kernel, user))):
        raise ctypes.WinError()
    return sum((value.dwHighDateTime << 32) + value.dwLowDateTime for value in (kernel, user)) / 10_000_000


def hardware_details(value, expected, label, *, fallback=False):
    require(set(value) >= {"backend", "device", "reason", "surfaceLimit"} and value["backend"] == expected,
            f"{label} selected unexpected video hardware: {value}")
    if expected != "software":
        require(value["device"] and 0 < value["surfaceLimit"] <= 64, f"{label} did not identify a bounded hardware device: {value}")
    elif fallback:
        require(value["reason"], f"{label} omitted the reason for software fallback")
    return value


def export_job(track, output, *, encoding="h264Mp4"):
    return {"version": 1, "source": "renderQueue", "input": str(track.queue), "output": str(output),
            "width": WIDTH * SCALE, "height": HEIGHT * SCALE, "encoding": encoding,
            **({"bitrate": 5_000_000} if encoding == "h264Mp4" else {}),
            "timing": "cfr", "timeBase": BASE, "frameRate": {"numerator": track.rate, "denominator": 1},
            "orientation": "topLeft", "color": "displaySrgb", "includesUi": False}


def stop_owned(process):
    if process.poll() is None:
        process.kill()
        process.wait(15)


@dataclass
class Export:
    process: subprocess.Popen
    track: Track
    movie: Path
    log: Path
    start: float
    peak_bytes: int = 0
    finish: float = 0.0

    def observe(self):
        if self.finish:
            return True
        if self.process.poll() is not None:
            self.finish = time.monotonic()
            return True
        try:
            self.peak_bytes = max(self.peak_bytes, working_set(self.process)["peakWorkingSetBytes"])
        except OSError:
            if self.process.poll() is None:
                raise
        return False


def launch_exports(stack, args, folder, tracks, env, *, encoding="h264Mp4"):
    folder.mkdir()
    exports = []
    for track in tracks:
        suffix = ".mp4" if encoding == "h264Mp4" else ".mkv"
        movie = folder / f"export-{track.number}{suffix}"
        spec = folder / f"export-{track.number}.json"
        write_json(spec, export_job(track, movie, encoding=encoding))
        log = spec.with_suffix(".log")
        with log.open("wb") as stream:
            start = time.monotonic()
            process = subprocess.Popen([args.renderer, "--export-video", spec], cwd=args.renderer.parent,
                                       env=env, stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                                       creationflags=NO_WINDOW)
        stack.callback(stop_owned, process)
        exports.append(Export(process, track, movie, log, start))
    return exports


def verify_export(args, export, expected_hardware, *, fallback=False):
    require(export.process.returncode == 0, f"Native video export failed: {export.log.read_text(errors='replace')}")
    clip = export.track
    receipt = json.loads(export.movie.with_suffix(export.movie.suffix + ".video.json").read_bytes())
    encode = hardware_details(receipt["encodeHardware"], expected_hardware, export.movie.name, fallback=fallback)
    require(receipt["framesWritten"] == clip.count and receipt["missingSourceFrames"] == receipt["droppedQueueFrames"] == 0
            and receipt["stopReason"] == "complete" and receipt["includesUi"] is False, "The native export lost or added frames")
    base = Fraction(receipt["timeBase"]["numerator"], receipt["timeBase"]["denominator"])
    expected = tuple(Fraction(tick, clip.rate) for tick in range(clip.count))
    require(tuple(row["outputPts"] * base for row in receipt["frames"]) == expected
            and all(row["durationPts"] * base == Fraction(1, clip.rate) for row in receipt["frames"])
            and [row["frameIndex"] for row in receipt["frames"]] == list(range(1, clip.count + 1)),
            "The native export receipt did not preserve source order and exact coded presentation times")
    stream, _, pts = read_frames(args.ffprobe, export.movie)
    codec = "h264" if export.movie.suffix == ".mp4" else "ffv1"
    require(stream["codec_name"] == codec and pts == expected
            and (stream["width"], stream["height"]) == (WIDTH * SCALE, HEIGHT * SCALE),
            "Independent ffprobe disagreed with the actual exported stream profile, presentation clock or dimensions")
    ids, colors = visible_frames(args.ffmpeg, export.movie, clip.count)
    require(ids == list(range(clip.first_id, clip.first_id + clip.count)), "Independent export decoding showed reordered or wrong source content")
    elapsed = export.finish - export.start
    return {"movie": str(export.movie), "visibleIds": ids, "colors": colors, "pts": [str(value) for value in pts],
            "hardware": encode, "seconds": elapsed, "cpuSeconds": cpu_seconds(export.process),
            "peakWorkingSetBytes": export.peak_bytes, "framesPerSecond": clip.count / elapsed}


def build_hardware_probe(build, work):
    def gui(code):
        for expression, label in [
            ('ImGui::BeginMenu("View")', "View menu"),
            ('ImGui::MenuItem("Camera player", nullptr, liveCamerasVisible_)', PANEL),
        ]:
            code = replace_once(code, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')
        return code
    return camera_probe(build, work, gui_probe=gui)


def file_tile(document, name):
    return next((row for row in document.get("cameraPlayer", {}).get("tiles", [])
                 if row["source"] == "file" and row["cameraId"] == name), None)


def video_ready(tile):
    return (tile and tile["visible"] and tile["presentedSerial"] > 0 and tile.get("decodeHardware")
            and (tile["width"], tile["height"]) == (WIDTH * SCALE, HEIGHT * SCALE))


def ns(seconds):
    return math.floor(seconds * 1_000_000_000 + Fraction(1, 2))


class HardwarePlayer(Workspace):
    def launch_panel(self):
        self.click("View menu")
        self.click(PANEL)
        self.editor.wait("native Camera player window created", lambda: self.ui().get("cameraPanelSize"))
        width, height = self.ui()["nativeClientSize"]
        self.editor.keyboard("camera-layout", position=[20, 32], size=[width - 48, height - 60])
        self.set_sources(True)

    def record(self, target, backend, *, fallback=False):
        start = time.monotonic()
        self.enter("##CameraRecordingPath", target)
        snapshot = self.wait(f"first decoded {target.name} frame", lambda doc: video_ready(file_tile(doc, target.name)))
        tile = file_tile(snapshot, target.name)
        hardware_details(tile["decodeHardware"], backend, target.name, fallback=fallback)
        return tile["id"], time.monotonic() - start

    def seek_witnesses(self, tracks):
        matching = {}
        for clip in tracks:
            index = 3 + clip.number * 4
            start = time.monotonic()
            tile_id = file_tile(self.observe(), clip.name)["id"]
            time_ns = ns(clip.timestamps[index])
            self.enter(f"##CameraTileTimeNs:{tile_id}", time_ns)
            self.wait(f"exact seek to {clip.name} PTS", lambda doc: file_tile(doc, clip.name)["frameTimeNs"] == time_ns)
            matching[clip.name] = {"index": index, "timeNs": time_ns, "seekSeconds": time.monotonic() - start}
        measured = self.observe()
        screenshot = self.capture("four-seeked-camera-frames", {
            name: (file_tile(measured, name), {next(track.first_id for track in tracks if track.name == name) + row["index"]})
            for name, row in matching.items()
        })
        return matching, screenshot


def playback_and_export(args, probe, work, tracks, file444, decode, encode, label):
    folder = work / label
    folder.mkdir()
    (folder / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**hardware_settings(decode, encode), "VK_LAYER_SETTINGS_PATH": str(folder), "VK_LOADER_DEBUG": "layer"}
    flags = ["--hidden", "--validation", "--width", "1660", "--height", "2240", "--msaa", "1",
             "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
             "--render-technique", "deferred-raster", "--sky", "plain", "--asset-cache-dir", str(work / "cache"),
             "--model", str(REPO / "models/validation/cornell_box_local_light.gltf")]
    editor = CaptureEditor(probe, folder / "editor", env, flags)
    player = HardwarePlayer(editor)
    try:
        player.launch_panel()
        runs = {}
        for clip in tracks:
            tile, latency = player.record(clip.clip, decode)
            runs[clip.name] = {"tile": tile, "openSeconds": latency}
        player.set_sources(False)
        seek_data, screenshot = player.seek_witnesses(tracks)
        loaded = player.observe()
        if args.expected_revision:
            require(loaded["build"]["revision"] == args.expected_revision, f"Unexpected native build: {loaded['build']}")
        cpu_before = cpu_seconds(editor.process)
        start = time.monotonic()
        for run in runs.values():
            player.click(f"Play:{run['tile']}")
        playing = player.wait("four advancing video playback instances", lambda doc:
                              all(file_tile(doc, clip.name)["playing"] for clip in tracks), timeout=12)
        with ExitStack() as stack:
            jobs = launch_exports(stack, args, folder / "exports", tracks, env)
            deadline = time.monotonic() + 35
            while True:
                finished = [job.observe() for job in jobs]
                latest = player.observe()
                require(time.monotonic() <= deadline, "Concurrent video export did not finish in time")
                if all(finished) and all(file_tile(latest, clip.name)["presentedFrames"] >
                                         file_tile(playing, clip.name)["presentedFrames"] for clip in tracks):
                    break
            elapsed = time.monotonic() - start
            player_metrics = {"seconds": elapsed, "cpuSeconds": cpu_seconds(editor.process) - cpu_before, **working_set(editor.process)}
            for clip in tracks:
                last, initial = file_tile(latest, clip.name), file_tile(loaded, clip.name)
                presented = last["presentedFrames"] - initial["presentedFrames"]
                require(presented > 0, f"Playback of {clip.name} stopped while other media was encoded")
                runs[clip.name].update({**seek_data[clip.name], "presentedFrames": presented,
                                       "presentedFramesPerSecond": presented / elapsed,
                                       "hardware": hardware_details(last["decodeHardware"], decode, clip.name)})
            exports = [verify_export(args, job, encode) for job in jobs]
        unsupported = None
        if decode != "software":
            player.set_columns(2, 3)
            player.set_sources(True)
            tile_id, seconds = player.record(file444, "software", fallback=True)
            player.set_sources(False)
            alongside = player.wait("both software and hardware decoder tiles remain presented", lambda doc:
                                    all(video_ready(file_tile(doc, clip.name)) for clip in tracks))
            for clip in tracks:
                hardware_details(file_tile(alongside, clip.name)["decodeHardware"], decode, clip.name)
            player.click(f"Pin:{tile_id}")
            witness = player.wait("unsupported high-444 file still presents on a software tile", lambda doc:
                                  video_ready(file_tile(doc, file444.name)) and doc["cameraPlayer"]["pinnedTile"] == tile_id)
            tile = file_tile(witness, file444.name)
            unsupported = {"openSeconds": seconds, "hardware": tile["decodeHardware"],
                           "screenshot": player.capture("unsupported-profile-software-fallback", {file444.name: (tile, {0})})}
        editor.close()
        return {"build": loaded["build"], "gpu": loaded["gpu"], "tracks": runs, "seekScreenshot": screenshot,
                "playback": player_metrics, "exports": exports, "unsupportedProfile": unsupported}
    finally:
        stop_owned(editor.process)


def max_rgb_delta(first, second):
    return max(abs(one - two) for frames in zip(first, second, strict=True)
               for colors in zip(*frames, strict=True) for one, two in zip(*colors, strict=True))


def compare_exports(software, hardware):
    checks = []
    for base, accelerated in zip(software["exports"], hardware["exports"], strict=True):
        require(base["visibleIds"] == accelerated["visibleIds"] and base["pts"] == accelerated["pts"],
                "Hardware and software exported differing ordered camera frames or presentation times")
        delta = max_rgb_delta(base["colors"], accelerated["colors"])
        require(delta <= 28, f"Hardware encode color deviated from software by {delta} levels")
        checks.append({"movie": accelerated["movie"], "maximumRgbPatchDelta": delta})
    require(all(row["timeNs"] == software["tracks"][name]["timeNs"] for name, row in hardware["tracks"].items()),
            "Native software and hardware playback used different selected presentation timestamps")
    return checks


def run_api_probe(args, work, label, tracks, *, decode, encode, expected_decode, expected_encode,
                  unsupported=None, no_video_icd=None, encode_device=None):
    folder = work / label
    folder.mkdir()
    env = hardware_settings(decode, encode, vk_icd=no_video_icd)
    if encode_device is not None:
        env["CONTAINER_VIDEO_ENCODE_DEVICE"] = str(encode_device)
    output = folder / "api-output.json"
    diagnostic = output.with_suffix(".log")
    start = time.monotonic()
    with output.open("wb") as stream, diagnostic.open("wb") as log:
        process = subprocess.Popen([args.media_probe, folder, *(track.clip for track in tracks)],
                                   env=env, stdin=subprocess.DEVNULL, stdout=stream, stderr=log, creationflags=NO_WINDOW)
        try:
            peak = 0
            while process.poll() is None:
                try:
                    peak = max(peak, working_set(process)["peakWorkingSetBytes"])
                except OSError:
                    if process.poll() is None:
                        raise
                require(time.monotonic() - start < 55.0, f"Production API benchmark stalled: {diagnostic}")
                time.sleep(0.01)
            require(process.returncode == 0, f"Production API benchmark failed: {output.read_text(errors='replace')}")
            timing = {"wallSeconds": time.monotonic() - start, "cpuSeconds": cpu_seconds(process), "peakWorkingSetBytes": peak}
        finally:
            stop_owned(process)
    data = json.loads(output.read_bytes())
    frames_written = 0
    for index, (track, trial) in enumerate(zip(tracks, data["tracks"], strict=True), start=1):
        hardware_details(trial["decodeHardware"], expected_decode, track.name, fallback=expected_decode != decode)
        hardware_details(trial["encodeHardware"], expected_encode, track.name, fallback=expected_encode != encode)
        if encode_device is not None:
            require("device" in trial["encodeHardware"]["reason"].casefold(),
                    "Unavailable encode device fallback did not identify a device selection problem")
        if unsupported:
            require(trial["pixelFormat"] == unsupported, f"Unexpected coded profile in fallback case {label}")
        source = Fraction(trial["timeBase"]["numerator"], trial["timeBase"]["denominator"])
        encoded = Fraction(trial["encodeTimeBase"]["numerator"], trial["encodeTimeBase"]["denominator"])
        frames = trial["frames"]
        ids = list(range(track.first_id, track.first_id + track.count))
        require([row["id"] for row in frames] == ids and tuple(row["pts"] * source for row in frames) == track.timestamps
                and tuple(row["encodedPts"] * encoded for row in frames) == track.timestamps,
                f"The production media API changed camera sequence or PTS for {track.name}")
        frames_written += len(frames)
        for row in frames:
            hardware_details(row["hardware"], expected_decode, track.name, fallback=expected_decode != decode)
            require(max_rgb_delta([row["rgb"]], [[rgb for _, _, rgb in PALETTE]]) <= 24,
                    f"The native media API returned incorrect RGB for {track.name}")
        movie = folder / f"probe-{index}.mp4"
        _, _, independent_pts = read_frames(args.ffprobe, movie)
        own_ids, _ = visible_frames(args.ffmpeg, movie, track.count)
        require(independent_pts == track.timestamps and own_ids == ids,
                f"Independent decoding disagreed with the benchmark output {movie.name}")
    timing["framesPerSecond"] = frames_written / data["seconds"]
    return {"tracks": data["tracks"], "metrics": timing, "rawReport": str(output)}


def run_no_video_device(args, work, tracks):
    env = hardware_settings("vulkan", "vulkan", vk_icd=args.no_video_icd)
    known = command([args.vulkaninfo], env=env, creationflags=0).decode("utf-8", errors="replace")
    require("deviceName" in known and "VK_KHR_video_queue" not in known, "Specified ICD does not identify a Vulkan device without video")
    status = run_api_probe(args, work, "vulkan-without-video-extensions", [tracks[0]], decode="vulkan", encode="vulkan",
                           expected_decode="software", expected_encode="software", no_video_icd=args.no_video_icd)
    status["devices"] = [line.strip() for line in known.splitlines() if "deviceName" in line]
    return status


def verify_ffv1_fallback(args, work, backend, track):
    with ExitStack() as stack:
        job, = launch_exports(stack, args, work / "ffv1-software-fallback", [track], hardware_settings(backend, backend),
                              encoding="ffv1Matroska")
        until = time.monotonic() + 40
        while not job.observe():
            require(time.monotonic() < until, "FFV1 fallback stalled")
            time.sleep(0.01)
        return verify_export(args, job, "software", fallback=True)


def compare_api(software, accelerated):
    comparisons = []
    for base, fast in zip(software["tracks"], accelerated["tracks"], strict=True):
        first, second = base["frames"], fast["frames"]
        require([row["id"] for row in first] == [row["id"] for row in second]
                and [row["pts"] for row in first] == [row["pts"] for row in second],
                "The actual hardware decoder changed presentation order or PTS")
        delta = max_rgb_delta([row["rgb"] for row in first], [row["rgb"] for row in second])
        require(delta <= 24, f"Actual software and hardware decoded video differ by {delta} RGB levels")
        comparisons.append(delta)
    return comparisons


def verify_crop(args, work, source, backend):
    results = {}
    for mode in ("software", backend):
        value = json.loads(command([args.media_probe, "-", source.clip], env=hardware_settings(mode, "software")))
        result, = value["tracks"]
        hardware_details(result["decodeHardware"], mode, source.name)
        require((result["width"], result["height"]) == (256, 224), "Decoder description exposed the coded crop extent")
        base = Fraction(result["timeBase"]["numerator"], result["timeBase"]["denominator"])
        require(tuple(row["pts"] * base for row in result["frames"]) == source.timestamps
                and [row["id"] for row in result["frames"]] == list(range(source.first_id, source.first_id + source.count)),
                "Decoder did not preserve the cropped chart positions and exact indexed PTS")
        for frame in [*result["frames"], result["seek"]]:
            hardware_details(frame["hardware"], mode, source.name)
            require((frame["width"], frame["height"], frame["rgbaBytes"]) == (256, 224, 256 * 224 * 4)
                    and max_rgb_delta([frame["rgb"]], [[rgb for _, _, rgb in PALETTE]]) <= 24,
                    "Decoded crop did not produce tightly packed visible RGBA with correct colors")
        expected = result["frames"][5]
        require(result["seek"] == {key: value for key, value in expected.items() if key != "durationPts"},
                "Seeking after the cropped stream ended changed the selected frame or layout")
        results[mode] = result
    colors = max_rgb_delta([row["rgb"] for row in results["software"]["frames"]],
                           [row["rgb"] for row in results[backend]["frames"]])
    require(colors <= 24, "Software and hardware apply different SPS crop color handling")
    report = {"source": str(source.clip), "visibleDimensions": [256, 224], "maximumRgbPatchDelta": colors,
              "decoders": results}
    write_json(work / "crop-results.json", report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for label in ("build-dir", "output-dir", "x264", "ffmpeg", "ffprobe"):
        parser.add_argument("--" + label, type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private editor probe executable")
    parser.add_argument("--media-probe", type=Path, help="Use the explicitly built video_hardware_probe target")
    parser.add_argument("--backend", default="vulkan", choices=("vulkan", "cuda"))
    parser.add_argument("--expected-revision")
    parser.add_argument("--frames", type=int, default=120)
    parser.add_argument("--no-video-icd", type=Path, help="Vulkan ICD without video extensions, such as a local SwiftShader installation")
    parser.add_argument("--vulkaninfo", default="vulkaninfo")
    parser.add_argument("--fixture-only", action="store_true", help="Prepare and independently validate the fixture without launching the native app")
    parser.add_argument("--api-only", action="store_true", help="Run only the production media API benchmark and its fallback witnesses")
    args = parser.parse_args()
    require(12 <= args.frames <= 160 and (args.fixture_only or args.api_only or args.frames >= 96),
            "Use 12 to 160 frames or at least 96 for interactive playback")
    require(not (args.fixture_only and args.api_only), "Select only one restricted test mode")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    args.build_dir = args.build_dir.resolve(strict=True)
    args.renderer = (args.build_dir / "VulkanSceneRenderer.exe").resolve(strict=True)
    if not args.media_probe:
        args.media_probe = args.build_dir / "tests" / "video_hardware_probe.exe"
    for name in ("x264", "ffmpeg", "ffprobe", "no_video_icd", "probe_exe", "media_probe"):
        path = getattr(args, name)
        if path is not None and not (name == "media_probe" and args.fixture_only):
            setattr(args, name, path.resolve(strict=True))
    work = Path(mkdtemp(prefix="video-hardware-", dir=args.output_dir.resolve()))
    print(f"Native hardware video evidence {work}", flush=True)
    tracks, file444 = make_tracks(args, work)
    cropped = make_cropped_track(args, work)
    original = {track.name: fingerprint(track.clip) for track in tracks}
    report = {"tracks": original, "unsupportedProfile": str(file444), "croppedSource": str(cropped.clip)}
    if not args.fixture_only:
        backend = args.backend
        sw = run_api_probe(args, work, "api-software", tracks, decode="software", encode="software",
                           expected_decode="software", expected_encode="software")
        accelerated = run_api_probe(args, work, "api-" + backend, tracks, decode=backend, encode=backend,
                                    expected_decode=backend, expected_encode=backend)
        decode_only = run_api_probe(args, work, "api-hardware-decode-only", tracks, decode=backend, encode="software",
                                    expected_decode=backend, expected_encode="software")
        unavailable_encode = run_api_probe(args, work, "api-unavailable-encode-device", tracks,
                                           decode=backend, encode=backend, encode_device=255,
                                           expected_decode=backend, expected_encode="software")
        handling = run_api_probe(args, work, "api-unsupported-decoding", [Track(
            tracks[0].number, file444.name, file444, tracks[0].queue, tracks[0].rate, tracks[0].first_id, tracks[0].count,
            tracks[0].timestamps)], decode=backend, encode=backend, expected_decode="software", expected_encode=backend,
            unsupported="yuv444p")
        report["mediaApi"] = {"software": sw, backend: accelerated, "decodeOnly": decode_only, "unsupportedDecode": handling,
                              "unavailableEncodeDevice": unavailable_encode,
                              "maximumRgbPatchDeltas": compare_api(sw, accelerated),
                              "unavailableEncodeRgbPatchDeltas": compare_api(sw, unavailable_encode)}
        report["ffv1SoftwareFallback"] = verify_ffv1_fallback(args, work, backend, tracks[2])
        report["croppedDecode"] = verify_crop(args, work, cropped, backend)
        if args.no_video_icd:
            report["noVideoExtensions"] = run_no_video_device(args, work, tracks)
    if not (args.fixture_only or args.api_only):
        probe = args.probe_exe or build_hardware_probe(args.build_dir, work)
        sw = playback_and_export(args, probe, work, tracks, file444, "software", "software", "ui-software")
        accelerated = playback_and_export(args, probe, work, tracks, file444, args.backend, args.backend, "ui-" + args.backend)
        report["nativeCameraPlayer"] = {"software": sw, args.backend: accelerated, "parity": compare_exports(sw, accelerated),
                                        "probeExecutable": str(probe)}
    require({track.name: fingerprint(track.clip) for track in tracks} == original, "Hardware comparison changed the source camera files")
    write_json(work / "results.json", report)
    print("Video hardware regression passed", flush=True)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Compare concurrent native playback and video export across hardware policies."""

import argparse
from contextlib import ExitStack
import ctypes
from ctypes import wintypes
from dataclasses import dataclass
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import re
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
MAX_CHART_RGB_DELTA = 24
MAX_EXPORTED_BACKEND_DELTA = 28
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
HARDWARE_KEYS = ("CONTAINER_VIDEO_DECODE", "CONTAINER_VIDEO_ENCODE",
                 "CONTAINER_VIDEO_DECODE_DEVICE", "CONTAINER_VIDEO_ENCODE_DEVICE")
MISSING_VULKAN_ENCODE_QUEUE = "The selected Vulkan device has no H.264 encode queue."
VULKAN_VIDEO_QUEUE_EXTENSION = "VK_KHR_video_queue"
VULKAN_H264_DECODE_EXTENSIONS = {VULKAN_VIDEO_QUEUE_EXTENSION, "VK_KHR_video_decode_queue", "VK_KHR_video_decode_h264"}
VULKAN_H264_ENCODE_EXTENSIONS = {VULKAN_VIDEO_QUEUE_EXTENSION, "VK_KHR_video_encode_queue", "VK_KHR_video_encode_h264"}
MASKED_VULKAN_EXTENSIONS = {"VK_KHR_video_encode_queue", "VK_KHR_video_encode_h264", "VK_KHR_video_encode_h265", "VK_KHR_video_encode_av1"}
ZERO_VULKAN_UUID = "00000000-0000-0000-0000-000000000000"
VULKAN_UUID_PATTERN = re.compile(r"[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}")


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


def visible_frames(ffmpeg, path, count, tolerance=MAX_CHART_RGB_DELTA):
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


def make_chart_queue(directory, first_id, count, rate):
    directory.mkdir()
    size = (WIDTH * SCALE, HEIGHT * SCALE)
    for index in range(count):
        chart_id = first_id + index
        make_numbered_chart(directory, chart_id)
        compact = directory / f"chart-{chart_id:03d}.png"
        with Image.open(compact) as image:
            image.resize(size, Image.Resampling.NEAREST).save(directory / f"frame-{index:04d}.png")
        compact.unlink()
    queue = directory / "render-queue.json"
    write_json(queue, {"version": 1, "timeBase": {"numerator": 1, "denominator": rate}, "frames": [
        {"path": f"frame-{index:04d}.png", "tick": index, "frameIndex": index + 1, "includesUi": False}
        for index in range(count)
    ]})
    return queue


def make_tracks(args, work, *, include_unsupported=True):
    options = ["-nostdin", "-hide_banner", "-v", "error", "-y"]
    tracks = []
    width, height = WIDTH * SCALE, HEIGHT * SCALE
    charts = work / "charts"
    charts.mkdir()
    for number, rate in enumerate(RATE, start=1):
        first_id = (number - 1) * 160
        directory = charts / f"feed-{number}"
        queue = make_chart_queue(directory, first_id, args.frames, rate)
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
        tracks.append(Track(number, clip.name, clip, queue, rate, first_id, args.frames, pts))
    if not include_unsupported:
        return tracks, None

    # Reserve 640–799 so a texture from another tile cannot satisfy the fallback screenshot's chart check.
    first_id, rate = 640, RATE[0]
    directory = charts / "unsupported-high444"
    queue = make_chart_queue(directory, first_id, args.frames, rate)
    unsupported = work / "unsupported-high444.mp4"
    command([args.x264, *options, "-framerate", str(rate), "-i", directory / "frame-%04d.png",
             "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv444p", "-threads", "1", "-an",
             "-c:v", "libx264", "-crf", "10", "-profile:v", "high444", "-colorspace", "bt709",
             "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv", unsupported])
    stream, _, pts = read_frames(args.ffprobe, unsupported)
    require(stream["codec_name"] == "h264" and stream["profile"].startswith("High 4:4:4")
            and stream["pix_fmt"] == "yuv444p" and (stream["width"], stream["height"]) == (width, height)
            and pts == tracks[0].timestamps, "Unsupported probe did not encode the expected High 4:4:4 track")
    ids, _ = visible_frames(args.ffmpeg, unsupported, args.frames)
    require(ids == list(range(first_id, first_id + args.frames)), "The unsupported-profile fixture lost chart IDs")
    return tracks, Track(len(tracks) + 1, unsupported.name, unsupported, queue, rate, first_id, args.frames, pts)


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


def make_vulkan_format_fixtures(args, work):
    count = 12
    rates = (12, 24)
    small = (384, 224, "yuv420p", "high")
    cases = {"resize": (small, (576, 336, "yuv420p", "high")),
             "unsupportedChroma": (small, (384, 224, "yuv444p", "high444"))}
    options = ["-nostdin", "-hide_banner", "-v", "error"]
    fixtures = {}
    for name, formats in cases.items():
        directory = work / name
        directory.mkdir()
        timeline = []
        layout = []
        for segment, (rate, (width, height, pixel_format, profile)) in enumerate(zip(rates, formats, strict=True)):
            charts = directory / f"charts-{segment}"
            charts.mkdir()
            for index in range(count):
                chart_id = segment * count + index
                make_numbered_chart(charts, chart_id)
                with Image.open(charts / f"chart-{chart_id:03d}.png") as chart:
                    chart.resize((width, height), Image.Resampling.NEAREST).save(charts / f"frame-{index:02d}.png")
            part = directory / f"segment-{segment}.mp4"
            command([args.x264, *options, "-framerate", str(rate), "-i", charts / "frame-%02d.png",
                     "-vf", f"scale=out_color_matrix=bt709:out_range=tv,format={pixel_format}", "-threads", "1", "-an",
                     "-c:v", "libx264", "-preset", "veryfast", "-crf", "12", "-profile:v", profile,
                     "-bf", "2" if segment == 0 else "0", "-g", str(count), "-sc_threshold", "0",
                     "-x264-params", "repeat-headers=1:open-gop=0", "-video_track_timescale", "60000",
                     "-colorspace", "bt709", "-color_range", "tv", part])
            stream, frames, pts = read_frames(args.ffprobe, part)
            expected_profile = "High" if profile == "high" else "High 4:4:4 Predictive"
            require(stream["codec_name"] == "h264" and stream["profile"] == expected_profile
                    and pts == tuple(Fraction(index, rate) for index in range(count))
                    and [index for index, frame in enumerate(frames) if frame["key_frame"]] == [0]
                    and frames[0]["pict_type"] == "I"
                    and any(frame["pict_type"] == "B" for frame in frames) == (segment == 0),
                    f"Wrong H.264 profile, GOP, or source clock for {name} segment {segment}")
            timeline.extend(timestamp + segment for timestamp in pts)
            layout.extend([(width, height, pixel_format)] * count)

        # MP4 keeps the exact source PTS even with B-frames. The concat demuxer
        # stitches the streams and preserves each IDR's in-band SPS/PPS.
        concat = directory / "join.ffconcat"
        concat.write_text("ffconcat version 1.0\nfile segment-0.mp4\nduration 1.0\nfile segment-1.mp4\n", encoding="ascii")
        movie = directory / f"{name}.mkv"
        command([args.ffmpeg, *options, "-f", "concat", "-i", concat, "-map", "0:v:0", "-c:v", "copy", movie])
        stream, frames, pts = read_frames(args.ffprobe, movie)
        base = Fraction(stream["time_base"])
        expected_pts = tuple(int(timestamp / base + Fraction(1, 2)) * base for timestamp in timeline)
        require(stream["codec_name"] == "h264" and pts == expected_pts
                and all(left < right for left, right in zip(pts, pts[1:])), f"Wrong joined H.264 clock for {name}")
        require([(row["width"], row["height"], row["pix_fmt"]) for row in frames] == layout
                and [index for index, row in enumerate(frames) if row["key_frame"]] == [0, count]
                and all(frames[index]["pict_type"] == "I" for index in (0, count))
                and any(frame["pict_type"] == "B" for frame in frames[:count]),
                f"Wrong decoded format transition or IDR boundary for {name}")
        ids, colors = visible_frames(args.ffmpeg, movie, 2 * count)
        require(ids == list(range(2 * count)), f"Independent H.264 decoding lost or reordered chart IDs for {name}")
        expected = [{"pts": int(row["pts"]), "id": chart_id, "width": row["width"], "height": row["height"],
                     "pixelFormat": row["pix_fmt"], "rgb": rgb}
                    for row, chart_id, rgb in zip(frames, ids, colors, strict=True)]
        fixtures[name] = movie, base, expected, count
    return fixtures


def hardware_settings(decode, encode, *, vk_icd=None, shared_device=None):
    settings = {name: value for name, value in os.environ.items() if name not in HARDWARE_KEYS}
    settings.update({"CONTAINER_VIDEO_DECODE": decode, "CONTAINER_VIDEO_ENCODE": encode,
                     "VK_LOADER_LAYERS_DISABLE": "~implicit~"})
    if shared_device is not None:
        for key in ("VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_ALLOW", "VK_LAYER_SETTINGS_PATH",
                    "VK_ADD_LAYER_PATH", "VK_LAYER_PATH"):
            settings.pop(key, None)
        settings["CONTAINER_VIDEO_DECODE_DEVICE"] = settings["CONTAINER_VIDEO_ENCODE_DEVICE"] = str(shared_device)
    if shared_device is not None or vk_icd:
        for key in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_ADD_DRIVER_FILES", "VK_LOADER_DRIVERS_SELECT", "VK_LOADER_DRIVERS_DISABLE"):
            settings.pop(key, None)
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
        # Sources starts collapsed once the first tile is present.
        self.set_sources(True)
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


def playback_and_export(args, probe, work, tracks, unsupported_track, decode, encode, label):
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
            tile_id, seconds = player.record(unsupported_track.clip, "software", fallback=True)
            player.set_sources(False)
            alongside = player.wait("both software and hardware decoder tiles remain presented", lambda doc:
                                    all(video_ready(file_tile(doc, clip.name)) for clip in tracks))
            for clip in tracks:
                hardware_details(file_tile(alongside, clip.name)["decodeHardware"], decode, clip.name)
            player.click(f"Pin:{tile_id}")
            witness = player.wait("unsupported High 4:4:4 file presents in the pinned tile", lambda doc:
                                  video_ready(file_tile(doc, unsupported_track.name))
                                  and doc["cameraPlayer"]["pinnedTile"] == tile_id)
            tile = file_tile(witness, unsupported_track.name)
            fallback = hardware_details(tile["decodeHardware"], "software", unsupported_track.name, fallback=True)
            reason = fallback["reason"].casefold()
            require(fallback["surfaceLimit"] == 0 and reason.startswith(f"{decode} ")
                    and ("profile" in reason or "pixel format" in reason),
                    f"The pinned tile did not explain the {decode} profile fallback: {fallback}")
            require(not tile["playing"] and tile["frameTimeNs"] == ns(unsupported_track.timestamps[0]),
                    "The pinned fallback tile must hold the first frame at its expected presentation time")
            fallback_image = player.capture("unsupported-profile-software-fallback",
                                            {unsupported_track.name: (tile, {unsupported_track.first_id})})
            captured = player.observe()
            displayed = file_tile(captured, unsupported_track.name)
            require(video_ready(displayed) and captured["cameraPlayer"]["pinnedTile"] == tile_id
                    and not displayed["playing"] and displayed["presentedSerial"] == tile["presentedSerial"]
                    and displayed["frameTimeNs"] == tile["frameTimeNs"] and displayed["decodeHardware"] == fallback,
                    "The pinned software frame or its diagnostics changed during the screenshot")
            unsupported = {"openSeconds": seconds, "requestedBackend": decode, "tileId": tile_id,
                           "presentedSerial": tile["presentedSerial"], "frameTimeNs": tile["frameTimeNs"],
                           "expectedChartId": unsupported_track.first_id,
                           "hardware": fallback, "screenshot": fallback_image}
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
        require(delta <= MAX_EXPORTED_BACKEND_DELTA, f"Hardware encode color deviated from software by {delta} levels")
        checks.append({"movie": accelerated["movie"], "maximumRgbPatchDelta": delta})
    require(all(row["timeNs"] == software["tracks"][name]["timeNs"] for name, row in hardware["tracks"].items()),
            "Native software and hardware playback used different selected presentation timestamps")
    return checks


def verify_api_export(args, movie, track, ids):
    stream, _, timestamps = read_frames(args.ffprobe, movie)
    visible_ids, patches = visible_frames(args.ffmpeg, movie, track.count)
    require(stream["codec_name"] == "h264" and timestamps == track.timestamps and visible_ids == ids,
            f"Independent H.264 decoding disagreed with the benchmark output {movie}")
    palette = [rgb for _, _, rgb in PALETTE]
    delta = max_rgb_delta(patches, [palette] * track.count)
    return {"path": str(movie), "codec": stream["codec_name"], "timeBase": stream["time_base"],
            "visibleIds": visible_ids, "presentationTimestamps": [str(pts) for pts in timestamps],
            "rgbPatches": patches, "rgbPatchSha256": hashlib.sha256(bytes(
                channel for frame in patches for rgb in frame for channel in rgb)).hexdigest(),
            "maximumRgbPatchDelta": delta}


def compare_independent_api_exports(reference, candidate):
    deltas = []
    for base, output in zip(reference["independentOutputs"], candidate["independentOutputs"], strict=True):
        require(base["visibleIds"] == output["visibleIds"] and
                base["presentationTimestamps"] == output["presentationTimestamps"],
                f"Independent export frame order or presentation times differ for {output['path']}")
        delta = max_rgb_delta(base["rgbPatches"], output["rgbPatches"])
        require(delta <= MAX_EXPORTED_BACKEND_DELTA,
                f"Independently decoded export {output['path']} differs from {base['path']} by {delta} RGB levels")
        deltas.append(delta)
    return deltas


def run_api_probe(args, work, label, tracks, *, decode, encode, expected_decode, expected_encode,
                  unsupported=None, no_video_icd=None, encode_device=None, shared_device=None, profiles_settings=None):
    folder = work / label
    folder.mkdir()
    env = hardware_settings(decode, encode, vk_icd=no_video_icd, shared_device=shared_device)
    if profiles_settings:
        env.update(profiles_settings)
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
    independent_outputs = []
    for index, (track, trial) in enumerate(zip(tracks, data["tracks"], strict=True), start=1):
        hardware_details(trial["decodeHardware"], expected_decode, track.name, fallback=expected_decode != decode)
        hardware_details(trial["encodeHardware"], expected_encode, track.name, fallback=expected_encode != encode)
        if encode_device is not None:
            reason = trial["encodeHardware"]["reason"].casefold()
            require(f"{encode} device {int(encode_device)}" in reason and "could not open" in reason,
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
        independent_outputs.append(verify_api_export(args, folder / f"probe-{index}.mp4", track, ids))
    timing["framesPerSecond"] = frames_written / data["seconds"]
    return {"tracks": data["tracks"], "metrics": timing, "rawReport": str(output),
            "independentOutputs": independent_outputs}


def run_no_video_device(args, work, tracks):
    ordinal = 0
    requested = hardware_settings("vulkan", "vulkan", vk_icd=args.no_video_icd, shared_device=ordinal)
    device, inventory = vulkan_inventory(args, work, "vulkan-without-video-extensions", ordinal, requested,
                                         allow_software_icd=True)
    require(not device["videoExtensions"] and all(
        not any(flag.startswith("QUEUE_VIDEO_") for flag in family["queueFlags"])
        for family in device["queueFamilies"]),
        f"Specified ICD exposes Vulkan Video capabilities on {device['deviceName']}")
    software_env = hardware_settings("software", "software", vk_icd=args.no_video_icd, shared_device=ordinal)
    software = run_api_probe(args, work, "api-software-without-video-extensions", tracks,
                             decode="software", encode="software", expected_decode="software", expected_encode="software",
                             no_video_icd=args.no_video_icd, shared_device=ordinal)
    status = run_api_probe(args, work, "vulkan-without-video-extensions", tracks, decode="vulkan", encode="vulkan",
                           expected_decode="software", expected_encode="software",
                           no_video_icd=args.no_video_icd, shared_device=ordinal)
    reason = f"vulkan on {device['deviceName']}. Missing Vulkan device extension {VULKAN_VIDEO_QUEUE_EXTENSION}."
    for track in status["tracks"]:
        for hardware in (track["decodeHardware"], track["encodeHardware"], *(row["hardware"] for row in track["frames"])):
            require(hardware["reason"] == reason and hardware["surfaceLimit"] == 0,
                    f"Expected a Vulkan Video extension rejection from the inventoried device: {hardware}")
            if device["deviceUUID"] != ZERO_VULKAN_UUID:
                verify_vulkan_device_uuid(hardware, ordinal, device, "software fallback")
    for base, fallback in zip(software["independentOutputs"], status["independentOutputs"], strict=True):
        for key in ("visibleIds", "presentationTimestamps", "rgbPatchSha256"):
            require(base[key] == fallback[key], f"Independently decoded fallback {key} differs for {fallback['path']}")
        fallback.update({"fingerprint": fingerprint(Path(fallback["path"])), "softwareReferencePath": base["path"],
                         "softwareReferenceFingerprint": fingerprint(Path(base["path"]))})
    env_keys = (*HARDWARE_KEYS, "VK_DRIVER_FILES", "VK_LOADER_LAYERS_DISABLE")
    status.update({
        "devices": [line.strip() for line in Path(inventory).read_text(encoding="utf-8").splitlines()
                    if "deviceName" in line],
        "device": device, "deviceOrdinal": ordinal, "deviceInventory": inventory,
        "environment": {name: {key: values[key] for key in env_keys}
                        for name, values in (("software", software_env), ("forcedVulkan", requested))},
        "softwareReference": {key: software[key] for key in ("rawReport", "metrics")},
        "maximumRgbPatchDeltas": compare_api(software, status),
    })
    return status


def vulkan_device_extensions(section):
    blocks = re.findall(r"(?ms)^Device Extensions: count = ([0-9]+)[ \t]*\n(.*?)(?=^\S|\Z)", section)
    require(len(blocks) == 1, "Missing or ambiguous Vulkan device extension inventory")
    declared, contents = blocks[0]
    extensions = re.findall(r"(?m)^[ \t]+(VK_[A-Za-z0-9_]+)[ \t]*: extension revision [0-9]+[ \t]*$", contents)
    require(len(extensions) == len(set(extensions)) == int(declared), "Incomplete Vulkan device extension inventory")
    return sorted(name for name in extensions if name.startswith("VK_KHR_video_"))


def vulkan_codec_operations(contents):
    fields = list(re.finditer(r"(?m)^([ \t]+)videoCodecOperations:[ \t]*(?:count = ([0-9]+))?[ \t]*$", contents))
    if not fields:
        require("videoCodecOperations" not in contents, "Unrecognized Vulkan video codec operation list")
        return None
    require(len(fields) == 1, "Ambiguous Vulkan video codec operation list")
    field = fields[0]
    indentation, declared = field.groups()
    operations = []
    for line in contents[field.end():].splitlines():
        if not line.strip():
            continue
        prefix = line[:len(line) - len(line.lstrip())]
        if not prefix.startswith(indentation) or len(prefix) <= len(indentation):
            break
        operations.append(line.strip().removeprefix("VK_"))
    if declared is None:
        require(operations == ["None"], "Unrecognized empty Vulkan video codec operation list")
        return []
    require(len(operations) == len(set(operations)) == int(declared)
            and all(re.fullmatch(r"VIDEO_CODEC_OPERATION_[A-Z0-9_]+", op) for op in operations),
            "Incomplete Vulkan video codec operation list")
    return sorted(operations)


def vulkan_queue_families(section):
    blocks = re.findall(r"(?ms)^VkQueueFamilyProperties(?:2)?:[ \t]*\n(?:[ \t]*\n)*=+[ \t]*\n(.*?)"
                        r"(?=^VkPhysicalDeviceMemoryProperties(?:2)?:[ \t]*$)", section)
    require(len(blocks) == 1, "Missing or ambiguous Vulkan queue family inventory")
    require(not re.search(r"(?m)^\S", blocks[0]), "Incomplete Vulkan queue family inventory")
    fields = re.split(r"(?m)^[ \t]+queueProperties\[([0-9]+)\]:[ \t]*$", blocks[0])
    families = []
    for index, contents in zip(map(int, fields[1::2]), fields[2::2], strict=True):
        require(index == len(families), "Noncontiguous or duplicate Vulkan queue family index")
        counts = re.findall(r"(?m)^[ \t]+queueCount[ \t]*=[ \t]*([0-9]+)[ \t]*$", contents)
        flag_rows = re.findall(r"(?m)^[ \t]+queueFlags[ \t]*=[ \t]*([^\n]+)$", contents)
        require(len(counts) == len(flag_rows) == 1, f"Incomplete or ambiguous Vulkan queue family {index}")
        count = int(counts[0])
        require(count > 0, f"Invalid Vulkan queue count in family {index}")
        flags = [value.strip().removeprefix("VK_") for value in flag_rows[0].split("|")]
        if flags == ["None"]:
            flags = []
        require(len(flags) == len(set(flags)) and all(re.fullmatch(r"QUEUE_[A-Z0-9_]+", flag) for flag in flags),
                f"Invalid Vulkan queue flags in family {index}")
        operations = vulkan_codec_operations(contents)
        for direction in ("DECODE", "ENCODE"):
            require(not any(op.startswith(f"VIDEO_CODEC_OPERATION_{direction}_") for op in operations or ())
                    or f"QUEUE_VIDEO_{direction}_BIT_KHR" in flags,
                    f"Inconsistent Vulkan Video {direction.lower()} flags in queue family {index}")
        families.append({"index": index, "queueCount": count, "queueFlags": sorted(flags),
                         "videoCodecOperations": operations})
    require(families and blocks[0].count("queueProperties[") == len(families), "Incomplete Vulkan queue family inventory")
    return families


def physical_vulkan_device(summary, ordinal, *, allow_masked_uuid=False, allow_software_icd=False):
    sections = re.split(r"(?m)^GPU([0-9]+):[ \t]*$", summary.replace("\r\n", "\n"))
    ordinals = list(map(int, sections[1::2]))
    require(len(set(ordinals)) == len(ordinals), "Ambiguous Vulkan device ordinals")
    devices = dict(zip(ordinals, sections[2::2], strict=True))
    seen_uuids = set()
    for other in devices.values():
        uuids = {value.strip().lower() for value in re.findall(r"(?m)^[ \t]+deviceUUID[ \t]*=[ \t]*([^\n]+)", other)}
        nonzero = {uuid for uuid in uuids if uuid != ZERO_VULKAN_UUID and VULKAN_UUID_PATTERN.fullmatch(uuid)}
        require(not seen_uuids.intersection(nonzero), "Duplicate nonzero Vulkan device UUIDs in the inventory")
        seen_uuids.update(nonzero)
    section = devices.get(ordinal, "")
    keys = ("apiVersion|deviceType|deviceName|deviceUUID|driverUUID|vendorID|deviceID|driverName|driverInfo|driverVersion|"
            "pciDomain|pciBus|pciDevice|pciFunction")
    device = {}
    for key, raw_value in re.findall(rf"(?m)^[ \t]+({keys})[ \t]*=[ \t]*([^\n]+)", section):
        value = raw_value.strip()
        if key == "deviceUUID":
            value = value.lower()
        if key in ("deviceName", "deviceUUID", "deviceType"):
            require(device.get(key, value) == value, f"Ambiguous Vulkan {key} for ordinal {ordinal}")
        device[key] = value
    device_types = {"PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU", "PHYSICAL_DEVICE_TYPE_DISCRETE_GPU"}
    if allow_software_icd:
        device_types.update({"PHYSICAL_DEVICE_TYPE_CPU", "PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU", "PHYSICAL_DEVICE_TYPE_OTHER"})
    expected_device = "an inventoried device" if allow_software_icd else "a physical integrated or discrete GPU"
    require(device.get("deviceName") and device.get("deviceType") in device_types,
            f"Vulkan ordinal {ordinal} must identify {expected_device}: {device or list(devices)}")
    uuid = device.get("deviceUUID", "")
    require(VULKAN_UUID_PATTERN.fullmatch(uuid) and (uuid != ZERO_VULKAN_UUID or allow_masked_uuid or allow_software_icd),
            f"Vulkan ordinal {ordinal} does not expose a canonical nonzero device UUID")
    if uuid == ZERO_VULKAN_UUID:
        name_matches = sum(device["deviceName"] in {name.strip() for name in re.findall(
            r"(?m)^[ \t]+deviceName[ \t]*=[ \t]*([^\n]+)", other)} for other in devices.values())
        require(name_matches == 1, "The Profiles layer masked the Vulkan device UUID and the device name is ambiguous")
    device["videoExtensions"] = vulkan_device_extensions(section)
    device["queueFamilies"] = vulkan_queue_families(section)
    return device


def vulkan_inventory(args, work, label, ordinal, environment, *, allow_masked_uuid=False, allow_software_icd=False,
                     show_video=False):
    # VulkanInfo's Win32 WSI probe can hang with CREATE_NO_WINDOW.
    flags = ["--text", "--show-video-props"] if show_video else ["--text"]
    report = command([args.vulkaninfo, *flags], env=environment, creationflags=0).decode("utf-8", errors="replace")
    inventory = work / f"{label}.txt"
    inventory.write_text(report, encoding="utf-8")
    return physical_vulkan_device(report, ordinal, allow_masked_uuid=allow_masked_uuid,
                                  allow_software_icd=allow_software_icd), str(inventory)


def vulkan_h264_queue(device, direction):
    queue_flag = f"QUEUE_VIDEO_{direction}_BIT_KHR"
    operation = f"VIDEO_CODEC_OPERATION_{direction}_H264_BIT_KHR"
    families = [row for row in device["queueFamilies"] if row["queueCount"] and queue_flag in row["queueFlags"]]
    require(all(row["videoCodecOperations"] is not None for row in families),
            f"Missing independent Vulkan {direction.lower()} codec operation evidence for {device['deviceName']}")
    return any(operation in row["videoCodecOperations"] for row in families)


def vulkan_decode_only_reasons(device):
    extensions = set(device["videoExtensions"])
    decode_queue = vulkan_h264_queue(device, "DECODE")
    require(VULKAN_H264_DECODE_EXTENSIONS <= extensions and decode_queue,
            f"VulkanInfo did not confirm H.264 decode extensions and a decode queue for {device['deviceName']}")
    missing_encode = VULKAN_H264_ENCODE_EXTENSIONS - extensions
    encode_queue = vulkan_h264_queue(device, "ENCODE")
    if missing_encode:
        return {f"Missing Vulkan device extension {name}." for name in missing_encode}
    require(not encode_queue,
            f"VulkanInfo exposes both H.264 encode extensions and an encode queue for {device['deviceName']}")
    return {MISSING_VULKAN_ENCODE_QUEUE}


def verify_vulkan_device_uuid(hardware, ordinal, device, label, *, masked_reference_uuid=None):
    expected = device["deviceUUID"]
    actual = hardware.get("vulkanDeviceUuid")
    if expected == ZERO_VULKAN_UUID and masked_reference_uuid:
        if actual in (None, "", ZERO_VULKAN_UUID):
            return  # The caller still verifies the unique name or attributed error.
        expected = masked_reference_uuid
    require(expected != ZERO_VULKAN_UUID and actual == expected,
            f"Vulkan ordinal {ordinal} {label} selected UUID {actual!r}, expected {expected}")


def verify_vulkan_decode_device(report, ordinal, device, *, masked_reference_uuid=None):
    for track in report["tracks"]:
        decoders = [track["decodeHardware"], *(frame["hardware"] for frame in track["frames"])]
        for decoder in decoders:
            require(decoder["backend"] == "vulkan" and decoder["device"] == device["deviceName"],
                    f"Vulkan ordinal {ordinal} did not decode on the inventoried adapter")
            verify_vulkan_device_uuid(decoder, ordinal, device, "decoder", masked_reference_uuid=masked_reference_uuid)


def verify_vulkan_encode_device(report, ordinal, device):
    for track in report["tracks"]:
        encoder = track["encodeHardware"]
        require(encoder["backend"] == "vulkan" and encoder["device"] == device["deviceName"],
                f"Vulkan ordinal {ordinal} did not encode on the inventoried adapter")
        verify_vulkan_device_uuid(encoder, ordinal, device, "encoder")


def vulkan_high_decode_level(report, ordinal):
    sections = re.split(r"(?m)^GPU([0-9]+):[ \t]*$", report)
    device = dict(zip(map(int, sections[1::2]), sections[2::2], strict=True))[ordinal]
    levels = []
    for profile in re.split(r"(?m)^Video Profile Definition:", device)[1:]:
        definition, _, caps = profile.partition("Video Profile Capabilities:")
        if not all(token in definition for token in (
            "VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR", "STD_VIDEO_H264_PROFILE_IDC_HIGH\n",
            "VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR", "VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR",
        )) or definition.count("VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR") != 2:
            continue
        matches = re.findall(r"(?m)^[ \t]+maxLevelIdc\s*=\s*STD_VIDEO_H264_LEVEL_IDC_([0-9])_([0-9])\s*$", caps)
        require(len(matches) == 1, "VulkanInfo did not report a unique H.264 High progressive decode level")
        major, minor = matches[0]
        levels.append(int(major + minor))
    require(len(levels) == 1, "VulkanInfo did not identify one progressive 8-bit 4:2:0 H.264 High decode profile")
    return levels[0]


def require_vulkan_level_fallback(decoder, ordinal, device, level, maximum):
    hardware_details(decoder, "software", "decode level fallback", fallback=True)
    verify_vulkan_device_uuid(decoder, ordinal, device, "decode level fallback")
    reason = decoder["reason"].casefold()
    require(decoder["surfaceLimit"] == 0 and reason.startswith(f"vulkan on {device['deviceName']}".casefold())
            and all(token in reason for token in ("h.264", "level", f"{level / 10:.1f}", f"{maximum / 10:.1f}")),
            f"Fallback did not explain the H.264 level limit: {decoder}")


def annex_b_h264_sps(ffmpeg, movie):
    annex_b = command([ffmpeg, "-nostdin", "-v", "error", "-i", movie, "-map", "0:v:0", "-c:v", "copy",
                       "-bsf:v", "h264_mp4toannexb", "-f", "h264", "-"])
    return [nal for nal in re.split(rb"\x00\x00(?:\x00)?\x01", annex_b) if len(nal) >= 4 and (nal[0] & 31) == 7]


def verify_vulkan_level_join(args, work, paths, levels, device, maximum):
    ordinal = args.vulkan_file_levels
    name = f"levels-{levels[0]}-{levels[1]}"
    playlist = work / f"{name}.ffconcat"
    playlist.write_text("ffconcat version 1.0\n" + "".join(f"file {path.name}\n" for path in paths), encoding="ascii")
    movie = playlist.with_suffix(".mkv")
    flags = ["-nostdin", "-v", "error"]
    command([args.ffmpeg, *flags, "-f", "concat", "-safe", "1", "-i", playlist, "-map", "0:v:0",
             "-c:v", "copy", movie])
    sps = annex_b_h264_sps(args.ffmpeg, movie)
    require(tuple(dict.fromkeys(nal[3] for nal in sps)) == tuple(dict.fromkeys(levels))
            and len({nal[1:3] + nal[4:] for nal in sps}) == 1,
            f"{name} did not preserve the joined in-band H.264 parameter sets with only the level changed")

    stream, frames, timestamps = read_frames(args.ffprobe, movie)
    boundary = args.frames
    require(len(frames) == boundary * 2 and frames[boundary]["key_frame"] == 1 and timestamps[0] == 0
            and all(a < b for a, b in zip(timestamps, timestamps[1:]))
            and all((frame["width"], frame["height"], frame["pix_fmt"]) == (WIDTH * SCALE, HEIGHT * SCALE, "yuv420p")
                    for frame in frames), f"{name} changed the expected frame count, coded geometry, or timeline")
    ids, colors = visible_frames(args.ffmpeg, movie, len(frames))
    require(ids == list(range(boundary)) * 2, f"{name} reordered the independently decoded charts")
    original = fingerprint(movie)
    reports = {}
    for mode in ("software", "vulkan"):
        env = hardware_settings(mode, "software", shared_device=ordinal)
        trial, = json.loads(command([args.media_probe, "-", movie], env=env))["tracks"]
        write_json(work / f"{name}-{mode}-probe.json", trial)
        reports[mode] = trial
        base = Fraction(trial["timeBase"]["numerator"], trial["timeBase"]["denominator"])
        require([frame["id"] for frame in trial["frames"]] == ids
                and tuple(frame["pts"] * base for frame in trial["frames"]) == timestamps,
                f"{name} {mode} changed the exact frame identities or presentation times")
        require(max_rgb_delta([frame["rgb"] for frame in trial["frames"]], colors) <= MAX_CHART_RGB_DELTA,
                f"{name} {mode} decoded different colors from the independent reference")
    software, vulkan = (reports[mode]["frames"] for mode in ("software", "vulkan"))
    for frame in software:
        hardware_details(frame["hardware"], "software", name)
    first_software = next((index for index, frame in enumerate(vulkan) if frame["hardware"]["backend"] == "software"),
                          len(vulkan))
    if levels[1] > maximum:
        # A new IDR can trigger a fallback while earlier B-frames are still delayed.
        require(0 < first_software <= boundary and first_software >= boundary - stream["has_b_frames"],
                f"{name} did not switch at the new level within the decoder's reorder delay: {first_software}")
    else:
        require(first_software == len(vulkan), f"{name} unnecessarily left Vulkan at the joined IDR")
    for index, frame in enumerate(vulkan):
        if index < first_software:
            decoder = hardware_details(frame["hardware"], "vulkan", name)
            require(decoder["device"] == device["deviceName"], f"{name} picked the wrong Vulkan device")
            verify_vulkan_device_uuid(decoder, ordinal, device, name)
        else:
            require_vulkan_level_fallback(frame["hardware"], ordinal, device, levels[1], maximum)
    delta = max_rgb_delta([frame["rgb"] for frame in software], [frame["rgb"] for frame in vulkan])
    require(delta <= MAX_CHART_RGB_DELTA and fingerprint(movie) == original,
            f"{name} diverged from software decoding or changed its source")
    return {"source": str(movie), "fingerprint": original, "levels": levels, "firstChangedFrame": boundary,
            "firstSoftwareFrame": first_software, "maximumRgbPatchDelta": delta, "decoders": reports}


def verify_vulkan_file_levels(args, work):
    ordinal = args.vulkan_file_levels
    environment = hardware_settings("vulkan", "software", shared_device=ordinal)
    device, inventory = vulkan_inventory(args, work, "vulkan-file-level-device", ordinal, environment, show_video=True)
    maximum = vulkan_high_decode_level(Path(inventory).read_text(encoding="utf-8"), ordinal)
    supported, unsupported = 40, 60
    require(supported <= maximum < unsupported,
            f"This case needs an H.264 High progressive Vulkan decode level between 4.0 and 5.2, got {maximum / 10:.1f}")

    rate = RATE[0]
    charts = work / "charts"
    queue = make_chart_queue(charts, 0, args.frames, rate)
    flags = ["-nostdin", "-v", "error"]
    base, higher = work / "h264-level-40.mp4", work / "h264-level-60.mp4"
    command([args.x264, *flags, "-framerate", str(rate), "-i", charts / "frame-%04d.png",
             "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p", "-threads", "1",
             "-an", "-c:v", "libx264", "-preset", "veryfast", "-crf", "14", "-profile:v", "high",
             "-level:v", "4.0", "-bf", "2", "-g", str(rate), "-sc_threshold", "0", "-colorspace", "bt709",
             "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv", base])
    # Change the advertised SPS level without re-encoding the source pictures.
    command([args.ffmpeg, *flags, "-i", base, "-map", "0:v:0", "-c:v", "copy", "-bsf:v",
             f"h264_metadata=level={unsupported}", higher])
    timestamps = tuple(Fraction(tick, rate) for tick in range(args.frames))
    tracks = []
    for level, path in ((supported, base), (unsupported, higher)):
        stream, frames, pts = read_frames(args.ffprobe, path)
        require((stream["codec_name"], stream["profile"], stream["level"], stream["pix_fmt"],
                 stream["width"], stream["height"], stream["field_order"])
                == ("h264", "High", level, "yuv420p", WIDTH * SCALE, HEIGHT * SCALE, "progressive")
                and pts == timestamps and any(frame["pict_type"] == "B" for frame in frames),
                f"Wrong H.264 level, scan, dimensions, or timestamps in {path}")
        tracks.append(Track(len(tracks) + 1, path.name, path, queue, rate, 0, args.frames, pts))
    source_hashes = {track.name: fingerprint(track.clip) for track in tracks}
    before, after = (visible_frames(args.ffmpeg, track.clip, track.count) for track in tracks)
    require(before == after and before[0] == list(range(args.frames)),
            "Changing the H.264 level altered the visible source frames")

    report = {"device": device, "deviceOrdinal": ordinal, "deviceInventory": inventory,
              "maximumH264HighDecodeLevel": maximum, "tracks": source_hashes, "cases": {}}
    for track, level, expected in zip(tracks, (supported, unsupported), ("vulkan", "software"), strict=True):
        software = run_api_probe(args, work, f"level-{level}-software-reference", [track], decode="software",
                                 encode="software", expected_decode="software", expected_encode="software",
                                 shared_device=ordinal)
        requested = run_api_probe(args, work, f"level-{level}-vulkan-request", [track], decode="vulkan",
                                  encode="software", expected_decode=expected, expected_encode="software",
                                  shared_device=ordinal)
        trial, = requested["tracks"]
        reference, = software["tracks"]
        require(trial["encodeHardware"] == reference["encodeHardware"]
                and trial["encodeHardware"]["reason"] == "Software encoding selected.",
                "The decode policy changed the independent software encoder")
        if expected == "vulkan":
            verify_vulkan_decode_device(requested, ordinal, device)
        else:
            for decoder in (trial["decodeHardware"], *(frame["hardware"] for frame in trial["frames"])):
                require_vulkan_level_fallback(decoder, ordinal, device, level, maximum)
            reference_export, = software["independentOutputs"]
            fallback_export, = requested["independentOutputs"]
            for key in ("visibleIds", "presentationTimestamps", "rgbPatchSha256"):
                require(fallback_export[key] == reference_export[key], f"Level fallback changed exported {key}")
        report["cases"][str(level)] = {
            "softwareReference": software, "vulkanRequest": requested,
            "maximumRgbPatchDeltas": compare_api(software, requested),
            "maximumExportRgbPatchDeltas": compare_independent_api_exports(software, requested),
        }
    report["joins"] = [verify_vulkan_level_join(args, work, (base, end), (supported, level), device, maximum)
                       for end, level in ((base, supported), (higher, unsupported))]
    require({track.name: fingerprint(track.clip) for track in tracks} == source_hashes,
            "The level comparison changed its source clips")
    return report


def verify_vulkan_decode_only(report, ordinal, device, reasons, *, masked_reference_uuid=None):
    verify_vulkan_decode_device(report, ordinal, device, masked_reference_uuid=masked_reference_uuid)
    attribution = f"vulkan on {device['deviceName']}. "
    for track in report["tracks"]:
        encoder = track["encodeHardware"]
        verify_vulkan_device_uuid(encoder, ordinal, device, "encode fallback", masked_reference_uuid=masked_reference_uuid)
        reason = encoder["reason"]
        require(encoder["backend"] == "software" and reason.startswith(attribution) and reason.removeprefix(attribution) in reasons,
                f"Vulkan ordinal {ordinal} did not report the expected H.264 encode capability failure: {reason}")


def run_physical_decode_only(args, work, tracks, device, inventory, reasons):
    ordinal = args.physical_decode_only
    software = run_api_probe(args, work, "physical-decode-only-software-reference", tracks,
                             decode="software", encode="software", expected_decode="software", expected_encode="software",
                             no_video_icd=args.physical_decode_only_icd, shared_device=ordinal)
    report = run_api_probe(args, work, "physical-vulkan-decode-only", tracks, decode="vulkan", encode="vulkan",
                           expected_decode="vulkan", expected_encode="software",
                           no_video_icd=args.physical_decode_only_icd, shared_device=ordinal)
    verify_vulkan_decode_only(report, ordinal, device, reasons)
    report.update({"softwareReference": software, "maximumRgbPatchDeltas": compare_api(software, report),
                   "maximumExportRgbPatchDeltas": compare_independent_api_exports(software, report),
                   "deviceOrdinal": ordinal, "device": device, "deviceInventory": inventory,
                   "icd": str(args.physical_decode_only_icd) if args.physical_decode_only_icd else None})
    return report


def verify_vulkan_extension_mask(unmasked, masked):
    for name in ("deviceName", "deviceType", "vendorID", "deviceID", "driverVersion"):
        require(unmasked.get(name) and unmasked[name] == masked.get(name), f"The Profiles layer changed the adapter's {name}")
    for name in ("pciDomain", "pciBus", "pciDevice", "pciFunction"):
        require(unmasked.get(name) == masked.get(name), f"The Profiles layer changed the adapter's {name}")
    # The Profiles layer can zero out the device and driver UUIDs despite preserving the PCI identity.
    for name in ("deviceUUID", "driverUUID"):
        if masked.get(name) and masked[name] != ZERO_VULKAN_UUID:
            require(unmasked.get(name) == masked[name], f"The Profiles layer changed the adapter's {name}")
    before, after = set(unmasked["videoExtensions"]), set(masked["videoExtensions"])
    require(VULKAN_H264_DECODE_EXTENSIONS | VULKAN_H264_ENCODE_EXTENSIONS <= before,
            f"The unmasked Vulkan device did not expose both H.264 directions: {before}")
    require(vulkan_h264_queue(unmasked, "DECODE") and vulkan_h264_queue(unmasked, "ENCODE"),
            "The unmasked Vulkan device did not expose both H.264 queues")
    require(after <= before and not (MASKED_VULKAN_EXTENSIONS & after)
            and all(name.startswith("VK_KHR_video_encode_") for name in before - after),
            f"The Profiles layer did not selectively hide Vulkan Video encode extensions: {before} → {after}")
    return vulkan_decode_only_reasons(masked)


def run_simulated_decode_only(args, work, tracks):
    ordinal = args.simulated_decode_only_device
    layer_dir = args.simulated_decode_only_layer_dir
    require((layer_dir / "VkLayer_khronos_profiles.json").is_file(), f"No Khronos Profiles layer manifest in {layer_dir}")
    settings = work / "vk_layer_settings.txt"
    settings.write_text("khronos_profiles.exclude_device_extensions = " + ",".join(sorted(MASKED_VULKAN_EXTENSIONS)) + "\n",
                        encoding="ascii")
    profiles = {"VK_ADD_LAYER_PATH": str(layer_dir), "VK_LOADER_LAYERS_ENABLE": "VK_LAYER_KHRONOS_profiles",
                "VK_LAYER_SETTINGS_PATH": str(work)}
    environment = hardware_settings("vulkan", "vulkan", shared_device=ordinal)
    unmasked, unmasked_inventory = vulkan_inventory(args, work, "unmasked-vulkan-device", ordinal, environment)
    masked, masked_inventory = vulkan_inventory(args, work, "masked-vulkan-device", ordinal, {**environment, **profiles},
                                                allow_masked_uuid=True)
    masked_reasons = verify_vulkan_extension_mask(unmasked, masked)
    # Keep one codec pair per process here. The Profiles layer can stall during
    # concurrent device creation. The regular hardware run measures concurrency.
    def individual_tracks(label, expected_encode, settings=None):
        reports = [run_api_probe(args, work, f"{label}-{track.number}", [track], decode="vulkan", encode="vulkan",
                                 expected_decode="vulkan", expected_encode=expected_encode, shared_device=ordinal,
                                 profiles_settings=settings) for track in tracks]
        return {"tracks": [result["tracks"][0] for result in reports],
                "independentOutputs": [result["independentOutputs"][0] for result in reports],
                "individualRuns": [{key: value for key, value in result.items() if key not in ("tracks", "independentOutputs")}
                                   for result in reports]}

    software = run_api_probe(args, work, "simulated-decode-only-software-reference", tracks,
                             decode="software", encode="software", expected_decode="software", expected_encode="software")
    baseline = individual_tracks("unmasked-vulkan-hardware", "vulkan")
    verify_vulkan_decode_device(baseline, ordinal, unmasked)
    verify_vulkan_encode_device(baseline, ordinal, unmasked)
    fallback = individual_tracks("masked-vulkan-decode-only", "software", profiles)
    verify_vulkan_decode_only(fallback, ordinal, masked, masked_reasons, masked_reference_uuid=unmasked["deviceUUID"])
    return {"deviceOrdinal": ordinal, "unmaskedDevice": unmasked, "maskedDevice": masked,
            "unmaskedDeviceInventory": unmasked_inventory, "maskedDeviceInventory": masked_inventory,
            "profilesSettings": str(settings), "softwareReference": software, "unmasked": baseline, "masked": fallback,
            "maximumRgbPatchDeltas": compare_api(baseline, fallback),
            "unmaskedExportRgbPatchDeltas": compare_independent_api_exports(software, baseline),
            "maskedExportRgbPatchDeltas": compare_independent_api_exports(software, fallback)}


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


def verify_vulkan_startup_crop(args, work, ordinal, environment, device):
    aligned = make_cropped_track(args, work)
    coded = aligned.clip.with_name("coded.mp4")
    crop = aligned.clip.with_name("crop-left32-top16.mp4")
    command([args.ffmpeg, "-nostdin", "-v", "error", "-i", coded, "-map", "0:v:0", "-c", "copy", "-bsf:v",
             "h264_metadata=crop_left=32:crop_top=16", crop])
    stream, frames, timestamps = read_frames(args.ffprobe, crop)
    require(stream["codec_name"] == "h264" and stream["profile"] == "High" and stream["pix_fmt"] == "yuv420p"
            and timestamps == aligned.timestamps and frames[0]["key_frame"] == 1,
            "The startup crop fixture must begin at an H.264 High keyframe with the original presentation times")
    base = Fraction(stream["time_base"])
    duration = Fraction(1, aligned.rate) / base
    require(duration.denominator == 1, "The startup crop frame duration is not exact in the stream time base")
    original = fingerprint(crop)
    results = {}
    for mode, env in (("software", hardware_settings("software", "software")), ("vulkan", environment)):
        result, = json.loads(command([args.media_probe, "-", crop], env=env))["tracks"]
        results[mode] = result
        write_json(work / f"startup-crop-{mode}-probe.json", result)

    software, vulkan = results["software"], results["vulkan"]
    software_frames, vulkan_frames = software["frames"], vulkan["frames"]
    fallback = vulkan["decodeHardware"]["backend"] == "software"
    for mode, result in results.items():
        expected_backend = "software" if mode == "software" or fallback else "vulkan"
        result_base = result["timeBase"]
        require(result["codec"] == "h264"
                and (result["width"], result["height"], result["pixelFormat"])
                == (frames[0]["width"], frames[0]["height"], frames[0]["pix_fmt"])
                and Fraction(result_base["numerator"], result_base["denominator"]) == base
                and tuple(frame["pts"] * base for frame in result["frames"]) == timestamps,
                f"{mode} changed the initial format, visible dimensions or presentation times of the startup crop")
        for label, receipt in [("opening description", result["decodeHardware"]),
                               *((f"frame {i}", frame["hardware"]) for i, frame in enumerate(result["frames"]))]:
            hardware = hardware_details(receipt, expected_backend, f"{mode} startup crop {label}",
                                        fallback=mode == "vulkan" and fallback)
            if mode != "vulkan":
                continue
            verify_vulkan_device_uuid(hardware, ordinal, device, f"startup crop {label}")
            if fallback:
                reason = hardware["reason"]
                require(hardware["surfaceLimit"] == 0 and reason.startswith(f"vulkan on {device['deviceName']}. ")
                        and "The hardware transfer cannot preserve the software decoder's frame crop." in reason,
                        f"Vulkan startup crop {label} did not attribute the crop fallback: {hardware}")
            else:
                require(hardware["device"] == device["deviceName"],
                        f"Vulkan startup crop {label} did not use the inventoried device")

    maximum_delta = 0
    for i, (baseline, attempted, reference) in enumerate(zip(software_frames, vulkan_frames, frames, strict=True)):
        witness = {"pts": int(reference["pts"]), "width": reference["width"], "height": reference["height"],
                   "pixelFormat": reference["pix_fmt"], "id": baseline["id"], "rgb": baseline["rgb"]}
        for mode, frame in (("software", baseline), ("vulkan", attempted)):
            require(frame["durationPts"] == duration, f"{mode} startup crop frame {i} changed the frame duration")
            delta = verify_coded_frame(frame, witness, f"{mode} startup crop frame {i}")
            maximum_delta = max(maximum_delta, delta)
    require(not fallback or maximum_delta == 0, "Startup crop fallback did not reproduce the software RGB samples exactly")
    require(fingerprint(crop) == original, "The decoder changed the startup crop fixture")
    return {"source": str(crop), "fingerprint": original, "startupFallback": fallback,
            "maximumRgbPatchDelta": maximum_delta, "decoders": results}


def make_coded_format_track(args, work):
    # Keep one Matroska track and switch its in-band HEVC parameter sets at an IDR.
    count, rate = 12, 12
    dimensions = WIDTH * 2, HEIGHT * 2
    formats = "yuv420p", "yuv420p10le"
    options = ["-nostdin", "-hide_banner", "-v", "error"]
    raw_files = []
    for segment, pixel_format in enumerate(formats):
        directory = work / pixel_format
        directory.mkdir()
        for index in range(count):
            chart_id = segment * count + index
            make_numbered_chart(directory, chart_id)
            with Image.open(directory / f"chart-{chart_id:03d}.png") as chart:
                chart.resize(dimensions, Image.Resampling.NEAREST).save(directory / f"frame-{index:02d}.png")
        raw = work / f"{pixel_format}.hevc"
        command([args.x265 or args.ffmpeg, *options, "-framerate", str(rate), "-i", directory / "frame-%02d.png",
                 "-vf", f"scale=out_color_matrix=bt709:out_range=tv,format={pixel_format}", "-threads", "1", "-an",
                 "-c:v", "libx265", "-preset", "fast", "-crf", "12", "-x265-params",
                 f"repeat-headers=1:bframes=0:keyint={count}:scenecut=0:pools=1:frame-threads=1",
                 "-colorspace", "bt709", "-color_range", "tv", "-f", "hevc", raw])
        raw_files.append(raw)
    joined = work / "coded-formats.hevc"
    joined.write_bytes(b"".join(path.read_bytes() for path in raw_files))
    movie = joined.with_suffix(".mkv")
    # The elementary streams have no file-level timestamps. Supply a continuous
    # presentation clock when remuxing without replacing the parameter sets.
    command([args.ffmpeg, *options, "-f", "hevc", "-i", joined, "-map", "0:v:0", "-c", "copy", "-bsf:v",
             f"setts=pts=N/({rate}*TB):dts=N/({rate}*TB):duration=1/({rate}*TB)", movie])
    stream, frames, timestamps = read_frames(args.ffprobe, movie)
    expected_formats = [pixel_format for pixel_format in formats for _ in range(count)]
    require(stream["codec_name"] == "hevc" and [frame["pix_fmt"] for frame in frames] == expected_formats
            and all((frame["width"], frame["height"]) == dimensions for frame in frames)
            and [i for i, frame in enumerate(frames) if frame["key_frame"]] == [0, count]
            and timestamps[0] == 0 and all(a < b for a, b in zip(timestamps, timestamps[1:])),
            "The HEVC fixture did not establish the expected 8-to-10-bit switch in a continuous track")
    ids, colors = visible_frames(args.ffmpeg, movie, len(frames))
    require(ids == list(range(len(frames))), "Independent HEVC decoding lost or reordered the witness charts")
    expected = [{"pts": int(frame["pts"]), "pixelFormat": frame["pix_fmt"], "id": chart_id,
                 "width": frame["width"], "height": frame["height"], "rgb": rgb}
                for frame, chart_id, rgb in zip(frames, ids, colors, strict=True)]
    return movie, Fraction(stream["time_base"]), expected, count - 1


def verify_coded_format_seek(args, work):
    movie, time_base, expected, last_eight_bit = make_coded_format_track(args, work)
    target_pts = expected[last_eight_bit]["pts"]
    original = fingerprint(movie)
    report = {"passed": False, "source": str(movie), "fingerprint": original, "timeBase": str(time_base), "seekPts": target_pts,
              "independentFrames": expected, "decoders": {}}
    for mode in ("software", "cuda"):
        environment = hardware_settings(mode, "software")
        if mode == "cuda":
            environment["CONTAINER_VIDEO_DECODE_DEVICE"] = str(args.cuda_coded_format_seek)
        result, = json.loads(command([args.media_probe, "-", "--seek-pts", str(target_pts), movie],
                                     env=environment))["tracks"]
        report["decoders"][mode] = result
        write_json(work / "results.json", report)
        hardware_details(result["decodeHardware"], mode, movie.name)
        base = result["timeBase"]
        require(result["codec"] == "hevc" and result["pixelFormat"] == expected[0]["pixelFormat"]
                and Fraction(base["numerator"], base["denominator"]) == time_base
                and len(result["frames"]) == len(expected), f"{mode} changed the coded stream or dropped frames")
        witnesses = [(f"sequential frame {i}", frame, reference)
                     for i, (frame, reference) in enumerate(zip(result["frames"], expected, strict=True))]
        witnesses.extend((("seek", result["seek"], expected[last_eight_bit]),
                          ("seek successor", result["seekNext"], expected[last_eight_bit + 1])))
        for label, frame, reference in witnesses:
            label = f"{mode} {label} at PTS {reference['pts']}"
            require(frame is not None, f"{label} returned no frame")
            hardware = hardware_details(frame["hardware"], mode, label)
            if mode == "cuda":
                require(hardware["device"] == f"cuda device {args.cuda_coded_format_seek}",
                        f"{label} did not use the requested CUDA device: {hardware}")
            verify_coded_frame(frame, reference, label)
    require(fingerprint(movie) == original, "The coded-format comparison changed its source video")
    report["passed"] = True
    write_json(work / "results.json", report)


def verify_coded_frame(frame, reference, label):
    for key in ("pts", "pixelFormat", "id", "width", "height"):
        require(frame[key] == reference[key], f"{label} reported {key} {frame[key]!r}, expected {reference[key]!r}")
    delta = max_rgb_delta([frame["rgb"]], [reference["rgb"]])
    require(frame["rgbaBytes"] == frame["width"] * frame["height"] * 4 and delta <= 24,
            f"{label} did not preserve the independent chart colors in tightly packed RGBA (RGB delta {delta})")
    return delta


def verify_vulkan_format_changes(args, work, ordinal):
    work.mkdir()
    fixtures = make_vulkan_format_fixtures(args, work)
    environment = hardware_settings("vulkan", "software")
    environment["CONTAINER_VIDEO_DECODE_DEVICE"] = str(ordinal)
    device, inventory = vulkan_inventory(args, work, "vulkan-format-change-device", ordinal, environment)
    require(VULKAN_H264_DECODE_EXTENSIONS <= set(device["videoExtensions"]) and vulkan_h264_queue(device, "DECODE"),
            "The requested adapter has no physical H.264 decode support")
    report = {"device": device, "inventory": str(inventory), "cases": {}}
    for case, (movie, time_base, expected, boundary) in fixtures.items():
        original = fingerprint(movie)
        target = expected[boundary - 1]["pts"]
        results, deltas = {}, {}
        for mode, env in (("software", hardware_settings("software", "software")), ("vulkan", environment)):
            result, = json.loads(command([args.media_probe, "-", "--seek-pts", str(target), movie], env=env))["tracks"]
            write_json(work / f"{movie.stem}-{mode}-probe.json", result)
            label = f"{case} {mode}"
            start = hardware_details(result["decodeHardware"], mode, label)
            base = result["timeBase"]
            frames = result["frames"]
            require(result["codec"] == "h264" and result["pixelFormat"] == expected[0]["pixelFormat"]
                    and Fraction(base["numerator"], base["denominator"]) == time_base and len(frames) == len(expected),
                    f"{label} changed the initial format, time base, or decoded frame count")
            fallback = len(frames)
            if mode == "vulkan":
                verify_vulkan_device_uuid(start, ordinal, device, label)
                if case == "unsupportedChroma":
                    fallback = next((i for i, frame in enumerate(frames) if frame["hardware"]["backend"] == "software"), len(frames))
                    # Negotiation can restart decode while old B-frames are still pending.
                    require(0 < fallback <= boundary, f"{label} did not switch from Vulkan to software at the profile change")

            witnesses = [(f"frame {i}", frame, reference, mode if i < fallback else "software")
                         for i, (frame, reference) in enumerate(zip(frames, expected, strict=True))]
            seek_backend = "software" if fallback < len(frames) else mode
            witnesses.extend((("seek", result["seek"], expected[boundary - 1], seek_backend),
                              ("seek successor", result["seekNext"], expected[boundary], seek_backend)))
            frame_deltas = []
            for name, frame, reference, backend in witnesses:
                frame_label = f"{label} {name}"
                require(frame is not None, f"{frame_label} returned no frame")
                fell_back = backend != mode
                hardware = hardware_details(frame["hardware"], backend, frame_label, fallback=fell_back)
                if backend == "vulkan" or fell_back:
                    verify_vulkan_device_uuid(hardware, ordinal, device, frame_label)
                if fell_back:
                    reason = hardware["reason"].casefold()
                    require(hardware["surfaceLimit"] == 0 and reason.startswith("vulkan ")
                            and ("profile" in reason or "pixel format" in reason),
                            f"{frame_label} did not explain the unsupported H.264 format: {hardware}")
                frame_deltas.append(verify_coded_frame(frame, reference, frame_label))
            results[mode] = result
            deltas[mode] = max(frame_deltas)
        comparison = max_rgb_delta([frame["rgb"] for frame in results["software"]["frames"]],
                                   [frame["rgb"] for frame in results["vulkan"]["frames"]])
        require(comparison <= 24, f"{case} software and Vulkan results differ by {comparison} RGB levels")
        require(fingerprint(movie) == original, f"The decoder changed the source fixture {movie.name}")
        report["cases"][case] = {"source": str(movie), "fingerprint": original, "timeBase": str(time_base),
                                 "firstChangedFrame": boundary, "seekPts": target, "independentFrames": expected,
                                 "maximumRgbPatchDeltas": deltas, "softwareVulkanRgbPatchDelta": comparison,
                                 "decoders": results}
    report["cases"]["startupCrop"] = verify_vulkan_startup_crop(args, work, ordinal, environment, device)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for label in ("build-dir", "output-dir", "ffmpeg", "ffprobe"):
        parser.add_argument("--" + label, type=Path, required=True)
    parser.add_argument("--x264", type=Path, help="FFmpeg with libx264 for the H.264 fixtures")
    parser.add_argument("--x265", type=Path, help="Optional FFmpeg with libx265 for --cuda-coded-format-seek (defaults to --ffmpeg)")
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private editor probe executable")
    parser.add_argument("--media-probe", type=Path, help="Use the explicitly built video_hardware_probe target")
    parser.add_argument("--backend", default="vulkan", choices=("vulkan", "cuda"))
    parser.add_argument("--expected-revision")
    parser.add_argument("--frames", type=int, default=120)
    parser.add_argument("--no-video-icd", type=Path, help="Vulkan ICD without video extensions, such as a local SwiftShader installation")
    parser.add_argument("--vulkaninfo", default="vulkaninfo")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--fixture-only", action="store_true", help="Prepare and independently validate the fixture without launching the native app")
    modes.add_argument("--api-only", action="store_true", help="Run only the production media API benchmark and its fallback witnesses")
    modes.add_argument("--no-video-only", action="store_true", help="Verify software fallback on --no-video-icd without the editor or an accelerated GPU")
    modes.add_argument("--cuda-coded-format-seek", type=int, metavar="DEVICE_ORDINAL",
                       help="Qualify exact seeks across an HEVC 8-to-10-bit switch on the specified CUDA device")
    modes.add_argument("--vulkan-format-changes", type=int, metavar="DEVICE_ORDINAL",
                       help="Qualify H.264 resolution changes and chroma fallback on the specified Vulkan decode device")
    modes.add_argument("--vulkan-file-levels", type=int, metavar="DEVICE_ORDINAL",
                       help="Qualify H.264 file playback below and above the Vulkan device level limit")
    modes.add_argument("--physical-decode-only", type=int, metavar="DEVICE_ORDINAL",
                       help="Force both Vulkan directions on a physical GPU with H.264 decode and no H.264 encode capability")
    modes.add_argument("--simulated-decode-only-layer-dir", type=Path, metavar="DIRECTORY",
                       help="Compare both Vulkan directions before and after the Khronos Profiles layer hides encode support")
    parser.add_argument("--simulated-decode-only-device", type=int, metavar="DEVICE_ORDINAL",
                        help="Vulkan device ordinal for the simulated decode-only comparison (default 0)")
    parser.add_argument("--physical-decode-only-icd", type=Path, metavar="MANIFEST",
                        help="Optional Vulkan driver manifest for --physical-decode-only")
    args = parser.parse_args()
    physical = args.physical_decode_only is not None
    simulated = args.simulated_decode_only_layer_dir is not None
    vulkan_levels = args.vulkan_file_levels is not None
    restricted_decode = physical or simulated
    restricted_media = restricted_decode or args.no_video_only
    coded_format = args.cuda_coded_format_seek is not None
    vulkan_format = args.vulkan_format_changes is not None
    if args.no_video_only and (not args.no_video_icd or args.backend != "vulkan" or args.probe_exe or args.expected_revision):
        parser.error("--no-video-only requires --no-video-icd and uses only the Vulkan media probe")
    if coded_format:
        if not 0 <= args.cuda_coded_format_seek <= 255 or args.no_video_icd or args.probe_exe or args.expected_revision:
            parser.error("--cuda-coded-format-seek requires a CUDA device ordinal from 0 to 255 and uses only the media probe")
    else:
        if not args.x264:
            parser.error("--x264 is required for the H.264 fixtures")
        if args.x265:
            parser.error("--x265 requires --cuda-coded-format-seek")
        if not vulkan_format:
            require(12 <= args.frames <= 160 and (restricted_media or vulkan_levels or args.fixture_only or args.api_only or args.frames >= 96),
                    "Use 12 to 160 frames or at least 96 for interactive playback")
    if vulkan_format and (not 0 <= args.vulkan_format_changes <= 255 or args.backend != "vulkan"
                          or args.no_video_icd or args.probe_exe or args.expected_revision):
        parser.error("--vulkan-format-changes requires a Vulkan device ordinal from 0 to 255 and uses only the media probe")
    if vulkan_levels and (not 0 <= args.vulkan_file_levels <= 255 or args.backend != "vulkan"
                          or args.no_video_icd or args.probe_exe or args.expected_revision):
        parser.error("--vulkan-file-levels requires a Vulkan device ordinal from 0 to 255 and uses only the media probe")
    if physical and not 0 <= args.physical_decode_only <= 255:
        parser.error("--physical-decode-only requires a Vulkan device ordinal from 0 to 255")
    if restricted_decode and (args.backend != "vulkan" or args.no_video_icd or args.probe_exe or args.expected_revision):
        parser.error("Decode-only comparison uses the Vulkan media API and excludes editor or no-video ICD options")
    if not physical and args.physical_decode_only_icd:
        parser.error("--physical-decode-only-icd requires --physical-decode-only")
    if args.simulated_decode_only_device is None:
        args.simulated_decode_only_device = 0
    elif not simulated or not 0 <= args.simulated_decode_only_device <= 255:
        parser.error("--simulated-decode-only-device requires the Profiles layer directory and an ordinal from 0 to 255")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    args.build_dir = args.build_dir.resolve(strict=True)
    if not (restricted_media or coded_format or vulkan_format or vulkan_levels):
        args.renderer = (args.build_dir / "VulkanSceneRenderer.exe").resolve(strict=True)
    if not args.media_probe:
        args.media_probe = args.build_dir / "tests" / "video_hardware_probe.exe"
    for name in ("x264", "x265", "ffmpeg", "ffprobe", "no_video_icd", "physical_decode_only_icd", "simulated_decode_only_layer_dir",
                 "probe_exe", "media_probe"):
        path = getattr(args, name)
        if path is not None and not (name == "media_probe" and args.fixture_only):
            setattr(args, name, path.resolve(strict=True))
    work = Path(mkdtemp(prefix="video-hardware-", dir=args.output_dir.resolve()))
    print(f"Native hardware video evidence {work}", flush=True)
    if coded_format:
        verify_coded_format_seek(args, work)
        print("CUDA coded-format seek regression passed", flush=True)
        return
    if vulkan_format:
        report = verify_vulkan_format_changes(args, work / "vulkan-format-changes", args.vulkan_format_changes)
        write_json(work / "results.json", {"vulkanFormatChanges": report})
        print("Vulkan H.264 format-change regression passed", flush=True)
        return
    if vulkan_levels:
        report = verify_vulkan_file_levels(args, work)
        write_json(work / "results.json", {"vulkanFileLevels": report})
        print("Vulkan H.264 file level regression passed", flush=True)
        return
    if physical:
        environment = hardware_settings("vulkan", "vulkan", vk_icd=args.physical_decode_only_icd,
                                        shared_device=args.physical_decode_only)
        device, inventory = vulkan_inventory(args, work, "physical-vulkan-device", args.physical_decode_only, environment)
        decode_only_reasons = vulkan_decode_only_reasons(device)
    tracks, unsupported_track = make_tracks(args, work, include_unsupported=not restricted_media)
    sources = tracks if unsupported_track is None else [*tracks, unsupported_track]
    original = {track.name: fingerprint(track.clip) for track in sources}
    report = {"tracks": {track.name: original[track.name] for track in tracks}}
    if physical:
        report["physicalDecodeOnly"] = run_physical_decode_only(args, work, tracks, device, inventory, decode_only_reasons)
    elif simulated:
        report["simulatedDecodeOnly"] = run_simulated_decode_only(args, work, tracks)
    elif args.no_video_only:
        report["noVideoExtensions"] = run_no_video_device(args, work, tracks)
    else:
        cropped = make_cropped_track(args, work)
        report.update({"unsupportedProfile": str(unsupported_track.clip),
                       "unsupportedProfileFingerprint": original[unsupported_track.name],
                       "unsupportedProfileFirstChartId": unsupported_track.first_id, "croppedSource": str(cropped.clip)})
    if not (args.fixture_only or restricted_media):
        backend = args.backend
        sw = run_api_probe(args, work, "api-software", tracks, decode="software", encode="software",
                           expected_decode="software", expected_encode="software")
        accelerated = run_api_probe(args, work, "api-" + backend, tracks, decode=backend, encode=backend,
                                    expected_decode=backend, expected_encode=backend)
        decode_only = run_api_probe(args, work, "api-hardware-decode-only", tracks, decode=backend, encode="software",
                                    expected_decode=backend, expected_encode="software")
        # A leading zero before an invalid octal digit used to select CUDA device 0.
        unavailable_encode = run_api_probe(args, work, "api-unavailable-encode-device", tracks,
                                           decode=backend, encode=backend, encode_device="089" if backend == "cuda" else 255,
                                           expected_decode=backend, expected_encode="software")
        handling = run_api_probe(args, work, "api-unsupported-decoding", [unsupported_track], decode=backend, encode=backend,
                                 expected_decode="software", expected_encode=backend, unsupported="yuv444p")
        report["mediaApi"] = {"software": sw, backend: accelerated, "decodeOnly": decode_only, "unsupportedDecode": handling,
                              "unavailableEncodeDevice": unavailable_encode,
                              "maximumRgbPatchDeltas": compare_api(sw, accelerated),
                              "unavailableEncodeRgbPatchDeltas": compare_api(sw, unavailable_encode),
                              "maximumExportRgbPatchDeltas": compare_independent_api_exports(sw, accelerated),
                              "decodeOnlyExportRgbPatchDeltas": compare_independent_api_exports(sw, decode_only),
                              "unavailableEncodeExportRgbPatchDeltas": compare_independent_api_exports(sw, unavailable_encode)}
        report["ffv1SoftwareFallback"] = verify_ffv1_fallback(args, work, backend, tracks[2])
        report["croppedDecode"] = verify_crop(args, work, cropped, backend)
        if args.no_video_icd:
            report["noVideoExtensions"] = run_no_video_device(args, work, tracks)
    if not (args.fixture_only or args.api_only or restricted_media):
        probe = args.probe_exe or build_hardware_probe(args.build_dir, work)
        sw = playback_and_export(args, probe, work, tracks, unsupported_track, "software", "software", "ui-software")
        accelerated = playback_and_export(args, probe, work, tracks, unsupported_track, args.backend, args.backend,
                                          "ui-" + args.backend)
        report["nativeCameraPlayer"] = {"software": sw, args.backend: accelerated, "parity": compare_exports(sw, accelerated),
                                        "probeExecutable": str(probe)}
    require({track.name: fingerprint(track.clip) for track in sources} == original, "Hardware comparison changed the source camera files")
    write_json(work / "results.json", report)
    print("Video hardware regression passed", flush=True)


if __name__ == "__main__":
    main()

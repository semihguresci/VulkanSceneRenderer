#!/usr/bin/env python3
"""Compare RTSP camera recording under software and Vulkan Video."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from fractions import Fraction
import json
import os
from pathlib import Path
import statistics
import subprocess
import time
from types import SimpleNamespace
from uuid import UUID

from PIL import Image

import camera_session_runtime_regression as session_test
import video_hardware_runtime_regression as hardware_test
from live_camera_rtsp_runtime_regression import (
    NO_WINDOW, VALIDATION_LAYER, inspect_native_validation, loopback_port, native_validation_environment, require,
    start, start_relay, write_json,
)
from rtsp_video_hardware_regression import wait_publishers
from video_pts_fixtures import HEIGHT, PALETTE, WIDTH


POLICIES = ("software", "vulkan")
RTP_CLOCK = 90_000
NS = 1_000_000_000
RECORD_SECONDS = 12
CLIP_SECONDS = 24
MIN_MATCHED_SECONDS = 6
RGB_TOLERANCE = 24
DEVICE_CREATE_MARKER = b"vkCreateDevice layer callstack setup to:"
FALLBACK_SIZE = (128, 96)
FALLBACK_RECORD_SECONDS = 7
FALLBACK_SEGMENT_MS = 500
TRACKS = tuple(session_test.Clip(f"camera-{index + 1}", rate, 240 * index, 240 * index + CLIP_SECONDS * rate - 1,
                                 ("front", "rear")[index % 2]) for index, rate in enumerate((8, 10, 8, 10)))
IDENTITIES = tuple(("loopback-robot", clip.name) for clip in TRACKS)


def native_json(path):
    rows = [json.loads(line) for line in path.read_bytes().splitlines() if line.startswith(b"{")]
    require(len(rows) == 1, f"Expected one native JSON receipt in {path}")
    return rows[0]


def make_sources(args):
    sources = args.output / "sources"
    charts = sources / "charts"
    charts.mkdir(parents=True)
    reference = {}
    for clip in TRACKS:
        count = clip.last_id - clip.first_id + 1
        for frame_id in range(clip.first_id, clip.last_id + 1):
            session_test.make_numbered_chart(charts, frame_id)
        session_test.encode_source(args, clip, charts, sources)
        movie = clip.path(sources)
        stream, frames = session_test.ffprobe_frames(args, movie)
        ids, colors = hardware_test.visible_frames(args.ffmpeg, movie, count, tolerance=RGB_TOLERANCE)
        require(stream["codec_name"] == "h264" and stream["pix_fmt"] == "yuv420p"
                and len(frames) == count and ids == list(range(clip.first_id, clip.last_id + 1))
                and [Fraction(int(frame["pts"])) * Fraction(stream["time_base"]) for frame in frames]
                    == [Fraction(index, clip.rate) for index in range(count)],
                f"The independently decoded source did not match the authored fixture {movie}")
        reference[clip.name] = {"fingerprint": hardware_test.fingerprint(movie), "rate": clip.rate,
                                "frames": dict(zip(ids, colors, strict=True))}
    write_json(sources / "source-reference.json", reference)
    return sources, reference


def recording_job(folder, urls, *, clips=TRACKS, segment_ms=2000):
    feeds = []
    tracks = []
    for clip, url in zip(clips, urls, strict=True):
        identity = {"robotId": "loopback-robot", "cameraId": clip.name}
        feeds.append({**identity, "source": "rtsp", "url": url, "staleMs": 800,
                      "retryMs": 300, "openTimeoutMs": 3000, "readTimeoutMs": 2500})
        tracks.append({**identity, "mode": "reencode", "encoding": "h264Mp4", "nominalDurationNs": NS // clip.rate,
                       "clock": {"domain": "hostReceive", "sourceAnchorNs": 0, "sessionAnchorNs": 0,
                                 "provenance": "same recording host"}})
    write_json(folder / "cameras.json", {"version": 1, "feeds": feeds})
    job = folder / "recording-job.json"
    write_json(job, {"version": 1, "cameraConfig": "cameras.json", "segmentMs": segment_ms, "segmentBytes": 2 * 1024 * 1024,
                     "maxBytes": 64 * 1024 * 1024, "maxSegments": 64, "tracks": tracks})
    return job


def start_publishers(stack, args, folder, sources):
    urls = []
    publishers = []
    for pair in range(2):
        relay_output = folder / f"relay-{pair + 1}"
        relay_output.mkdir()
        relay = SimpleNamespace(output=relay_output, mediamtx=args.mediamtx, ffmpeg=args.ffmpeg)
        port = loopback_port()
        start_relay(stack, relay, port)
        pair_streams = [session_test.publish_clip(stack, relay, port, sources, clip)
                        for clip in TRACKS[2 * pair:2 * pair + 2]]
        children, addresses = zip(*pair_streams, strict=True)
        wait_publishers(relay, *children)
        publishers.extend(children)
        urls.extend(addresses)
    return publishers, urls


class RecorderProgress:
    def __init__(self, process, archive):
        self.process = process
        self.archive = archive
        self.observed = {}
        self.peak_working_set = 0

    def poll(self):
        receipts = [sorted((self.archive / f"track-{index:03d}").glob("segment-*.json")) for index in range(len(TRACKS))]
        instant = {"monotonic": time.perf_counter(), "wallNs": time.time_ns()}
        for track in receipts:
            for receipt in track:
                self.observed.setdefault(receipt, instant)
        if self.process.poll() is None:
            try:
                self.peak_working_set = max(self.peak_working_set, hardware_test.working_set(self.process)["peakWorkingSetBytes"])
            except OSError:
                if self.process.poll() is None:
                    raise
        return receipts

    def checkpoint(self, previous):
        receipts = self.poll()
        return receipts if all(len(current) > old for current, old in zip(receipts, previous, strict=True)) else None


def duration_ms(first, last):
    return (last - first) * 1000


def same_hardware(record, backend, limit, label):
    result = hardware_test.hardware_details(record, backend, label)
    require(result["surfaceLimit"] == (limit if backend == "vulkan" else 0), f"Unexpected surface budget for {label}: {result}")
    if backend == "vulkan":
        require(result.get("vulkanDeviceUuid"), f"Missing physical Vulkan device identity for {label}")
    return result


def sample_archive(args, archive, folder, wave, identity, receipt, env, backend):
    segment = json.loads(receipt.read_bytes())
    mapped = [frame for frame in segment["frames"] if frame["sessionNs"] is not None]
    require(mapped, f"No mapped frames in {receipt}")
    frame = mapped[len(mapped) // 2]
    target = (frame["sessionNs"] + frame["sessionEndNs"]) // 2
    name = f"playback-{wave}-{identity[1]}"
    png = folder / f"{name}.png"
    start_time = time.perf_counter()
    command = [str(args.renderer), "--sample-camera-session", str(archive), str(target), *identity, str(png)]
    process = subprocess.run(command, cwd=folder, env=env, capture_output=True, timeout=10, creationflags=NO_WINDOW)
    elapsed = duration_ms(start_time, time.perf_counter())
    log = folder / f"{name}.log"
    log.write_bytes(process.stdout + b"\n" + process.stderr)
    require(process.returncode == 0 and png.is_file(), f"Native archive playback failed. See {log}")
    sampled = native_json(log)
    row = session_test.index_tracks(sampled, IDENTITIES)[identity]
    require(sampled["sessionNs"] == target and row["status"] == "available" and row["frame"] == frame
            and row["segmentOrdinal"] == segment["ordinal"] and row["timeBase"] == segment["timeBase"]
            and row["media"] == f"{receipt.parent.name}/{segment['media']}", f"Wrong native archive frame selected by {name}")
    require(sum("playbackDecodeHardware" in track for track in sampled["tracks"]) == 1,
            f"{name} reported playback hardware for frames that it did not decode")
    source_hardware = same_hardware(row["sourceDecodeHardware"], backend, 32, f"{name} source decode")
    playback_hardware = same_hardware(row["playbackDecodeHardware"], backend, 32, f"{name} playback decode")
    require(source_hardware.get("vulkanDeviceUuid") == playback_hardware.get("vulkanDeviceUuid"),
            f"Native playback selected a different Vulkan adapter for {name}")
    with Image.open(png) as decoded:
        image = decoded.convert("RGB")
        require(image.size == (WIDTH, HEIGHT), f"Incorrect native playback dimensions in {png}")
        visible_id = session_test.read_chart(lambda x, y: image.getpixel((x, y)), png, RGB_TOLERANCE)
        colors = [image.getpixel((x, y)) for x, y, _ in PALETTE]
    return {"cameraId": identity[1], "segment": segment["ordinal"], "outputPts": frame["outputPts"],
            "sourcePts": frame["sourcePts"], "visibleId": visible_id, "rgb": colors, "latencyMs": elapsed,
            "requestedSessionNs": target, "png": str(png), "receipt": row}


def playback_wave(args, recorder, progress, folder, wave, confirmations, env, backend):
    with ThreadPoolExecutor(max_workers=len(TRACKS)) as workers:
        pending = [workers.submit(sample_archive, args, progress.archive, folder, wave, identity, paths[-1], env, backend)
                   for identity, paths in zip(IDENTITIES, confirmations, strict=True)]
        while not all(job.done() for job in pending):
            require(recorder.poll() is None, "Recorder stopped before concurrent archive playback finished")
            progress.poll()
            time.sleep(.025)
        require(recorder.poll() is None, "Archive playback finished after recording ended")
        return [job.result() for job in pending]


def verify_segment(args, clip, path, segment, backend, source_colors, *, size=(WIDTH, HEIGHT), fallback=False,
                   decode_backend=None):
    encoder = same_hardware(segment["encodeHardware"], backend, 8, f"{path} encoder")
    stream, decoded, _ = hardware_test.read_frames(args.ffprobe, path)
    rows = segment["frames"]
    base = session_test.fraction(segment["timeBase"])
    require(stream["codec_name"] == segment["codec"] == "h264" and Fraction(stream["time_base"]) == base
            and (stream["width"], stream["height"]) == size and rows
            and len(rows) == len(decoded) == segment["frameCount"] and decoded[0]["key_frame"] == 1,
            f"MP4 segment is not the indexed independently decodable H.264 media: {path}")
    span, = segment["sourceDecodeSpans"]
    require(span["firstFrameId"] == rows[0]["frameId"], f"Source decoder provenance did not cover the committed segment {path}")
    source = same_hardware(span["hardware"], decode_backend or backend, 32, f"{path} decoder")
    if not fallback and (decode_backend or backend) == backend:
        require(source.get("vulkanDeviceUuid") == encoder.get("vulkanDeviceUuid"), f"{path} changed Vulkan adapters between directions")
    ids, colors = hardware_test.visible_frames(args.ffmpeg, path, len(rows), tolerance=RGB_TOLERANCE)
    verified = []
    for row, actual, frame_id, rgb in zip(rows, decoded, ids, colors, strict=True):
        pts = int(actual["pts"])
        duration = int(actual.get("duration", actual.get("pkt_duration", 0)))
        require(pts == row["outputPts"] and duration == row["outputDurationPts"] and duration > 0,
                f"MP4 packet timing differs from the archive index: {path} at {pts}")
        require(clip.contains(frame_id) and hardware_test.max_rgb_delta([rgb], [source_colors[frame_id]]) <= RGB_TOLERANCE,
                f"Recorded colors or visible ID differ from source {clip.name} in {path}")
        source_pts = row["sourcePts"]
        if source_pts is not None:
            require(session_test.fraction(row["sourceTimeBase"]) == Fraction(1, RTP_CLOCK),
                    f"The original RTP time base was lost in {path}")
        if verified and source_pts is not None and verified[0]["sourcePts"] is not None:
            require((source_pts - verified[0]["sourcePts"]) * Fraction(1, RTP_CLOCK)
                    == (pts - verified[0]["outputPts"]) * base,
                    f"Output timing drifted from source in {path} at chart {frame_id}")
        verified.append({"segment": segment["ordinal"], "id": frame_id, "sourcePts": source_pts,
                         "outputPts": pts, "outputDurationPts": duration, "outputBase": str(base), "rgb": rgb})
    return {"segment": segment["ordinal"], "bytes": segment["mediaBytes"], "encodeHardware": encoder,
            "sourceDecodeHardware": source, "frames": verified}


def measurements(values):
    if not values:
        return {"samples": 0}
    ordered = sorted(values)
    return {"samples": len(values), "min": ordered[0], "median": statistics.median(values),
            "p95": ordered[-1] if len(values) < 20 else ordered[(95 * len(values) + 99) // 100 - 1], "max": ordered[-1]}


def checkpoint_device_trace(tracks, backend, log, *, decode_backend=None):
    counts = {}
    for (_, camera), track in tracks.items():
        closures = [segment["closure"] for segment in track["segments"]]
        checkpoints = closures[:-1].count("checkpoint")
        require(checkpoints > 0 and "disconnected" not in closures,
                f"Expected ordinary checkpoints on one continuous input for {camera}: {closures}")
        counts[camera] = {"closures": closures, "ordinaryCheckpoints": checkpoints,
                          "encodeDeviceOpens": len(closures) - checkpoints if backend == "vulkan" else 0}
    decode_devices = len(tracks) if (decode_backend or backend) == "vulkan" else 0
    return {"log": str(log), "marker": DEVICE_CREATE_MARKER.decode("ascii"),
            "actualDeviceOpens": log.read_bytes().count(DEVICE_CREATE_MARKER),
            "expectedDeviceOpens": decode_devices + sum(track["encodeDeviceOpens"] for track in counts.values()),
            "expectedDecodeDeviceOpens": decode_devices, "tracks": counts}


def verify_recording(args, folder, progress, backend, decode_backend, reference, playback, started, wall_seconds):
    index = session_test.inspect_session(args, progress.archive)
    write_json(folder / "archive-index.json", index)
    summary = native_json(folder / "recorder.log")
    require(index["state"] == summary["state"] == "complete" and index["incompleteTail"] == [],
            f"Recorder did not close every segment cleanly for {backend}")
    tracks = session_test.index_tracks(index, IDENTITIES)
    verified = {}
    for identity, clip, status in zip(IDENTITIES, TRACKS, summary["tracks"], strict=True):
        track = tracks[identity]
        require(track["mode"] == "reencode" and track["source"] == "rtsp" and len(track["segments"]) >= 2
                and status["state"] == "complete", f"No completed live reencode track for {clip.name}")
        track_path = progress.archive / track["directory"]
        source_colors = reference[clip.name]["frames"]
        segments = [verify_segment(args, clip, track_path / segment["media"], segment, backend, source_colors,
                                   decode_backend=decode_backend)
                    for segment in track["segments"]]
        require(status["sourceDecodeHardware"] == segments[-1]["sourceDecodeHardware"]
                == track["recordingStatus"]["sourceDecodeHardware"], f"Latest source decoder diagnostic is missing on {clip.name}")
        all_frames = []
        media_offset = Fraction(0)
        for segment in segments:
            first, last = segment["frames"][0], segment["frames"][-1]
            base = Fraction(first["outputBase"])
            for row in segment["frames"]:
                row["independentMediaTime"] = str(media_offset + (row["outputPts"] - first["outputPts"]) * base)
                all_frames.append(row)
            media_offset += (last["outputPts"] + last["outputDurationPts"] - first["outputPts"]) * base
        require(len(all_frames) == status["writtenFrames"] and status["discardedFrames"] == 0,
                f"The recorder discarded frames on {clip.name}")
        timestamped = [row for row in all_frames if row["sourcePts"] is not None]
        require(len(timestamped) >= clip.rate * MIN_MATCHED_SECONDS and timestamped == all_frames[-len(timestamped):],
                f"Missing source RTP timestamp after startup on {clip.name}")
        first = timestamped[0]
        require([row["id"] for row in timestamped] == list(range(first["id"], timestamped[-1]["id"] + 1))
                and all(Fraction(row["sourcePts"] - first["sourcePts"], RTP_CLOCK) == Fraction(row["id"] - first["id"], clip.rate)
                        for row in timestamped), f"The archive skipped or retimed visible RTSP frames on {clip.name}")
        receipt_times = [(segment, progress.observed[track_path / f"segment-{segment['ordinal']:06d}.json"])
                         for segment in track["segments"]]
        latencies = [(observed["wallNs"] - row["hostReceiveUnixNs"]) / 1e6
                     for segment, observed in receipt_times for row in segment["frames"]
                     if observed["wallNs"] >= row["hostReceiveUnixNs"]]
        verified[clip.name] = {"frames": len(all_frames), "untimestampedStartupFrames": len(all_frames) - len(timestamped),
                               "firstCommitMs": duration_ms(started, receipt_times[0][1]["monotonic"]),
                               "hostReceiptToObservedCommitMs": measurements(latencies), "segments": segments}
    for item in playback:
        track = verified[item["cameraId"]]
        segment = next(row for row in track["segments"] if row["segment"] == item["segment"])
        frame = next(row for row in segment["frames"] if row["outputPts"] == item["outputPts"])
        require(item["visibleId"] == frame["id"] and item["sourcePts"] == frame["sourcePts"]
                and item["receipt"]["sourceDecodeHardware"] == segment["sourceDecodeHardware"]
                and hardware_test.max_rgb_delta([item["rgb"]], [frame["rgb"]]) <= RGB_TOLERANCE,
                f"Native archive playback differed from independent decode: {item['png']}")
    total = sum(track["frames"] for track in verified.values())
    result = {"recorderWallSeconds": wall_seconds, "recorderCpuSeconds": hardware_test.cpu_seconds(progress.process),
            "recorderPeakWorkingSetBytes": progress.peak_working_set, "committedFramesPerSecond": total / wall_seconds,
            "tracks": verified, "concurrentArchivePlayback": playback,
            "playbackLatencyMs": measurements([item["latencyMs"] for item in playback])}
    if args.verify_checkpoint_device_reuse or args.strict_vulkan_checkpoints:
        result["checkpointDeviceTrace"] = checkpoint_device_trace(tracks, backend, folder / "recorder.log",
                                                                  decode_backend=decode_backend)
    return result


def record_policy(args, sources, backend, reference):
    folder = args.output / backend
    folder.mkdir()
    archive = folder / "archive"
    decode_backend = "software" if args.strict_vulkan_checkpoints else backend
    hardware = hardware_test.hardware_settings(decode_backend, backend, shared_device=args.device)
    recorder_env = hardware
    if args.strict_vulkan_checkpoints:
        validation = native_validation_environment(SimpleNamespace(output=folder, validation_layer_dir=args.validation_layer_dir))
        # Ignore external Vulkan driver overrides, validation filters and layer settings.
        layer_keys = ("VK_LAYER_PATH", "VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_DISABLE", "VK_LAYER_SETTINGS_PATH",
                      "VK_LOADER_DEBUG", "VK_KHRONOS_VALIDATION_VALIDATE_SYNC")
        recorder_env = {key: value for key, value in hardware.items() if not key.upper().startswith("VK_")}
        recorder_env.update({key: validation[key] for key in layer_keys})
    elif args.verify_checkpoint_device_reuse:
        hardware.pop("VK_LOADER_DEBUG", None)
        recorder_env = {**hardware, "VK_LOADER_DEBUG": "layer"}
    with ExitStack() as stack:
        publishers, urls = start_publishers(stack, args, folder, sources)
        job = recording_job(folder, urls)
        started = time.perf_counter()
        recorder = start(stack, folder, "recorder", [args.renderer, "--record-camera-session", job, str(RECORD_SECONDS), archive], recorder_env)
        progress = RecorderProgress(recorder, archive)
        playback = []
        previous = [0] * len(TRACKS)
        for wave in (1, 2):
            confirmations = session_test.wait_recording(recorder, lambda: progress.checkpoint(previous),
                f"a new committed segment on every track for archive playback wave {wave}", timeout=8)
            previous = [len(paths) for paths in confirmations]
            playback += playback_wave(args, recorder, progress, folder, wave, confirmations, hardware, decode_backend)
        while recorder.poll() is None:
            require(time.perf_counter() - started < RECORD_SECONDS + 5, "Recorder failed to stop at the bounded duration")
            progress.poll()
            time.sleep(.025)
        progress.poll()
        wall_seconds = time.perf_counter() - started
        require(recorder.returncode == 0 and all(publisher.poll() is None for publisher in publishers),
                f"Recording or live input failed under {backend}. See {folder}")
    if args.strict_vulkan_checkpoints:
        validation = inspect_native_validation(folder / "recorder.log", args.validation_layer_dir,
                                               args.validation_layer_library)
        validation["passed"] = validation["passed"] and not validation["uniqueVuids"]
        write_json(folder / "vulkan-validation.json", validation)
    result = verify_recording(args, folder, progress, backend, decode_backend, reference, playback, started, wall_seconds)
    if args.strict_vulkan_checkpoints:
        result["vulkanValidation"] = validation
    return result


def compare_policies(results, *, clips=TRACKS, min_matched_seconds=MIN_MATCHED_SECONDS):
    comparison = {}
    for clip in clips:
        software, vulkan = ({frame["id"]: frame for segment in results[policy]["tracks"][clip.name]["segments"]
                             for frame in segment["frames"] if frame["sourcePts"] is not None} for policy in POLICIES)
        shared = sorted(software.keys() & vulkan.keys())
        require(len(shared) >= clip.rate * min_matched_seconds and shared == list(range(shared[0], shared[-1] + 1)),
                f"Too few contiguous source IDs were recorded by both policies on {clip.name}")
        first = shared[0]
        for frame_id in shared:
            require(software[frame_id]["sourcePts"] - software[first]["sourcePts"]
                    == vulkan[frame_id]["sourcePts"] - vulkan[first]["sourcePts"],
                    f"Software and Vulkan source clocks differ on {clip.name} at visible ID {frame_id}")
            for track in (software, vulkan):
                require(Fraction(track[frame_id]["independentMediaTime"]) - Fraction(track[first]["independentMediaTime"])
                        == Fraction(frame_id - first, clip.rate),
                        f"Recorded media time drifted across checkpoints on {clip.name} at visible ID {frame_id}")
        maximum_delta = max(hardware_test.max_rgb_delta([software[frame_id]["rgb"]], [vulkan[frame_id]["rgb"]])
                            for frame_id in shared)
        require(maximum_delta <= RGB_TOLERANCE, f"Software/Vulkan color drift on {clip.name}: {maximum_delta}")
        comparison[clip.name] = {"matchedFrames": len(shared), "firstVisibleId": first, "lastVisibleId": shared[-1],
                                 "maxChannelColorDelta": maximum_delta}
    return comparison


def make_fallback_source(args, clip):
    sources = args.output / "sources"
    charts = sources / "charts"
    charts.mkdir(parents=True)
    count = clip.last_id - clip.first_id + 1
    for frame_id in range(clip.first_id, clip.last_id + 1):
        session_test.make_numbered_chart(charts, frame_id)
    width, height = FALLBACK_SIZE
    movie = clip.path(sources)
    hardware_test.command([args.ffmpeg, "-nostdin", "-v", "error", "-framerate", str(clip.rate),
                           "-i", charts / "chart-%03d.png", "-an",
                           "-vf", f"scale={width}:{height}:flags=neighbor:out_color_matrix=bt709:out_range=tv,format=yuv420p",
                           "-c:v", "libx264", "-threads", "1", "-profile:v", "baseline", "-tune", "zerolatency",
                           "-bf", "0", "-g", str(clip.rate), "-sc_threshold", "0", "-x264-params",
                           "repeat-headers=1:open-gop=0", "-colorspace", "bt709", "-color_range", "tv",
                           "-video_track_timescale", str(RTP_CLOCK), movie])
    stream, _, pts = hardware_test.read_frames(args.ffprobe, movie)
    ids, colors = hardware_test.visible_frames(args.ffmpeg, movie, count, tolerance=RGB_TOLERANCE)
    require((stream["width"], stream["height"]) == FALLBACK_SIZE and stream["codec_name"] == "h264"
            and stream["pix_fmt"] == "yuv420p" and pts == tuple(Fraction(i, clip.rate) for i in range(count))
            and ids == list(range(count)), "Invalid unsupported-extent checkpoint source")
    return sources, {"fingerprint": hardware_test.fingerprint(movie), "frames": dict(zip(ids, colors, strict=True))}


def verify_fallback_recording(args, folder, archive, process, policy, clip, source):
    index = session_test.inspect_session(args, archive)
    log = folder / "recorder.log"
    summary = native_json(log)
    status, = summary["tracks"]
    identity = ("loopback-robot", clip.name)
    tracks = session_test.index_tracks(index, (identity,))
    track = tracks[identity]
    require(process.returncode == 0 and index["state"] == summary["state"] == status["state"] == "complete"
            and not index["incompleteTail"] and status["discardedFrames"] == 0
            and track["source"] == "rtsp" and track["mode"] == "reencode" and len(track["segments"]) >= 4
            and [segment["closure"] for segment in track["segments"]] == ["checkpoint"] * (len(track["segments"]) - 1) + ["stop"],
            f"{policy} did not complete and preserve all frames across ordinary checkpoints")
    write_json(folder / "archive-index.json", index)
    trace = checkpoint_device_trace(tracks, policy, log, decode_backend="software")
    segments, all_frames = [], []
    for segment in track["segments"]:
        media = archive / track["directory"] / segment["media"]
        record = verify_segment(args, clip, media, segment, "software", source["frames"], size=FALLBACK_SIZE,
                                fallback=policy == "vulkan")
        for i, frame in enumerate(record["frames"]):
            base = Fraction(frame["outputBase"])
            require(frame["outputPts"] * base == Fraction(i, clip.rate)
                    and frame["outputDurationPts"] * base == Fraction(1, clip.rate),
                    f"{policy} changed the 8 fps source timing in {media.name}")
            frame["independentMediaTime"] = str(Fraction(len(all_frames), clip.rate))
            all_frames.append(frame)
        segments.append(record)

    hardware = segments[0]["encodeHardware"]
    require(hardware == status["encodeHardware"] == track["recordingStatus"]["encodeHardware"]
            and all(segment["encodeHardware"] == hardware for segment in segments),
            f"{policy} changed its encoder or fallback diagnostics across checkpoints")
    if policy == "vulkan":
        uuid = hardware.get("vulkanDeviceUuid") or ""
        require(len(uuid) == 36 and str(UUID(uuid)) == uuid and UUID(uuid).int != 0
                and "Vulkan video extent 128 × 96 is outside the profile range" in hardware["reason"],
                f"Expected an identified Vulkan device rejecting 128 × 96 H.264 encode: {hardware}")
    else:
        require(hardware["reason"] == "Software encoding selected.", f"Unexpected software control: {hardware}")
    timed = [row for row in all_frames if row["sourcePts"] is not None]
    require(len(all_frames) == status["writtenFrames"] and len(timed) >= 4 * clip.rate
            and timed == all_frames[-len(timed):], f"{policy} lost frame or source timestamp evidence")
    first = timed[0]
    for i, row in enumerate(timed):
        require(row["id"] == first["id"] + i and row["sourcePts"] - first["sourcePts"] == i * (RTP_CLOCK // clip.rate),
                f"{policy} skipped or retimed visible frame {row['id']}")
    return {"tracks": {clip.name: {"segments": segments, "frames": len(all_frames)}},
            "checkpointDeviceTrace": trace, "recorderCpuSeconds": hardware_test.cpu_seconds(process)}


def record_fallback_checkpoints(args, result):
    clip = session_test.Clip("fallback-extent-camera", 8, 0, 103, "front")
    sources, source = make_fallback_source(args, clip)
    result["fallbackCheckpoint"] = {"extent": list(FALLBACK_SIZE), "segmentMs": FALLBACK_SEGMENT_MS,
                                    "sourceFingerprint": source["fingerprint"]}
    processes = {}
    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, args, port)
        publisher, url = session_test.publish_clip(stack, args, port, sources, clip)
        wait_publishers(args, publisher)
        for policy in POLICIES:
            folder = args.output / policy
            folder.mkdir()
            archive = folder / "archive"
            job = recording_job(folder, [url], clips=(clip,), segment_ms=FALLBACK_SEGMENT_MS)
            env = hardware_test.hardware_settings("software", policy, shared_device=args.device)
            env["VK_LOADER_DEBUG"] = "layer"
            process = start(stack, folder, "recorder",
                            [args.renderer, "--record-camera-session", job, str(FALLBACK_RECORD_SECONDS), archive], env)
            processes[policy] = folder, archive, process
        for policy, (folder, _, process) in processes.items():
            require(process.wait(timeout=FALLBACK_RECORD_SECONDS + 6) == 0,
                    f"{policy} could not record the unsupported-extent feed; see {folder / 'recorder.log'}")
        require(publisher.poll() is None, "RTSP publisher exited during the fallback recording")

    for policy, (folder, archive, process) in processes.items():
        result["policies"][policy] = verify_fallback_recording(args, folder, archive, process, policy, clip, source)
    result["comparison"] = compare_policies(result["policies"], clips=(clip,), min_matched_seconds=4)
    require(hardware_test.fingerprint(clip.path(sources)) == source["fingerprint"],
            "A publisher changed the fallback checkpoint source")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("ffmpeg", "ffprobe", "mediamtx", "renderer", "output"):
        parser.add_argument("--" + flag, type=Path, required=True)
    parser.add_argument("--device", type=int, default=0, help="Vulkan device ordinal for decode and encode")
    checks = parser.add_mutually_exclusive_group()
    checks.add_argument("--verify-checkpoint-device-reuse", action="store_true",
                        help="Trace recorder device creation and verify reuse across ordinary checkpoints")
    checks.add_argument("--verify-fallback-checkpoint-device-reuse", action="store_true",
                        help="Verify one Vulkan device open when the selected adapter rejects 128×96 H.264 encode")
    checks.add_argument("--strict-vulkan-checkpoints", action="store_true",
                        help="Verify retained Vulkan encoders through recorder shutdown with strict Vulkan validation")
    parser.add_argument("--validation-layer-dir", type=Path, help="Pinned Khronos validation layer for strict recording")
    parser.add_argument("--vulkan-loader", type=Path, help="Pinned Vulkan loader used beside the strict recorder executable")
    args = parser.parse_args()
    if os.name != "nt" or args.device < 0:
        parser.error("The launch and resource measurements require Windows and a nonnegative Vulkan device ordinal")
    for flag in ("ffmpeg", "ffprobe", "mediamtx", "renderer"):
        setattr(args, flag, getattr(args, flag).resolve(strict=True))
    if args.strict_vulkan_checkpoints:
        if not args.validation_layer_dir or not args.vulkan_loader:
            parser.error("--strict-vulkan-checkpoints requires --validation-layer-dir and --vulkan-loader")
        try:
            args.validation_layer_dir = args.validation_layer_dir.resolve(strict=True)
            manifest = args.validation_layer_dir / "VkLayer_khronos_validation.json"
            layer = json.loads(manifest.read_bytes())["layer"]
            args.validation_layer_library = (args.validation_layer_dir / layer["library_path"]).resolve(strict=True)
            require(layer["name"] == VALIDATION_LAYER and args.validation_layer_library.is_relative_to(args.validation_layer_dir),
                    "The Khronos layer manifest must identify its local validation library")
            loader_pin = args.vulkan_loader.resolve(strict=True)
            app_loader = args.renderer.with_name("vulkan-1.dll")
            loader_fingerprint = hardware_test.fingerprint(loader_pin)
            require(hardware_test.fingerprint(app_loader) == loader_fingerprint,
                    "The recorder's app-local vulkan-1.dll must match --vulkan-loader")
            validation_inputs = {"loader": str(app_loader), "loaderPin": str(loader_pin),
                                 "loaderFingerprint": loader_fingerprint, "layerManifest": str(manifest),
                                 "layerManifestFingerprint": hardware_test.fingerprint(manifest),
                                 "layerLibraryFingerprint": hardware_test.fingerprint(args.validation_layer_library)}
        except (OSError, ValueError, KeyError, TypeError, AssertionError, RuntimeError) as error:
            parser.error(f"Cannot pin the strict recorder Vulkan runtime: {error}")
    elif args.validation_layer_dir or args.vulkan_loader:
        parser.error("--validation-layer-dir and --vulkan-loader require --strict-vulkan-checkpoints")
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    result = {"schema": "container.camera-session-video-hardware-comparison", "version": 1, "passed": False,
              "renderer": str(args.renderer), "rendererFingerprint": hardware_test.fingerprint(args.renderer),
              "vulkanDeviceOrdinal": args.device, "policies": {}}
    if args.strict_vulkan_checkpoints:
        result.update(mode="strictVulkanCheckpoints", sourceDecode="software", validationInputs=validation_inputs,
                      independentTools={name: {"path": str(getattr(args, name)),
                                               **hardware_test.fingerprint(getattr(args, name))}
                                        for name in ("ffmpeg", "ffprobe")})
    try:
        if args.verify_fallback_checkpoint_device_reuse:
            record_fallback_checkpoints(args, result)
        else:
            sources, reference = make_sources(args)
            for backend in (("vulkan",) if args.strict_vulkan_checkpoints else POLICIES):
                result["policies"][backend] = record_policy(args, sources, backend, reference)
            if not args.strict_vulkan_checkpoints:
                result["comparison"] = compare_policies(result["policies"])
            require(all(hardware_test.fingerprint(clip.path(sources)) == reference[clip.name]["fingerprint"] for clip in TRACKS),
                    "A publisher changed the shared authored video sources")
        if args.verify_checkpoint_device_reuse or args.verify_fallback_checkpoint_device_reuse or args.strict_vulkan_checkpoints:
            for backend, policy in result["policies"].items():
                trace = policy["checkpointDeviceTrace"]
                actual, expected = trace["actualDeviceOpens"], trace["expectedDeviceOpens"]
                require(actual == expected,
                        f"{backend} checkpoint device creation count: expected {expected}, observed {actual}. See {trace['log']}")
        if args.strict_vulkan_checkpoints:
            policy = result["policies"]["vulkan"]
            trace = policy["checkpointDeviceTrace"]
            require(trace["expectedDecodeDeviceOpens"] == 0, "Strict recording must isolate Vulkan encode devices")
            for camera, track in trace["tracks"].items():
                closures = track["closures"]
                frames = policy["tracks"][camera]["segments"]
                # The RTSP reader can deliver untimestamped frames before its clock is established.
                if closures[0] == "clockDiscontinuity":
                    require(all(frame["sourcePts"] is None for frame in frames[0]["frames"])
                            and frames[1]["frames"][0]["sourcePts"] is not None,
                            f"{camera} changed its clock after timestamped capture began: {track}")
                    closures = closures[1:]
                require(track["ordinaryCheckpoints"] >= 2
                        and closures == ["checkpoint"] * track["ordinaryCheckpoints"] + ["stop"],
                        f"{camera} did not retain one encoder device across successive checkpoints: {track}")
            uuids = {segment["encodeHardware"]["vulkanDeviceUuid"] for track in policy["tracks"].values()
                     for segment in track["segments"]}
            require(len(uuids) == 1 and UUID(next(iter(uuids))).int != 0,
                    f"The strict recorder did not consistently encode on one identifiable Vulkan adapter: {uuids}")
            result["vulkanDeviceUuid"] = next(iter(uuids))
            validation = policy["vulkanValidation"]
            require(validation["passed"], f"The recorder failed strict Vulkan validation: {validation}")
        result["passed"] = True
    except (OSError, ValueError, AssertionError, RuntimeError, subprocess.SubprocessError) as error:
        result["failure"] = str(error)
        raise
    finally:
        write_json(args.output / "results.json", result)
    print(args.output / "results.json")


if __name__ == "__main__":
    main()

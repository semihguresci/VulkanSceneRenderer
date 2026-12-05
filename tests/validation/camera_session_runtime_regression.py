#!/usr/bin/env python3
"""Verify offline recording and replay of independent robot camera tracks."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from dataclasses import dataclass
from fractions import Fraction
import hashlib
import json
import os
from pathlib import Path
import random
import re
import struct
import subprocess
from threading import Event
import time

from PIL import Image, ImageDraw

from live_camera_rtsp_runtime_regression import (
    NO_WINDOW, loopback_port, probe_stream, require, start, start_relay, stop_owned, write_json,
)
from video_pts_fixtures import HEIGHT, PALETTE, WIDTH, make_chart, pixel_id


NANOSECONDS = 1_000_000_000
RGB_BYTES = WIDTH * HEIGHT * 3
HIGH_BITS = tuple((24 + 24 * bit, 53) for bit in range(6))
FRONT_ID = ("robot-a", "front")
REAR_ID = ("robot-a", "rear")
LATE_ID = ("robot-b", "survey")
LATE_OPTICAL_FRAME = "survey_optical"
LATE_FIRST_ID = 900
LATE_LAST_ID = 999
LATE_RATE = 12
FRONT_CLOCK_OFFSET_NS = 375_000_000
RECORD_SECONDS = 13
MAX_SESSION_BYTES = 268_435_456
MAX_SEGMENTS = 64
MAX_FRAMES_PER_SEGMENT = 180
IDENTITIES = (FRONT_ID, REAR_ID, LATE_ID)
CALIBRATION = {
    "distortionModel": "plumb_bob",
    "k": [150.0, 0.0, 96.0, 0.0, 150.0, 56.0, 0.0, 0.0, 1.0],
    "r": [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
    "p": [150.0, 0.0, 96.0, 0.0, 0.0, 150.0, 56.0, 0.0, 0.0, 0.0, 1.0, 0.0],
    "d": [0.0] * 5,
    "binningX": 0,
    "binningY": 0,
    "roi": {"xOffset": 0, "yOffset": 0, "width": WIDTH, "height": HEIGHT, "doRectify": False},
}


@dataclass(frozen=True)
class Clip:
    name: str
    rate: int
    first_id: int
    last_id: int
    relay_path: str

    def path(self, folder):
        return folder / f"{self.name}.mp4"

    def contains(self, frame_id):
        return self.first_id <= frame_id <= self.last_id


FRONT = Clip("front", 15, 0, 239, "front")
REAR = Clip("rear", 30, 240, 719, "rear")
FRONT_RETURN = Clip("front-return", 15, 720, 899, "front")


def command(args, timeout=30):
    child = subprocess.run(
        args, stdin=subprocess.DEVNULL, capture_output=True, timeout=timeout, creationflags=NO_WINDOW
    )
    require(child.returncode == 0, f"{Path(args[0]).name} failed: {child.stderr.decode(errors='replace')}")
    return child.stdout


def chart_path(charts, frame_id):
    return charts / f"chart-{frame_id:03d}.png"


def make_numbered_chart(charts, frame_id):
    path = chart_path(charts, frame_id)
    make_chart(path, frame_id)
    with Image.open(path) as source:
        image = source.copy()
    draw = ImageDraw.Draw(image)
    for bit, (x, y) in enumerate(HIGH_BITS, start=4):
        level = 235 if frame_id & (1 << bit) else 22
        draw.rectangle((x - 8, y - 4, x + 7, y + 3), fill=(level, level, level))
    image.save(path)


def encode_source(args, clip, charts, directory):
    gop = clip.rate // 2
    command([
        args.ffmpeg, "-v", "error", "-framerate", str(clip.rate), "-start_number", str(clip.first_id),
        "-i", charts / "chart-%03d.png", "-frames:v", str(clip.last_id - clip.first_id + 1),
        "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p",
        "-an", "-c:v", "libx264", "-threads", "1", "-profile:v", "baseline",
        "-preset", "ultrafast", "-crf", "12",
        "-x264-params", f"keyint={gop}:min-keyint={gop}:scenecut=0:bframes=0:open-gop=0",
        "-color_range", "tv", "-colorspace", "bt709", "-color_trc", "bt709", "-color_primaries", "bt709",
        "-video_track_timescale", "90000", clip.path(directory),
    ])


def ffprobe_frames(args, media, max_frames=None):
    options = [
        args.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_streams", "-show_frames", "-of", "json",
    ]
    if max_frames is not None:
        options += ["-read_intervals", f"%+#{max_frames}"]
    result = json.loads(command([*options, media]))
    stream, = result["streams"]
    frames = result["frames"]
    require((stream["width"], stream["height"]) == (WIDTH, HEIGHT), f"Invalid chart layout in {media}")
    require(frames and len(frames) <= 1000, f"Unexpected decoded frame count in {media}")
    return stream, frames


def decode_charts(args, media, max_frames, tolerance=14):
    options = [args.ffmpeg, "-v", "error", "-threads", "1"]
    if str(media).startswith("rtsp://"):
        options += ["-rtsp_transport", "tcp", "-timeout", "2200000", "-analyzeduration", "800000"]
    raw = command([
        *options, "-i", media, "-map", "0:v:0", "-frames:v", str(max_frames), "-threads", "1",
        "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
    ])
    require(raw and len(raw) % RGB_BYTES == 0, f"Missing or incomplete decoded frames in {media}")
    ids = []
    for offset in range(0, len(raw), RGB_BYTES):
        def sample(x, y):
            position = offset + 3 * (y * WIDTH + x)
            return raw[position:position + 3]

        ids.append(read_chart(sample, media, tolerance))
    return ids


def read_chart(sample, label, tolerance):
    high = sum((sum(sample(x, y)) > 3 * 128) << bit for bit, (x, y) in enumerate(HIGH_BITS, start=4))
    frame_id = high | pixel_id(sample)
    for x, y, expected in PALETTE:
        actual = tuple(sample(x, y))
        require(
            max(abs(a - b) for a, b in zip(actual, expected, strict=True)) <= tolerance,
            f"Chart {frame_id} in {label} has incorrect RGB at ({x}, {y}): {actual}",
        )
    return frame_id


def make_fixtures(args):
    directory = args.output / "fixtures"
    charts = directory / "charts"
    charts.mkdir(parents=True)
    for frame_id in range(LATE_LAST_ID + 1):
        make_numbered_chart(charts, frame_id)
    clips = (FRONT, REAR, FRONT_RETURN)
    with ThreadPoolExecutor(max_workers=3) as pool:
        for task in [pool.submit(encode_source, args, clip, charts, directory) for clip in clips]:
            task.result()
    for clip in clips:
        media = clip.path(directory)
        stream, frames = ffprobe_frames(args, media, max_frames=8)
        require(stream["codec_name"] == "h264" and "Baseline" in stream["profile"], "H.264 fixture is not baseline")
        base = Fraction(stream["time_base"])
        times = [int(frame["pts"]) * base for frame in frames]
        require(len(times) == 8 and times == [Fraction(frame, clip.rate) for frame in range(8)],
                f"Fixture does not have exact {clip.rate} fps source PTS")
        require(decode_charts(args, media, 8) == list(range(clip.first_id, clip.first_id + 8)),
                f"Fixture visible IDs do not agree with the source order for {clip.name}")
    return directory


def publish_clip(stack, args, port, fixtures, clip):
    url = f"rtsp://127.0.0.1:{port}/{clip.relay_path}"
    process = start(stack, args.output, f"{clip.name}-publisher", [
        args.ffmpeg, "-nostdin", "-v", "error", "-re", "-stream_loop", "-1",
        "-i", clip.path(fixtures), "-map", "0:v:0", "-an", "-c:v", "copy",
        "-rtsp_transport", "tcp", "-f", "rtsp", url,
    ])
    return process, url


def probe_publisher(args, url, clip):
    summary = probe_stream(args, url, (WIDTH, HEIGHT), clip.rate, clip.name)
    ids = decode_charts(args, url, 8)
    require(len(ids) == 8 and all(clip.contains(frame_id) for frame_id in ids), f"Unexpected live IDs for {clip.name}: {ids}")
    require(all(b == a + 1 or (a == clip.last_id and b == clip.first_id) for a, b in zip(ids, ids[1:])),
            f"Missing, repeated or reordered live frame ID in {clip.name}: {ids}")
    return dict(summary, visibleIds=ids)


def fixture_only(args, fixtures, stack, port):
    front, front_url = publish_clip(stack, args, port, fixtures, FRONT)
    rear, rear_url = publish_clip(stack, args, port, fixtures, REAR)
    with ThreadPoolExecutor(max_workers=2) as pool:
        front_probe = pool.submit(probe_publisher, args, front_url, FRONT)
        rear_probe = pool.submit(probe_publisher, args, rear_url, REAR)
        first = {"front": front_probe.result(), "rear": rear_probe.result()}
    require(front.poll() is None and rear.poll() is None, "A fixture publisher stopped unexpectedly")
    stop_owned(front)
    recovered, url = publish_clip(stack, args, port, fixtures, FRONT_RETURN)
    first["frontRecovered"] = probe_publisher(args, url, FRONT_RETURN)
    require(recovered.poll() is None and rear.poll() is None, "A publisher stopped on reconnect")
    return first


def job_document(folder, port, limit_to_front=False):
    feeds_path = folder / "feeds.json"
    ros_snapshot = folder / "survey.bin"
    feed_entries = [
        {
            "robotId": identity[0], "cameraId": identity[1], "source": "rtsp",
            "url": f"rtsp://127.0.0.1:{port}/{path}",
            "staleMs": 500, "retryMs": 200, "openTimeoutMs": 2000, "readTimeoutMs": 1700,
        }
        for identity, path in [(FRONT_ID, FRONT.relay_path), (REAR_ID, REAR.relay_path)]
    ]
    feed_entries.append({
        "robotId": LATE_ID[0], "cameraId": LATE_ID[1], "source": "ros2",
        "snapshot": ros_snapshot.name, "opticalFrame": LATE_OPTICAL_FRAME, "staleMs": 450,
    })
    if limit_to_front:
        feed_entries = feed_entries[:1]
    write_json(feeds_path, {"version": 1, "feeds": feed_entries})
    tracks = []
    for identity, rate, mode, offset in [
        (FRONT_ID, FRONT.rate, "remux", FRONT_CLOCK_OFFSET_NS),
        (REAR_ID, REAR.rate, "reencode", 0),
        (LATE_ID, LATE_RATE, "reencode", None),
    ]:
        clock = {"domain": "unmapped"} if offset is None else {
            "domain": "hostReceive", "sourceAnchorNs": 0, "sessionAnchorNs": offset,
            "provenance": "fixtureCalibration",
        }
        entry = {
            "robotId": identity[0], "cameraId": identity[1], "mode": mode,
            "clock": clock, "nominalDurationNs": NANOSECONDS // rate,
        }
        if mode == "reencode":
            entry["encoding"] = "ffv1Matroska"
        tracks.append(entry)
    job = folder / "record-job.json"
    write_json(job, {
        "version": 1, "cameraConfig": feeds_path.name, "segmentMs": 1000, "segmentBytes": 16_777_216,
        "maxBytes": MAX_SESSION_BYTES, "maxFramesPerSegment": MAX_FRAMES_PER_SEGMENT,
        "maxSegments": 1 if limit_to_front else MAX_SEGMENTS, "maxBufferedBytes": 33_554_432,
        "tracks": tracks[:1] if limit_to_front else tracks,
    })
    return job, ros_snapshot


def encode_json(document):
    return json.dumps(document, sort_keys=True, separators=(",", ":"), allow_nan=False).encode("utf-8")


def publish_ros_snapshot(snapshot, metadata, rgb):
    header = encode_json(metadata)
    staged = snapshot.with_suffix(".tmp")
    staged.write_bytes(b"VSRCAM1\0" + struct.pack("<I", len(header)) + header + rgb)
    for attempt in range(5):
        try:
            os.replace(staged, snapshot)
        except PermissionError:
            if attempt == 4:
                raise
            time.sleep(0.004)
        else:
            break


CALIBRATION_ID = hashlib.sha256(encode_json({
    "opticalFrame": LATE_OPTICAL_FRAME, "width": WIDTH, "height": HEIGHT, "calibration": CALIBRATION,
})).hexdigest()


def run_ros_fixture(snapshot, charts, stop):
    previous = 0
    origin = time.monotonic()
    while not stop.is_set():
        sequence = previous + 1
        frame_id = LATE_FIRST_ID + (previous % (LATE_LAST_ID - LATE_FIRST_ID + 1))
        stamp = 42 * NANOSECONDS + previous * NANOSECONDS // LATE_RATE
        with Image.open(chart_path(charts, frame_id)) as image:
            rgb = image.tobytes()
        publish_ros_snapshot(snapshot, {
            "schema": "container.ros-camera-snapshot", "version": 1, "robotId": LATE_ID[0], "cameraId": LATE_ID[1],
            "session": "01" * 16, "sequence": sequence, "width": WIDTH, "height": HEIGHT,
            "encoding": "rgb8", "opticalFrame": LATE_OPTICAL_FRAME, "acquisitionStamp": {
                "seconds": stamp // NANOSECONDS, "nanoseconds": stamp % NANOSECONDS,
            },
            "receivedUnixNanoseconds": time.time_ns(), "calibrationId": CALIBRATION_ID,
            "calibration": CALIBRATION, "droppedImages": 0,
        }, rgb)
        previous = sequence
        stop.wait(max(0.0, origin + sequence / LATE_RATE - time.monotonic()))
    return previous


def start_ros_fixture(stack, snapshot, fixtures):
    pool = ThreadPoolExecutor(max_workers=1)
    stop = Event()
    stack.callback(pool.shutdown)
    stack.callback(stop.set)
    return stop, pool.submit(run_ros_fixture, snapshot, fixtures / "charts", stop)


def wait_recording(process, predicate, description, timeout=7.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        require(process.poll() is None, f"Recorder exited before {description}")
        ready = predicate()
        if ready:
            return ready
        time.sleep(0.03)
    raise AssertionError(f"Recorder did not reach {description}")


def track_directory(session, identity):
    return session / f"track-{IDENTITIES.index(identity):03d}"


def wait_initial_segments(process, session):
    wait_recording(
        process, lambda: all(list(track_directory(session, track).glob("segment-*.json")) for track in (FRONT_ID, REAR_ID)),
        "the first completed segment on both RTSP tracks",
    )


def inspect_session(args, session):
    return json.loads(command([args.renderer, "--inspect-camera-session", session]))


def index_tracks(document, identities=IDENTITIES):
    tracks = {(track["robotId"], track["cameraId"]): track for track in document["tracks"]}
    require(len(document["tracks"]) == len(tracks) and set(tracks) == set(identities), "Session lost durable camera IDs")
    return tracks


def index_frames(track):
    return [(segment, frame) for segment in track["segments"] for frame in segment["frames"]]


def fraction(base):
    return Fraction(base["numerator"], base["denominator"])


def check_recording(args, session, recording):
    require(recording["version"] == 1 and recording["state"] == "complete", "Graceful recording did not finalize")
    require(recording["incompleteTail"] == [], "Gracefully completed recording retained an unfinished tail")
    tracks = index_tracks(recording)
    require(
        sum(path.stat().st_size for path in session.rglob("*") if path.is_file()) <= MAX_SESSION_BYTES,
        "Recording exceeded the configured disk budget",
    )
    require(sum(len(track["segments"]) for track in tracks.values()) <= MAX_SEGMENTS, "Segment limit exceeded")
    for identity, track in tracks.items():
        entries = index_frames(track)
        require(entries, f"Missing video frames for {identity}")
        ids = [frame["frameId"] for _, frame in entries]
        require(len(set(ids)) == len(ids), f"Frame IDs were reused on {identity}")
        for segment in track["segments"]:
            require(len(segment["frames"]) <= MAX_FRAMES_PER_SEGMENT, f"Frame limit exceeded on {identity}")
            require((track_directory(session, identity) / segment["media"]).is_file(), "Indexed media was not published")
        if identity in (FRONT_ID, LATE_ID):
            require(all("sourceDecodeSpans" not in segment for segment in track["segments"])
                    and "sourceDecodeHardware" not in track["recordingStatus"],
                    f"Packet copy or raw ROS acquired source decoder provenance on {identity}")
        if identity == LATE_ID:
            require(track["clock"]["domain"] == "unmapped", "Late ROS source acquired an unverified session mapping")
            for segment, frame in entries:
                require(segment["codec"] == "ffv1" and segment["calibrationId"] == CALIBRATION_ID,
                        "ROS media lost its selected codec or calibration reference")
                require(segment["calibration"] == dict(CALIBRATION, opticalFrame=LATE_OPTICAL_FRAME),
                        "ROS optical frame or measured camera calibration changed")
                require(frame["sessionNs"] is None and frame["sessionEndNs"] is None,
                        "Unmapped frame was projected onto session time")
                sequence = frame["sourceSequence"]
                expected_stamp = 42 * NANOSECONDS + (sequence - 1) * NANOSECONDS // LATE_RATE
                require(frame["sourceSession"] == "01" * 16 and frame["acquisition"]["nanoseconds"] == expected_stamp,
                        "ROS source frame sequence, producer session or acquisition time changed")
            continue
        offset = FRONT_CLOCK_OFFSET_NS if identity == FRONT_ID else 0
        require(track["clock"] == {
            "domain": "hostReceive", "sourceAnchorNs": 0, "sessionAnchorNs": offset, "provenance": "fixtureCalibration",
        }, f"Clock mapping or its provenance changed on {identity}")
        for segment, frame in entries:
            require(frame["sessionNs"] == frame["hostRelativeNs"] + offset, f"Known clock offset lost on {identity}")
            require(frame["sessionEndNs"] > frame["sessionNs"], f"Empty mapped frame interval on {identity}")
            require(type(frame["sourcePts"]) is int and fraction(frame["sourceTimeBase"]) == Fraction(1, 90000),
                    f"Original RTP media time base or PTS lost on {identity}")
            require(segment["codec"] == ("h264" if identity == FRONT_ID else "ffv1"), "Track mode changed codec")
    first_late = index_frames(tracks[LATE_ID])[0][1]
    require(
        all(first_late["hostRelativeNs"] > index_frames(tracks[identity])[0][1]["hostRelativeNs"] + 600_000_000
            for identity in (FRONT_ID, REAR_ID)),
        "Late-source witness did not start substantially after both RTSP sources",
    )
    return tracks


def h264_slice_digests(args, media):
    raw = command([
        args.ffmpeg, "-v", "error", "-i", media, "-map", "0:v:0", "-c:v", "copy",
        "-bsf:v", "h264_mp4toannexb", "-f", "h264", "-",
    ])
    nals = re.split(rb"\x00\x00\x00?\x01", raw)
    digests = {hashlib.sha256(nal.rstrip(b"\0")).hexdigest() for nal in nals if nal and (nal[0] & 31) in (1, 5)}
    require(digests, f"No H.264 VCL slice data in {media}")
    return digests


def check_segment_media(args, session, identity, segment, fixtures, clip=None):
    path = track_directory(session, identity) / segment["media"]
    stream, decoded = ffprobe_frames(args, path)
    ids = decode_charts(args, path, max_frames=len(decoded))
    require(len(ids) == len(decoded), f"External decoder and frame probe disagree in {path}")
    require(stream["codec_name"] == segment["codec"] and Fraction(stream["time_base"]) == fraction(segment["timeBase"]),
            "Indexed codec/time base differs from independent FFprobe")
    decoded_by_pts = {int(row["pts"]): frame_id for row, frame_id in zip(decoded, ids, strict=True)}
    require(len(decoded_by_pts) == len(decoded), f"Duplicate output PTS in {path}")
    require(set(decoded_by_pts) == {row["outputPts"] for row in segment["frames"]}, "Indexed frame PTS differ from media")
    if clip is not None:
        require(all(clip.contains(frame_id) for frame_id in ids), f"Visible chart IDs came from a different source: {ids}")
        for previous, frame in zip(segment["frames"], segment["frames"][1:]):
            old_id, new_id = (decoded_by_pts[entry["outputPts"]] for entry in (previous, frame))
            advance = Fraction(frame["sourcePts"] - previous["sourcePts"]) * fraction(frame["sourceTimeBase"]) * clip.rate
            cycle = clip.last_id - clip.first_id + 1
            require(advance.denominator == 1 and advance > 0 and advance % cycle == (new_id - old_id) % cycle,
                    f"Visible frame identity disagrees with source media timestamps in {path}")
    if segment["codec"] == "h264":
        require(clip is not None and h264_slice_digests(args, path) <= h264_slice_digests(args, clip.path(fixtures)),
                "Remux track did not preserve original H.264 VCL slice bytes")
    if identity == LATE_ID:
        for frame in segment["frames"]:
            expected = LATE_FIRST_ID + (frame["sourceSequence"] - 1) % (LATE_LAST_ID - LATE_FIRST_ID + 1)
            require(decoded_by_pts[frame["outputPts"]] == expected, "Stored ROS frame does not match its producer sequence")
    return decoded_by_pts


def sample_camera(args, session, name, session_ns, identity, status, expected=None, identities=IDENTITIES):
    png = args.output / f"{name}.png"
    document = json.loads(command([
        args.renderer, "--sample-camera-session", session, str(session_ns), *identity, png,
    ]))
    require(document["sessionNs"] == session_ns, "Sample did not preserve the requested session time")
    track = index_tracks(document, identities)[identity]
    require(track["status"] == status, f"{name} expected {status}: {track}")
    if identity in (FRONT_ID, LATE_ID):
        require("sourceDecodeHardware" not in track, f"{name} invented source decode hardware")
    if status == "available":
        segment, frame, expected_id = expected
        require(track["frame"] is not None and png.is_file(), f"{name} did not decode an available frame")
        require("playbackDecodeHardware" in track, f"{name} omitted the selected playback decoder")
        require(
            track["frame"] == frame and track["segmentOrdinal"] == segment["ordinal"]
            and track["timeBase"] == segment["timeBase"]
            and track["media"] == f"{track_directory(session, identity).name}/{segment['media']}",
            f"{name} resolved to a different segment or indexed source frame",
        )
        with Image.open(png) as decoded:
            image = decoded.convert("RGB")
            require(image.size == (WIDTH, HEIGHT), f"Incorrect sampled PNG dimensions in {png}")
            actual_id = read_chart(lambda x, y: image.getpixel((x, y)), png, 14)
            require(actual_id == expected_id, f"{name} expected visible ID {expected_id}, got {actual_id}")
        document["decodedVisibleId"] = actual_id
    else:
        require(track["frame"] is None and not png.exists() and "playbackDecodeHardware" not in track,
                f"{name} returned a frame or decoder outside known availability")
    write_json(args.output / f"{name}.json", document)
    return document


def named_samples(args, session, tracks, fixtures):
    front, rear, late = (tracks[identity] for identity in IDENTITIES)
    front_first = front["segments"][0]
    front_last = front["segments"][-1]
    front_first_ids = check_segment_media(args, session, FRONT_ID, front_first, fixtures, FRONT)
    front_last_ids = check_segment_media(args, session, FRONT_ID, front_last, fixtures, FRONT_RETURN)
    check_segment_media(args, session, LATE_ID, late["segments"][0], fixtures)
    gaps = [item for item in front["gaps"] if item["reason"] == "disconnected"]
    gap = max(gaps, key=lambda item: item["endNs"] - item["startNs"], default=None)
    require(gap and gap["endNs"] - gap["startNs"] >= 500_000_000,
            "The known front disconnect did not produce an explicit gap")
    rear_at_gap = next(
        ((segment, frame) for segment, frame in index_frames(rear)
         if gap["startNs"] < frame["sessionNs"] < gap["endNs"]), None,
    )
    require(rear_at_gap is not None, "No uninterrupted rear-camera frames during the front outage")
    rear_segment, rear_frame = rear_at_gap
    rear_ids = check_segment_media(args, session, REAR_ID, rear_segment, fixtures, REAR)
    first_frame = front_first["frames"][len(front_first["frames"]) // 2]
    latest_frame = front_last["frames"][len(front_last["frames"]) // 2]
    first_start = front_first["frames"][0]["sessionNs"]
    require(first_start > 0, "Fixture requires an observable mapped pre-start interval")
    sample_camera(args, session, "front-prestart", first_start - 1, FRONT_ID, "notStarted")
    before = sample_camera(args, session, "front-before-disconnect", first_frame["sessionNs"], FRONT_ID, "available",
                           (front_first, first_frame, front_first_ids[first_frame["outputPts"]]))
    outage = sample_camera(args, session, "front-disconnected", rear_frame["sessionNs"], FRONT_ID, "gap")
    require(index_tracks(outage)[FRONT_ID]["gap"] == gap, "Sample did not return the known indexed gap")
    rear_witness = sample_camera(args, session, "rear-during-disconnect", rear_frame["sessionNs"], REAR_ID, "available",
                                (rear_segment, rear_frame, rear_ids[rear_frame["outputPts"]]))
    recovered = sample_camera(args, session, "front-recovered", latest_frame["sessionNs"], FRONT_ID, "available",
                              (front_last, latest_frame, front_last_ids[latest_frame["outputPts"]]))
    sample_camera(args, session, "survey-unsynchronized", latest_frame["sessionNs"], LATE_ID, "unsynchronized")
    return {"gap": gap, "visibleIds": {
        "frontBefore": before["decodedVisibleId"], "rearDuring": rear_witness["decodedVisibleId"],
        "frontAfter": recovered["decodedVisibleId"],
    }}


def graceful_recording(args, fixtures):
    session = args.output / "complete-session"
    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, args, port)
        job, snapshot = job_document(args.output, port)
        front, _ = publish_clip(stack, args, port, fixtures, FRONT)
        rear, _ = publish_clip(stack, args, port, fixtures, REAR)
        record = start(stack, args.output, "record-complete", [
            args.renderer, "--record-camera-session", job, str(RECORD_SECONDS), session,
        ])
        wait_initial_segments(record, session)
        stop_owned(front)
        stop_ros, ros_task = start_ros_fixture(stack, snapshot, fixtures)
        time.sleep(1.7)
        returned, _ = publish_clip(stack, args, port, fixtures, FRONT_RETURN)
        require(record.wait(timeout=RECORD_SECONDS + 4) == 0, "Native recorder did not stop gracefully")
        stop_ros.set()
        require(ros_task.result(timeout=3) >= 12, "Late ROS fixture did not publish enough source frames")
        require(rear.poll() is None and returned.poll() is None, "An active publisher stopped unexpectedly")
    recording = inspect_session(args, session)
    write_json(args.output / "complete-inspect.json", recording)
    tracks = check_recording(args, session, recording)
    return named_samples(args, session, tracks, fixtures)


def forced_recovery(args, fixtures):
    relay_args = argparse.Namespace(**vars(args))
    relay_args.output = args.output / "interrupted-fixture"
    relay_args.output.mkdir()
    session = args.output / "interrupted-session"

    def staged_media():
        return {
            path.relative_to(session).as_posix()
            for path in session.glob("track-*/*.partial.*")
            if path.suffix in {".mp4", ".mkv"}
        }

    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, relay_args, port)
        job, _ = job_document(relay_args.output, port)
        publish_clip(stack, relay_args, port, fixtures, FRONT)
        publish_clip(stack, relay_args, port, fixtures, REAR)
        recorder = start(stack, relay_args.output, "record-interrupted", [
            args.renderer, "--record-camera-session", job, "30", session,
        ])
        wait_initial_segments(recorder, session)
        wait_recording(
            recorder, staged_media,
            "an actual staged media tail next to committed segments",
        )
        recorder.kill()
        require(recorder.wait(timeout=5) != 0, "Forced recorder exit was reported as clean")
        staged = staged_media()
        require(staged, "No physical staged media remained after the forced exit")
    recording = inspect_session(args, session)
    write_json(args.output / "interrupted-inspect.json", recording)
    tracks = index_tracks(recording)
    require(recording["state"] != "complete" and recording["incompleteTail"], "Reopen did not report the interrupted tail")
    require(any(name in recording["incompleteTail"] for name in staged), "A real unfinished segment disappeared on reopen")
    for identity in (FRONT_ID, REAR_ID):
        require(tracks[identity]["segments"], f"Reopen lost previously committed tracks for {identity}")
        require(not any(".partial." in seg["media"] for seg in tracks[identity]["segments"]), "Tail was surfaced as complete media")
    segment = tracks[FRONT_ID]["segments"][0]
    ids = check_segment_media(args, session, FRONT_ID, segment, fixtures, FRONT)
    frame = segment["frames"][len(segment["frames"]) // 2]
    witness = sample_camera(args, session, "interrupted-complete-frame", frame["sessionNs"], FRONT_ID, "available",
                            (segment, frame, ids[frame["outputPts"]]))
    return {"incompleteTail": recording["incompleteTail"], "reopenedVisibleId": witness["decodedVisibleId"]}


def segment_limit(args, fixtures):
    relay_args = argparse.Namespace(**vars(args))
    relay_args.output = args.output / "limited-fixture"
    relay_args.output.mkdir()
    session = args.output / "limited-session"
    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, relay_args, port)
        job, _ = job_document(relay_args.output, port, limit_to_front=True)
        publish_clip(stack, relay_args, port, fixtures, FRONT)
        recorder = start(stack, relay_args.output, "record-limited", [
            args.renderer, "--record-camera-session", job, "30", session,
        ])
        require(recorder.wait(timeout=10) == 0, "Checkpoint cap did not stop the recorder cleanly")
    recording = inspect_session(args, session)
    write_json(args.output / "limited-inspect.json", recording)
    require(recording["state"] == "limited" and not recording["incompleteTail"],
            "Checkpoint cap did not produce an honest, cleanly committed limit state")
    track = index_tracks(recording, (FRONT_ID,))[FRONT_ID]
    require(len(track["segments"]) == 1, "Single-checkpoint limit did not commit exactly one segment")
    segment, = track["segments"]
    ids = check_segment_media(args, session, FRONT_ID, segment, fixtures, FRONT)
    frame = segment["frames"][len(segment["frames"]) // 2]
    witness = sample_camera(args, session, "limited-complete-frame", frame["sessionNs"], FRONT_ID, "available",
                            (segment, frame, ids[frame["outputPts"]]), identities=(FRONT_ID,))
    return {"committedSegments": len(track["segments"]), "reopenedVisibleId": witness["decodedVisibleId"]}


def ros_odd_h264(args):
    robot = "ros-fixture"
    cameras = (("odd", 161, 96, "h264Mp4"), ("even", 96, 96, "ffv1Matroska"))
    stamp_ns = 125_000_000
    color = (34, 162, 210)
    feeds, tracks, snapshots = [], [], []
    for camera, width, height, encoding in cameras:
        optical_frame = camera + "_optical"
        snapshot = args.output / f"{camera}.bin"
        feeds.append({"robotId": robot, "cameraId": camera, "source": "ros2", "snapshot": snapshot.name,
                      "opticalFrame": optical_frame, "staleMs": 600})
        tracks.append({"robotId": robot, "cameraId": camera, "mode": "reencode", "encoding": encoding,
                       "clock": {"domain": "ros", "sourceAnchorNs": 42 * NANOSECONDS, "sessionAnchorNs": 0,
                                 "provenance": "fixtureCalibration"}})
        calibration = {**CALIBRATION,
                       "k": [150, 0, width / 2, 0, 150, height / 2, 0, 0, 1],
                       "p": [150, 0, width / 2, 0, 0, 150, height / 2, 0, 0, 0, 1, 0],
                       "roi": {**CALIBRATION["roi"], "width": width, "height": height}}
        calibration_id = hashlib.sha256(encode_json({"opticalFrame": optical_frame, "width": width, "height": height,
                                                     "calibration": calibration})).hexdigest()
        metadata = {"schema": "container.ros-camera-snapshot", "version": 1, "robotId": robot, "cameraId": camera,
                    "session": "01" * 16, "sequence": 1, "width": width, "height": height, "encoding": "rgb8",
                    "opticalFrame": optical_frame, "acquisitionStamp": {"seconds": 42, "nanoseconds": stamp_ns},
                    "calibrationId": calibration_id, "calibration": calibration, "droppedImages": 0}
        snapshots.append((snapshot, metadata, bytes(color) * width * height))

    write_json(args.output / "feeds.json", {"version": 1, "feeds": feeds})
    job = args.output / "record-job.json"
    write_json(job, {"version": 1, "cameraConfig": "feeds.json", "tracks": tracks})
    session = args.output / "session"
    failed_directory = session / "track-000"
    status_path = failed_directory / "track.status.json"
    log = args.output / "record-ros-odd-h264.log"
    with ExitStack() as stack:
        recorder = start(stack, args.output, log.stem, [args.renderer, "--record-camera-session", job, "8", session])
        wait_recording(recorder, (session / "session.json").is_file, "the ROS session manifest")
        path, metadata, pixels = snapshots[0]
        publish_ros_snapshot(path, {**metadata, "receivedUnixNanoseconds": time.time_ns()}, pixels)
        wait_recording(recorder, status_path.is_file, "the odd track's failed status", timeout=4.0)
        published_failure = json.loads(status_path.read_bytes())
        require(published_failure["state"] == "failed",
                "The odd H.264 track must fail before the healthy camera publishes")
        path, metadata, pixels = snapshots[1]
        publish_ros_snapshot(path, {**metadata, "receivedUnixNanoseconds": time.time_ns()}, pixels)
        require(recorder.wait(timeout=12) == 1, f"Expected a failed recording exit. See {log}")

    summary = json.loads(log.read_bytes().splitlines()[-1])
    odd_status, even_status = summary["tracks"]
    require(summary["state"] == odd_status["state"] == "failed" and
            "H.264 requires even video width and height." in odd_status["detail"],
            f"Expected an actionable odd-dimension failure: {summary}")
    require(json.loads(status_path.read_bytes()) == odd_status == published_failure,
            "The persisted terminal failure differs from the CLI summary")
    require(odd_status["observedFrames"] == 1 and
            odd_status["writtenFrames"] == odd_status["segments"] == odd_status["committedBytes"] == 0 and
            "encodeHardware" not in odd_status and "sourceDecodeHardware" not in odd_status and
            list(failed_directory.iterdir()) == [status_path],
            "The failed track must not publish media, partial files, segments, or hardware provenance")

    identities = tuple((robot, camera) for camera, *_ in cameras)
    recording = inspect_session(args, session)
    indexed = index_tracks(recording, identities)
    odd, even = (indexed[identity] for identity in identities)
    require(recording["state"] == "failed" and not recording["incompleteTail"] and not odd["segments"] and
            odd["recordingStatus"] == odd_status, "Reopening the session lost the track's terminal failure")
    require(even_status["state"] == "complete" and even_status["writtenFrames"] == 1 and
            even["recordingStatus"] == even_status, "The healthy camera failed to record alongside the rejected track")
    segment, = even["segments"]
    require((segment["codec"], segment["width"], segment["height"], segment["calibrationId"]) ==
            ("ffv1", 96, 96, metadata["calibrationId"]), f"Incorrect FFV1 frame provenance: {segment}")
    frame, = segment["frames"]
    require(frame["sessionNs"] == stamp_ns and frame["sourceSequence"] == 1 and
            frame["acquisition"] == {"clock": "ros", "nanoseconds": 42 * NANOSECONDS + stamp_ns, "source": "rosHeader"},
            "The recorded frame lost its mapped ROS clock or sequence")
    png = args.output / "healthy-ffv1-frame.png"
    evidence = json.loads(command([args.renderer, "--sample-camera-session", session, str(stamp_ns), *identities[1], png]))
    sampled = index_tracks(evidence, identities)
    require(sampled[identities[1]]["status"] == "available" and sampled[identities[1]]["frame"] == frame and
            sampled[identities[0]]["status"] == "empty" and sampled[identities[0]]["frame"] is None,
            f"Could not sample only the healthy recorded frame: {evidence}")
    with Image.open(png) as decoded:
        require(decoded.size == (96, 96) and decoded.convert("RGB").getextrema() == tuple((value, value) for value in color),
                "The healthy archived FFV1 frame did not decode to the source RGB pixels")
    return {"summary": summary, "archive": recording, "sample": evidence, "samplePng": str(png)}


def ros_h264_byte_limit(args):
    robot, camera, optical_frame = "byte-limit-robot", "detail-camera", "detail_optical"
    identity = {"robotId": robot, "cameraId": camera}
    width, height, cap, interval = 960, 540, 65_536, 50_000_000
    snapshot, job, session = (args.output / name for name in ("camera.bin", "record-job.json", "session"))
    write_json(args.output / "feeds.json", {"version": 1, "feeds": [{**identity, "source": "ros2",
        "snapshot": snapshot.name, "opticalFrame": optical_frame, "staleMs": 1800}]})
    write_json(job, {"version": 1, "cameraConfig": "feeds.json", "segmentBytes": cap, "segmentMs": 1000,
        "tracks": [{**identity, "mode": "reencode", "encoding": "h264Mp4", "nominalDurationNs": interval,
                    "clock": {"domain": "ros", "sourceAnchorNs": 42 * NANOSECONDS, "sessionAnchorNs": 0,
                              "provenance": "fixtureCalibration"}}]})
    calibration = {**CALIBRATION, "k": [600, 0, width / 2, 0, 600, height / 2, 0, 0, 1],
        "p": [600, 0, width / 2, 0, 0, 600, height / 2, 0, 0, 0, 1, 0],
        "roi": {**CALIBRATION["roi"], "width": width, "height": height}}
    calibration_id = hashlib.sha256(encode_json({"opticalFrame": optical_frame, "width": width, "height": height,
                                                "calibration": calibration})).hexdigest()
    metadata = {**identity, "schema": "container.ros-camera-snapshot", "version": 1, "session": "01" * 16,
        "width": width, "height": height, "encoding": "rgb8", "opticalFrame": optical_frame,
        "calibrationId": calibration_id, "calibration": calibration, "droppedImages": 0}
    env = dict(os.environ, CONTAINER_VIDEO_ENCODE="vulkan", CONTAINER_VIDEO_DECODE="software")
    env.setdefault("CONTAINER_VIDEO_ENCODE_DEVICE", "0")
    track = session / "track-000"
    checkpoint = [track / f"segment-000001.{suffix}" for suffix in ("mp4", "json")]
    track_status = track / "track.status.json"
    log = args.output / "record-ros-h264-byte-limit.log"
    color = (34, 162, 210)
    flat = bytes(color) * width * height
    noise = random.Random(463018)
    first = checkpoint_hashes = None
    with ExitStack() as stack:
        recorder = start(stack, args.output, log.stem, [args.renderer, "--record-camera-session", job, "9", session], env=env)
        wait_recording(recorder, (session / "session.json").is_file, "the ROS session manifest")
        for sequence in range(1, 88):
            if recorder.poll() is not None:
                break
            if first is None and track_status.is_file():
                first = json.loads(track_status.read_bytes())
                require(first["state"] == "recording" and first["segments"] == 1, f"No earlier checkpoint: {first}")
                checkpoint_hashes = [hashlib.sha256(path.read_bytes()).hexdigest() for path in checkpoint]
            require(first or sequence <= 42, f"No flat segment checkpoint. See {log}")
            tick = (sequence - 1) * interval
            publish_ros_snapshot(snapshot, {**metadata, "sequence": sequence,
                "acquisitionStamp": {"seconds": 42 + tick // NANOSECONDS, "nanoseconds": tick % NANOSECONDS},
                "receivedUnixNanoseconds": time.time_ns()}, noise.randbytes(len(flat)) if first else flat)
            time.sleep(0.085)
        require(recorder.wait(timeout=12) == 1, f"Expected a failed recording exit. See {log}")

    summary = json.loads(log.read_bytes().splitlines()[-1])
    final, = summary["tracks"]
    recording = inspect_session(args, session)
    write_json(args.output / "recording.json", recording)
    archived = index_tracks(recording, ((robot, camera),))[(robot, camera)]
    require(final["detail"] == f"The encoded video exceeds its configured byte limit of {cap} bytes.",
            f"Wrong late failure: {final}")
    require(summary["state"] == recording["state"] == final["state"] == "failed" and
            final == archived["recordingStatus"] == json.loads(track_status.read_bytes()), "Failure status did not survive reopen")
    segment, = archived["segments"]
    hardware, failed = segment["encodeHardware"], final["failedEncodeHardware"]
    require(hardware == final["encodeHardware"] == first["encodeHardware"] and
            hardware["backend"] == failed["backend"] == "vulkan" and hardware["device"] == failed["device"] and
            hardware["vulkanDeviceUuid"] and hardware["vulkanDeviceUuid"] == failed["vulkanDeviceUuid"], final)
    require(final["writtenFrames"] == first["writtenFrames"] == segment["frameCount"] < final["observedFrames"] and
            final["segments"] == 1 and segment["mediaBytes"] < cap and not recording["incompleteTail"] and
            set(track.iterdir()) == {*checkpoint, track_status} and
            checkpoint_hashes == [hashlib.sha256(path.read_bytes()).hexdigest() for path in checkpoint],
            "The failed segment altered an earlier checkpoint or left unpublished files")
    frame = segment["frames"][0]
    png = args.output / "earlier-segment.png"
    sample = json.loads(command([args.renderer, "--sample-camera-session", session, str(frame["sessionNs"]), robot, camera, png]))
    sampled, = sample["tracks"]
    require(sampled["status"] == "available" and sampled["frame"] == frame, "Could not reopen the committed frame")
    with Image.open(png) as decoded:
        pixel = decoded.convert("RGB").getpixel((width // 2, height // 2))
        require(decoded.size == (width, height) and max(abs(a - b) for a, b in zip(pixel, color, strict=True)) <= 6,
                f"The committed frame no longer decodes to the source color: {pixel}")
    return {"summary": summary, "archive": recording, "sample": sample, "checkpointSha256": checkpoint_hashes}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    for name in ["mediamtx", "ffmpeg", "ffprobe"]:
        parser.add_argument("--" + name, type=Path)
    parser.add_argument("--renderer", type=Path, help="Omit to verify the synthetic RTSP fixture only")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--ros-odd-h264", action="store_true", help="Test ROS H.264 dimension rejection without RTSP or FFmpeg tools")
    modes.add_argument("--ros-h264-byte-limit", action="store_true", help="Test a late Vulkan H.264 segment byte-limit failure")
    args = parser.parse_args()
    ros_check = ros_odd_h264 if args.ros_odd_h264 else ros_h264_byte_limit if args.ros_h264_byte_limit else None
    if ros_check:
        if args.renderer is None:
            parser.error("ROS camera checks require --renderer")
    elif any(getattr(args, name) is None for name in ("mediamtx", "ffmpeg", "ffprobe")):
        parser.error("the RTSP fixture requires --mediamtx, --ffmpeg and --ffprobe")
    args.output = args.output.resolve()
    for name in ["mediamtx", "ffmpeg", "ffprobe", "renderer"]:
        executable = getattr(args, name)
        if executable is not None:
            setattr(args, name, executable.resolve(strict=True))
    args.output.mkdir(parents=True, exist_ok=False)
    if ros_check:
        write_json(args.output / "result.json", ros_check(args))
        print(f"ROS H.264 regression passed. Evidence written to {args.output}")
        return
    fixtures = make_fixtures(args)
    if args.renderer is not None:
        report = {
            "recording": graceful_recording(args, fixtures),
            "interrupted": forced_recovery(args, fixtures),
            "segmentLimit": segment_limit(args, fixtures),
        }
    else:
        with ExitStack() as stack:
            port = loopback_port()
            start_relay(stack, args, port)
            report = fixture_only(args, fixtures, stack, port)
    write_json(args.output / "result.json", report)
    print(f"Camera session regression passed. Evidence written to {args.output}")


if __name__ == "__main__":
    main()

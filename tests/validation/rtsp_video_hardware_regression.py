#!/usr/bin/env python3
"""Verify live Vulkan Video fallback at an in-band H.264 RTSP profile change."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import subprocess
import time

from live_camera_rtsp_runtime_regression import (
    NO_WINDOW, loopback_port, publish, require, start, start_relay, stop_owned, write_json,
)


SIZE = (192, 112)
RATE = 8
BEFORE = 44
AFTER = 48
RTP_CLOCK = 90_000
PALETTE = {"red": (253, 0, 0), "blue": (0, 0, 255), "green": (1, 128, 1), "yellow": (253, 253, 0)}


def command(args):
    result = subprocess.run(args, capture_output=True, timeout=30, creationflags=NO_WINDOW)
    require(result.returncode == 0, f"{Path(args[0]).name} failed: {result.stderr.decode(errors='replace')}")
    return result.stdout


def color_delta(first, second):
    return max(abs(left - right) for left, right in zip(first, second, strict=True))


def independent_decode(args, movie):
    result = json.loads(command([args.ffprobe, "-v", "error", "-select_streams", "v:0",
                                 "-show_entries", "stream=time_base:frame=pts,key_frame,pix_fmt,width,height,pict_type",
                                 "-of", "json", movie]))
    pixels = command([args.ffmpeg, "-nostdin", "-v", "error", "-hwaccel", "none", "-i", movie,
                      "-vf", "scale=2:2", "-fps_mode", "passthrough", "-an", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"])
    require(len(pixels) == len(result["frames"]) * 12, f"{movie.name} FFmpeg and ffprobe frame counts differ")
    require(result["streams"] == [{"time_base": "1/1000"}], f"{movie.name} does not have the expected Matroska clock")
    for index, frame in enumerate(result["frames"]):
        frame["rgb"] = list(pixels[12 * index:12 * index + 3])
    return result


def make_fixture(args, reordered):
    for name, count, profile, pixel, gop, b_frames in (
        ("red", BEFORE, "high", "yuv420p", RATE, 2 if reordered else 0),
        ("green", AFTER, "high444", "yuv444p", AFTER, 0),
    ):
        filters = f"format={pixel}"
        if name == "green":
            # The only 4:4:4 IDR is visibly distinct from its dependent pictures.
            filters += ",drawbox=color=blue:t=fill:enable='eq(n,0)'"
        command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", f"color=c={name}:s={SIZE[0]}x{SIZE[1]}:r={RATE}",
                 "-vf", filters, "-frames:v", str(count), "-an", "-c:v", "libx264", "-threads", "1",
                 "-pix_fmt", pixel, "-profile:v", profile, "-tune", "zerolatency", "-preset", "veryfast", "-bf", str(b_frames),
                 "-g", str(gop), "-sc_threshold", "0", "-x264-params", "repeat-headers=1:open-gop=0",
                 "-video_track_timescale", str(RTP_CLOCK), args.output / f"{name}.mp4"])
    concat = args.output / "join.ffconcat"
    concat.write_text("ffconcat version 1.0\nfile red.mp4\nduration 5.5\nfile green.mp4\n", encoding="ascii")
    joined = args.output / "joined.mkv"
    command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "concat", "-i", concat, "-map", "0:v:0", "-c:v", "copy", joined])
    reference = independent_decode(args, joined)
    frames = reference["frames"]
    require([index for index, row in enumerate(frames) if row["key_frame"]] == [*range(0, BEFORE, RATE), BEFORE],
            "The joined source has unexpected keyframes")
    require([row["pts"] for row in frames] == [index * (1000 // RATE) for index in range(BEFORE + AFTER)],
            "Joined source frame count or PTS differs")
    require(any(row["pict_type"] == "B" for row in frames[:BEFORE]) == reordered, "Unexpected pre-switch frame reordering")
    for index, row in enumerate(frames):
        color = "red" if index < BEFORE else "blue" if index == BEFORE else "green"
        require((row["width"], row["height"]) == SIZE and row["pix_fmt"] == ("yuv420p" if index < BEFORE else "yuv444p")
                and color_delta(row["rgb"], PALETTE[color]) <= 4, f"Unexpected source frame {index}: {row}")
    write_json(args.output / "independent-source.json", reference)
    return joined, frames


def wait_publishers(args, front, rear):
    log = args.output / "mediamtx.log"
    deadline = time.monotonic() + 4
    while time.monotonic() < deadline:
        require(front.poll() is None and rear.poll() is None, "A fixture publisher stopped before opening its path")
        contents = log.read_text(encoding="utf-8", errors="replace")
        if all(f"is publishing to path '{path}'" in contents for path in ("front", "rear")):
            return
        time.sleep(0.05)
    raise AssertionError("MediaMTX did not open both fixture paths")


def start_probe(stack, args, label, url, backend):
    environment = os.environ.copy()
    environment.update(CONTAINER_VIDEO_DECODE=backend, CONTAINER_VIDEO_DECODE_DEVICE=str(args.device))
    return start(stack, args.output, label, [args.media_probe, "--rtsp", url], environment)


def read_probe(path):
    rows = [json.loads(line) for line in path.read_bytes().split(b"\n")[:-1] if line.startswith(b"{")]
    return ([row for row in rows if row["kind"] == "packet"], [row for row in rows if row["kind"] == "frame"])


def boundary_frame(frames, name):
    candidates = [frame for frame in frames if color_delta(frame["rgb"], PALETTE["blue"]) <= 4]
    require(len(candidates) == 1, f"{name} observed {len(candidates)} blue boundary IDRs instead of one")
    return candidates[0]


def relative_window(rows, boundary, units_per_second):
    first = boundary - 2 * units_per_second
    last = boundary + (AFTER - 1) * (units_per_second // RATE)
    return [(row["pts"] - boundary, row) for row in rows if row["pts"] is not None and first <= row["pts"] <= last]


def qualify(args, source, reference):
    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, args, port)
        front_url, rear_url = (f"rtsp://127.0.0.1:{port}/{path}" for path in ("front", "rear"))
        front = start(stack, args.output, "publish-front", [args.ffmpeg, "-nostdin", "-v", "warning", "-re", "-i", source,
                      "-map", "0:v:0", "-c:v", "copy", "-rtsp_transport", "tcp", "-f", "rtsp", front_url])
        rear = publish(stack, args, "publish-rear", rear_url, SIZE, RATE, "yellow")
        wait_publishers(args, front, rear)
        probes = {backend: start_probe(stack, args, backend, front_url, backend) for backend in ("vulkan", "software")}
        healthy = start_probe(stack, args, "healthy-rear", rear_url, "vulkan")
        received = args.output / "independent-received.mkv"
        # A subscriber can first receive untimestamped pictures from a partial
        # GOP. Keep the independent copy timestamped without filling gaps in
        # the transition window checked below.
        capture = start(stack, args.output, "independent-receiver", [args.ffmpeg, "-nostdin", "-v", "warning", "-rtsp_transport", "tcp",
                        "-timeout", "3000000", "-analyzeduration", "800000", "-i", front_url, "-map", "0:v:0", "-c:v", "copy",
                        "-bsf:v", "noise=drop='eq(pts,nopts)'", received])
        for label, probe in {"front publisher": front, **probes, "independent receiver": capture}.items():
            require(probe.wait(timeout=20) == 0, f"{label} stopped with exit code {probe.returncode}; see its log")
        require(healthy.poll() is None and rear.poll() is None, "The healthy stream stopped during front fallback")
        stop_owned(healthy)

    relay_log = (args.output / "mediamtx.log").read_text(encoding="utf-8", errors="replace")
    require(relay_log.count("is publishing to path 'front'") == 1 and relay_log.count("is reading from path 'front'") == 3,
            "The front publisher or one of its three readers opened another session")
    captures = {key: read_probe(args.output / f"{key}.log") for key in (*probes, "healthy-rear")}
    independent = independent_decode(args, received)
    write_json(args.output / "independent-rtsp.json", independent)

    independent_frames = independent["frames"]
    independent_boundary = boundary_frame(independent_frames, "Independent FFmpeg capture")
    captured = relative_window(independent_frames, independent_boundary["pts"], 1000)
    expected_offsets = list(range(-2 * RATE, AFTER))
    require([offset for offset, _ in captured] == [index * (1000 // RATE) for index in expected_offsets],
            "Independent RTSP decode did not receive the full expected transition window")
    for index, (_, actual) in zip(expected_offsets, captured, strict=True):
        source_row = reference[BEFORE + index]
        require(all(actual[key] == source_row[key] for key in ("key_frame", "pix_fmt", "width", "height"))
                and color_delta(actual["rgb"], source_row["rgb"]) <= 2, f"Relay changed source frame offset {index}")

    expected_rtp = [index * (RTP_CLOCK // RATE) for index in expected_offsets]
    packet_witnesses = {}
    matches = {}
    for backend in probes:
        packets, frames = captures[backend]
        boundary = boundary_frame(frames, backend)
        frame_window = relative_window(frames, boundary["pts"], RTP_CLOCK)
        actual_rtp = [offset for offset, _ in frame_window]
        require(actual_rtp == expected_rtp,
                f"{backend} missing RTP offsets {sorted(set(expected_rtp) - set(actual_rtp))}, "
                f"extra RTP offsets {sorted(set(actual_rtp) - set(expected_rtp))} or frames out of order")
        packet_window = relative_window(packets, boundary["pts"], RTP_CLOCK)
        require(sorted(offset for offset, _ in packet_window) == expected_rtp,
                f"{backend} did not tap each access unit exactly once")
        packet_witnesses[backend] = [(offset, row["idr"], row["bytes"], row["payloadHash"]) for offset, row in packet_window]
        require([offset for offset, row in packet_window if offset >= 0 and row["idr"]] == [0],
                f"{backend} did not receive the sole 4:4:4 IDR followed by dependent frames")
        for (offset, frame), (_, independently_decoded) in zip(frame_window, captured, strict=True):
            require(frame["timeBase"] == {"numerator": 1, "denominator": RTP_CLOCK}
                    and (frame["width"], frame["height"]) == SIZE
                    and color_delta(frame["rgb"], independently_decoded["rgb"]) <= 4,
                    f"{backend} geometry, clock or pixel differs at RTP offset {offset}: {frame}")
            accelerated = backend == "vulkan" and offset < 0
            hardware = frame["hardware"]
            require(hardware["backend"] == ("vulkan" if accelerated else "software")
                    and hardware["surfaceLimit"] == (32 if accelerated else 0),
                    f"{backend} presented unexpected hardware at RTP offset {offset}: {hardware}")
            if backend == "vulkan":
                require(bool(hardware["device"]) if accelerated else "progressive 8-bit 4:2:0 H.264" in hardware["reason"],
                        f"{backend} missing device or profile fallback reason at RTP offset {offset}: {hardware}")
        matches[backend] = {"boundary": boundary, "framesCompared": len(frame_window), "packetsCompared": len(packet_window)}
    require(packet_witnesses["vulkan"] == packet_witnesses["software"], "Vulkan changed the tapped H.264 access units or their order")
    rear_frames = [row for row in captures["healthy-rear"][1] if row["pts"] is not None]
    require(len(rear_frames) >= 5 * RATE
            and all(right["pts"] - left["pts"] == RTP_CLOCK // RATE for left, right in zip(rear_frames, rear_frames[1:]))
            and all(row["hardware"]["backend"] == "vulkan" and color_delta(row["rgb"], PALETTE["yellow"]) <= 4 for row in rear_frames),
            "The independent Vulkan stream lost frames, color, or hardware during front fallback")
    return {"front": matches, "rearFrames": len(rear_frames), "relativeRtpPts": expected_rtp}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("media-probe", "mediamtx", "ffmpeg", "ffprobe", "output"):
        parser.add_argument("--" + flag, type=Path, required=True)
    parser.add_argument("--device", type=int, default=0, help="Vulkan device ordinal")
    parser.add_argument("--include-in-order", action="store_true", help="Also verify a no-B-frame predecessor")
    args = parser.parse_args()
    for flag in ("media_probe", "mediamtx", "ffmpeg", "ffprobe"):
        setattr(args, flag, getattr(args, flag).resolve(strict=True))
    require(args.device >= 0, "The Vulkan device ordinal must be nonnegative")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    result = {}
    for reordered in ([True, False] if args.include_in_order else [True]):
        label = "reordered" if reordered else "in-order"
        args.output = output / label
        args.output.mkdir()
        source, reference = make_fixture(args, reordered)
        result[label] = qualify(args, source, reference)
    write_json(output / "results.json", result)
    print(output / "results.json")


if __name__ == "__main__":
    main()
